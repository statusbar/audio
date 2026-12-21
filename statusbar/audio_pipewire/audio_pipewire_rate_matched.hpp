#pragma once
// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Audio to and from PipeWire for a client that runs on its own sample clock.
//
// PipewirePlayback is a rate-matched ring with a PipeWire playback stream on its device side: the
// client pushes blocks at its own pace, and the stream's resampler is steered so the ring holds
// its fill. PipewireCapture is the same for a capture stream, and the client pops. The client's
// calls never wait; see audio_rate_matched_ring.hpp for what the rings do.

#include "statusbar/audio/audio_rate_match_loop.hpp"
#include "statusbar/audio/audio_rate_matched_ring.hpp"
#include "statusbar/audio_pipewire/audio_pipewire_stream.hpp"
#include "statusbar/status/status.hpp"

#include <cstdint>
#include <memory>

namespace statusbar::audio {

/// What a rate-matched PipeWire stream is asked to be.
struct PipewireRateMatchedConfig
{
    /// The ring and its loop. sample_rate_hz is one of AudioConfig's rates. max_device_frames
    /// has to cover the longest graph cycle and the resampler's extra frames; PipeWire's own
    /// limit is 8192 frames a cycle.
    RateMatchConfig match{
        .sample_rate_hz = 48'000,
        .channels = 2,
        .target_frames = 1024,
        .max_device_frames = 8448,
        .bandwidth_mhz = 20,
        .max_offset_ppb = 500'000};
    uint32_t cycle_frames{1024};  ///< the graph cycle asked for; PipeWire decides
    PipewireStreamOptions stream{};
};

/// A client's audio played through PipeWire.
class PipewirePlayback
{
  public:
    /// @return AudioError::InvalidConfig for a configuration that cannot be. Nothing is connected
    ///         until start().
    [[nodiscard]] static auto create(PipewireRateMatchedConfig const& config) -> StatusValue<std::unique_ptr<PipewirePlayback>>;

    /// Connect and run. Not from the client's realtime thread: it waits for PipeWire.
    [[nodiscard]] auto start() -> Status;
    void stop();

    /// The client's thread: one block of its audio. Never waits.
    [[nodiscard]] auto push(RateMatchedRingBase::Source const src) noexcept -> Status { return ring_.push(src); }

    [[nodiscard]] auto ring() const noexcept -> RateMatchedPlaybackRing const& { return ring_; }
    [[nodiscard]] auto stream() const noexcept -> PipewireOutputStream const& { return *stream_; }

  private:
    PipewirePlayback(RateMatchPlan const& plan, std::unique_ptr<PipewireOutputStream> stream);

    RateMatchedPlaybackRing ring_;
    std::unique_ptr<PipewireOutputStream> stream_;
};

/// PipeWire's audio captured for a client.
class PipewireCapture
{
  public:
    [[nodiscard]] static auto create(PipewireRateMatchedConfig const& config) -> StatusValue<std::unique_ptr<PipewireCapture>>;

    [[nodiscard]] auto start() -> Status;
    void stop();

    /// The client's thread: one block of captured audio, or silence. Never waits.
    [[nodiscard]] auto pop(RateMatchedRingBase::Destination const dst) noexcept -> Status { return ring_.pop(dst); }

    [[nodiscard]] auto ring() const noexcept -> RateMatchedCaptureRing const& { return ring_; }
    [[nodiscard]] auto stream() const noexcept -> PipewireInputStream const& { return *stream_; }

  private:
    PipewireCapture(RateMatchPlan const& plan, std::unique_ptr<PipewireInputStream> stream);

    RateMatchedCaptureRing ring_;
    std::unique_ptr<PipewireInputStream> stream_;
};

}  // namespace statusbar::audio
