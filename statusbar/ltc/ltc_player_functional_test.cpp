// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Functional test for the fixed-timecode LTC player (ltc_player.hpp) on a
// MockOutputStream that runs its callbacks on its own thread, as a device
// does. Nothing sleeps: the player's wait is "until the stream stops", and
// the stream stops when the run is played.

#include "statusbar/audio/audio.hpp"
#include "statusbar/ltc/ltc.hpp"
#include "statusbar/test/test.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

using namespace statusbar::ltc;
using statusbar::audio::AudioConfig;
using statusbar::audio::MockOutputStream;
using statusbar::audio::SampleFormat;

namespace {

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

// Play 30 frames on a threaded mock with a 48-frame period (it divides each
// run's length, so the last captured period is a full one)
auto check_threaded_fixed_playback(FrameRate rate) -> void
{
    MockOutputStream stream(
        statusbar::audio::make_mock_device("Mock LTC Out", "mock-ltc", 0, 1),
        AudioConfig{
            .sample_rate = statusbar::audio::SampleRate::Rate_48000,
            .channels = 1,
            .format = SampleFormat::Float32,
            .buffer_frames = 512,
            .non_interleaved = true},
        MockOutputStream::MockConfig{.callback_frames = 48});
    PlayerTiming const timing{.wait_for = [&stream](PlayerTiming::Duration) { stream.wait_until_stopped(); }};
    std::vector<std::string> lines;
    PlayerOutput const out{.info = [&lines](std::string_view line) { lines.emplace_back(line); }};
    Generator gen(Generator::SampleRate::Rate_48000, rate);

    int const result = play_with_fixed_timecode(gen, Timecode{.rate = rate}, 30, stream, timing, out);

    EXPECT_EQ(result, 0);
    EXPECT_FALSE(stream.is_running());
    EXPECT_TRUE(stream.get_output_channel(0) == expected_samples(rate, Timecode{.rate = rate}, 30));
    EXPECT_EQ(stream.get_output_channel(0).size(), static_cast<size_t>(gen.samples_for_frames(30)));
    EXPECT_FALSE(lines.empty());
    EXPECT_EQ(lines.back(), "\nPlayback complete!");
}

}  // namespace

TEST(ltc_player_functional, fixed_playback_on_a_threaded_stream)
{
    check_threaded_fixed_playback(FrameRate::Rate_25);
    check_threaded_fixed_playback(FrameRate::Rate_29_97_DF);
    check_threaded_fixed_playback(FrameRate::Rate_30_NDF);
}

TEST_MAIN(statusbar_ltc, ltc_player_functional_test)
