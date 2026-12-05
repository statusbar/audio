#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// LTC Players
// Play LTC through an audio output stream: a fixed run of timecode, or
// timecode from the realtime clock steered by the servo. The runners start
// the stream, report progress until the run ends, then stop the stream.
//
// The runners read no clock and never sleep themselves: PlayerTiming tells
// them the time and does their waiting, so a tool fills it from the real
// clocks and a test drives it on synthetic time. The one clock read left is
// the servo's audio callback, which takes the realtime clock each period.

#include "statusbar/audio/audio.hpp"
#include "statusbar/ltc/ltc_generator.hpp"
#include "statusbar/ltc/ltc_playback.hpp"
#include "statusbar/ltc/ltc_servo.hpp"
#include "statusbar/ltc/ltc_timecode.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace statusbar::ltc {

/// Takes one line of a player's output, without its newline
using LineSink = std::function<void(std::string_view)>;

/// Print @p line and a newline to stdout
auto print_line_to_stdout(std::string_view line) -> void;

/// Print @p line and a newline to stderr
auto print_line_to_stderr(std::string_view line) -> void;

/// Where a player's lines go
struct PlayerOutput
{
    bool quiet{false};                     ///< Drop progress and information lines; errors still go out
    LineSink info{print_line_to_stdout};   ///< Progress and information lines
    LineSink error{print_line_to_stderr};  ///< Error lines, never quieted

    /// Send a progress or information line, unless quiet
    template <typename... Args>
    auto say(std::format_string<Args...> fmt, Args&&... args) const -> void
    {
        if (!quiet) {
            info(std::format(fmt, std::forward<Args>(args)...));
        }
    }

    /// Send an error line
    template <typename... Args>
    auto fail(std::format_string<Args...> fmt, Args&&... args) const -> void
    {
        error(std::format(fmt, std::forward<Args>(args)...));
    }
};

/// How a player waits and tells the time
struct PlayerTiming
{
    using Duration = std::chrono::steady_clock::duration;
    using TimePoint = std::chrono::steady_clock::time_point;

    std::function<TimePoint()> now;             ///< Monotonic time, for elapsed playback
    std::function<void(Duration)> wait_for;     ///< Wait about this long between progress reports
    std::function<double()> realtime;           ///< Seconds since the epoch, to refresh the UTC offset
    std::function<LocalTimeInfo()> local_time;  ///< Local time, for the servo's first timecode
};

/// Play @p total_frames of LTC from @p start through @p stream: report
/// progress every 100 ms of waiting until the run is played or the stream
/// stops, then stop the stream.
/// @param gen Generator for the frames (frame rate and sample rate)
/// @param start First timecode
/// @param total_frames SMPTE frames to play
/// @param stream Output stream, mono float, not started
/// @param timing Waits between progress reports
/// @param out Where the lines go
/// @return 0 when played, 1 after an error line if the stream did not start
[[nodiscard]] auto play_with_fixed_timecode(
    Generator& gen,
    Timecode start,
    size_t total_frames,
    audio::OutputStream& stream,
    PlayerTiming const& timing,
    PlayerOutput const& out) -> int;

/// What the realtime-clock player plays
struct ServoPlayerOptions
{
    Generator::SampleRate sample_rate{Generator::SampleRate::Rate_48000};
    FrameRate frame_rate{FrameRate::Rate_30_NDF};
    double rise_time_us{40.0};      ///< Rise/fall time in microseconds
    double duration_seconds{10.0};  ///< Stop after this much monotonic time
    std::string time_offset;        ///< HH:MM:SS that maps to SMPTE 00:00:00:00; empty for none
};

/// A servo generator and its playback state, started from the realtime clock
class ServoPlayer
{
  public:
    /// Set the first timecode from timing.local_time() and size the
    /// callback's scratch buffer for @p stream's period.
    /// @param options What to play
    /// @param time_offset_seconds Parsed options.time_offset (0 for none)
    /// @param stream Output stream the player will start
    /// @param timing Clocks and waiting for the player
    /// @param out Where the lines go
    ServoPlayer(
        ServoPlayerOptions const& options,
        int32_t time_offset_seconds,
        audio::OutputStream& stream,
        PlayerTiming timing,
        PlayerOutput out);

    ServoPlayer(ServoPlayer const&) = delete;
    auto operator=(ServoPlayer const&) -> ServoPlayer& = delete;
    ServoPlayer(ServoPlayer&&) = delete;
    auto operator=(ServoPlayer&&) -> ServoPlayer& = delete;
    ~ServoPlayer() = default;

    /// Start, report once a second until the duration is up or the stream
    /// stops, then stop the stream.
    /// @return 0 when played, 1 after an error line if the stream did not start
    [[nodiscard]] auto run(audio::OutputStream& stream) -> int;

    /// The playback state the audio callback updates
    [[nodiscard]] auto state() const noexcept -> ServoPlaybackState const& { return state_; }

    /// The servo generator
    [[nodiscard]] auto generator() const noexcept -> ServoGenerator const& { return servo_gen_; }

  private:
    auto start(audio::OutputStream& stream) -> bool;
    auto monitor(audio::OutputStream& stream) -> void;
    auto report(int64_t elapsed_sec) const -> void;

    PlayerTiming timing_;
    PlayerOutput out_;
    double duration_seconds_;
    LocalTimeInfo time_info_;
    ServoGenerator servo_gen_;
    ServoPlaybackState state_;
};

/// Play LTC from the realtime clock with servo compensation through
/// @p stream until options.duration_seconds have passed or the stream stops.
/// @param options What to play
/// @param stream Output stream, mono float, not started
/// @param timing Clocks and waiting for the player
/// @param out Where the lines go
/// @return 0 when played, 1 after an error line (bad time offset, stream did not start)
[[nodiscard]] auto play_with_realtime_clock(
    ServoPlayerOptions const& options, audio::OutputStream& stream, PlayerTiming const& timing, PlayerOutput const& out) -> int;

}  // namespace statusbar::ltc
