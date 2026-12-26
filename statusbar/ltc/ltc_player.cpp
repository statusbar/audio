// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// LTC players: fixed timecode and realtime clock with servo

#include "statusbar/ltc/ltc_player.hpp"

#include "statusbar/audio/audio.hpp"
#include "statusbar/ltc/ltc_generator.hpp"
#include "statusbar/ltc/ltc_playback.hpp"
#include "statusbar/ltc/ltc_servo.hpp"
#include "statusbar/ltc/ltc_timecode.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <print>
#include <string_view>
#include <utility>

namespace statusbar::ltc {

auto print_line_to_stdout(std::string_view line) -> void
{
    std::println("{}", line);
}

auto print_line_to_stderr(std::string_view line) -> void
{
    std::println(stderr, "{}", line);
}

namespace {

// Start the stream on the fixed-timecode callback; false after a message on failure
auto start_fixed_stream(FixedPlaybackState& state, audio::OutputStream& stream, PlayerOutput const& out) -> bool
{
    auto start_result =
        stream.start([&state](audio::AudioCallbackParamsFloat const& params) { return process_fixed_callback(state, params); });
    if (!start_result) {
        out.fail("Error: Failed to start audio stream: {}", start_result.error().message());
        return false;
    }
    return true;
}

// Report progress until playback finishes or the stream stops
auto monitor_fixed_playback(
    FixedPlaybackState& state, audio::OutputStream& stream, PlayerTiming const& timing, PlayerOutput const& out) -> void
{
    uint8_t const fps = frames_per_second(state.generator->frame_rate());
    while ((!state.is_finished()) && stream.is_running()) {
        timing.wait_for(std::chrono::milliseconds(100));
        size_t const current_frames = state.frames_generated.load(std::memory_order_relaxed);
        if ((current_frames > 0) && ((current_frames % fps) == 0)) {
            double progress = static_cast<double>(current_frames) * 100.0 / static_cast<double>(state.total_frames);
            out.say("  Progress: {:.1f}% (TC: {})", progress, state.published_timecode().to_string());
        }
    }
}

// Start, report until the run is played, then stop
auto run_fixed_playback(FixedPlaybackState& state, audio::OutputStream& stream, PlayerTiming const& timing, PlayerOutput const& out)
    -> int
{
    if (!start_fixed_stream(state, stream, out)) {
        return 1;
    }
    out.say("Playing LTC audio... (press Ctrl+C to stop)");
    monitor_fixed_playback(state, stream, timing, out);
    stream.stop();
    out.say("\nPlayback complete!");
    return 0;
}

// Parse the optional HH:MM:SS time offset; nullopt (after a message) if it is malformed
auto resolve_time_offset(ServoPlayerOptions const& options, PlayerOutput const& out) -> std::optional<int32_t>
{
    if (options.time_offset.empty()) {
        return 0;
    }
    auto offset = parse_time_offset(options.time_offset);
    if (!offset) {
        out.fail("Error: Invalid time offset format. Use HH:MM:SS (e.g., 09:00:00)");
        return std::nullopt;
    }
    out.say("Time offset: {} (maps to SMPTE 00:00:00:00)", options.time_offset);
    return offset;
}

}  // namespace

auto play_with_fixed_timecode(
    Generator& gen,
    Timecode start,
    size_t total_frames,
    audio::OutputStream& stream,
    PlayerTiming const& timing,
    PlayerOutput const& out) -> int
{
    FixedPlaybackState state(&gen, start, total_frames);
    state.frame_buffer.reserve(gen.samples_per_frame());
    out.say("\nAudio device: {}", stream.device().name);
    return run_fixed_playback(state, stream, timing, out);
}

ServoPlayer::ServoPlayer(
    ServoPlayerOptions const& options,
    int32_t time_offset_seconds,
    audio::OutputStream& stream,
    PlayerTiming timing,
    PlayerOutput out)
    : timing_(std::move(timing))
    , out_(std::move(out))
    , duration_seconds_(options.duration_seconds)
    , time_info_(timing_.local_time())
    , servo_gen_(options.sample_rate, options.frame_rate, options.rise_time_us)
    , state_(
          &servo_gen_,
          static_cast<uint32_t>(options.sample_rate),
          options.frame_rate,
          time_info_.epoch_seconds,
          time_offset_seconds)
{
    // Initialize with the current realtime (with offset if specified)
    auto initial_tc = Timecode::from_realtime(options.frame_rate, time_info_.local_time, time_info_.millis, time_offset_seconds);
    servo_gen_.set_timecode(initial_tc, time_info_.epoch_seconds);
    out_.say("Initial timecode: {} (from CLOCK_REALTIME)", initial_tc.to_string());

    // The audio callback may not allocate or call localtime_r: size the scratch
    // buffer for the longest period the device can deliver, and hand the
    // callback the UTC offset so it derives local time arithmetically.
    state_.prepare(std::max<size_t>(4096, 4 * static_cast<size_t>(stream.effective_period_frames())));
    state_.utc_offset_seconds.store(utc_offset_seconds_at(time_info_.epoch_seconds));
}

auto ServoPlayer::start(audio::OutputStream& stream) -> bool
{
    auto start_result = stream.start([this](audio::AudioCallbackParamsFloat const& params) {
        return process_servo_callback(state_, get_realtime_timestamp(), params);
    });
    if (!start_result) {
        out_.fail("Error: Failed to start audio stream: {}", start_result.error().message());
        return false;
    }
    out_.say("Playing LTC audio from realtime clock... (press Ctrl+C to stop)");
    return true;
}

auto ServoPlayer::run(audio::OutputStream& stream) -> int
{
    if (!start(stream)) {
        return 1;
    }
    monitor(stream);
    stream.stop();
    out_.say("\nPlayback complete!");
    return 0;
}

auto ServoPlayer::monitor(audio::OutputStream& stream) -> void
{
    auto const start_monotonic = timing_.now();
    while (state_.is_running() && stream.is_running()) {
        timing_.wait_for(std::chrono::seconds(1));

        // Keep the callback's UTC offset current across a daylight-saving change
        state_.utc_offset_seconds.store(utc_offset_seconds_at(timing_.realtime()));

        auto const elapsed_sec = std::chrono::duration_cast<std::chrono::seconds>(timing_.now() - start_monotonic).count();
        report(elapsed_sec);

        // Check duration
        if (elapsed_sec >= static_cast<int64_t>(duration_seconds_)) {
            state_.set_running(false);
            break;
        }
    }
}

auto ServoPlayer::report(int64_t elapsed_sec) const -> void
{
    out_.say(
        "  [{:3}s] TC: {}  Servo: {:.6f}  Samples: {}  Short periods: {}",
        elapsed_sec,
        state_.published_timecode().to_string(),
        state_.published_phase.load(std::memory_order_relaxed),
        state_.total_samples_generated.load(std::memory_order_relaxed),
        state_.short_periods.load(std::memory_order_relaxed));
}

auto play_with_realtime_clock(
    ServoPlayerOptions const& options, audio::OutputStream& stream, PlayerTiming const& timing, PlayerOutput const& out) -> int
{
    out.say("\nAudio device: {}", stream.device().name);
    out.say("Mode: Realtime clock with servo compensation");
    auto const time_offset_seconds = resolve_time_offset(options, out);
    if (!time_offset_seconds) {
        return 1;
    }

    ServoPlayer player(options, *time_offset_seconds, stream, timing, out);
    return player.run(stream);
}

}  // namespace statusbar::ltc
