#include "transport/alsa_playback.hpp"

#include <alsa/asoundlib.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <system_error>
#include <vector>

namespace {

// Only this test executable wraps ALSA calls. Positive transfers still go to
// ALSA's real null PCM. Record the offsets it accepts, including after EINTR.
enum class Fault { none, inspect_format, partial_writes, broken_write, no_progress, broken_drain, broken_close, queued, delay_error };
Fault fault = Fault::none;
int calls = 0;
std::vector<std::int16_t> accepted;
enum class PcmCall { drain, drop, close };
std::vector<PcmCall> lifecycle;
using meili::transport::AlsaPlayback;

void expect_errno(const auto& operation, int expected) {
    try {
        operation();
        ADD_FAILURE() << "expected ALSA operation to fail";
    } catch (const std::system_error& error) {
        EXPECT_EQ(error.code(), std::error_code(expected, std::generic_category()));
    }
}

}  // namespace

extern "C" snd_pcm_sframes_t __real_snd_pcm_writei(snd_pcm_t*, const void*, snd_pcm_uframes_t);
extern "C" int __real_snd_pcm_drain(snd_pcm_t*);
extern "C" int __real_snd_pcm_drop(snd_pcm_t*);
extern "C" int __real_snd_pcm_close(snd_pcm_t*);
extern "C" int __real_snd_pcm_delay(snd_pcm_t*, snd_pcm_sframes_t*);

extern "C" int __wrap_snd_pcm_delay(snd_pcm_t* pcm, snd_pcm_sframes_t* delay) {
    if (fault == Fault::delay_error) return -EIO;
    if (fault == Fault::queued) { *delay = 777; return 0; }
    return __real_snd_pcm_delay(pcm, delay);
}

extern "C" snd_pcm_sframes_t __wrap_snd_pcm_writei(snd_pcm_t* pcm, const void* ptr, snd_pcm_uframes_t frames) {
    if (fault == Fault::inspect_format) {
        snd_pcm_hw_params_t* params;
        snd_pcm_hw_params_alloca(&params);
        unsigned int rate = 0, channels = 0;
        snd_pcm_format_t format = SND_PCM_FORMAT_UNKNOWN;
        if (snd_pcm_hw_params_current(pcm, params) < 0 ||
            snd_pcm_hw_params_get_rate(params, &rate, nullptr) < 0 ||
            snd_pcm_hw_params_get_channels(params, &channels) < 0 ||
            snd_pcm_hw_params_get_format(params, &format) < 0) return -EIO;
        ++calls;
        EXPECT_EQ(rate, 48000u);
        EXPECT_EQ(channels, 1u);
        EXPECT_EQ(format, SND_PCM_FORMAT_S16);
    }
    if (fault == Fault::no_progress) return 0;
    if (fault == Fault::broken_write) return -EPIPE;
    if (fault == Fault::partial_writes) {
        if (++calls == 2) return -EINTR;
        frames = std::min<snd_pcm_uframes_t>(3, frames);
        const auto transferred = __real_snd_pcm_writei(pcm, ptr, frames);
        if (transferred > 0) {
            const auto* samples = static_cast<const std::int16_t*>(ptr);
            accepted.insert(accepted.end(), samples, samples + transferred);
        }
        return transferred;
    }
    return __real_snd_pcm_writei(pcm, ptr, frames);
}

extern "C" int __wrap_snd_pcm_drain(snd_pcm_t* pcm) {
    lifecycle.push_back(PcmCall::drain);
    return fault == Fault::broken_drain ? -EIO : __real_snd_pcm_drain(pcm);
}

extern "C" int __wrap_snd_pcm_drop(snd_pcm_t* pcm) {
    lifecycle.push_back(PcmCall::drop);
    return __real_snd_pcm_drop(pcm);
}

extern "C" int __wrap_snd_pcm_close(snd_pcm_t* pcm) {
    lifecycle.push_back(PcmCall::close);
    const int status = __real_snd_pcm_close(pcm);
    return status == 0 && fault == Fault::broken_close ? -ENOSPC : status;
}

namespace {

TEST(alsa_playback, unfinished_destructor_drops_then_closes_device) {
    fault = Fault::none;
    lifecycle.clear();
    {
        AlsaPlayback output{"null"};
        output.write(std::array<std::int16_t, 2>{11, -13});
    }
    EXPECT_EQ(lifecycle, (std::vector{PcmCall::drop, PcmCall::close}));
}

TEST(alsa_playback, interruption_subtracts_device_latency_and_discards_pending_tail) {
    fault = Fault::queued;
    lifecycle.clear();
    AlsaPlayback output{"null", AlsaPlayback::Mode::nonblocking};
    std::vector<std::int16_t> frame(960, 3000);
    std::size_t written = 0;
    for (int i = 0; i < 8; ++i) written += output.try_write(frame);
    ASSERT_GT(written, 777u);
    EXPECT_FALSE(output.try_finish());
    EXPECT_EQ(output.stop(), written - 777);
    EXPECT_EQ(output.stop(), written - 777);
    EXPECT_EQ(lifecycle, (std::vector{PcmCall::drop, PcmCall::close}));
    fault = Fault::none;
}

TEST(alsa_playback, a_failed_device_clock_is_reported_and_the_queue_is_dropped) {
    fault = Fault::queued;
    lifecycle.clear();
    AlsaPlayback output{"null", AlsaPlayback::Mode::nonblocking};
    std::vector<std::int16_t> frame(960, -1100);
    for (int i = 0; i < 8; ++i) ASSERT_GT(output.try_write(frame), 0u);
    ASSERT_FALSE(output.try_finish());
    fault = Fault::delay_error;
    expect_errno([&] { (void)output.stop(); }, EIO);
    EXPECT_EQ(lifecycle, (std::vector{PcmCall::drop, PcmCall::close}));
    fault = Fault::none;
}

TEST(alsa_playback, close_error_persists_without_releasing_device_twice) {
    fault = Fault::broken_close;
    lifecycle.clear();
    {
        AlsaPlayback output{"null"};
        const std::array<std::int16_t, 2> samples{3, -4};
        output.write(samples);
        expect_errno([&] { output.finish(); }, ENOSPC);
        fault = Fault::none;
        expect_errno([&] { output.finish(); }, ENOSPC);
        expect_errno([&] { output.write(samples); }, ENOSPC);
    }
    EXPECT_EQ(lifecycle, (std::vector{PcmCall::drain, PcmCall::close}));
}

TEST(alsa_playback, configures_native_pcm_on_the_open_device) {
    fault = Fault::inspect_format;
    calls = 0;
    AlsaPlayback output{"null"};
    output.write(std::array<std::int16_t, 1>{200});
    output.finish();
    EXPECT_EQ(calls, 1);
}

TEST(alsa_playback, retries_short_write_and_interrupted_transfer_at_correct_offset) {
    fault = Fault::partial_writes;
    calls = 0;
    accepted.clear();
    AlsaPlayback output{"null"};
    const std::vector<std::int16_t> samples{1, -2, 3, -4, 5, -6, 7, -8, 9, -10};
    output.write(samples);
    output.finish();
    EXPECT_EQ(accepted, samples);
}

TEST(alsa_playback, failed_write_remains_visible_to_finish) {
    const std::array<std::int16_t, 1> sample{5};
    for (const auto& [failure, error] : {std::pair{Fault::broken_write, EPIPE}, std::pair{Fault::no_progress, EIO}}) {
        fault = failure;
        AlsaPlayback output{"null"};
        expect_errno([&] { output.write(sample); }, error);
        fault = Fault::none;
        expect_errno([&] { output.write(sample); }, error);
        expect_errno([&] { output.finish(); }, error);
    }
}

TEST(alsa_playback, failed_drain_remains_visible_to_repeated_finish) {
    fault = Fault::broken_drain;
    AlsaPlayback output{"null"};
    expect_errno([&] { output.finish(); }, EIO);
    fault = Fault::none;
    expect_errno([&] { output.finish(); }, EIO);
}

}  // namespace
