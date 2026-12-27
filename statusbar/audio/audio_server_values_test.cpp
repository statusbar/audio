// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The checks of what an audio server or a device hands a stream: a chunk's place in its plane,
// the samples of an interleaved period, and a delay in ticks.

#include "statusbar/audio/audio_server_values.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>
#include <optional>

using namespace statusbar::audio;

namespace {

constexpr uint32_t FLOAT_BYTES = 4;
constexpr int64_t INT64_LOWEST = std::numeric_limits<int64_t>::min();
constexpr int64_t INT64_HIGHEST = std::numeric_limits<int64_t>::max();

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

TEST(audio_server_values, a_period_no_32_bit_index_reaches_is_refused)
{
    EXPECT_EQ(interleaved_samples(1024, 8), std::optional<uint32_t>{8192});
    EXPECT_EQ(interleaved_samples(0, 8), std::optional<uint32_t>{0});
    EXPECT_EQ(interleaved_samples(0x10000, 0xFFFF), std::optional<uint32_t>{0xFFFF0000U});
    EXPECT_FALSE(interleaved_samples(0x10000, 0x10000).has_value());
    EXPECT_FALSE(interleaved_samples(0xFFFFFFFFU, 2).has_value());
}

TEST(audio_server_values, a_delay_in_ticks_becomes_nanoseconds)
{
    EXPECT_EQ(ticks_to_ns(48'000, 1, 48'000), std::optional<int64_t>{1'000'000'000});
    EXPECT_EQ(ticks_to_ns(-480, 1, 48'000), std::optional<int64_t>{-10'000'000});
    EXPECT_EQ(ticks_to_ns(0, 1, 48'000), std::optional<int64_t>{0});
    EXPECT_EQ(ticks_to_ns(3, 2, 4), std::optional<int64_t>{1'500'000'000});
}

TEST(audio_server_values, a_delay_that_does_not_fit_is_refused)
{
    EXPECT_FALSE(ticks_to_ns(480, 1, 0).has_value());
    // 2^31 ticks times 1e9 fits in 64 bits; times a rate numerator of 5 it does not.
    EXPECT_TRUE(ticks_to_ns(int64_t{1} << 31, 4, 1).has_value());
    EXPECT_FALSE(ticks_to_ns(int64_t{1} << 31, 5, 1).has_value());
    EXPECT_FALSE(ticks_to_ns(-(int64_t{1} << 31), 5, 1).has_value());
    EXPECT_FALSE(ticks_to_ns(INT64_LOWEST, 1, 48'000).has_value());
    EXPECT_FALSE(ticks_to_ns(INT64_HIGHEST, 1, 48'000).has_value());
    EXPECT_FALSE(ticks_to_ns(int64_t{1} << 40, 0xFFFFFFFFU, 0xFFFFFFFFU).has_value());
}

TEST(audio_server_values, a_count_above_the_signed_range_is_refused)
{
    EXPECT_EQ(signed_count(0), std::optional<int64_t>{0});
    EXPECT_EQ(signed_count(static_cast<uint64_t>(INT64_HIGHEST)), std::optional<int64_t>{INT64_HIGHEST});
    EXPECT_FALSE(signed_count(static_cast<uint64_t>(INT64_HIGHEST) + 1U).has_value());
    EXPECT_FALSE(signed_count(std::numeric_limits<uint64_t>::max()).has_value());
}

TEST_MAIN(statusbar_audio, audio_server_values_test)
