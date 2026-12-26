// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for the LTC players (ltc_player.hpp), on synthetic time.
//
// The stream is a MockOutputStream in manual_steps mode: no thread, and each
// wait the player asks for runs that much audio on this thread, one period
// after another. The servo callback still reads the realtime clock each
// period (process_servo_callback); nothing here depends on its value.

#include "statusbar/audio/audio.hpp"
#include "statusbar/ltc/ltc.hpp"
#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using namespace statusbar::ltc;
using statusbar::audio::AudioConfig;
using statusbar::audio::AudioError;
using statusbar::audio::MockOutputStream;
using statusbar::audio::SampleFormat;

namespace {

// 2027-01-15 08:00:00 UTC, a synthetic instant for the realtime clock
double constexpr synthetic_epoch = 1'800'000'000.0;

uint32_t constexpr sample_rate_hz = 48000;

auto mono_48k_config() -> AudioConfig
{
    return AudioConfig{
        .sample_rate = statusbar::audio::SampleRate::Rate_48000,
        .channels = 1,
        .format = SampleFormat::Float32,
        .buffer_frames = 512,
        .non_interleaved = true};
}

auto make_stream(uint32_t period_frames, AudioError error_on_start = AudioError::None) -> MockOutputStream
{
    return MockOutputStream(
        statusbar::audio::make_mock_device("Mock LTC Out", "mock-ltc", 0, 1),
        mono_48k_config(),
        MockOutputStream::MockConfig{.callback_frames = period_frames, .error_on_start = error_on_start, .manual_steps = true});
}

// Synthetic monotonic and realtime clocks; each wait runs that much audio
struct SyntheticTime
{
    explicit SyntheticTime(MockOutputStream& s)
        : stream(s)
    {}

    auto wait(PlayerTiming::Duration d) -> void
    {
        ++waits;
        now += d;
        auto const frames = std::chrono::duration_cast<std::chrono::microseconds>(d).count() * sample_rate_hz / 1'000'000;
        (void)stream.step(static_cast<size_t>(frames) / stream.effective_period_frames());
    }

    [[nodiscard]] auto realtime() const -> double
    {
        return synthetic_epoch + std::chrono::duration<double>(now.time_since_epoch()).count();
    }

    auto timing() -> PlayerTiming
    {
        return PlayerTiming{
            .now = [this] { return now; },
            .wait_for = [this](PlayerTiming::Duration d) { wait(d); },
            .realtime = [this] { return realtime(); },
            .local_time = [this] { return local_time_from_epoch(realtime(), 0); }};
    }

    MockOutputStream& stream;
    PlayerTiming::TimePoint now{};
    size_t waits{0};
};

// Collects the player's lines
struct Lines
{
    auto output(bool quiet) -> PlayerOutput
    {
        return PlayerOutput{
            .quiet = quiet,
            .info = [this](std::string_view line) { info.emplace_back(line); },
            .error = [this](std::string_view line) { error.emplace_back(line); }};
    }

    std::vector<std::string> info;
    std::vector<std::string> error;
};

// What a Generator writes for @p frames frames from @p start
auto expected_samples(FrameRate rate, Timecode start, size_t frames) -> std::vector<float>
{
    Generator gen(Generator::SampleRate::Rate_48000, rate);
    std::vector<float> all;
    std::vector<float> frame;
    frame.reserve(gen.samples_per_frame());
    for (size_t i = 0; i < frames; ++i) {
        frame.clear();
        gen.generate_frame(start, frame);
        all.insert(all.end(), frame.begin(), frame.end());
        start.increment_frame();
    }
    return all;
}

auto first_mismatch(std::vector<float> const& a, std::vector<float> const& b) -> size_t
{
    size_t i = 0;
    while ((i < a.size()) && (i < b.size()) && (a[i] == b[i])) {
        ++i;
    }
    return i;
}

// Play @p frames from @p start at @p rate and check what reached the stream.
// The 48-frame (1 ms) period divides each run's length (30 frames: 57600,
// 48048 and 48000 samples), so the run ends on a period boundary and the
// last captured period is a full one: the mock keeps no part of the period
// whose callback reports the end.
auto check_fixed_playback(FrameRate rate, Timecode start, size_t frames) -> void
{
    auto stream = make_stream(48);
    SyntheticTime time(stream);
    Lines lines;
    Generator gen(Generator::SampleRate::Rate_48000, rate);

    int const result = play_with_fixed_timecode(gen, start, frames, stream, time.timing(), lines.output(false));

    auto const expected = expected_samples(rate, start, frames);
    auto const& written = stream.get_output_channel(0);
    EXPECT_EQ(result, 0);
    EXPECT_FALSE(stream.is_running());
    EXPECT_EQ(expected.size(), static_cast<size_t>(gen.samples_for_frames(frames)));
    EXPECT_EQ(written.size(), expected.size());
    EXPECT_EQ(first_mismatch(written, expected), expected.size());
    EXPECT_TRUE(lines.error.empty());
    EXPECT_TRUE(time.waits > 0);
}

}  // namespace

TEST(ltc_player, fixed_25fps_writes_generator_output)
{
    check_fixed_playback(FrameRate::Rate_25, Timecode{.hours = 1, .rate = FrameRate::Rate_25}, 30);
}

TEST(ltc_player, fixed_29_97df_writes_generator_output)
{
    // Starts two frames before a dropped minute boundary: 00:00:59;28, 59;29, 01:00;02, ...
    check_fixed_playback(
        FrameRate::Rate_29_97_DF, Timecode{.minutes = 0, .seconds = 59, .frames = 28, .rate = FrameRate::Rate_29_97_DF}, 30);
}

TEST(ltc_player, fixed_30ndf_writes_generator_output)
{
    check_fixed_playback(FrameRate::Rate_30_NDF, Timecode{.rate = FrameRate::Rate_30_NDF}, 30);
}

TEST(ltc_player, fixed_29_97df_frames_alternate_in_length)
{
    Generator gen(Generator::SampleRate::Rate_48000, FrameRate::Rate_29_97_DF);
    // 1601.6 samples a frame: five frames are 8008 samples, not 5 x 1602
    EXPECT_EQ(gen.samples_for_frames(5), 8008U);
    EXPECT_EQ(expected_samples(FrameRate::Rate_29_97_DF, Timecode{.rate = FrameRate::Rate_29_97_DF}, 5).size(), 8008U);
}

TEST(ltc_player, fixed_reports_progress_lines)
{
    auto stream = make_stream(48);
    SyntheticTime time(stream);
    Lines lines;
    Generator gen(Generator::SampleRate::Rate_48000, FrameRate::Rate_25);

    // 25 frames is one second of audio, ten 100 ms waits. The tenth ends on
    // the last frame's last sample and the eleventh finds the run over; both
    // see all 25 frames generated and report 100%.
    int const result =
        play_with_fixed_timecode(gen, Timecode{.rate = FrameRate::Rate_25}, 25, stream, time.timing(), lines.output(false));

    EXPECT_EQ(result, 0);
    EXPECT_EQ(time.waits, 11U);
    EXPECT_EQ(lines.info.size(), 5U);
    EXPECT_EQ(lines.info.front(), "\nAudio device: Mock LTC Out");
    EXPECT_EQ(lines.info[1], "Playing LTC audio... (press Ctrl+C to stop)");
    EXPECT_EQ(lines.info[lines.info.size() - 2], "  Progress: 100.0% (TC: 00:00:01:00)");
    EXPECT_EQ(lines.info.back(), "\nPlayback complete!");
}

TEST(ltc_player, fixed_quiet_prints_nothing)
{
    auto stream = make_stream(48);
    SyntheticTime time(stream);
    Lines lines;
    Generator gen(Generator::SampleRate::Rate_48000, FrameRate::Rate_30_NDF);

    int const result =
        play_with_fixed_timecode(gen, Timecode{.rate = FrameRate::Rate_30_NDF}, 30, stream, time.timing(), lines.output(true));

    EXPECT_EQ(result, 0);
    EXPECT_TRUE(lines.info.empty());
    EXPECT_TRUE(lines.error.empty());
    EXPECT_EQ(stream.get_output_channel(0).size(), 48000U);
}

TEST(ltc_player, fixed_stream_that_fails_to_start)
{
    auto stream = make_stream(48, AudioError::DeviceBusy);
    SyntheticTime time(stream);
    Lines lines;
    Generator gen(Generator::SampleRate::Rate_48000, FrameRate::Rate_30_NDF);

    // Quiet: the error still goes out
    int const result =
        play_with_fixed_timecode(gen, Timecode{.rate = FrameRate::Rate_30_NDF}, 30, stream, time.timing(), lines.output(true));

    EXPECT_EQ(result, 1);
    EXPECT_EQ(time.waits, 0U);
    EXPECT_TRUE(lines.info.empty());
    EXPECT_EQ(lines.error.size(), 1U);
    EXPECT_EQ(lines.error.front(), "Error: Failed to start audio stream: " + make_error_code(AudioError::DeviceBusy).message());
}

TEST(ltc_player, servo_stops_after_the_duration)
{
    // A 480-frame period: one second of waiting is 100 periods
    auto stream = make_stream(480);
    SyntheticTime time(stream);
    Lines lines;
    ServoPlayerOptions const options{.frame_rate = FrameRate::Rate_30_NDF, .duration_seconds = 3.0};

    ServoPlayer player(options, 0, stream, time.timing(), lines.output(false));
    int const result = player.run(stream);

    EXPECT_EQ(result, 0);
    EXPECT_EQ(time.waits, 3U);
    EXPECT_FALSE(stream.is_running());
    EXPECT_FALSE(player.state().is_running());
    EXPECT_EQ(stream.total_frames(), 3U * 48000U);
    EXPECT_EQ(player.state().total_samples_generated.load(), stream.total_frames());
    EXPECT_EQ(player.state().short_periods.load(), 0U);
    EXPECT_TRUE(player.state().sample_buffer.capacity() >= 480);
    EXPECT_TRUE(lines.error.empty());
    // Initial timecode, playing, one line a second, complete
    EXPECT_EQ(lines.info.size(), 6U);
    EXPECT_EQ(lines.info.front(), "Initial timecode: 08:00:00:00 (from CLOCK_REALTIME)");
    EXPECT_EQ(lines.info[1], "Playing LTC audio from realtime clock... (press Ctrl+C to stop)");
    EXPECT_EQ(lines.info[2].substr(0, 12), "  [  1s] TC:");
    EXPECT_EQ(lines.info[4].substr(0, 12), "  [  3s] TC:");
    EXPECT_EQ(lines.info.back(), "\nPlayback complete!");
}

TEST(ltc_player, servo_quiet_prints_nothing)
{
    auto stream = make_stream(480);
    SyntheticTime time(stream);
    Lines lines;
    ServoPlayerOptions const options{.frame_rate = FrameRate::Rate_25, .duration_seconds = 2.0, .time_offset = "07:00:00"};

    int const result = play_with_realtime_clock(options, stream, time.timing(), lines.output(true));

    EXPECT_EQ(result, 0);
    EXPECT_EQ(time.waits, 2U);
    EXPECT_EQ(stream.total_frames(), 2U * 48000U);
    EXPECT_TRUE(lines.info.empty());
    EXPECT_TRUE(lines.error.empty());
}

TEST(ltc_player, servo_reports_device_mode_and_offset)
{
    auto stream = make_stream(480);
    SyntheticTime time(stream);
    Lines lines;
    ServoPlayerOptions const options{.frame_rate = FrameRate::Rate_30_NDF, .duration_seconds = 1.0, .time_offset = "07:00:00"};

    int const result = play_with_realtime_clock(options, stream, time.timing(), lines.output(false));

    EXPECT_EQ(result, 0);
    EXPECT_TRUE(lines.info.size() >= 4);
    EXPECT_EQ(lines.info[0], "\nAudio device: Mock LTC Out");
    EXPECT_EQ(lines.info[1], "Mode: Realtime clock with servo compensation");
    EXPECT_EQ(lines.info[2], "Time offset: 07:00:00 (maps to SMPTE 00:00:00:00)");
    // 08:00:00 local with 07:00:00 mapping to zero
    EXPECT_EQ(lines.info[3], "Initial timecode: 01:00:00:00 (from CLOCK_REALTIME)");
}

TEST(ltc_player, servo_bad_time_offset)
{
    auto stream = make_stream(480);
    SyntheticTime time(stream);
    Lines lines;
    ServoPlayerOptions const options{.time_offset = "9am"};

    int const result = play_with_realtime_clock(options, stream, time.timing(), lines.output(true));

    EXPECT_EQ(result, 1);
    EXPECT_EQ(time.waits, 0U);
    EXPECT_EQ(stream.callback_count(), 0U);
    EXPECT_EQ(lines.error.size(), 1U);
    EXPECT_EQ(lines.error.front(), "Error: Invalid time offset format. Use HH:MM:SS (e.g., 09:00:00)");
}

TEST(ltc_player, servo_stream_that_fails_to_start)
{
    auto stream = make_stream(480, AudioError::HardwareError);
    SyntheticTime time(stream);
    Lines lines;
    ServoPlayerOptions const options{.duration_seconds = 1.0};

    ServoPlayer player(options, 0, stream, time.timing(), lines.output(false));
    int const result = player.run(stream);

    EXPECT_EQ(result, 1);
    EXPECT_EQ(time.waits, 0U);
    EXPECT_EQ(lines.error.size(), 1U);
    EXPECT_EQ(lines.error.front(), "Error: Failed to start audio stream: " + make_error_code(AudioError::HardwareError).message());
}

TEST(ltc_player, servo_stops_when_the_stream_stops)
{
    // The stream stops itself after 150 periods (1.5 s), before the 10 s duration
    auto stream = MockOutputStream(
        statusbar::audio::make_mock_device("Mock LTC Out", "mock-ltc", 0, 1),
        mono_48k_config(),
        MockOutputStream::MockConfig{.callback_frames = 480, .max_callbacks = 150, .manual_steps = true});
    SyntheticTime time(stream);
    Lines lines;
    ServoPlayerOptions const options{.duration_seconds = 10.0};

    ServoPlayer player(options, 0, stream, time.timing(), lines.output(true));
    int const result = player.run(stream);

    EXPECT_EQ(result, 0);
    EXPECT_EQ(time.waits, 2U);
    EXPECT_EQ(stream.total_frames(), 150U * 480U);
    EXPECT_EQ(player.state().total_samples_generated.load(), stream.total_frames());
}

TEST_MAIN(statusbar_ltc, ltc_player_test)
