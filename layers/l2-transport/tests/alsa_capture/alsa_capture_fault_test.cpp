#include "transport/alsa_capture.hpp"

#include <alsa/asoundlib.h>
#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <system_error>

namespace {
using meili::transport::AlsaCapture;

enum class Fault { none, inspect_device, interrupted_short_read, would_block, overrun, no_progress, busy, configure, close };
Fault fault;
int reads;
int closes;
int open_flags;

class alsa_capture : public ::testing::Test {
protected:
    void SetUp() override {
        fault = Fault::none;
        reads = 0;
        closes = 0;
        open_flags = -1;
    }
};

void expect_error(const auto& action, int expected) {
    try {
        action();
        ADD_FAILURE() << "expected device error " << expected;
    } catch (const std::system_error& failure) {
        EXPECT_EQ(failure.code(), std::error_code(expected, std::generic_category()));
    }
}
} // namespace

extern "C" snd_pcm_sframes_t __real_snd_pcm_readi(snd_pcm_t*, void*, snd_pcm_uframes_t);
extern "C" int __real_snd_pcm_open(snd_pcm_t**, const char*, snd_pcm_stream_t, int);
extern "C" int __real_snd_pcm_close(snd_pcm_t*);
extern "C" int __real_snd_pcm_set_params(snd_pcm_t*, snd_pcm_format_t, snd_pcm_access_t, unsigned,
                                         unsigned, int, unsigned);

extern "C" int __wrap_snd_pcm_open(snd_pcm_t** pcm, const char* name, snd_pcm_stream_t stream, int flags) {
    open_flags = flags;
    if (fault == Fault::busy) return -EBUSY;
    return __real_snd_pcm_open(pcm, name, stream, flags);
}

extern "C" snd_pcm_sframes_t __wrap_snd_pcm_readi(snd_pcm_t* pcm, void* buffer, snd_pcm_uframes_t frames) {
    ++reads;
    switch (fault) {
    case Fault::inspect_device: {
        snd_pcm_hw_params_t* params;
        snd_pcm_hw_params_alloca(&params);
        EXPECT_EQ(snd_pcm_stream(pcm), SND_PCM_STREAM_CAPTURE);
        EXPECT_EQ(snd_pcm_hw_params_current(pcm, params), 0);
        unsigned channels = 0, rate = 0;
        snd_pcm_format_t format = SND_PCM_FORMAT_UNKNOWN;
        snd_pcm_access_t access{};
        EXPECT_EQ(snd_pcm_hw_params_get_channels(params, &channels), 0);
        EXPECT_EQ(snd_pcm_hw_params_get_rate(params, &rate, nullptr), 0);
        EXPECT_EQ(snd_pcm_hw_params_get_format(params, &format), 0);
        EXPECT_EQ(snd_pcm_hw_params_get_access(params, &access), 0);
        EXPECT_EQ(channels, 1u);
        EXPECT_EQ(rate, 48000u);
        EXPECT_EQ(format, SND_PCM_FORMAT_S16);
        EXPECT_EQ(access, SND_PCM_ACCESS_RW_INTERLEAVED);
        break;
    }
    case Fault::interrupted_short_read:
        if (reads == 1) return -EINTR;
        if (reads != 2 || frames < 2) return -EIO;
        static_cast<std::int16_t*>(buffer)[0] = -32768;
        static_cast<std::int16_t*>(buffer)[1] = 3071;
        return 2;
    case Fault::overrun:
        return -EPIPE;
    case Fault::would_block:
        return -EAGAIN;
    case Fault::no_progress:
        return 0;
    default:
        break;
    }
    return __real_snd_pcm_readi(pcm, buffer, frames);
}

extern "C" int __wrap_snd_pcm_set_params(snd_pcm_t* pcm, snd_pcm_format_t format, snd_pcm_access_t access,
                                         unsigned channels, unsigned rate, int resample, unsigned latency) {
    if (fault == Fault::configure) return -EINVAL;
    return __real_snd_pcm_set_params(pcm, format, access, channels, rate, resample, latency);
}

extern "C" int __wrap_snd_pcm_close(snd_pcm_t* pcm) {
    ++closes;
    const int status = __real_snd_pcm_close(pcm);
    return status == 0 && fault == Fault::close ? -EIO : status;
}

namespace {
TEST_F(alsa_capture, configures_capture_direction_and_native_pcm_format) {
    fault = Fault::inspect_device;
    AlsaCapture capture{"null"};
    EXPECT_EQ(open_flags, 0);
    std::array<std::int16_t, 1> sample{};
    EXPECT_EQ(capture.read(sample), 1u);
    EXPECT_EQ(reads, 1);
}

TEST_F(alsa_capture, nonblocking_open_reports_a_busy_device) {
    fault = Fault::busy;
    expect_error([] { AlsaCapture capture{"null", AlsaCapture::Mode::nonblocking}; }, EBUSY);
    EXPECT_EQ(open_flags, SND_PCM_NONBLOCK);
    EXPECT_EQ(closes, 0);
}

TEST_F(alsa_capture, nonblocking_attempt_returns_control_on_interruption_and_then_reports_a_short_read) {
    fault = Fault::interrupted_short_read;
    AlsaCapture capture{"null", AlsaCapture::Mode::nonblocking};
    EXPECT_EQ(open_flags, SND_PCM_NONBLOCK);
    std::array<std::int16_t, 4> samples{19, 20, 21, 22};
    EXPECT_EQ(capture.try_read({}), 0u);
    EXPECT_EQ(reads, 0);
    EXPECT_EQ(capture.try_read(samples), 0u);
    EXPECT_EQ(reads, 1);
    EXPECT_EQ(samples, (std::array<std::int16_t, 4>{19, 20, 21, 22}));
    EXPECT_EQ(capture.try_read(samples), 2u);
    EXPECT_EQ(samples, (std::array<std::int16_t, 4>{-32768, 3071, 21, 22}));
}

TEST_F(alsa_capture, nonblocking_read_with_no_samples_preserves_device_and_buffer) {
    AlsaCapture capture{"null", AlsaCapture::Mode::nonblocking};
    std::array<std::int16_t, 2> samples{17, -11};
    for (Fault temporary : {Fault::would_block, Fault::no_progress}) {
        fault = temporary;
        EXPECT_EQ(capture.try_read(samples), 0u);
        EXPECT_EQ(samples, (std::array<std::int16_t, 2>{17, -11}));
        EXPECT_EQ(closes, 0);
    }
    fault = Fault::none;
    EXPECT_EQ(capture.try_read(samples), samples.size());
    EXPECT_EQ(reads, 3);
    capture.close();
    capture.close();
    EXPECT_THROW((void)capture.try_read({}), std::logic_error);
    EXPECT_EQ(closes, 1);
}

TEST_F(alsa_capture, both_modes_reject_the_other_read_method_before_io) {
    AlsaCapture blocking{"null"};
    AlsaCapture nonblocking{"null", AlsaCapture::Mode::nonblocking};
    EXPECT_THROW((void)blocking.try_read({}), std::logic_error);
    EXPECT_THROW((void)nonblocking.read({}), std::logic_error);
    EXPECT_EQ(reads, 0);
    EXPECT_EQ(blocking.read({}), 0u);
    EXPECT_EQ(nonblocking.try_read({}), 0u);
}

TEST_F(alsa_capture, nonblocking_overrun_preserves_terminal_error_and_releases_once) {
    AlsaCapture capture{"null", AlsaCapture::Mode::nonblocking};
    std::array<std::int16_t, 1> sample{};
    fault = Fault::overrun;
    expect_error([&] { (void)capture.try_read(sample); }, EPIPE);
    fault = Fault::none;
    expect_error([&] { (void)capture.try_read({}); }, EPIPE);
    expect_error([&] { (void)capture.read({}); }, EPIPE);
    expect_error([&] { capture.close(); }, EPIPE);
    EXPECT_EQ(reads, 1);
    EXPECT_EQ(closes, 1);
}

TEST_F(alsa_capture, retries_interruption_and_returns_short_count_without_touching_tail) {
    fault = Fault::interrupted_short_read;
    AlsaCapture capture{"null"};
    std::array<std::int16_t, 4> samples{19, 20, 21, 22};
    EXPECT_EQ(capture.read({}), 0u);
    EXPECT_EQ(reads, 0);
    EXPECT_EQ(capture.read(samples), 2u);
    EXPECT_EQ(reads, 2);
    EXPECT_EQ(samples, (std::array<std::int16_t, 4>{-32768, 3071, 21, 22}));
}

TEST_F(alsa_capture, first_read_error_is_terminal_including_zero_progress) {
    for (Fault failure : {Fault::overrun, Fault::no_progress}) {
        fault = failure;
        const int expected = failure == Fault::overrun ? EPIPE : EIO;
        const auto closed_before = closes;
        const auto reads_before = reads;
        {
            AlsaCapture capture{"null"};
            std::array<std::int16_t, 2> samples{17, -11};
            expect_error([&] { (void)capture.read(samples); }, expected);
            EXPECT_EQ(closes, closed_before + 1);
            fault = Fault::none;
            expect_error([&] { (void)capture.read(samples); }, expected);
            expect_error([&] { (void)capture.read({}); }, expected);
            expect_error([&] { capture.close(); }, expected);
        }
        EXPECT_EQ(reads, reads_before + 1);
        EXPECT_EQ(closes, closed_before + 1);
    }
}

TEST_F(alsa_capture, close_failure_is_reported_once_per_call_and_device_released_once) {
    {
        AlsaCapture capture{"null"};
        fault = Fault::close;
        expect_error([&] { capture.close(); }, EIO);
        fault = Fault::none;
        expect_error([&] { capture.close(); }, EIO);
        expect_error([&] { (void)capture.read({}); }, EIO);
    }
    EXPECT_EQ(closes, 1);
}

TEST_F(alsa_capture, releases_open_device_when_configuration_fails) {
    fault = Fault::configure;
    expect_error([] { AlsaCapture capture{"null"}; }, EINVAL);
    EXPECT_EQ(closes, 1);
}

TEST_F(alsa_capture, destruction_releases_open_capture_device) {
    { AlsaCapture capture{"null"}; }
    EXPECT_EQ(closes, 1);
}
} // namespace
