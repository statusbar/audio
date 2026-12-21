// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/audio/audio_rate_matched_ring.hpp"

#include "statusbar/audio/audio_error.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>

namespace statusbar::audio {

namespace {

/// Whether every buffer of @p blocks holds @p frames.
template <typename Blocks>
[[nodiscard]] auto even(Blocks const blocks, size_t const frames) noexcept -> bool
{
    return std::ranges::all_of(blocks, [frames](auto const& block) { return block.sample.size() == frames; });
}

/// The frames of a block that is as the plan says: one buffer for each channel, all of one length,
/// from one frame to @p longest. Nothing for any other block.
template <typename Blocks>
[[nodiscard]] auto block_frames(Blocks const blocks, RateMatchPlan const& plan, int64_t const longest) noexcept
    -> std::optional<int64_t>
{
    if (blocks.size() != static_cast<size_t>(plan.channels())) {
        return std::nullopt;
    }
    auto const frames = static_cast<int64_t>(blocks[0].sample.size());
    bool const length_allowed = (frames >= 1) && (frames <= longest);
    if ((!length_allowed) || (!even(blocks, blocks[0].sample.size()))) {
        return std::nullopt;
    }
    return frames;
}

void silence(RateMatchedRingBase::Destination const dst) noexcept
{
    for (auto const& block : dst) {
        std::ranges::fill(block.sample, 0.0F);
    }
}

}  // namespace

RateMatchedRingBase::RateMatchedRingBase(RateMatchPlan const& plan, std::pmr::memory_resource* const memory_resource)
    : plan_{plan}
    , ring_{static_cast<size_t>(plan.channels()), static_cast<size_t>(plan.capacity_frames()), memory_resource}
    , loop_{plan}
{}

auto RateMatchedRingBase::counts() const noexcept -> RateMatchCounts
{
    return RateMatchCounts{
        .starts = starts_.load(std::memory_order_relaxed),
        .underruns = underruns_.load(std::memory_order_relaxed),
        .too_full = too_full_.load(std::memory_order_relaxed),
        .overruns = overruns_.load(std::memory_order_relaxed),
        .refused = refused_.load(std::memory_order_relaxed)};
}

auto RateMatchedRingBase::fill() const noexcept -> RateMatchFill
{
    return RateMatchFill{.last = fill_last_.load(), .lowest = fill_lowest_.load(), .highest = fill_highest_.load()};
}

auto RateMatchedRingBase::rate() const noexcept -> realtime::RateOffset
{
    return realtime::RateOffset::from_scaled(rate_scaled_.load()).value_or(realtime::RateOffset{});
}

void RateMatchedRingBase::keep_newest(int64_t const keep) noexcept
{
    int64_t const extra = fill_frames() - keep;
    if (extra > 0) {
        ring_.skip(static_cast<size_t>(extra));
    }
}

void RateMatchedRingBase::stop_running(std::atomic<itc::Count>& why) noexcept
{
    count(why);
    running_.publish(false);
}

auto RateMatchedRingBase::follow(int64_t const ahead_frames, int64_t const low_fill, int64_t const cycle_frames) noexcept
    -> realtime::RateOffset
{
    auto const rate = loop_.update(ahead_frames, cycle_frames);
    rate_scaled_.publish(rate.scaled());
    note_fill(low_fill);
    return rate;
}

void RateMatchedRingBase::rejoin() noexcept
{
    loop_.rejoin();
    rate_scaled_.publish(loop_.rate().scaled());
    fill_range_begun_ = false;
}

void RateMatchedRingBase::begin_running() noexcept
{
    // The count first: a device thread that reads the ring as running has then also been given
    // the new count.
    count(starts_);
    running_.publish(true);
}

void RateMatchedRingBase::note_fill(int64_t const low_fill) noexcept
{
    // A fill is never above the ring's size, which RateMatchPlan keeps far inside 32 bits.
    auto const fill = static_cast<int32_t>(low_fill);
    fill_last_.publish(fill);
    if ((!fill_range_begun_) || (fill < fill_lowest_.load())) {
        fill_lowest_.publish(fill);
    }
    if ((!fill_range_begun_) || (fill > fill_highest_.load())) {
        fill_highest_.publish(fill);
    }
    fill_range_begun_ = true;
}

RateMatchedPlaybackRing::RateMatchedPlaybackRing(RateMatchPlan const& plan, std::pmr::memory_resource* const memory_resource)
    : RateMatchedRingBase{plan, memory_resource}
{}

auto RateMatchedPlaybackRing::push(Source const src) noexcept -> Status
{
    auto const frames = block_frames(src, plan_, target());
    if (!frames) {
        count(refused_);
        return failure(AudioError::InvalidConfig);
    }
    if (room_frames() < (*frames)) {
        return dropped();
    }
    ring_.push(src);
    return success();
}

auto RateMatchedPlaybackRing::pop(Destination const dst) noexcept -> realtime::RateOffset
{
    auto const frames = block_frames(dst, plan_, plan_.max_device_frames());
    if (!frames) {
        silence(dst);
        count(refused_);
        return held_rate();
    }
    if (!ready(*frames)) {
        silence(dst);
        return held_rate();
    }
    ring_.pop(dst);
    int64_t const low_fill = fill_frames();
    return follow(low_fill - target(), low_fill, *frames);
}

auto RateMatchedPlaybackRing::ready(int64_t const frames) noexcept -> bool
{
    int64_t const fill = fill_frames();
    if (!running()) {
        return start(fill, frames);
    }
    if (fill < frames) {
        return stop(underruns_);
    }
    if ((fill - frames) > (2 * target())) {
        return stop(too_full_);
    }
    return true;
}

auto RateMatchedPlaybackRing::start(int64_t const fill, int64_t const frames) noexcept -> bool
{
    // Less room than a client's longest block: one may have been dropped while nobody popped.
    if ((!looked_) || (room_frames() < target())) {
        return empty();
    }
    if (fill < (target() + frames)) {
        return false;
    }
    keep_newest(target() + frames);
    begin_running();
    rejoin();
    return true;
}

auto RateMatchedPlaybackRing::stop(std::atomic<itc::Count>& why) noexcept -> bool
{
    stop_running(why);
    return empty();
}

auto RateMatchedPlaybackRing::empty() noexcept -> bool
{
    keep_newest(0);
    looked_ = true;
    return false;
}

auto RateMatchedPlaybackRing::dropped() noexcept -> Status
{
    if (running()) {
        count(overruns_);
    }
    return failure(AudioError::BufferOverrun);
}

RateMatchedCaptureRing::RateMatchedCaptureRing(RateMatchPlan const& plan, std::pmr::memory_resource* const memory_resource)
    : RateMatchedRingBase{plan, memory_resource}
{}

auto RateMatchedCaptureRing::push(Source const src) noexcept -> realtime::RateOffset
{
    auto const frames = block_frames(src, plan_, plan_.max_device_frames());
    if (!frames) {
        count(refused_);
        return held_rate();
    }
    int64_t const low_fill = fill_frames();
    if (room_frames() < (*frames)) {
        return dropped();
    }
    store(src, *frames);
    return after_push(low_fill, *frames);
}

auto RateMatchedCaptureRing::pop(Destination const dst) noexcept -> Status
{
    auto const frames = block_frames(dst, plan_, target());
    if (!frames) {
        silence(dst);
        count(refused_);
        return failure(AudioError::InvalidConfig);
    }
    if (!ready(*frames)) {
        silence(dst);
        return failure(AudioError::BufferUnderrun);
    }
    ring_.pop(dst);
    return success();
}

auto RateMatchedCaptureRing::ready(int64_t const frames) noexcept -> bool
{
    int64_t const fill = fill_frames();
    if (!running()) {
        return start(fill);
    }
    if (fill < frames) {
        return stop(underruns_);
    }
    if (fill > ((2 * target()) + device_frames_.load())) {
        return stop(too_full_);
    }
    return true;
}

auto RateMatchedCaptureRing::start(int64_t const fill) noexcept -> bool
{
    // No room for the device's next block: one may have been dropped while nobody popped.
    int64_t const device_frames = device_frames_.load();
    if ((!looked_) || (room_frames() < device_frames)) {
        return empty();
    }
    // Only a push takes the fill this far, and the device publishes its cycle's length before it
    // pushes. A client that looks at each of its ticks so starts just after a push: by the
    // device's next one it has popped about one device cycle, and the low point is on the target.
    if (fill < (target() + device_frames)) {
        return false;
    }
    keep_newest(target() + device_frames);
    begin_running();
    return true;
}

auto RateMatchedCaptureRing::stop(std::atomic<itc::Count>& why) noexcept -> bool
{
    stop_running(why);
    return empty();
}

auto RateMatchedCaptureRing::empty() noexcept -> bool
{
    keep_newest(0);
    looked_ = true;
    return false;
}

void RateMatchedCaptureRing::store(Source const src, int64_t const frames) noexcept
{
    // The cycle's length first: a client that sees this push must be able to read it.
    device_frames_.publish(static_cast<int32_t>(frames));
    ring_.push(src);
}

auto RateMatchedCaptureRing::after_push(int64_t const low_fill, int64_t const frames) noexcept -> realtime::RateOffset
{
    // Running is read before the count of starts, the other way round from how the client writes
    // them. A fill read in the cycle a start is first seen in may be from before that start, so
    // that cycle only rejoins.
    bool const is_running = running();
    auto const starts = starts_.load(std::memory_order_relaxed);
    if (starts != starts_followed_) {
        starts_followed_ = starts;
        rejoin();
        return held_rate();
    }
    // Past twice the target the client has stopped popping, and is about to find the ring too
    // full: that fill says nothing about the two clocks.
    bool const followed = is_running && (low_fill <= (2 * target()));
    return followed ? follow(target() - low_fill, low_fill, frames) : held_rate();
}

auto RateMatchedCaptureRing::dropped() noexcept -> realtime::RateOffset
{
    if (running()) {
        count(overruns_);
    }
    return held_rate();
}

}  // namespace statusbar::audio
