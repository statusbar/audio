// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Implementation of AudioPresentationQueueBase
/// Separated from module to prevent atomic operations from being inlined across module boundaries

#include "statusbar/audio/audio_presentation_queue.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace statusbar::audio {

AudioPresentationQueueBase::AudioPresentationQueueBase(
    size_t channels, size_t capacity, std::pmr::memory_resource* resource) noexcept
    : capacity_(capacity)
    , channels_(channels)
    , center_time_(0)
    , ring_index_(capacity)
    , slot_resource_(resource != nullptr ? resource : std::pmr::get_default_resource())
{}

void AudioPresentationQueueBase::init_base(size_t channels, size_t capacity) noexcept
{
    channels_ = channels;
    capacity_ = capacity;
    ring_index_ = RingIndex{capacity};
    center_time_.store(0, std::memory_order_relaxed);
    center_stamp_.store(0, std::memory_order_relaxed);
}

auto AudioPresentationQueueBase::center_time() const noexcept -> int64_t
{
    return center_time_.load(std::memory_order_acquire);
}

auto AudioPresentationQueueBase::earliest_valid_time() const noexcept -> int64_t
{
    return center_time_.load(std::memory_order_acquire);
}

auto AudioPresentationQueueBase::latest_valid_time() const noexcept -> int64_t
{
    return center_time_.load(std::memory_order_acquire) + static_cast<int64_t>(capacity_) - 1;
}

auto AudioPresentationQueueBase::can_write(int64_t start_time, size_t frame_count) const noexcept -> bool
{
    if (frame_count == 0) {
        return true;
    }
    int64_t const center = center_time_.load(std::memory_order_acquire);
    int64_t const end_time = start_time + static_cast<int64_t>(frame_count) - 1;
    return (start_time >= center) && (end_time < (center + static_cast<int64_t>(capacity_)));
}

auto AudioPresentationQueueBase::load_center_time_acquire() const noexcept -> int64_t
{
    return center_time_.load(std::memory_order_acquire);
}

auto AudioPresentationQueueBase::load_center_time_relaxed() const noexcept -> int64_t
{
    return center_time_.load(std::memory_order_relaxed);
}

void AudioPresentationQueueBase::store_center_time_relaxed(int64_t value) noexcept
{
    center_time_.store(value, std::memory_order_relaxed);
    center_stamp_.store(stamp_of(value), std::memory_order_relaxed);
}

void AudioPresentationQueueBase::store_center_time_release(int64_t value) noexcept
{
    center_time_.store(value, std::memory_order_release);
    center_stamp_.store(stamp_of(value), std::memory_order_release);
}

RingIndex::RingIndex(size_t const capacity) noexcept
    : capacity_{static_cast<int64_t>(capacity == 0 ? 1 : capacity)}
    , mask_{capacity == 0 ? 0U : static_cast<uint64_t>(capacity) - 1U}
    , masked_{(capacity == 0) || ((capacity & (capacity - 1U)) == 0)}
{}

auto AudioPresentationQueueBase::is_time_in_range(int64_t time) const noexcept -> bool
{
    int64_t const center = center_time_.load(std::memory_order_acquire);
    return (time >= center) && (time < (center + static_cast<int64_t>(capacity_)));
}

void AudioPresentationQueueBase::init_slot_states(size_t capacity)
{
    // Value-initialised (C++20): for std::atomic<uint8_t> that means zero,
    // which is SlotState::Empty.
    slot_states_ = make_resource_array<std::atomic<uint8_t>>(capacity, slot_resource_);
    slot_times_ = make_resource_array<std::atomic<TimeStamp32>>(capacity, slot_resource_);
}

void AudioPresentationQueueBase::reset_all_slots() noexcept
{
    if (slot_states_ == nullptr) {
        return;
    }
    for (size_t i = 0; i < capacity_; ++i) {
        slot_states_[i].store(static_cast<uint8_t>(SlotState::Empty), std::memory_order_relaxed);
        slot_times_[i].store(0, std::memory_order_relaxed);
    }
}

auto AudioPresentationQueueBase::try_acquire_for_write(size_t idx, int64_t time) noexcept -> bool
{
    uint8_t expected = static_cast<uint8_t>(SlotState::Empty);
    if (slot_states_[idx].compare_exchange_strong(
            expected, static_cast<uint8_t>(SlotState::Busy), std::memory_order_acquire, std::memory_order_relaxed)) {
        return true;
    }
    // A Full slot holding a sample for an earlier time is a stale write the
    // consumer never read (it skipped the slot as Busy, or the write landed
    // after its pass); it may be taken over. A sample for the same or a later
    // time is real data: never touch it. Only the producer writes slot times,
    // so its own relaxed read here is current.
    if ((expected != static_cast<uint8_t>(SlotState::Full)) ||
        (!stamp_is_before(slot_times_[idx].load(std::memory_order_relaxed), stamp_of(time)))) {
        return false;
    }
    return slot_states_[idx].compare_exchange_strong(
        expected, static_cast<uint8_t>(SlotState::Busy), std::memory_order_acquire, std::memory_order_relaxed);
}

auto AudioPresentationQueueBase::slot_holds(size_t idx, int64_t time) const noexcept -> bool
{
    return slot_times_[idx].load(std::memory_order_relaxed) == stamp_of(time);
}

void AudioPresentationQueueBase::set_slot_time(size_t idx, int64_t time) noexcept
{
    slot_times_[idx].store(stamp_of(time), std::memory_order_relaxed);
}

auto AudioPresentationQueueBase::try_acquire_for_read(size_t idx) noexcept -> ReadAcquireOutcome
{
    uint8_t expected = static_cast<uint8_t>(SlotState::Full);
    if (slot_states_[idx].compare_exchange_strong(
            expected, static_cast<uint8_t>(SlotState::Busy), std::memory_order_acquire, std::memory_order_relaxed)) {
        return ReadAcquireOutcome::Acquired;
    }
    if (expected == static_cast<uint8_t>(SlotState::Busy)) {
        return ReadAcquireOutcome::WasBusy;
    }
    return ReadAcquireOutcome::WasEmpty;
}

void AudioPresentationQueueBase::release_after_write(size_t idx) noexcept
{
    slot_states_[idx].store(static_cast<uint8_t>(SlotState::Full), std::memory_order_release);
}

void AudioPresentationQueueBase::release_after_read(size_t idx) noexcept
{
    slot_states_[idx].store(static_cast<uint8_t>(SlotState::Empty), std::memory_order_release);
}

void AudioPresentationQueueBase::release_after_peek(size_t idx) noexcept
{
    slot_states_[idx].store(static_cast<uint8_t>(SlotState::Full), std::memory_order_release);
}

auto AudioPresentationQueueBase::load_slot_state_relaxed(size_t idx) const noexcept -> SlotState
{
    return static_cast<SlotState>(slot_states_[idx].load(std::memory_order_relaxed));
}

}  // namespace statusbar::audio