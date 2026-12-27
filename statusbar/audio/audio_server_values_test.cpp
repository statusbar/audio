// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The checks of what an audio server or a device hands a stream: a chunk's place in its plane.

#include "statusbar/audio/audio_server_values.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <optional>

using namespace statusbar::audio;

namespace {

constexpr uint32_t FLOAT_BYTES = 4;

}  // namespace

TEST(audio_server_values, a_chunk_inside_its_plane_gives_its_frames)
{
    EXPECT_EQ(chunk_frames(PlaneChunk{.maxsize = 8192, .offset = 0, .size = 8192}, FLOAT_BYTES), std::optional<uint32_t>{2048});
    EXPECT_EQ(chunk_frames(PlaneChunk{.maxsize = 8192, .offset = 4096, .size = 4096}, FLOAT_BYTES), std::optional<uint32_t>{1024});
    EXPECT_EQ(chunk_frames(PlaneChunk{.maxsize = 8192, .offset = 8192, .size = 0}, FLOAT_BYTES), std::optional<uint32_t>{0});
    EXPECT_EQ(chunk_frames(PlaneChunk{.maxsize = 8192, .offset = 0, .size = 4098}, FLOAT_BYTES), std::optional<uint32_t>{1024});
}

TEST(audio_server_values, a_chunk_that_passes_the_end_of_its_plane_is_refused)
{
    // Each of the two is no more than maxsize; together they pass it.
    EXPECT_FALSE(chunk_frames(PlaneChunk{.maxsize = 8192, .offset = 4096, .size = 8192}, FLOAT_BYTES).has_value());
    EXPECT_FALSE(chunk_frames(PlaneChunk{.maxsize = 8192, .offset = 4, .size = 8192}, FLOAT_BYTES).has_value());
    EXPECT_FALSE(chunk_frames(PlaneChunk{.maxsize = 8192, .offset = 0, .size = 8196}, FLOAT_BYTES).has_value());
    EXPECT_FALSE(chunk_frames(PlaneChunk{.maxsize = 8192, .offset = 8196, .size = 0}, FLOAT_BYTES).has_value());
    EXPECT_FALSE(chunk_frames(PlaneChunk{.maxsize = 8192, .offset = 0xFFFFFFFCU, .size = 8}, FLOAT_BYTES).has_value());
    EXPECT_FALSE(chunk_frames(PlaneChunk{.maxsize = 0, .offset = 0, .size = 4}, FLOAT_BYTES).has_value());
}

TEST(audio_server_values, a_chunk_that_starts_off_a_sample_is_refused)
{
    EXPECT_FALSE(chunk_in_plane(PlaneChunk{.maxsize = 8192, .offset = 2, .size = 16}, FLOAT_BYTES));
    EXPECT_FALSE(chunk_in_plane(PlaneChunk{.maxsize = 8192, .offset = 4097, .size = 0}, FLOAT_BYTES));
    EXPECT_TRUE(chunk_in_plane(PlaneChunk{.maxsize = 8192, .offset = 4, .size = 16}, FLOAT_BYTES));
    EXPECT_FALSE(chunk_in_plane(PlaneChunk{.maxsize = 8192, .offset = 0, .size = 16}, 0));
}

TEST(audio_server_values, a_plane_holds_a_cycle_only_when_its_chunk_has_the_frames)
{
    PlaneChunk const whole{.maxsize = 8192, .offset = 0, .size = 8192};
    PlaneChunk const shorter{.maxsize = 4096, .offset = 0, .size = 4096};
    PlaneChunk const outside{.maxsize = 8192, .offset = 4096, .size = 8192};
    EXPECT_TRUE(chunk_holds(whole, 2048, FLOAT_BYTES));
    EXPECT_FALSE(chunk_holds(whole, 2049, FLOAT_BYTES));
    EXPECT_FALSE(chunk_holds(shorter, 2048, FLOAT_BYTES));
    EXPECT_TRUE(chunk_holds(shorter, 1024, FLOAT_BYTES));
    EXPECT_FALSE(chunk_holds(outside, 0, FLOAT_BYTES));
    EXPECT_TRUE(chunk_holds(whole, 0, FLOAT_BYTES));
}

TEST_MAIN(statusbar_audio, audio_server_values_test)
