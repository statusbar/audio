#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Rings that carry audio between a client's sample clock and a device's.
///
/// A client makes or takes frames on one clock; a device plays or captures them on another. Each
/// ring here is an AudioRing between the two threads and a RateMatchLoop on the device's side. In
/// every device cycle the device's call answers with the client clock's rate over the device
/// clock's, which the device hands to its resampler (rate_ratio() gives it as a ratio). The ring
/// moves frames only; the rate conversion is the device's.
///
/// RateMatchedPlaybackRing: the client pushes, the device pops.
/// RateMatchedCaptureRing: the device pushes, the client pops.
///
/// Both hold the same thing steady: the fill at the low point of each device cycle, at the plan's
/// target. In playback that point is just after the device's pop; in capture it is just before
/// the device's push. A frame therefore waits in the ring for the target and, on average, half a
/// device cycle more.
///
/// The side that pops owns starting and stopping:
/// - It starts when the ring holds the target and one device cycle, and drops what is older, so a
///   start is on the target and not near it. In capture that is at the client's first look after
///   the push that brought the ring there, which puts the low point within a client tick or two
///   of the target.
/// - With too few frames it counts an underrun and stops.
/// - With more than twice the target at the low point it counts the ring as too full and stops.
/// - A stop empties the ring. So does the popping side's first look at it, and any look while
///   stopped that finds it full, since a full ring has had blocks dropped. While stopped it gives
///   silence. What it starts on next has therefore all come since, in one piece: audio that
///   waited while one side was away is never played.
/// The side that pushes never waits: a block the ring has no room for is dropped whole.
///
/// No function here waits, locks, allocates or reads a clock. A block is taken whole or not at
/// all. Each ring has exactly one client thread and one device thread.

#include "statusbar/audio/audio_rate_match_loop.hpp"
#include "statusbar/audio/audio_ring.hpp"
#include "statusbar/audio/audio_types.hpp"
#include "statusbar/itc/itc_counter.hpp"
#include "statusbar/itc/itc_published.hpp"
#include "statusbar/realtime/realtime_scaled_rate.hpp"
#include "statusbar/status/status.hpp"

#include <atomic>
#include <cstdint>
#include <memory_resource>
#include <span>

namespace statusbar::audio {

/// What a rate-matched ring has counted. Any thread reads them.
struct RateMatchCounts
{
    itc::Count starts{0};     ///< times the popping side started, the first included
    itc::Count underruns{0};  ///< times it found too few frames while running, and stopped
    itc::Count too_full{0};   ///< times it found more than twice the target at the low point, and stopped
    itc::Count overruns{0};   ///< blocks the pushing side dropped while the other side was running
    itc::Count refused{0};    ///< blocks that were empty, too long, or not one even buffer a channel
};

/// The fill at the low point of the device's cycle, in frames, since the ring last started. Each
/// value is read on its own, so the three may be from neighbouring cycles.
struct RateMatchFill
{
    int32_t last{0};
    int32_t lowest{0};
    int32_t highest{0};
};

/// What both rings are made of. Not for use on its own.
class RateMatchedRingBase
{
  public:
    using Source = std::span<InputAudioBuffer<float> const>;
    using Destination = std::span<OutputAudioBuffer<float> const>;

    RateMatchedRingBase(RateMatchedRingBase const&) = delete;
    auto operator=(RateMatchedRingBase const&) -> RateMatchedRingBase& = delete;
    RateMatchedRingBase(RateMatchedRingBase&&) = delete;
    auto operator=(RateMatchedRingBase&&) -> RateMatchedRingBase& = delete;

    /// The plan the ring was made from.
    [[nodiscard]] auto plan() const noexcept -> RateMatchPlan const& { return plan_; }
    /// Any thread.
    [[nodiscard]] auto counts() const noexcept -> RateMatchCounts;
    /// Any thread.
    [[nodiscard]] auto fill() const noexcept -> RateMatchFill;
    /// Whether the popping side is running. Any thread.
    [[nodiscard]] auto running() const noexcept -> bool { return running_.load(); }
    /// The rate the device's side last answered. Any thread.
    [[nodiscard]] auto rate() const noexcept -> realtime::RateOffset;

  protected:
    RateMatchedRingBase(RateMatchPlan const& plan, std::pmr::memory_resource* memory_resource);
    ~RateMatchedRingBase() = default;

    /// Frames in the ring now.
    [[nodiscard]] auto fill_frames() const noexcept -> int64_t { return static_cast<int64_t>(ring_.available_read()); }
    [[nodiscard]] auto room_frames() const noexcept -> int64_t { return static_cast<int64_t>(ring_.available_write()); }
    [[nodiscard]] auto target() const noexcept -> int64_t { return plan_.target_frames(); }
    /// Popping thread: drops the oldest frames until @p keep are left. A fill already at or below
    /// that is left.
    void keep_newest(int64_t keep) noexcept;
    /// Popping thread: counts @p why and stops. The caller then empties the ring.
    void stop_running(std::atomic<itc::Count>& why) noexcept;
    /// Device thread: one cycle of the loop, with what any thread may read of it published.
    [[nodiscard]] auto follow(int64_t ahead_frames, int64_t low_fill, int64_t cycle_frames) noexcept -> realtime::RateOffset;
    /// Device thread: after a start, the loop forgets its error and the fill's range begins again.
    void rejoin() noexcept;
    void begin_running() noexcept;
    void count(std::atomic<itc::Count>& counter) noexcept { counter.fetch_add(1, std::memory_order_relaxed); }
    [[nodiscard]] auto held_rate() const noexcept -> realtime::RateOffset { return loop_.rate(); }

    RateMatchPlan plan_;
    AudioRing<float> ring_;
    RateMatchLoop loop_;
    itc::Published<bool> running_{false};
    std::atomic<itc::Count> starts_{0};
    std::atomic<itc::Count> underruns_{0};
    std::atomic<itc::Count> too_full_{0};
    std::atomic<itc::Count> overruns_{0};
    std::atomic<itc::Count> refused_{0};

  private:
    void note_fill(int64_t low_fill) noexcept;

    itc::Published<int32_t> rate_scaled_{0};
    itc::Published<int32_t> fill_last_{0};
    itc::Published<int32_t> fill_lowest_{0};
    itc::Published<int32_t> fill_highest_{0};
    bool fill_range_begun_{false};  ///< device thread
};

/// Client pushes, device pops.
class RateMatchedPlaybackRing : public RateMatchedRingBase
{
  public:
    /// @param plan What to make
    /// @param memory_resource Where the ring's samples come from; nullptr is the default resource
    explicit RateMatchedPlaybackRing(RateMatchPlan const& plan, std::pmr::memory_resource* memory_resource = nullptr);

    /// Client thread. Puts one block in the ring.
    /// @param src One buffer for each of the plan's channels, all of the same length, no longer
    ///        than the plan's target
    /// @return AudioError::BufferOverrun when the ring has no room and the block was dropped,
    ///         AudioError::InvalidConfig for a block that is not as the plan says
    [[nodiscard]] auto push(Source src) noexcept -> Status;

    /// Device thread. Fills @p dst from the ring, or with silence while the ring is not running.
    /// @param dst One buffer for each of the plan's channels, all of the same length, no longer
    ///        than the plan's longest device cycle
    /// @return The client clock's rate over the device clock's, for the device's resampler
    [[nodiscard]] auto pop(Destination dst) noexcept -> realtime::RateOffset;

  private:
    [[nodiscard]] auto ready(int64_t frames) noexcept -> bool;
    [[nodiscard]] auto start(int64_t fill, int64_t frames) noexcept -> bool;
    [[nodiscard]] auto stop(std::atomic<itc::Count>& why) noexcept -> bool;
    [[nodiscard]] auto empty() noexcept -> bool;
    [[nodiscard]] auto dropped() noexcept -> Status;

    bool looked_{false};  ///< device thread: whether it has looked at the ring, and so emptied it, yet
};

/// Device pushes, client pops.
class RateMatchedCaptureRing : public RateMatchedRingBase
{
  public:
    /// @param plan What to make
    /// @param memory_resource Where the ring's samples come from; nullptr is the default resource
    explicit RateMatchedCaptureRing(RateMatchPlan const& plan, std::pmr::memory_resource* memory_resource = nullptr);

    /// Device thread. Puts one captured block in the ring; a block the ring has no room for is
    /// dropped.
    /// @param src One buffer for each of the plan's channels, all of the same length, no longer
    ///        than the plan's longest device cycle
    /// @return The client clock's rate over the device clock's, for the device's resampler
    [[nodiscard]] auto push(Source src) noexcept -> realtime::RateOffset;

    /// Client thread. Fills @p dst from the ring, or with silence while the ring is not running.
    /// @param dst One buffer for each of the plan's channels, all of the same length, no longer
    ///        than the plan's target
    /// @return AudioError::BufferUnderrun when @p dst was given silence, AudioError::InvalidConfig
    ///         for a block that is not as the plan says
    [[nodiscard]] auto pop(Destination dst) noexcept -> Status;

  private:
    [[nodiscard]] auto ready(int64_t frames) noexcept -> bool;
    [[nodiscard]] auto start(int64_t fill) noexcept -> bool;
    [[nodiscard]] auto stop(std::atomic<itc::Count>& why) noexcept -> bool;
    [[nodiscard]] auto empty() noexcept -> bool;
    void store(Source src, int64_t frames) noexcept;
    [[nodiscard]] auto after_push(int64_t low_fill, int64_t frames) noexcept -> realtime::RateOffset;
    [[nodiscard]] auto dropped() noexcept -> realtime::RateOffset;

    itc::Published<int32_t> device_frames_{0};  ///< the device's last cycle, for the client's start
    bool looked_{false};                        ///< client thread: whether it has looked at the ring, and so emptied it, yet
    itc::Count starts_followed_{0};             ///< device thread: the starts its loop has rejoined after
};

}  // namespace statusbar::audio
