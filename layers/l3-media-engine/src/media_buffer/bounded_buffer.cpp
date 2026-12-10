#include "bounded_buffer.hpp"

#include <rigtorp/SPSCQueue.h>

#include <cassert>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

namespace media {
namespace {

constexpr std::uint64_t micros_per_second = 1'000'000;

std::uint64_t add_drop_counts(std::uint64_t first, std::uint64_t second) {
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    return second > maximum - first ? maximum : first + second;
}

std::uint64_t sample_budget(Microseconds duration) {
    const auto micros = static_cast<std::uint64_t>(duration.count());
    return micros / micros_per_second * pcm_sample_rate_hz +
           micros % micros_per_second * pcm_sample_rate_hz / micros_per_second;
}

Microseconds sample_duration(std::uint64_t samples) {
    // Split the conversion to keep the intermediate sample product bounded.
    const auto seconds = samples / pcm_sample_rate_hz;
    const auto partial = samples % pcm_sample_rate_hz * micros_per_second / pcm_sample_rate_hz;
    const auto maximum = static_cast<std::uint64_t>(Microseconds::max().count());
    if (seconds > (maximum - partial) / micros_per_second) {
        return Microseconds::max();
    }
    return Microseconds{static_cast<Microseconds::rep>(seconds * micros_per_second + partial)};
}

std::optional<Error> operation_error(const Operation& op) {
    if (op.stop.stop_requested()) {
        return Error{ErrorCode::operation_aborted, "buffer operation canceled"};
    }
    if (Clock::now() >= op.deadline) {
        return Error{ErrorCode::deadline_exceeded, "buffer deadline exceeded"};
    }
    return std::nullopt;
}

template<class Ready>
void wait_for_change(std::condition_variable_any& condition, std::unique_lock<std::mutex>& lock,
                     const Operation& op, Ready ready) {
    if (op.deadline == Deadline::max()) {
        condition.wait(lock, op.stop, ready);
    } else {
        condition.wait_until(lock, op.stop, op.deadline, ready);
    }
}

}  // namespace

template<class Frame>
struct BoundedBuffer<Frame>::Storage {
    using Queue = rigtorp::SPSCQueue<Entry>;

    explicit Storage(std::size_t capacity) : entries(capacity) {}

    // The enclosing mutex serializes all accesses, including transfers of the
    // consumer role to a producer evicting old entries or to a stats caller.
    Queue entries;
};

template<class Frame>
BoundedBuffer<Frame>::BoundedBuffer(BufferSide side, OverflowPolicy policy, BufferLimits limits,
                                  std::optional<std::uint64_t> sample_limit)
    : side_(side), policy_(policy), limits_(limits), sample_limit_(sample_limit),
      storage_(std::make_unique<Storage>(limits.frames)) {}

template<class Frame>
BoundedBuffer<Frame>::~BoundedBuffer() = default;

template<class Frame>
Result<std::unique_ptr<BoundedBuffer<Frame>>> BoundedBuffer<Frame>::create(
    BufferSide side, OverflowPolicy policy, BufferLimits limits) {
    if (limits.frames == 0 || limits.payload_bytes == 0) {
        return Error{ErrorCode::invalid_config, "buffer capacities must be positive"};
    }
    // Reject pathological requests before SPSCQueue can clamp them. The
    // allocator checks the complete allocation, including the queue's slack.
    const auto max_slots = std::allocator_traits<std::allocator<Entry>>::max_size(std::allocator<Entry>{});
    if (limits.frames > max_slots) {
        return Error{ErrorCode::invalid_config, "buffer frame capacity is too large"};
    }
    std::optional<std::uint64_t> sample_limit;
    if (limits.audio_time) {
        if constexpr (std::is_same_v<Frame, VideoFrame>) {
            return Error{ErrorCode::invalid_config, "video buffer cannot have an audio time budget"};
        } else {
            if (*limits.audio_time <= Microseconds::zero()) {
                return Error{ErrorCode::invalid_config, "audio time budget must be positive"};
            }
            sample_limit = sample_budget(*limits.audio_time);
            if (*sample_limit == 0) {
                return Error{ErrorCode::invalid_config, "audio time budget cannot hold one sample"};
            }
        }
    }
    try {
        auto buffer = std::unique_ptr<BoundedBuffer>(new BoundedBuffer(side, policy, limits, sample_limit));
        if (buffer->storage_->entries.capacity() < limits.frames) {
            return Error{ErrorCode::invalid_config, "buffer did not allocate the requested frame capacity"};
        }
        return buffer;
    } catch (const std::length_error&) {
        return Error{ErrorCode::invalid_config, "buffer frame capacity is too large"};
    } catch (const std::bad_alloc&) {
        return Error{ErrorCode::invalid_config, "could not allocate requested buffer"};
    }
}

template<class Frame>
Result<typename BoundedBuffer<Frame>::Weight> BoundedBuffer<Frame>::measure(const Frame& frame) const {
    auto validation = validate_frame(frame);
    if (auto* error = std::get_if<Error>(&validation)) {
        return std::move(*error);
    }
    Weight weight{payload_bytes(frame), 0};
    if constexpr (std::is_same_v<Frame, AudioFrame>) {
        weight.samples = frame.samples.size() / frame.channels;
    }
    if (weight.bytes > limits_.payload_bytes ||
        (sample_limit_ && weight.samples > *sample_limit_)) {
        return Error{ErrorCode::capacity_exceeded, "frame exceeds buffer capacity"};
    }
    return weight;
}

template<class Frame>
bool BoundedBuffer<Frame>::fits(Weight weight) const {
    return storage_->entries.size() < limits_.frames &&
           weight.bytes <= limits_.payload_bytes - stats_.queued_bytes &&
           (!sample_limit_ || weight.samples <= *sample_limit_ - queued_samples_);
}

template<class Frame>
std::optional<Error> BoundedBuffer<Frame>::write_terminal_error() const {
    switch (state_) {
    case State::open:
        return std::nullopt;
    case State::failed:
        return failure_;
    case State::aborted:
        return Error{ErrorCode::operation_aborted, "buffer was aborted"};
    case State::sealed:
    case State::ended:
        return Error{ErrorCode::invalid_state, "buffer is sealed"};
    }
    return std::nullopt;
}

template<class Frame>
Result<EnqueueAck> BoundedBuffer<Frame>::try_push(Frame frame) {
    return enqueue(std::move(frame), OverflowPolicy::drop_oldest, {});
}

template<class Frame>
Result<EnqueueAck> BoundedBuffer<Frame>::push(Frame frame, Operation op) {
    return enqueue(std::move(frame), OverflowPolicy::wait, op);
}

template<class Frame>
Result<EnqueueAck> BoundedBuffer<Frame>::enqueue(Frame frame, OverflowPolicy policy, Operation op) {
    // Validation does not inspect queue state and may run outside the queue mutex.
    auto measured = measure(frame);
    std::unique_lock lock(mutex_);
    const auto reject = [&](Error error) -> Result<EnqueueAck> {
        ++stats_.rejected;
        return error;
    };
    if (auto error = write_terminal_error()) {
        return reject(std::move(*error));
    }
    if (policy != policy_) {
        return reject({ErrorCode::invalid_state, "submission does not match buffer policy"});
    }
    if (auto error = operation_error(op)) {
        return reject(std::move(*error));
    }
    if (auto* error = std::get_if<Error>(&measured)) {
        return reject(std::move(*error));
    }
    const auto weight = std::get<Weight>(measured);

    // A single waiting producer preserves the ordering checks through a capacity wait.
    if (last_sequence_) {
        if (side_ == BufferSide::egress && frame.meta.sequence <= *last_sequence_) {
            return reject({ErrorCode::invalid_frame, "egress sequence is not increasing"});
        }
        if (side_ == BufferSide::ingress && *last_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
            return reject({ErrorCode::capacity_exceeded, "ingress sequence is exhausted"});
        }
    }
    if (frame.meta.pts && last_pts_ && *frame.meta.pts < *last_pts_) {
        return reject({ErrorCode::invalid_frame, "frame PTS precedes the last known PTS"});
    }

    if (policy_ == OverflowPolicy::wait && !fits(weight)) {
        wait_for_change(changed_, lock, op, [&] { return state_ != State::open || fits(weight); });
        if (auto error = write_terminal_error()) {
            return reject(std::move(*error));
        }
        if (auto error = operation_error(op)) {
            return reject(std::move(*error));
        }
    }

    std::uint64_t removed = 0;
    while (!fits(weight)) {
        auto entry = pop_front();
        pending_drops_ = add_drop_counts(pending_drops_, add_drop_counts(1, entry.frame.meta.dropped_before));
        ++removed;
    }
    stats_.evicted += removed;
    if (side_ == BufferSide::ingress) {
        frame.meta.sequence = last_sequence_ ? *last_sequence_ + 1 : 0;
    }
    const EnqueueAck ack{frame.meta.sequence, removed};
    const auto pts = frame.meta.pts;
    if (!storage_->entries.try_emplace(Entry{std::move(frame), weight, Clock::now()})) {
        return reject({ErrorCode::invalid_state, "bounded queue refused an available slot"});
    }
    last_sequence_ = ack.sequence;
    if (pts) {
        last_pts_ = pts;
    }
    stats_.queued_bytes += weight.bytes;
    queued_samples_ += weight.samples;
    ++stats_.accepted;
    lock.unlock();
    changed_.notify_all();
    return ack;
}

template<class Frame>
typename BoundedBuffer<Frame>::Entry BoundedBuffer<Frame>::pop_front() {
    auto* front = storage_->entries.front();
    assert(front);
    auto entry = std::move(*front);
    storage_->entries.pop();
    stats_.queued_bytes -= entry.weight.bytes;
    queued_samples_ -= entry.weight.samples;
    return entry;
}

template<class Frame>
ReadResult<Frame> BoundedBuffer<Frame>::read(Operation op) {
    std::unique_lock lock(mutex_);
    wait_for_change(changed_, lock, op, [&] { return state_ != State::open || !storage_->entries.empty(); });
    if (state_ == State::failed) {
        return *failure_;
    }
    if (state_ == State::aborted) {
        return Error{ErrorCode::operation_aborted, "buffer was aborted"};
    }
    if (state_ == State::ended || (state_ == State::sealed && storage_->entries.empty())) {
        state_ = State::ended;
        return EndOfStream{};
    }
    if (auto error = operation_error(op)) {
        return std::move(*error);
    }

    auto entry = pop_front();
    entry.frame.meta.dropped_before = add_drop_counts(entry.frame.meta.dropped_before, pending_drops_);
    pending_drops_ = 0;
    ++stats_.read;
    lock.unlock();
    changed_.notify_all();
    return std::move(entry.frame);
}

template<class Frame>
bool BoundedBuffer<Frame>::seal() {
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::open) {
            return !failure_ && stats_.purged == 0;
        }
        state_ = State::sealed;
    }
    changed_.notify_all();
    return true;
}

template<class Frame>
void BoundedBuffer<Frame>::purge() {
    stats_.purged += storage_->entries.size();
    while (storage_->entries.front()) {
        storage_->entries.pop();
    }
    stats_.queued_bytes = 0;
    queued_samples_ = 0;
    pending_drops_ = 0;
}

template<class Frame>
void BoundedBuffer<Frame>::abort() {
    {
        std::lock_guard lock(mutex_);
        if (state_ == State::open || state_ == State::sealed) {
            state_ = State::aborted;
            purge();
        }
    }
    changed_.notify_all();
}

template<class Frame>
void BoundedBuffer<Frame>::fail(Error error) {
    {
        std::lock_guard lock(mutex_);
        // Only an output may report a publication failure after observed EOS.
        if (failure_ || state_ == State::aborted ||
            (state_ == State::ended && side_ == BufferSide::ingress)) {
            return;
        }
        failure_ = std::move(error);
        if (state_ != State::ended) {
            state_ = State::failed;
            purge();
        }
    }
    changed_.notify_all();
}

template<class Frame>
std::optional<Error> BoundedBuffer<Frame>::failure() const {
    std::lock_guard lock(mutex_);
    return failure_;
}

template<class Frame>
QueueStats BoundedBuffer<Frame>::stats() const {
    std::lock_guard lock(mutex_);
    auto snapshot = stats_;
    snapshot.queued_frames = storage_->entries.size();
    snapshot.queued_audio_time = sample_duration(queued_samples_);
    if (const auto* oldest = storage_->entries.front()) {
        snapshot.oldest_age = std::chrono::duration_cast<Microseconds>(
            Clock::now() - oldest->enqueued_at);
    }
    return snapshot;
}

template class BoundedBuffer<AudioFrame>;
template class BoundedBuffer<VideoFrame>;

}  // namespace media
