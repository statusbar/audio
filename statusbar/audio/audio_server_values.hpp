#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Checks of the numbers an audio server or a device hands a stream, each done before any
// arithmetic on the number: where a chunk of samples lies in its plane, how many samples an
// interleaved period has, and a delay counted in ticks of a rate. Nothing here names a server's
// own types, so every build compiles these and tests them.

#include "statusbar/safe_arith/safe_arith.hpp"

#include <cstdint>
#include <limits>
#include <optional>

namespace statusbar::audio {

/// Where one channel's samples lie in a plane of a buffer: size octets of them, offset octets
/// into a plane of maxsize octets.
struct PlaneChunk
{
    uint32_t maxsize{0};
    uint32_t offset{0};
    uint32_t size{0};
};

/// Whether @p chunk starts on a sample of @p sample_bytes octets and ends inside its plane.
[[nodiscard]] constexpr auto chunk_in_plane(PlaneChunk const& chunk, uint32_t const sample_bytes) noexcept -> bool
{
    if ((sample_bytes == 0) || (chunk.offset > chunk.maxsize)) {
        return false;
    }
    return ((chunk.offset % sample_bytes) == 0) && (chunk.size <= (chunk.maxsize - chunk.offset));
}

/// The whole samples of @p sample_bytes octets in @p chunk; nullopt for a chunk that
/// chunk_in_plane() refuses.
[[nodiscard]] constexpr auto chunk_frames(PlaneChunk const& chunk, uint32_t const sample_bytes) noexcept -> std::optional<uint32_t>
{
    if (!chunk_in_plane(chunk, sample_bytes)) {
        return std::nullopt;
    }
    return chunk.size / sample_bytes;
}

/// Whether @p chunk is one chunk_in_plane() takes and has @p frames samples or more.
[[nodiscard]] constexpr auto chunk_holds(PlaneChunk const& chunk, uint32_t const frames, uint32_t const sample_bytes) noexcept
    -> bool
{
    auto const held = chunk_frames(chunk, sample_bytes);
    return held.has_value() && (*held >= frames);
}

/// The samples in a period of @p frames interleaved frames of @p channels channels; nullopt when
/// a 32-bit index cannot reach every one of them.
[[nodiscard]] constexpr auto interleaved_samples(uint32_t const frames, uint32_t const channels) noexcept -> std::optional<uint32_t>
{
    if (!can_multiply(frames, channels)) {
        return std::nullopt;
    }
    return frames * channels;
}

/// A delay of @p ticks, each tick @p num / @p denom of a second, in nanoseconds. nullopt when
/// @p denom is zero and when a step of the conversion does not fit in 64 bits.
[[nodiscard]] constexpr auto ticks_to_ns(int64_t const ticks, uint32_t const num, uint32_t const denom) noexcept
    -> std::optional<int64_t>
{
    constexpr int64_t NS_PER_SECOND = 1'000'000'000;
    if ((denom == 0) || (!can_multiply(ticks, NS_PER_SECOND))) {
        return std::nullopt;
    }
    int64_t const whole = ticks * NS_PER_SECOND;
    if (!can_multiply(whole, int64_t{num})) {
        return std::nullopt;
    }
    return (whole * int64_t{num}) / int64_t{denom};
}

/// A count a server reports in 64 unsigned bits, as the signed count the stream keeps; nullopt
/// for one above what that holds.
[[nodiscard]] constexpr auto signed_count(uint64_t const count) noexcept -> std::optional<int64_t>
{
    if (count > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return std::nullopt;
    }
    return static_cast<int64_t>(count);
}

}  // namespace statusbar::audio
