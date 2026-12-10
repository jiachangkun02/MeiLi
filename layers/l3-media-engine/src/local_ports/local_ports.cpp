#include "media/local_ports.hpp"

#include "bounded_buffer.hpp"
#include "i420_layout.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace media {
namespace {

std::optional<Error> operation_error(Operation op) {
    if (op.stop.stop_requested())
        return Error{ErrorCode::operation_aborted, "local port operation cancelled"};
    if (Clock::now() >= op.deadline)
        return Error{ErrorCode::deadline_exceeded, "local port operation deadline exceeded"};
    return std::nullopt;
}

Error port_not_open() {
    return {ErrorCode::invalid_state, "local port is not open"};
}

template <class Function>
auto with_endpoint_cancel(Operation op, std::stop_token endpoint, Function&& function) {
    if (!op.stop.stop_possible()) return function(Operation{endpoint, op.deadline});
    std::stop_source combined;
    const auto stop = [&] { combined.request_stop(); };
    std::stop_callback caller_cancel(op.stop, stop);
    std::stop_callback endpoint_cancel(endpoint, stop);
    return function(Operation{combined.get_token(), op.deadline});
}

template <class F>
BufferLimits to_buffer_limits(std::optional<LocalPortLimits> limits) {
    if (!limits) return default_buffer_limits<F>();
    return {limits->frames, limits->payload_bytes, limits->audio_time};
}

Status accepted(Result<EnqueueAck> result) {
    if (auto* error = std::get_if<Error>(&result)) return std::move(*error);
    return ok();
}

Result<AudioFrame> copy_frame(BorrowedFrame<AudioFrame> view) {
    if (view.sample_rate_hz != pcm_sample_rate_hz || view.channels != 1)
        return Error{ErrorCode::unsupported_format, "expected 48 kHz mono PCM"};
    if (view.samples.empty())
        return Error{ErrorCode::invalid_frame, "empty PCM frame"};
    if (view.samples.size() > max_pcm_samples)
        return Error{ErrorCode::unsupported_format, "PCM frame exceeds 960 samples"};
    AudioFrame frame;
    frame.meta = view.meta;
    frame.sample_rate_hz = view.sample_rate_hz;
    frame.channels = view.channels;
    frame.samples.assign(view.samples.begin(), view.samples.end());
    return frame;
}

Result<VideoFrame> copy_frame(BorrowedFrame<VideoFrame> view) {
    std::array<detail::PlaneLayout, 3> planes;
    for (std::size_t i = 0; i < planes.size(); ++i) {
        const auto& plane = view.planes_i420[i];
        planes[i] = {plane.stride, plane.bytes.size(), plane.bytes.size()};
    }
    auto layout = detail::validate_i420_layout(view.width, view.height, planes);
    if (auto* error = std::get_if<Error>(&layout)) return std::move(*error);

    VideoFrame frame;
    frame.meta = view.meta;
    frame.width = view.width;
    frame.height = view.height;
    for (std::size_t index = 0; index < frame.planes_i420.size(); ++index) {
        auto& destination = frame.planes_i420[index];
        const auto& source = view.planes_i420[index];
        destination.stride = source.stride;
        destination.bytes.assign(source.bytes.begin(), source.bytes.end());
    }
    return frame;
}

enum class PortState { created, open, closing, closed };

Status open_port(std::atomic<PortState>& state, Operation op) {
    if (auto error = operation_error(op)) return std::move(*error);
    auto expected = PortState::created;
    if (!state.compare_exchange_strong(expected, PortState::open))
        return Error{ErrorCode::invalid_state, "local port has already been opened or closed"};
    return ok();
}

template <class F> struct InputState {
    explicit InputState(std::unique_ptr<BoundedBuffer<F>> queue) : buffer(std::move(queue)) {}

    void report_failure() {
        auto error = buffer->failure();
        if (!error) return;
        std::shared_ptr<PortEvents> listener;
        {
            std::lock_guard lock(events_mutex);
            if (failure_reported || notifications_closed) return;
            listener = events.lock();
            if (!listener) return;
            failure_reported = true;
            notifying_thread = std::this_thread::get_id();
        }
        listener->report_failure(std::move(*error));
        {
            std::lock_guard lock(events_mutex);
            notifying_thread = {};
        }
        events_changed.notify_all();
    }

    std::unique_ptr<BoundedBuffer<F>> buffer;
    std::mutex events_mutex;
    std::condition_variable_any events_changed;
    std::weak_ptr<PortEvents> events;
    bool failure_reported = false;
    bool notifications_closed = false;
    std::thread::id notifying_thread;
};

template <class F> class LocalFeeder final : public InputFeeder<F> {
public:
    explicit LocalFeeder(std::shared_ptr<InputState<F>> state) : state_(std::move(state)) {}
    ~LocalFeeder() override { seal(); }

    Status submit(F frame) override { return accepted(state_->buffer->try_push(std::move(frame))); }

    Status submit_copy(BorrowedFrame<F> borrowed) override {
        auto result = copy_frame(borrowed);
        if (auto* error = std::get_if<Error>(&result)) return std::move(*error);
        return submit(std::get<F>(std::move(result)));
    }

    void seal() noexcept override { state_->buffer->seal(); }

    void fail(Error error) override {
        state_->buffer->fail(std::move(error));
        state_->report_failure();
    }

    std::optional<QueueStats> stats() const override { return state_->buffer->stats(); }

private:
    std::shared_ptr<InputState<F>> state_;
};

template <class F> class LocalSource final : public FrameSource<F> {
public:
    explicit LocalSource(std::shared_ptr<InputState<F>> state) : state_(std::move(state)) {}
    ~LocalSource() override { (void)close({}); }

    Status open(OpenContext context) override {
        {
            std::lock_guard lock(state_->events_mutex);
            auto result = open_port(port_, context.operation);
            if (std::holds_alternative<Error>(result)) return result;
            state_->events = std::move(context.events);
        }
        state_->report_failure();
        return ok();
    }

    ReadResult<F> read(Operation op) override {
        if (port_.load() != PortState::open) return port_not_open();
        return state_->buffer->read(op);
    }

    void seal() noexcept override { state_->buffer->seal(); }

    void interrupt() noexcept override { state_->buffer->abort(); }

    Status close(Operation op) override {
        std::unique_lock lock(state_->events_mutex);
        if (port_.load() == PortState::closed) return ok();
        if (port_.load() != PortState::closing) {
            port_.store(PortState::closing);
            state_->notifications_closed = true;
            state_->events.reset();
            state_->buffer->abort();
        }
        if (state_->notifying_thread == std::this_thread::get_id())
            return Error{ErrorCode::invalid_state, "the failure callback cannot wait for its own exit"};
        if (auto error = operation_error(op)) return std::move(*error);

        const auto settled = [&] { return state_->notifying_thread == std::thread::id{}; };
        const bool finished = op.deadline == Deadline::max()
            ? state_->events_changed.wait(lock, op.stop, settled)
            : state_->events_changed.wait_until(lock, op.stop, op.deadline, settled);
        if (!finished) {
            if (auto error = operation_error(op)) return std::move(*error);
            return Error{ErrorCode::invalid_state, "failure callback exit was not confirmed"};
        }
        port_.store(PortState::closed);
        return ok();
    }

private:
    std::shared_ptr<InputState<F>> state_;
    std::atomic<PortState> port_{PortState::created};
};

template <class F> class LocalReader final : public OutputReader<F> {
public:
    explicit LocalReader(std::shared_ptr<BoundedBuffer<F>> buffer) : buffer_(std::move(buffer)) {}
    ~LocalReader() override { buffer_->abort(); }

    ReadResult<F> read(Operation op) override { return buffer_->read(op); }

    std::optional<QueueStats> stats() const override { return buffer_->stats(); }

private:
    std::shared_ptr<BoundedBuffer<F>> buffer_;
};

template <class F> class LocalSink final : public FrameSink<F> {
public:
    explicit LocalSink(std::shared_ptr<BoundedBuffer<F>> buffer) : buffer_(std::move(buffer)) {}
    ~LocalSink() override { (void)close({}); }

    Status open(OpenContext context) override { return open_port(port_, context.operation); }

    Status write(F frame, Operation op) override {
        if (port_.load() != PortState::open) return port_not_open();
        return with_endpoint_cancel(op, interrupt_.get_token(), [&](Operation linked) {
            return accepted(buffer_->push(std::move(frame), linked));
        });
    }

    Status drain(Operation op) override {
        if (auto failure = buffer_->failure()) return std::move(*failure);
        if (auto error = operation_error(op)) return std::move(*error);
        if (port_.load() != PortState::open) return port_not_open();
        if (interrupt_.stop_requested() || !buffer_->seal())
            return Error{ErrorCode::operation_aborted, "output drain interrupted"};
        return ok();
    }

    void interrupt() noexcept override { interrupt_.request_stop(); }

    Result<NativeTail> discard(Operation op) override {
        if (auto error = operation_error(op)) return std::move(*error);
        interrupt();
        buffer_->abort();
        return NativeTail::cleared;
    }

    Status close(Operation op) override {
        if (port_.load() == PortState::closed) return ok();
        if (auto error = operation_error(op)) return std::move(*error);
        if (interrupt_.stop_requested()) buffer_->abort();
        else buffer_->seal();
        port_.store(PortState::closed);
        return ok();
    }

private:
    std::shared_ptr<BoundedBuffer<F>> buffer_;
    std::atomic<PortState> port_{PortState::created};
    std::stop_source interrupt_;
};

}  // namespace

template <class F> Result<LocalInput<F>> make_local_input(std::optional<LocalPortLimits> limits) {
    auto result = BoundedBuffer<F>::create(BufferSide::ingress, OverflowPolicy::drop_oldest,
                                          to_buffer_limits<F>(limits));
    if (auto* error = std::get_if<Error>(&result)) return std::move(*error);
    auto state = std::make_shared<InputState<F>>(std::get<0>(std::move(result)));
    return LocalInput<F>{std::make_unique<LocalFeeder<F>>(state),
                         std::make_unique<LocalSource<F>>(state)};
}

template <class F> Result<LocalOutput<F>> make_local_output(std::optional<LocalPortLimits> limits) {
    auto result = BoundedBuffer<F>::create(BufferSide::egress, OverflowPolicy::wait,
                                          to_buffer_limits<F>(limits));
    if (auto* error = std::get_if<Error>(&result)) return std::move(*error);
    std::shared_ptr<BoundedBuffer<F>> queue = std::get<0>(std::move(result));
    return LocalOutput<F>{std::make_unique<LocalSink<F>>(queue),
                          std::make_unique<LocalReader<F>>(queue)};
}

template Result<LocalInput<AudioFrame>> make_local_input(std::optional<LocalPortLimits>);
template Result<LocalInput<VideoFrame>> make_local_input(std::optional<LocalPortLimits>);
template Result<LocalOutput<AudioFrame>> make_local_output(std::optional<LocalPortLimits>);
template Result<LocalOutput<VideoFrame>> make_local_output(std::optional<LocalPortLimits>);

}  // namespace media
