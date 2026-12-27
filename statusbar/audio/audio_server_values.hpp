#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Checks of the numbers an audio server or a device hands a stream, each done before any
// arithmetic on the number: where a chunk of samples lies in its plane. Nothing here names a
// server's own types, so every build compiles these and tests them.

#include <cstdint>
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

}  // namespace statusbar::audio
