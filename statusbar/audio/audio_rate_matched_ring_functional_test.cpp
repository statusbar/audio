// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// RateMatchedPlaybackRing and RateMatchedCaptureRing between two real threads.
//
// Nothing here is timed and nothing sleeps. The pushing thread moves a seeded burst of blocks and
// then waits until the popping thread has looked at the ring a seeded number of times more. It
// goes by turns too slowly and too fast for the popping thread, so the rings start, run dry and
// are found too full many times over, with both threads in them at once. How often each happens
// is up to the two threads and is not checked. What is checked holds however they fall. A block that comes out is
// whole silence or a whole piece of the ramp, no frame comes out before an earlier one, and the two
// channels of a frame are the same frame.

#include "statusbar/audio/audio_rate_match_loop.hpp"
#include "statusbar/audio/audio_rate_matched_ring.hpp"
#include "statusbar/audio/audio_types.hpp"
#include "statusbar/itc/itc_counter.hpp"
#include "statusbar/seeded_random/seeded_random.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

using namespace statusbar;
using namespace statusbar::audio;

namespace {

constexpr int64_t RAMP_FRAMES = 1'800'000;  // well under 2^24: every value of the ramp is a float exactly

[[nodiscard]] auto small_plan() -> RateMatchPlan
{
    return RateMatchPlan::make(RateMatchConfig{.target_frames = 4096, .max_device_frames = 256}).value();
}

/// Two channels of audio, as the rings take them.
struct Block
{
    explicit Block(int64_t const frames)
        : left(static_cast<size_t>(frames))
        , right(static_cast<size_t>(frames))
    {}

    [[nodiscard]] auto inputs() const -> std::array<InputAudioBuffer<float>, 2>
    {
        return {InputAudioBuffer<float>{.sample = left}, InputAudioBuffer<float>{.sample = right}};
    }
    [[nodiscard]] auto outputs() -> std::array<OutputAudioBuffer<float>, 2>
    {
        return {OutputAudioBuffer<float>{.sample = left}, OutputAudioBuffer<float>{.sample = right}};
    }

    std::vector<float> left;
    std::vector<float> right;
};

/// The ramp: frame i holds i + 1 on both channels, so no frame of it is silence.
class Ramp
{
  public:
    void fill(Block& block)
    {
        for (size_t i = 0; i < block.left.size(); ++i) {
            ++frames_;
            block.left[i] = static_cast<float>(frames_);
            block.right[i] = block.left[i];
        }
    }

    [[nodiscard]] auto frames() const -> int64_t { return frames_; }

  private:
    int64_t frames_{0};
};

/// What the popping thread was given.
struct Seen
{
    void take(Block const& block)
    {
        int64_t const silent = silent_frames(block);
        if (silent == static_cast<int64_t>(block.left.size())) {
            return;
        }
        ++audio_blocks;
        mixed_blocks += (silent != 0) ? 1 : 0;
        for (size_t i = 0; i < block.left.size(); ++i) {
            take(block.left[i], block.right[i]);
        }
    }

    int64_t audio_blocks{0};
    int64_t mixed_blocks{0};  ///< blocks that were part silence and part audio
    int64_t torn_frames{0};   ///< frames whose two channels differed
    int64_t out_of_order{0};  ///< frames that did not come after the frame before them

  private:
    [[nodiscard]] static auto silent_frames(Block const& block) -> int64_t
    {
        int64_t silent = 0;
        for (size_t i = 0; i < block.left.size(); ++i) {
            silent += ((block.left[i] == 0.0F) && (block.right[i] == 0.0F)) ? 1 : 0;
        }
        return silent;
    }

    void take(float const left, float const right)
    {
        torn_frames += (left != right) ? 1 : 0;
        out_of_order += (left <= last_) ? 1 : 0;
        last_ = left;
    }

    float last_{0.0F};
};

/// What the two threads tell each other.
struct Shared
{
    std::atomic<int64_t> looks{0};  ///< how many times the popping thread has popped
    std::atomic<bool> pushed_all{false};
};

/// The pushing thread's pace: up to so many blocks at once, then up to so many looks waited for.
struct Pace
{
    uint32_t longest_burst{1};
    uint32_t longest_wait{1};
};

/// A pace too slow for the popping thread and one too fast for it, taken by turns.
using Paces = std::array<Pace, 2>;
constexpr int64_t STEPS_AT_A_PACE = 64;

template <typename Ring>
void push_burst(Ring& ring, Ramp& ramp, Block& block, uint32_t const blocks)
{
    for (uint32_t i = 0; i < blocks; ++i) {
        ramp.fill(block);
        // A block the ring has no room for is dropped whole. That is the ring's answer and not a
        // fault; the ramp shows it as a step forward.
        static_cast<void>(ring.push(block.inputs()));
    }
}

void wait_for_looks(std::atomic<int64_t> const& looks, uint32_t const more)
{
    int64_t const until = looks.load() + static_cast<int64_t>(more);
    while (looks.load() < until) {
        std::this_thread::yield();
    }
}

template <typename Ring>
void push_ramp(Ring& ring, Paces const& paces, Shared const& shared, int64_t const block_frames)
{
    SeededRandom random{20};
    Block block{block_frames};
    Ramp ramp;
    for (int64_t step = 0; ramp.frames() < RAMP_FRAMES; ++step) {
        Pace const pace = paces[static_cast<size_t>((step / STEPS_AT_A_PACE) % 2)];
        push_burst(ring, ramp, block, 1 + random.below(pace.longest_burst));
        wait_for_looks(shared.looks, 1 + random.below(pace.longest_wait));
    }
}

template <typename Ring>
void pop_and_check(Ring& ring, Seen& seen, Shared& shared, int64_t const block_frames)
{
    Block block{block_frames};
    while (!shared.pushed_all.load()) {
        // Silence is an answer too: what came out is judged from the block.
        static_cast<void>(ring.pop(block.outputs()));
        seen.take(block);
        shared.looks.fetch_add(1);
    }
}

/// One thread pushes the ramp and this one pops it, until the ramp is all pushed.
template <typename Ring>
[[nodiscard]] auto pass_the_ramp(Ring& ring, Paces const paces, int64_t const push_frames, int64_t const pop_frames) -> Seen
{
    Seen seen;
    Shared shared;
    std::thread pusher{[&ring, &shared, paces, push_frames] {
        push_ramp(ring, paces, shared, push_frames);
        shared.pushed_all.store(true);
    }};
    pop_and_check(ring, seen, shared, pop_frames);
    pusher.join();
    return seen;
}

[[nodiscard]] auto whole_and_in_order(Seen const& seen) -> bool
{
    return (seen.audio_blocks > 0) && (seen.mixed_blocks == 0) && (seen.torn_frames == 0) && (seen.out_of_order == 0);
}

}  // namespace

TEST(rate_matched_playback_ring_threads, what_the_device_pops_is_whole_and_in_order)
{
    // One 480-frame client block for up to 120 device cycles of 8 frames, and then for up to 10.
    RateMatchedPlaybackRing ring{small_plan()};
    Paces const paces{Pace{.longest_burst = 1, .longest_wait = 120}, Pace{.longest_burst = 1, .longest_wait = 10}};
    auto const seen = pass_the_ramp(ring, paces, 480, 8);
    EXPECT_TRUE(whole_and_in_order(seen));
    EXPECT_TRUE(ring.counts().starts >= itc::Count{1});
    EXPECT_EQ(ring.counts().refused, itc::Count{0});
}

TEST(rate_matched_capture_ring_threads, what_the_client_pops_is_whole_and_in_order)
{
    // One 256-frame device cycle for up to 85 client blocks of 6 frames, and then for up to 20.
    RateMatchedCaptureRing ring{small_plan()};
    Paces const paces{Pace{.longest_burst = 1, .longest_wait = 85}, Pace{.longest_burst = 1, .longest_wait = 20}};
    auto const seen = pass_the_ramp(ring, paces, 256, 6);
    EXPECT_TRUE(whole_and_in_order(seen));
    EXPECT_TRUE(ring.counts().starts >= itc::Count{1});
    EXPECT_EQ(ring.counts().refused, itc::Count{0});
}

TEST_MAIN(statusbar_audio, audio_rate_matched_ring_functional_test)
