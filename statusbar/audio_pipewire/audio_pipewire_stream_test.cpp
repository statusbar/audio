// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// What of the PipeWire streams can be checked with no PipeWire to reach: what a stream refuses to
// be, what one that was never started reports, and the number PipeWire is given for a rate.

#include "statusbar/audio_pipewire/audio_pipewire_stream.hpp"

#include "statusbar/audio/audio_error.hpp"
#include "statusbar/audio/audio_types.hpp"
#include "statusbar/audio_pipewire/audio_pipewire_rate_matched.hpp"
#include "statusbar/realtime/realtime_scaled_rate.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <string>

using namespace statusbar;
using namespace statusbar::audio;

namespace {

template <typename Result>
[[nodiscard]] auto refused(Result const& result) -> bool
{
    return (!result.has_value()) && (result.error() == make_error_code(AudioError::InvalidConfig));
}

}  // namespace

TEST(pipewire_stream, a_stream_takes_planar_float_only)
{
    EXPECT_TRUE(PipewireOutputStream::create(AudioConfig{}).has_value());
    EXPECT_TRUE(PipewireInputStream::create(AudioConfig{}).has_value());
    EXPECT_TRUE(refused(PipewireOutputStream::create(AudioConfig{.format = SampleFormat::Int16})));
    EXPECT_TRUE(refused(PipewireInputStream::create(AudioConfig{.format = SampleFormat::Int32})));
    EXPECT_TRUE(refused(PipewireOutputStream::create(AudioConfig{.non_interleaved = false})));
}

TEST(pipewire_stream, a_stream_has_from_one_to_sixty_four_channels)
{
    EXPECT_TRUE(PipewireOutputStream::create(AudioConfig{.channels = 1}).has_value());
    EXPECT_TRUE(PipewireOutputStream::create(AudioConfig{.channels = 64}).has_value());
    EXPECT_TRUE(refused(PipewireOutputStream::create(AudioConfig{.channels = 0})));
    EXPECT_TRUE(refused(PipewireInputStream::create(AudioConfig{.channels = 65})));
    EXPECT_TRUE(refused(PipewireOutputStream::create(AudioConfig{.buffer_frames = 0})));
}

TEST(pipewire_stream, a_stream_never_started_reports_nothing_and_stops_quietly)
{
    auto stream = PipewireOutputStream::create(AudioConfig{.channels = 8}, PipewireStreamOptions{.target = "a-sink"}).value();
    EXPECT_FALSE(stream->is_running());
    EXPECT_EQ(stream->device().uid, std::string{"a-sink"});
    EXPECT_EQ(stream->device().max_output_channels, uint32_t{8});
    EXPECT_EQ(stream->stream_time(), 0.0);
    EXPECT_EQ(stream->timing().cycle_frames, int64_t{0});
    EXPECT_FALSE(stream->rate_refused());
    stream->set_rate(*realtime::rate_ppb(100'000));
    stream->stop();
    stream->stop();
    EXPECT_EQ(stream->last_error(), AudioError::None);
}

TEST(pipewire_stream, a_playback_stream_is_given_the_inverse_of_its_rate)
{
    // Measured: a playback stream told 1.01 is asked for 1/1.01 of a cycle's frames, and a
    // capture stream told 1.01 is given 1.01 of them.
    auto const fast = *realtime::rate_ppb(200'000);
    EXPECT_TRUE(std::abs(pipewire_playback_rate(fast) - (1.0 / 1.0002)) < 1e-9);
    EXPECT_TRUE(std::abs(pipewire_capture_rate(fast) - 1.0002) < 1e-9);
    EXPECT_EQ(pipewire_playback_rate(realtime::RateOffset{}), 1.0);
    EXPECT_EQ(pipewire_capture_rate(realtime::RateOffset{}), 1.0);
}

TEST(pipewire_rate_matched, a_rate_no_stream_has_is_refused)
{
    PipewireRateMatchedConfig config;
    EXPECT_TRUE(PipewirePlayback::create(config).has_value());
    EXPECT_TRUE(PipewireCapture::create(config).has_value());
    config.match.sample_rate_hz = 32'000;
    EXPECT_TRUE(refused(PipewirePlayback::create(config)));
    EXPECT_TRUE(refused(PipewireCapture::create(config)));
}

TEST(pipewire_rate_matched, what_the_ring_refuses_the_stream_refuses)
{
    PipewireRateMatchedConfig config;
    config.match.target_frames = 0;
    EXPECT_TRUE(refused(PipewirePlayback::create(config)));
    config.match.target_frames = 1024;
    config.match.channels = 65;
    EXPECT_TRUE(refused(PipewireCapture::create(config)));
}

TEST(pipewire_rate_matched, a_playback_never_started_takes_blocks_and_plays_none)
{
    auto playback = PipewirePlayback::create(PipewireRateMatchedConfig{}).value();
    std::array<float, 6> left{};
    std::array<float, 6> right{};
    std::array<InputAudioBuffer<float>, 2> const block{
        InputAudioBuffer<float>{.sample = left}, InputAudioBuffer<float>{.sample = right}};
    EXPECT_TRUE(playback->push(block).has_value());
    EXPECT_FALSE(playback->ring().running());
    EXPECT_FALSE(playback->stream().is_running());
}

TEST_MAIN(statusbar_audio_pipewire, audio_pipewire_stream_test)
