#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The loop that matches two sample clocks through the fill of a ring.
///
/// A client moves frames through a ring on its own sample clock, and a device moves them on
/// another. The two clocks differ by some parts per million, so the ring slowly fills or drains
/// unless something between the ring and the device converts the rate. RateMatchLoop says at what
/// rate: once in each of the device's cycles it is told how far the ring's fill is from its target,
/// and it answers with the client clock's rate over the device clock's. A resampler set to that
/// rate holds the fill on the target.
///
/// The loop is a proportional and integral stage behind two low-pass poles. The poles take out the
/// noise in the fill, which is read between two threads that do not run in step. The integral
/// holds the rate the loop has learned, and a fill that was put back by a jump leaves it alone.
///
/// The loop is told everything, reads no clock and calls nothing. Time passes for it only as the
/// frames of each cycle.

#include "statusbar/realtime/realtime_scaled_rate.hpp"
#include "statusbar/status/status.hpp"

#include <cstdint>

namespace statusbar::audio {

/// What a rate match is asked to be. RateMatchPlan::make() checks it.
struct RateMatchConfig
{
    /// The nominal sample rate of the frames in the ring, in Hz.
    int32_t sample_rate_hz{48'000};
    /// Channels in the ring.
    int32_t channels{2};
    /// The fill the ring holds at the low point of each device cycle, in frames. It is what covers
    /// a late wake of either thread, and it is the longest block the client may move at once.
    int32_t target_frames{1024};
    /// The longest cycle the device moves at once, in frames.
    int32_t max_device_frames{8192};
    /// The loop's bandwidth in millihertz. A narrow loop answers with a steadier rate and follows a
    /// change of rate more slowly.
    int32_t bandwidth_mhz{20};
    /// The farthest from one the answered rate goes, in parts per billion.
    int32_t max_offset_ppb{500'000};
};

/// A rate match that can be made: a RateMatchConfig that passed every check, and the ring's size
/// worked out from it. A value of this type is always usable, so what takes one has nothing left
/// to refuse.
class RateMatchPlan
{
  public:
    static constexpr int32_t MIN_SAMPLE_RATE_HZ = 8'000;
    static constexpr int32_t MAX_SAMPLE_RATE_HZ = 768'000;
    static constexpr int32_t MAX_CHANNELS = 64;
    /// The most frames a target or a device cycle may be.
    static constexpr int32_t MAX_FRAMES = 1 << 20;
    static constexpr int32_t MAX_BANDWIDTH_MHZ = 1'000;
    static constexpr int32_t MIN_OFFSET_PPB = 1'000;
    /// Inside what realtime::RateOffset holds on its slow side (975.6 ppm).
    static constexpr int32_t MAX_OFFSET_PPB = 900'000;

    /// The plan for @p config, or AudioError::InvalidConfig when a value is outside its range or
    /// the loop would be too fast for the longest device cycle: its bandwidth in radians per
    /// second, times that cycle in seconds, may be a half at most.
    /// @param config What is asked for
    [[nodiscard]] static auto make(RateMatchConfig const& config) noexcept -> StatusValue<RateMatchPlan>;

    [[nodiscard]] constexpr auto sample_rate_hz() const noexcept -> int32_t { return config_.sample_rate_hz; }
    [[nodiscard]] constexpr auto channels() const noexcept -> int32_t { return config_.channels; }
    [[nodiscard]] constexpr auto target_frames() const noexcept -> int32_t { return config_.target_frames; }
    [[nodiscard]] constexpr auto max_device_frames() const noexcept -> int32_t { return config_.max_device_frames; }
    [[nodiscard]] constexpr auto bandwidth_mhz() const noexcept -> int32_t { return config_.bandwidth_mhz; }
    [[nodiscard]] constexpr auto max_offset_ppb() const noexcept -> int32_t { return config_.max_offset_ppb; }

    /// The ring's size in frames: three times the target and twice the longest device cycle. A
    /// ring is called too full at twice the target; a client's block of up to the target and two
    /// device cycles fit on top, so the popping side finds a ring too full before a block is
    /// dropped.
    [[nodiscard]] constexpr auto capacity_frames() const noexcept -> int32_t
    {
        return (3 * config_.target_frames) + (2 * config_.max_device_frames);
    }

  private:
    constexpr explicit RateMatchPlan(RateMatchConfig const& config) noexcept
        : config_{config}
    {}

    RateMatchConfig config_;
};

/// The rate @p rate as a ratio, for a resampler that takes one: 1.0 is no change.
/// @param rate A rate offset
[[nodiscard]] constexpr auto rate_ratio(realtime::RateOffset const rate) noexcept -> double
{
    constexpr double STEPS_PER_ONE = 2199023255552.0;  // 2^41, the scale of realtime::RateOffset
    return 1.0 + (static_cast<double>(rate.scaled()) / STEPS_PER_ONE);
}

/// The loop. One thread, the device's, owns it.
class RateMatchLoop
{
  public:
    /// @param plan The plan whose sample rate, bandwidth and rate limit the loop takes
    explicit RateMatchLoop(RateMatchPlan const& plan) noexcept;

    /// One device cycle.
    /// @param ahead_frames How far the client is ahead of the device, past the target, in frames:
    ///        positive when the device has to move frames faster to hold the target
    /// @param cycle_frames Frames the device moved in this cycle. A cycle of none changes nothing.
    /// @return The client clock's rate over the device clock's
    [[nodiscard]] auto update(int64_t ahead_frames, int64_t cycle_frames) noexcept -> realtime::RateOffset;

    /// After the fill was put back on its target by a jump: forgets the error's history and keeps
    /// the rate learned so far.
    void rejoin() noexcept;

    /// The last rate answered: one, until the first update.
    [[nodiscard]] auto rate() const noexcept -> realtime::RateOffset { return rate_; }

  private:
    void smooth(double ahead_frames, double cycle_seconds) noexcept;
    void integrate(double cycle_seconds) noexcept;
    [[nodiscard]] auto wanted_offset() const noexcept -> double { return (proportional_ * smoothed_) + integral_; }

    double seconds_per_frame_;
    double filter_rad_per_s_;  ///< the corner of each low-pass pole
    double proportional_;      ///< rate offset per frame of error
    double integral_gain_;     ///< rate offset per frame of error, per second
    double max_offset_;        ///< the rate limit, as a fraction of one
    double first_pole_{0.0};
    double smoothed_{0.0};  ///< the error after both poles
    double integral_{0.0};  ///< the rate offset learned
    realtime::RateOffset rate_{};
};

}  // namespace statusbar::audio
