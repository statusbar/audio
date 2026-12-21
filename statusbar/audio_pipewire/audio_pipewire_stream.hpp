#pragma once
// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// PipeWire playback and capture streams, behind OutputStream and InputStream.
//
// A stream is an ordinary client of the PipeWire graph: a node the session manager links to a sink
// or a source. Whatever clocks that sink or source clocks the graph, and so the stream's callback.
// The callback runs on PipeWire's realtime data thread, once in each graph cycle, with planar
// 32-bit float blocks.
//
// Beyond OutputStream and InputStream a stream here can be told a rate: how many of its own frames
// pass for each frame of the graph. PipeWire's resampler does the conversion. A client on another
// sample clock puts a RateMatchedPlaybackRing or a RateMatchedCaptureRing in the callback and
// hands on what it answers; PipewirePlayback and PipewireCapture do exactly that.
//
// PipeWire's own headers stay inside the implementation.

#include "statusbar/audio/audio_error.hpp"
#include "statusbar/audio/audio_rate_match_loop.hpp"
#include "statusbar/audio/audio_stream.hpp"
#include "statusbar/audio/audio_types.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_scaled_rate.hpp"
#include "statusbar/status/status.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace statusbar::audio {

/// What a PipeWire stream is, beyond its AudioConfig.
struct PipewireStreamOptions
{
    std::string node_name{"statusbar"};  ///< the stream's node.name, which other programs show
    /// The node.name or object.serial of the sink or source to link to; empty for the default one.
    /// A stream that names a target is linked to that one or to none: while the target is away
    /// the stream is started and its callback is not called.
    std::string target{};
    std::string role{"Music"};         ///< media.role
    bool capture_sink_monitor{false};  ///< a capture stream records what a sink plays, in place of a source
};

/// What PipeWire last reported of a stream's timing. Zero until the stream has run a cycle.
struct PipewireStreamTiming
{
    /// From the stream to the device (playback) or from the device to the stream (capture): the
    /// graph's filters and the device's own buffer. It leaves out anything a converter does after
    /// the device.
    realtime::Nanoseconds graph_delay{0};
    int64_t resampler_frames{0};  ///< frames held in the stream's resampler
    int64_t cycle_frames{0};      ///< frames moved in the stream's last cycle
};

class PipewireStreamEngine;

/// A playback stream.
///
/// AudioConfig::format is Float32 and non_interleaved is true; anything else is refused.
/// buffer_frames asks for a graph cycle of that length and PipeWire decides.
/// thread_priority is not used: PipeWire gives its data thread its priority.
class PipewireOutputStream final : public OutputStream
{
  public:
    /// @return AudioError::InvalidConfig for a configuration a stream cannot have. Nothing is
    ///         connected until start().
    [[nodiscard]] static auto create(AudioConfig const& config, PipewireStreamOptions options = {})
        -> StatusValue<std::unique_ptr<PipewireOutputStream>>;

    ~PipewireOutputStream() noexcept override;
    PipewireOutputStream(PipewireOutputStream const&) = delete;
    auto operator=(PipewireOutputStream const&) -> PipewireOutputStream& = delete;
    PipewireOutputStream(PipewireOutputStream&&) = delete;
    auto operator=(PipewireOutputStream&&) -> PipewireOutputStream& = delete;

    /// Connect to PipeWire and run. Waits, for a few seconds at most, until PipeWire has taken the
    /// stream. AudioError::InitializationFailed when there is no PipeWire to reach.
    [[nodiscard]] auto start(AudioCallbackFloat&& callback) -> Status override;
    void stop() override;
    [[nodiscard]] auto is_running() const noexcept -> bool override;
    [[nodiscard]] auto config() const noexcept -> AudioConfig const& override;
    [[nodiscard]] auto stream_time() const noexcept -> double override;
    [[nodiscard]] auto effective_sample_rate() const noexcept -> double override;
    [[nodiscard]] auto effective_period_frames() const noexcept -> uint32_t override;
    [[nodiscard]] auto effective_buffer_frames() const noexcept -> uint32_t override;
    [[nodiscard]] auto device() const noexcept -> DeviceInfo const& override;
    [[nodiscard]] auto last_error() const noexcept -> AudioError override;

    /// Tell the stream how many of its frames pass for each frame of the graph, less one. Any
    /// thread may call it, the callback too; it takes effect in the stream's next cycle. Until the
    /// first call the stream runs with no resampler of its own.
    void set_rate(realtime::RateOffset stream_over_graph) noexcept;

    /// True once PipeWire has refused a rate: this stream has no resampler to steer.
    [[nodiscard]] auto rate_refused() const noexcept -> bool;

    [[nodiscard]] auto timing() const noexcept -> PipewireStreamTiming;

  private:
    explicit PipewireOutputStream(std::unique_ptr<PipewireStreamEngine> engine);
    std::unique_ptr<PipewireStreamEngine> engine_;
};

/// A capture stream. See PipewireOutputStream for what of AudioConfig is used.
class PipewireInputStream final : public InputStream
{
  public:
    [[nodiscard]] static auto create(AudioConfig const& config, PipewireStreamOptions options = {})
        -> StatusValue<std::unique_ptr<PipewireInputStream>>;

    ~PipewireInputStream() noexcept override;
    PipewireInputStream(PipewireInputStream const&) = delete;
    auto operator=(PipewireInputStream const&) -> PipewireInputStream& = delete;
    PipewireInputStream(PipewireInputStream&&) = delete;
    auto operator=(PipewireInputStream&&) -> PipewireInputStream& = delete;

    [[nodiscard]] auto start(AudioCallbackFloat&& callback) -> Status override;
    void stop() override;
    [[nodiscard]] auto is_running() const noexcept -> bool override;
    [[nodiscard]] auto config() const noexcept -> AudioConfig const& override;
    [[nodiscard]] auto stream_time() const noexcept -> double override;
    [[nodiscard]] auto effective_sample_rate() const noexcept -> double override;
    [[nodiscard]] auto effective_period_frames() const noexcept -> uint32_t override;
    [[nodiscard]] auto effective_buffer_frames() const noexcept -> uint32_t override;
    [[nodiscard]] auto device() const noexcept -> DeviceInfo const& override;
    [[nodiscard]] auto last_error() const noexcept -> AudioError override;

    /// As PipewireOutputStream::set_rate().
    void set_rate(realtime::RateOffset stream_over_graph) noexcept;
    [[nodiscard]] auto rate_refused() const noexcept -> bool;
    [[nodiscard]] auto timing() const noexcept -> PipewireStreamTiming;

  private:
    explicit PipewireInputStream(std::unique_ptr<PipewireStreamEngine> engine);
    std::unique_ptr<PipewireStreamEngine> engine_;
};

/// The number PipeWire's rate call takes for a playback stream whose frames pass at @p
/// stream_over_graph for each frame of the graph: the inverse of that ratio. Measured on PipeWire
/// 1.6: a playback stream told 1.01 is asked for 1/1.01 of a cycle's frames.
[[nodiscard]] constexpr auto pipewire_playback_rate(realtime::RateOffset const stream_over_graph) noexcept -> double
{
    return 1.0 / rate_ratio(stream_over_graph);
}

/// The same for a capture stream: the ratio itself. A capture stream told 1.01 is given 1.01 of a
/// cycle's frames.
[[nodiscard]] constexpr auto pipewire_capture_rate(realtime::RateOffset const stream_over_graph) noexcept -> double
{
    return rate_ratio(stream_over_graph);
}

}  // namespace statusbar::audio
