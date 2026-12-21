// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// RateMatchPlan and RateMatchLoop tests. Time here is the frames of each cycle: nothing waits.

#include "statusbar/audio/audio_rate_match_loop.hpp"

#include "statusbar/audio/audio_error.hpp"
#include "statusbar/realtime/realtime_scaled_rate.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/test/test.hpp"

#include <cmath>
#include <cstdint>

using namespace statusbar;
using namespace statusbar::audio;

namespace {

constexpr int64_t CYCLE_FRAMES = 1024;
constexpr double SAMPLE_RATE = 48'000.0;

static_assert(rate_ratio(realtime::RateOffset{}) == 1.0, "a rate of one is a ratio of one");
static_assert(rate_ratio(*realtime::rate_ppb(1'000'000 / 2)) > 1.000'499, "500 ppm fast is a ratio above one");
static_assert(rate_ratio(*realtime::rate_ppb(1'000'000 / 2)) < 1.000'501, "500 ppm fast is 1.0005");
static_assert(rate_ratio(*realtime::rate_ppb(-250'000)) < 0.999'751, "250 ppm slow is a ratio below one");

[[nodiscard]] auto refused(RateMatchConfig const& config) -> bool
{
    auto const plan = RateMatchPlan::make(config);
    return (!plan.has_value()) && (plan.error() == make_error_code(AudioError::InvalidConfig));
}

[[nodiscard]] auto default_plan() -> RateMatchPlan
{
    return RateMatchPlan::make(RateMatchConfig{}).value();
}

[[nodiscard]] auto ppm(realtime::RateOffset const rate) -> double
{
    return (rate_ratio(rate) - 1.0) * 1e6;
}

/// A ring's fill, as the loop sees it: a client @p client_ppm fast against the device, and a
/// resampler that takes each answer of the loop for the next cycle.
class Ring
{
  public:
    explicit Ring(double const client_ppm)
        : client_offset_{client_ppm * 1e-6}
    {}

    /// One device cycle: the fill moves by what the client brought less what the device took.
    auto cycle() -> realtime::RateOffset
    {
        ahead_frames_ += static_cast<double>(CYCLE_FRAMES) * (client_offset_ - (rate_ratio(rate_) - 1.0));
        rate_ = loop_.update(std::llround(ahead_frames_), CYCLE_FRAMES);
        return rate_;
    }

    void run(double const seconds)
    {
        auto const cycles = static_cast<int64_t>((seconds * SAMPLE_RATE) / static_cast<double>(CYCLE_FRAMES));
        for (int64_t i = 0; i < cycles; ++i) {
            rate_ = cycle();
        }
    }

    void set_client_ppm(double const client_ppm) { client_offset_ = client_ppm * 1e-6; }
    [[nodiscard]] auto ahead_frames() const -> double { return ahead_frames_; }
    [[nodiscard]] auto rate() const -> realtime::RateOffset { return rate_; }
    [[nodiscard]] auto loop() -> RateMatchLoop& { return loop_; }

  private:
    RateMatchLoop loop_{default_plan()};
    double client_offset_;
    double ahead_frames_{0.0};
    realtime::RateOffset rate_{};
};

/// The rate a loop holds ten seconds after an error of 200 frames that lasted @p cycles.
[[nodiscard]] auto after_held_at_limit(int const cycles) -> realtime::RateOffset
{
    RateMatchLoop loop{default_plan()};
    for (int i = 0; i < cycles; ++i) {
        static_cast<void>(loop.update(200, CYCLE_FRAMES));
    }
    for (int i = 0; i < 470; ++i) {
        static_cast<void>(loop.update(0, CYCLE_FRAMES));
    }
    return loop.rate();
}

}  // namespace

TEST(rate_match_plan, the_default_config_makes_a_plan)
{
    auto const plan = RateMatchPlan::make(RateMatchConfig{});
    EXPECT_TRUE(plan.has_value());
    EXPECT_EQ(plan->sample_rate_hz(), 48'000);
    EXPECT_EQ(plan->channels(), 2);
    EXPECT_EQ(plan->target_frames(), 1024);
    EXPECT_EQ(plan->max_device_frames(), 8192);
}

TEST(rate_match_plan, the_ring_holds_three_targets_and_two_device_cycles)
{
    auto const plan = RateMatchPlan::make(RateMatchConfig{.target_frames = 100, .max_device_frames = 1000});
    EXPECT_EQ(plan->capacity_frames(), 2300);
}

TEST(rate_match_plan, a_size_outside_its_range_is_refused)
{
    EXPECT_TRUE(refused(RateMatchConfig{.sample_rate_hz = 7'999}));
    EXPECT_TRUE(refused(RateMatchConfig{.sample_rate_hz = 768'001}));
    EXPECT_TRUE(refused(RateMatchConfig{.channels = 0}));
    EXPECT_TRUE(refused(RateMatchConfig{.channels = 65}));
    EXPECT_TRUE(refused(RateMatchConfig{.target_frames = 0}));
    EXPECT_TRUE(refused(RateMatchConfig{.target_frames = RateMatchPlan::MAX_FRAMES + 1}));
}

TEST(rate_match_plan, a_device_cycle_outside_its_range_is_refused)
{
    EXPECT_TRUE(refused(RateMatchConfig{.max_device_frames = 0}));
    EXPECT_TRUE(refused(RateMatchConfig{.max_device_frames = RateMatchPlan::MAX_FRAMES + 1}));
}

TEST(rate_match_plan, a_loop_setting_outside_its_range_is_refused)
{
    EXPECT_TRUE(refused(RateMatchConfig{.bandwidth_mhz = 0}));
    EXPECT_TRUE(refused(RateMatchConfig{.bandwidth_mhz = 1'001}));
    EXPECT_TRUE(refused(RateMatchConfig{.max_offset_ppb = 999}));
    EXPECT_TRUE(refused(RateMatchConfig{.max_offset_ppb = 900'001}));
}

TEST(rate_match_plan, the_ends_of_each_range_are_taken)
{
    EXPECT_FALSE(refused(RateMatchConfig{.sample_rate_hz = 8'000, .max_device_frames = 64}));
    EXPECT_FALSE(refused(RateMatchConfig{.sample_rate_hz = 768'000}));
    EXPECT_FALSE(refused(RateMatchConfig{.channels = 64}));
    EXPECT_FALSE(refused(RateMatchConfig{.max_offset_ppb = 1'000}));
    EXPECT_FALSE(refused(RateMatchConfig{.max_offset_ppb = 900'000}));
}

TEST(rate_match_plan, a_loop_too_fast_for_the_longest_cycle_is_refused)
{
    // 2 pi x 1 Hz x (4096 / 48000 s) is 0.536: above a half.
    EXPECT_TRUE(refused(RateMatchConfig{.max_device_frames = 4096, .bandwidth_mhz = 1'000}));
    // 2 pi x 1 Hz x (3072 / 48000 s) is 0.402.
    EXPECT_FALSE(refused(RateMatchConfig{.max_device_frames = 3072, .bandwidth_mhz = 1'000}));
}

TEST(rate_match_loop, the_rate_is_one_before_the_first_cycle)
{
    RateMatchLoop const loop{default_plan()};
    EXPECT_EQ(loop.rate(), realtime::RateOffset{});
}

TEST(rate_match_loop, no_error_keeps_the_rate_at_one)
{
    RateMatchLoop loop{default_plan()};
    for (int i = 0; i < 1000; ++i) {
        EXPECT_EQ(loop.update(0, CYCLE_FRAMES), realtime::RateOffset{});
    }
}

TEST(rate_match_loop, a_client_ahead_is_answered_with_a_faster_rate)
{
    RateMatchLoop loop{default_plan()};
    EXPECT_TRUE(ppm(loop.update(100, CYCLE_FRAMES)) > 0.0);
    EXPECT_EQ(loop.rate(), loop.update(0, 0));
}

TEST(rate_match_loop, a_client_behind_is_answered_with_a_slower_rate)
{
    RateMatchLoop loop{default_plan()};
    EXPECT_TRUE(ppm(loop.update(-100, CYCLE_FRAMES)) < 0.0);
}

TEST(rate_match_loop, a_cycle_of_no_frames_changes_nothing)
{
    RateMatchLoop loop{default_plan()};
    auto const before = loop.update(100, CYCLE_FRAMES);
    EXPECT_EQ(loop.update(100'000, 0), before);
    EXPECT_EQ(loop.update(100'000, -5), before);
    EXPECT_EQ(loop.rate(), before);
}

TEST(rate_match_loop, it_finds_a_client_that_runs_fast)
{
    Ring ring{100.0};
    ring.run(300.0);
    EXPECT_TRUE(std::abs(ppm(ring.rate()) - 100.0) < 0.05);
    EXPECT_TRUE(std::abs(ring.ahead_frames()) < 0.5);
}

TEST(rate_match_loop, it_finds_a_client_that_runs_slow)
{
    Ring ring{-250.0};
    ring.run(300.0);
    EXPECT_TRUE(std::abs(ppm(ring.rate()) + 250.0) < 0.05);
    EXPECT_TRUE(std::abs(ring.ahead_frames()) < 0.5);
}

TEST(rate_match_loop, the_fill_moves_little_while_it_finds_the_rate)
{
    // 100 ppm at 48 kHz is 4.8 frames a second. A critically damped loop of 20 mHz lets the fill
    // go 4.8 / (2 pi x 0.02 x e) = 14 frames off before it turns, and the poles add a little.
    Ring ring{100.0};
    double farthest = 0.0;
    for (int i = 0; i < 20'000; ++i) {
        ring.run(static_cast<double>(CYCLE_FRAMES) / SAMPLE_RATE);
        farthest = std::max(farthest, std::abs(ring.ahead_frames()));
    }
    EXPECT_TRUE(farthest > 10.0);
    EXPECT_TRUE(farthest < 20.0);
}

TEST(rate_match_loop, it_follows_a_change_of_rate)
{
    Ring ring{100.0};
    ring.run(300.0);
    ring.set_client_ppm(-100.0);
    ring.run(300.0);
    EXPECT_TRUE(std::abs(ppm(ring.rate()) + 100.0) < 0.05);
    EXPECT_TRUE(std::abs(ring.ahead_frames()) < 0.5);
}

TEST(rate_match_loop, the_rate_stops_at_its_limit)
{
    RateMatchLoop loop{default_plan()};
    for (int i = 0; i < 5000; ++i) {
        EXPECT_TRUE(ppm(loop.update(100'000, CYCLE_FRAMES)) <= 500.001);
    }
    EXPECT_TRUE(ppm(loop.rate()) > 499.999);
    for (int i = 0; i < 5000; ++i) {
        EXPECT_TRUE(ppm(loop.update(-100'000, CYCLE_FRAMES)) >= -500.001);
    }
    EXPECT_TRUE(ppm(loop.rate()) < -499.999);
}

TEST(rate_match_loop, time_at_the_limit_leaves_nothing_more_to_unwind)
{
    // An error of 200 frames asks for 1048 ppm, past the limit of 500. What the loop has learned
    // when the error is gone again is the same after 200 seconds at the limit as after 20: only
    // the way in and the way out add to it.
    double const after_20_s = ppm(after_held_at_limit(940));
    double const after_200_s = ppm(after_held_at_limit(9400));
    EXPECT_TRUE(std::abs(after_200_s - after_20_s) < 0.001);
    EXPECT_TRUE(after_20_s > 40.0);
    EXPECT_TRUE(after_20_s < 60.0);
}

TEST(rate_match_loop, rejoin_keeps_the_rate_it_learned)
{
    Ring ring{100.0};
    ring.run(300.0);
    ring.loop().rejoin();
    EXPECT_TRUE(std::abs(ppm(ring.loop().rate()) - 100.0) < 0.05);
    EXPECT_TRUE(std::abs(ppm(ring.loop().update(0, CYCLE_FRAMES)) - 100.0) < 0.05);
}

TEST(rate_match_loop, rejoin_forgets_the_error)
{
    // A large error fills the poles; after rejoin the same loop answers as one that never saw it.
    RateMatchLoop loop{default_plan()};
    RateMatchLoop fresh{default_plan()};
    static_cast<void>(loop.update(300, CYCLE_FRAMES));
    loop.rejoin();
    EXPECT_TRUE(std::abs(ppm(loop.update(10, CYCLE_FRAMES)) - ppm(fresh.update(10, CYCLE_FRAMES))) < 0.01);
}

// Test runner

TEST_MAIN(statusbar_audio, audio_rate_match_loop_test)
