// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/audio/audio_rate_match_loop.hpp"

#include "statusbar/audio/audio_error.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace statusbar::audio {

namespace {

/// The low-pass poles sit this many times above the loop's bandwidth: far enough to leave the
/// loop 53 degrees of phase margin, near enough to take the cycle-to-cycle noise out of the fill.
constexpr double FILTER_TIMES_BANDWIDTH = 10.0;

/// The loop is critically damped: it reaches a new rate without swinging past it.
constexpr double DAMPING = 1.0;

[[nodiscard]] constexpr auto in_range(int32_t const value, int32_t const low, int32_t const high) noexcept -> bool
{
    return (value >= low) && (value <= high);
}

[[nodiscard]] constexpr auto sizes_in_range(RateMatchConfig const& c) noexcept -> bool
{
    return in_range(c.sample_rate_hz, RateMatchPlan::MIN_SAMPLE_RATE_HZ, RateMatchPlan::MAX_SAMPLE_RATE_HZ) &&
        in_range(c.channels, 1, RateMatchPlan::MAX_CHANNELS) && in_range(c.target_frames, 1, RateMatchPlan::MAX_FRAMES) &&
        in_range(c.max_device_frames, 1, RateMatchPlan::MAX_FRAMES);
}

[[nodiscard]] constexpr auto loop_in_range(RateMatchConfig const& c) noexcept -> bool
{
    return in_range(c.bandwidth_mhz, 1, RateMatchPlan::MAX_BANDWIDTH_MHZ) &&
        in_range(c.max_offset_ppb, RateMatchPlan::MIN_OFFSET_PPB, RateMatchPlan::MAX_OFFSET_PPB);
}

/// Whether `2 pi x bandwidth x longest cycle` is a half at most, in integers with pi as 355/113.
/// The largest product here is 1420 x 1000 x 2^20, far inside 64 bits.
[[nodiscard]] constexpr auto slow_enough(RateMatchConfig const& c) noexcept -> bool
{
    int64_t const turned = int64_t{4} * 355 * c.bandwidth_mhz * c.max_device_frames;
    int64_t const allowed = int64_t{113} * 1000 * c.sample_rate_hz;
    return turned <= allowed;
}

/// @p offset, a fraction of one no larger than RateMatchPlan::MAX_OFFSET_PPB, as a rate. Its
/// scaled value is below 2^31 and above the form's slowest, so there is always one.
[[nodiscard]] auto as_rate(double const offset) noexcept -> realtime::RateOffset
{
    auto const scaled = static_cast<int32_t>(std::llround(std::ldexp(offset, 41)));
    return realtime::RateOffset::from_scaled(scaled).value_or(realtime::RateOffset{});
}

[[nodiscard]] auto bandwidth_rad_per_s(RateMatchPlan const& plan) noexcept -> double
{
    return 2.0 * std::numbers::pi * (static_cast<double>(plan.bandwidth_mhz()) / 1000.0);
}

}  // namespace

auto RateMatchPlan::make(RateMatchConfig const& config) noexcept -> StatusValue<RateMatchPlan>
{
    if ((!sizes_in_range(config)) || (!loop_in_range(config)) || (!slow_enough(config))) {
        return failure(AudioError::InvalidConfig);
    }
    return RateMatchPlan{config};
}

RateMatchLoop::RateMatchLoop(RateMatchPlan const& plan) noexcept
    : seconds_per_frame_{1.0 / static_cast<double>(plan.sample_rate_hz())}
    , filter_rad_per_s_{FILTER_TIMES_BANDWIDTH * bandwidth_rad_per_s(plan)}
    , proportional_{2.0 * DAMPING * bandwidth_rad_per_s(plan) * seconds_per_frame_}
    , integral_gain_{bandwidth_rad_per_s(plan) * bandwidth_rad_per_s(plan) * seconds_per_frame_}
    , max_offset_{static_cast<double>(plan.max_offset_ppb()) * 1e-9}
{}

auto RateMatchLoop::update(int64_t const ahead_frames, int64_t const cycle_frames) noexcept -> realtime::RateOffset
{
    if (cycle_frames <= 0) {
        return rate_;
    }
    double const cycle_seconds = static_cast<double>(cycle_frames) * seconds_per_frame_;
    smooth(static_cast<double>(ahead_frames), cycle_seconds);
    integrate(cycle_seconds);
    rate_ = as_rate(std::clamp(wanted_offset(), -max_offset_, max_offset_));
    return rate_;
}

void RateMatchLoop::rejoin() noexcept
{
    first_pole_ = 0.0;
    smoothed_ = 0.0;
    rate_ = as_rate(integral_);
}

void RateMatchLoop::smooth(double const ahead_frames, double const cycle_seconds) noexcept
{
    // The share of the way a pole moves toward its input over the cycle: 1 - e^(-corner x time).
    double const share = -std::expm1(-(filter_rad_per_s_ * cycle_seconds));
    first_pole_ += share * (ahead_frames - first_pole_);
    smoothed_ += share * (first_pole_ - smoothed_);
}

void RateMatchLoop::integrate(double const cycle_seconds) noexcept
{
    // At the rate limit the integral stops growing toward it, so that it has nothing to unwind
    // when the error turns.
    bool const held_at_top = (wanted_offset() > max_offset_) && (smoothed_ > 0.0);
    bool const held_at_bottom = (wanted_offset() < (-max_offset_)) && (smoothed_ < 0.0);
    if (held_at_top || held_at_bottom) {
        return;
    }
    integral_ = std::clamp(integral_ + (integral_gain_ * smoothed_ * cycle_seconds), -max_offset_, max_offset_);
}

}  // namespace statusbar::audio
