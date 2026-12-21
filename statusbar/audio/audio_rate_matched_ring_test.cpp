// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// RateMatchedPlaybackRing and RateMatchedCaptureRing tests.
//
// Two clocks are modelled, and nothing waits: a client that moves a few frames at each of its
// ticks, and a device that moves a whole cycle at each wake, a little late by a seeded amount.
// Between the ring and the device stands a resampler that takes each rate the ring answers for the
// next cycle. The audio is a ramp, so a frame lost or given twice shows.

#include "statusbar/audio/audio_rate_matched_ring.hpp"

#include "statusbar/audio/audio_error.hpp"
#include "statusbar/audio/audio_rate_match_loop.hpp"
#include "statusbar/audio/audio_types.hpp"
#include "statusbar/realtime/realtime_scaled_rate.hpp"
#include "statusbar/seeded_random/seeded_random.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <vector>

using namespace statusbar;
using namespace statusbar::audio;

namespace {

constexpr double SAMPLE_RATE = 48'000.0;
constexpr int64_t RAMP_LENGTH = int64_t{1} << 23;  // every value of it is a float exactly
constexpr int64_t TARGET = 1024;

[[nodiscard]] auto plan_of(RateMatchConfig const& config) -> RateMatchPlan
{
    return RateMatchPlan::make(config).value();
}

[[nodiscard]] auto ppm(realtime::RateOffset const rate) -> double
{
    return (rate_ratio(rate) - 1.0) * 1e6;
}

[[nodiscard]] auto is_error(Status const& status, AudioError const error) -> bool
{
    return (!status.has_value()) && (status.error() == make_error_code(error));
}

/// Two channels of audio, as the rings take them.
struct Block
{
    explicit Block(int64_t const frames)
        : left(static_cast<size_t>(frames))
        , right(static_cast<size_t>(frames))
    {}

    void resize(int64_t const frames)
    {
        left.resize(static_cast<size_t>(frames));
        right.resize(static_cast<size_t>(frames));
    }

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

/// The ramp: frame i holds (i mod RAMP_LENGTH) + 1 on both channels, so no frame of it is silence.
class RampWriter
{
  public:
    void fill(Block& block)
    {
        for (size_t i = 0; i < block.left.size(); ++i) {
            block.left[i] = static_cast<float>((next_ % RAMP_LENGTH) + 1);
            block.right[i] = block.left[i];
            ++next_;
        }
    }

    /// The value the next frame written will hold, for a ramp that has not yet gone round.
    [[nodiscard]] auto next_value() const -> float { return static_cast<float>(next_ + 1); }

  private:
    int64_t next_{0};
};

/// What came out. A frame of the ramp after silence begins a run; within a run each frame has to
/// follow the one before it, and one that does not is a break.
class RampReader
{
  public:
    void take(Block const& block)
    {
        for (size_t i = 0; i < block.left.size(); ++i) {
            take(block.left[i], block.right[i]);
        }
    }

    int64_t audio_frames{0};
    int64_t silent_frames{0};
    int64_t runs{0};
    int64_t breaks{0};
    float run_began_with{0.0F};  ///< the first frame of the latest run

  private:
    void take(float const left, float const right)
    {
        bool const silent = (left == 0.0F) && (right == 0.0F);
        breaks += (left != right) ? 1 : 0;
        silent_frames += silent ? 1 : 0;
        audio_frames += silent ? 0 : 1;
        follow(silent, left);
        last_ = left;
    }

    void follow(bool const silent, float const value)
    {
        bool const begins = (!silent) && (last_ == 0.0F);
        bool const within = (!silent) && (last_ != 0.0F);
        runs += begins ? 1 : 0;
        run_began_with = begins ? value : run_began_with;
        breaks += (within && (value != after(last_))) ? 1 : 0;
    }

    [[nodiscard]] static auto after(float const value) -> float
    {
        return (value == static_cast<float>(RAMP_LENGTH)) ? 1.0F : (value + 1.0F);
    }

    float last_{0.0F};
};

/// How the two sides run.
struct Clocks
{
    double client_ppm{0.0};       ///< the client's sample clock against the device's
    int64_t client_frames{6};     ///< frames at each client tick
    int64_t device_frames{1024};  ///< frames of the device's cycle, on its own side of the resampler
    double late_seconds{0.0};     ///< each device wake is late by up to this much
    uint64_t seed{1};
};

/// The two clocks, and the events they make in order. Time is the device's.
class Bench
{
  public:
    explicit Bench(Clocks const& clocks)
        : clocks_{clocks}
        , client_block_{clocks.client_frames}
        , random_{clocks.seed}
        , client_interval_{static_cast<double>(clocks.client_frames) / (SAMPLE_RATE * (1.0 + (clocks.client_ppm * 1e-6)))}
        , device_interval_{static_cast<double>(clocks.device_frames) / SAMPLE_RATE}
    {}
    Bench(Bench const&) = delete;
    auto operator=(Bench const&) -> Bench& = delete;
    Bench(Bench&&) = delete;
    auto operator=(Bench&&) -> Bench& = delete;

    void run(double const seconds)
    {
        double const end = now_ + seconds;
        while (now_ < end) {
            step();
        }
    }

    void set_client_ppm(double const client_ppm)
    {
        client_interval_ = static_cast<double>(clocks_.client_frames) / (SAMPLE_RATE * (1.0 + (client_ppm * 1e-6)));
    }

    /// Runs until the ring is running, a millisecond at a time, for a second at most.
    template <typename RingT>
    void run_until_running(RingT const& ring)
    {
        for (int i = 0; (i < 1000) && (!ring.running()); ++i) {
            run(0.001);
        }
    }

    [[nodiscard]] auto next_written() const -> float { return writer_.next_value(); }

    bool client_on{true};
    bool device_on{true};
    RampReader reader;
    realtime::RateOffset rate{};

  protected:
    ~Bench() = default;

    virtual void client_tick() = 0;
    virtual void device_cycle() = 0;

    RampWriter writer_;
    Clocks clocks_;
    Block client_block_;
    Block device_block_{0};

  private:
    void step()
    {
        bool const client_first = next_client_ <= next_device_;
        now_ = client_first ? next_client_ : next_device_;
        if (client_first) {
            client();
        } else {
            device();
        }
    }

    void client()
    {
        next_client_ += client_interval_;
        if (client_on) {
            client_tick();
        }
    }

    void device()
    {
        device_due_ += device_interval_;
        next_device_ = device_due_ + late();
        if (device_on) {
            device_block_.resize(resampled());
            device_cycle();
        }
    }

    /// The ring's frames for one device cycle at the rate last answered, with the part of a frame
    /// left over carried to the next cycle.
    [[nodiscard]] auto resampled() -> int64_t
    {
        double const wanted = (static_cast<double>(clocks_.device_frames) * rate_ratio(rate)) + carried_;
        auto const whole = static_cast<int64_t>(std::floor(wanted));
        carried_ = wanted - static_cast<double>(whole);
        return whole;
    }

    [[nodiscard]] auto late() -> double { return clocks_.late_seconds * (static_cast<double>(random_.below(1'000'000)) / 1e6); }

    SeededRandom random_;
    double client_interval_;
    double device_interval_;
    double now_{0.0};
    double next_client_{0.0};
    double device_due_{0.0};
    double next_device_{0.0};
    double carried_{0.0};
};

[[nodiscard]] auto two_channels(int64_t const max_device_frames = 2048) -> RateMatchConfig
{
    return RateMatchConfig{
        .channels = 2, .target_frames = static_cast<int32_t>(TARGET), .max_device_frames = static_cast<int32_t>(max_device_frames)};
}

class PlaybackBench final : public Bench
{
  public:
    explicit PlaybackBench(Clocks const& clocks)
        : Bench{clocks}
    {}

    RateMatchedPlaybackRing ring{plan_of(two_channels())};
    Status last_push{success()};

  private:
    void client_tick() override
    {
        writer_.fill(client_block_);
        last_push = ring.push(client_block_.inputs());
    }

    void device_cycle() override
    {
        rate = ring.pop(device_block_.outputs());
        reader.take(device_block_);
    }
};

class CaptureBench final : public Bench
{
  public:
    explicit CaptureBench(Clocks const& clocks)
        : Bench{clocks}
    {}

    RateMatchedCaptureRing ring{plan_of(two_channels())};
    Status last_pop{success()};

  private:
    void client_tick() override
    {
        last_pop = ring.pop(client_block_.outputs());
        reader.take(client_block_);
    }

    void device_cycle() override
    {
        writer_.fill(device_block_);
        rate = ring.push(device_block_.inputs());
    }
};

void push_blocks(RateMatchedPlaybackRing& ring, RampWriter& writer, Block& block, int const count)
{
    for (int i = 0; i < count; ++i) {
        writer.fill(block);
        EXPECT_TRUE(ring.push(block.inputs()).has_value());
    }
}

void push_blocks(RateMatchedCaptureRing& ring, RampWriter& writer, Block& block, int const count)
{
    for (int i = 0; i < count; ++i) {
        writer.fill(block);
        static_cast<void>(ring.push(block.inputs()));
    }
}

/// Whether the ring ran from its one start without a fault, and gave the ramp unbroken.
template <typename BenchT>
[[nodiscard]] auto ran_clean(BenchT const& bench) -> bool
{
    auto const counts = bench.ring.counts();
    bool const one_start = (counts.starts == 1) && (bench.reader.runs == 1);
    bool const no_faults = (counts.underruns == 0) && (counts.too_full == 0) && (counts.overruns == 0) && (counts.refused == 0);
    return one_start && no_faults && (bench.reader.breaks == 0) && bench.ring.running();
}

/// Whether the low point of every cycle since the last start stayed within @p frames of the target.
template <typename BenchT>
[[nodiscard]] auto fill_within(BenchT const& bench, int64_t const frames) -> bool
{
    auto const fill = bench.ring.fill();
    return (fill.lowest >= (TARGET - frames)) && (fill.highest <= (TARGET + frames));
}

class Counting final : public std::pmr::memory_resource
{
  public:
    size_t held{0};

  private:
    auto do_allocate(size_t const bytes, size_t const alignment) -> void* override
    {
        held += bytes;
        return std::pmr::get_default_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* const p, size_t const bytes, size_t const alignment) override
    {
        held -= bytes;
        std::pmr::get_default_resource()->deallocate(p, bytes, alignment);
    }
    [[nodiscard]] auto do_is_equal(std::pmr::memory_resource const& other) const noexcept -> bool override
    {
        return this == &other;
    }
};

}  // namespace

//
// Playback: the client pushes, the device pops.
//

TEST(rate_matched_playback_ring, its_samples_come_from_its_resource)
{
    Counting resource;
    {
        RateMatchedPlaybackRing const ring{plan_of(two_channels()), &resource};
        auto const samples = static_cast<size_t>(ring.plan().capacity_frames()) * 2 * sizeof(float);
        EXPECT_TRUE(resource.held >= samples);
    }
    EXPECT_EQ(resource.held, size_t{0});
}

TEST(rate_matched_playback_ring, the_device_gets_silence_until_the_ring_holds_the_target_and_a_cycle)
{
    PlaybackBench bench{Clocks{}};
    bench.run(0.040);  // 1920 frames pushed: under the 2048 a start takes
    EXPECT_FALSE(bench.ring.running());
    EXPECT_EQ(bench.reader.audio_frames, int64_t{0});
    EXPECT_TRUE(bench.reader.silent_frames > 0);
    EXPECT_EQ(bench.rate, realtime::RateOffset{});
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{0});
}

TEST(rate_matched_playback_ring, a_start_is_on_the_target)
{
    PlaybackBench bench{Clocks{}};
    bench.run_until_running(bench.ring);
    EXPECT_TRUE(bench.ring.running());
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{1});
    EXPECT_EQ(bench.ring.fill().last, TARGET);
    EXPECT_EQ(bench.reader.audio_frames, int64_t{1024});
}

TEST(rate_matched_playback_ring, what_waited_before_the_device_came_is_not_played)
{
    // 4800 frames wait when the device first looks. It empties the ring and gives silence. Of the
    // 3000 frames that come next it keeps the newest 2048, so the first frame out is the ramp's
    // frame 4800 + 952, which holds 5753.
    RateMatchedPlaybackRing ring{plan_of(two_channels())};
    RampWriter writer;
    Block six{6};
    Block cycle{1024};
    push_blocks(ring, writer, six, 800);
    static_cast<void>(ring.pop(cycle.outputs()));
    EXPECT_EQ(cycle.left[0], 0.0F);
    push_blocks(ring, writer, six, 500);
    static_cast<void>(ring.pop(cycle.outputs()));
    EXPECT_EQ(cycle.left[0], 5753.0F);
    EXPECT_EQ(cycle.right[1023], 6776.0F);
}

TEST(rate_matched_playback_ring, it_holds_the_target_against_a_fast_client)
{
    PlaybackBench bench{Clocks{.client_ppm = 100.0, .late_seconds = 100e-6}};
    bench.run(60.0);
    EXPECT_TRUE(ran_clean(bench));
    EXPECT_EQ(bench.ring.rate(), bench.rate);
    EXPECT_TRUE(std::abs(ppm(bench.rate) - 100.0) < 2.0);
    EXPECT_TRUE(fill_within(bench, 40));
}

TEST(rate_matched_playback_ring, it_holds_the_target_against_a_slow_client)
{
    PlaybackBench bench{Clocks{.client_ppm = -200.0, .late_seconds = 100e-6, .seed = 7}};
    bench.run(60.0);
    EXPECT_TRUE(ran_clean(bench));
    EXPECT_TRUE(std::abs(ppm(bench.rate) + 200.0) < 2.0);
    EXPECT_TRUE(fill_within(bench, 60));
}

TEST(rate_matched_playback_ring, a_device_that_wakes_a_millisecond_late_is_held_too)
{
    PlaybackBench bench{Clocks{.client_ppm = 50.0, .late_seconds = 1e-3, .seed = 3}};
    bench.run(60.0);
    EXPECT_TRUE(ran_clean(bench));
    EXPECT_TRUE(std::abs(ppm(bench.rate) - 50.0) < 30.0);
    EXPECT_TRUE(fill_within(bench, 60));
}

TEST(rate_matched_playback_ring, the_fills_range_shows_the_way_to_the_rate)
{
    // 200 ppm is 9.6 frames a second: the fill goes some 28 frames off before the loop has the
    // rate, down for a slow client and up for a fast one.
    PlaybackBench slow{Clocks{.client_ppm = -200.0}};
    PlaybackBench fast{Clocks{.client_ppm = 200.0}};
    slow.run(60.0);
    fast.run(60.0);
    EXPECT_TRUE(slow.ring.fill().lowest <= (TARGET - 20));
    EXPECT_TRUE(fast.ring.fill().highest >= (TARGET + 20));
    EXPECT_TRUE(fill_within(slow, 60));
    EXPECT_TRUE(fill_within(fast, 60));
}

TEST(rate_matched_playback_ring, short_device_cycles_are_held)
{
    PlaybackBench bench{Clocks{.client_ppm = 100.0, .device_frames = 128, .late_seconds = 50e-6}};
    bench.run(60.0);
    EXPECT_TRUE(ran_clean(bench));
    EXPECT_TRUE(std::abs(ppm(bench.rate) - 100.0) < 2.0);
    EXPECT_TRUE(fill_within(bench, 40));
}

TEST(rate_matched_playback_ring, it_follows_a_change_of_the_clients_rate)
{
    PlaybackBench bench{Clocks{.client_ppm = 100.0, .late_seconds = 100e-6}};
    bench.run(60.0);
    bench.set_client_ppm(-100.0);
    bench.run(70.0);
    EXPECT_TRUE(ran_clean(bench));
    EXPECT_TRUE(std::abs(ppm(bench.rate) + 100.0) < 5.0);
    EXPECT_TRUE(fill_within(bench, 60));
}

TEST(rate_matched_playback_ring, a_client_that_stops_is_an_underrun_and_then_a_new_start)
{
    PlaybackBench bench{Clocks{.client_ppm = 100.0}};
    bench.run(60.0);
    bench.client_on = false;
    bench.run(0.5);
    EXPECT_FALSE(bench.ring.running());
    EXPECT_EQ(bench.ring.counts().underruns, itc::Count{1});
    bench.client_on = true;
    bench.run(1.0);
    EXPECT_TRUE(bench.ring.running());
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{2});
    EXPECT_EQ(bench.reader.runs, int64_t{2});
    EXPECT_EQ(bench.reader.breaks, int64_t{0});
}

TEST(rate_matched_playback_ring, an_underrun_leaves_nothing_in_the_ring)
{
    // The ring runs dry with 480 frames in it. They are dropped: the 1572 frames that come next
    // are not yet the 2048 a start takes, and would be with the 480.
    RateMatchedPlaybackRing ring{plan_of(two_channels())};
    RampWriter writer;
    Block six{6};
    Block cycle{1024};
    static_cast<void>(ring.pop(cycle.outputs()));
    push_blocks(ring, writer, six, 400);
    static_cast<void>(ring.pop(cycle.outputs()));
    static_cast<void>(ring.pop(cycle.outputs()));
    EXPECT_TRUE(ring.running());
    push_blocks(ring, writer, six, 80);
    static_cast<void>(ring.pop(cycle.outputs()));
    EXPECT_EQ(ring.counts().underruns, itc::Count{1});
    push_blocks(ring, writer, six, 262);
    static_cast<void>(ring.pop(cycle.outputs()));
    EXPECT_FALSE(ring.running());
    EXPECT_EQ(cycle.left[0], 0.0F);
}

TEST(rate_matched_playback_ring, the_rate_it_learned_outlives_an_underrun)
{
    PlaybackBench bench{Clocks{.client_ppm = 100.0}};
    bench.run(60.0);
    bench.client_on = false;
    bench.run(0.5);
    bench.client_on = true;
    bench.run(0.1);
    EXPECT_TRUE(std::abs(ppm(bench.ring.rate()) - 100.0) < 5.0);
    bench.run(1.0);
    EXPECT_TRUE(std::abs(ppm(bench.rate) - 100.0) < 5.0);
    EXPECT_TRUE(fill_within(bench, 20));
}

TEST(rate_matched_playback_ring, a_device_that_stops_fills_the_ring_which_is_then_too_full)
{
    PlaybackBench bench{Clocks{}};
    bench.run(10.0);
    bench.device_on = false;
    bench.run(1.0);
    EXPECT_TRUE(is_error(bench.last_push, AudioError::BufferOverrun));
    EXPECT_TRUE(bench.ring.counts().overruns > 0);
    bench.device_on = true;
    bench.run(1.0);
    EXPECT_EQ(bench.ring.counts().too_full, itc::Count{1});
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{2});
    EXPECT_TRUE(fill_within(bench, 20));
}

TEST(rate_matched_playback_ring, a_device_that_was_away_plays_nothing_that_waited)
{
    PlaybackBench bench{Clocks{}};
    bench.run(10.0);
    bench.device_on = false;
    bench.run(1.0);
    float const written_at_return = bench.next_written();
    bench.device_on = true;
    bench.run(1.0);
    EXPECT_EQ(bench.reader.runs, int64_t{2});
    EXPECT_EQ(bench.reader.breaks, int64_t{0});
    EXPECT_TRUE(bench.reader.run_began_with >= written_at_return);
}

TEST(rate_matched_playback_ring, a_device_that_was_away_while_stopped_plays_nothing_that_waited)
{
    // The client stops: an underrun, and the ring is emptied. Then the device goes too, and the
    // client comes back and fills the ring. None of that is played when the device returns.
    PlaybackBench bench{Clocks{}};
    bench.run(10.0);
    bench.client_on = false;
    bench.run(0.5);
    bench.device_on = false;
    bench.client_on = true;
    bench.run(2.0);
    float const written_at_return = bench.next_written();
    bench.device_on = true;
    bench.run(1.0);
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{2});
    EXPECT_EQ(bench.reader.breaks, int64_t{0});
    EXPECT_TRUE(bench.reader.run_began_with >= written_at_return);
}

TEST(rate_matched_playback_ring, blocks_dropped_before_the_device_starts_are_not_counted)
{
    PlaybackBench bench{Clocks{}};
    bench.device_on = false;
    bench.run(2.0);
    EXPECT_TRUE(is_error(bench.last_push, AudioError::BufferOverrun));
    EXPECT_EQ(bench.ring.counts().overruns, itc::Count{0});
}

TEST(rate_matched_playback_ring, a_client_block_that_is_not_as_the_plan_says_is_refused)
{
    RateMatchedPlaybackRing ring{plan_of(two_channels())};
    Block const empty{0};
    Block const too_long{TARGET + 1};
    Block const longest{TARGET};
    Block const good{6};
    Block const shorter{5};
    EXPECT_TRUE(is_error(ring.push(empty.inputs()), AudioError::InvalidConfig));
    EXPECT_TRUE(is_error(ring.push(too_long.inputs()), AudioError::InvalidConfig));
    EXPECT_TRUE(is_error(ring.push(std::array{good.inputs()[0]}), AudioError::InvalidConfig));
    EXPECT_TRUE(is_error(ring.push(std::array{good.inputs()[0], shorter.inputs()[0]}), AudioError::InvalidConfig));
    EXPECT_EQ(ring.counts().refused, itc::Count{4});
    EXPECT_TRUE(ring.push(longest.inputs()).has_value());
}

TEST(rate_matched_playback_ring, a_device_block_that_is_not_as_the_plan_says_gets_silence)
{
    PlaybackBench bench{Clocks{}};
    bench.device_on = false;
    bench.run(0.100);
    Block too_long{2049};
    too_long.left.assign(2049, 9.0F);
    too_long.right.assign(2049, 9.0F);
    EXPECT_EQ(bench.ring.pop(too_long.outputs()), realtime::RateOffset{});
    EXPECT_EQ(too_long.left[0], 0.0F);
    EXPECT_EQ(too_long.right[2048], 0.0F);
    EXPECT_EQ(bench.ring.counts().refused, itc::Count{1});
    EXPECT_FALSE(bench.ring.running());
}

TEST(rate_matched_playback_ring, a_client_too_fast_for_the_rate_limit_is_met_with_the_limit)
{
    // 2000 ppm against a limit of 500: the ring cannot hold it. It runs at the limit, finds itself
    // too full now and then, and starts again on the target each time. Each run is unbroken.
    PlaybackBench bench{Clocks{.client_ppm = 2000.0}};
    bench.run(75.0);
    EXPECT_TRUE(ppm(bench.rate) > 499.0);
    EXPECT_TRUE(bench.ring.counts().too_full >= 4);
    EXPECT_EQ(bench.ring.counts().underruns, itc::Count{0});
    EXPECT_EQ(bench.ring.counts().starts, bench.ring.counts().too_full + 1);
    EXPECT_EQ(bench.reader.breaks, int64_t{0});
}

//
// Capture: the device pushes, the client pops.
//

TEST(rate_matched_capture_ring, the_client_gets_silence_until_the_device_pushes)
{
    CaptureBench bench{Clocks{}};
    bench.device_on = false;
    bench.run(0.100);
    EXPECT_FALSE(bench.ring.running());
    EXPECT_TRUE(is_error(bench.last_pop, AudioError::BufferUnderrun));
    EXPECT_EQ(bench.reader.audio_frames, int64_t{0});
    EXPECT_TRUE(bench.reader.silent_frames >= 4800);
}

TEST(rate_matched_capture_ring, the_clients_first_look_empties_the_ring)
{
    // Three device cycles wait when the client first looks. It empties the ring, and starts on
    // the two cycles that come after: the first frame it is given is the ramp's frame 3072.
    RateMatchedCaptureRing ring{plan_of(two_channels())};
    RampWriter writer;
    Block cycle{1024};
    Block six{6};
    push_blocks(ring, writer, cycle, 3);
    EXPECT_TRUE(is_error(ring.pop(six.outputs()), AudioError::BufferUnderrun));
    push_blocks(ring, writer, cycle, 1);
    EXPECT_TRUE(is_error(ring.pop(six.outputs()), AudioError::BufferUnderrun));
    EXPECT_FALSE(ring.running());
    push_blocks(ring, writer, cycle, 1);
    EXPECT_TRUE(ring.pop(six.outputs()).has_value());
    EXPECT_EQ(six.left[0], 3073.0F);
}

TEST(rate_matched_capture_ring, a_start_keeps_the_target_and_one_device_cycle)
{
    // Device cycles of 128 frames, and a client that looks only now and then: 1664 frames wait at
    // the look that starts. The newest 1152 are kept, so the first frame given is the ramp's 512.
    RateMatchedCaptureRing ring{plan_of(two_channels())};
    RampWriter writer;
    Block cycle{128};
    Block six{6};
    EXPECT_TRUE(is_error(ring.pop(six.outputs()), AudioError::BufferUnderrun));
    push_blocks(ring, writer, cycle, 5);
    EXPECT_TRUE(is_error(ring.pop(six.outputs()), AudioError::BufferUnderrun));
    push_blocks(ring, writer, cycle, 8);
    EXPECT_TRUE(ring.pop(six.outputs()).has_value());
    EXPECT_EQ(six.left[0], 513.0F);
    EXPECT_EQ(ring.counts().starts, itc::Count{1});
}

TEST(rate_matched_capture_ring, a_start_puts_the_low_point_on_the_target)
{
    // The client starts within a tick of a push; one device cycle later the low point is the
    // target, less what the client's ticks and the device's cycle do not share: under two ticks.
    CaptureBench bench{Clocks{}};
    bench.run(1.0);
    EXPECT_TRUE(bench.ring.running());
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{1});
    EXPECT_TRUE(fill_within(bench, 12));
}

TEST(rate_matched_capture_ring, what_waited_before_the_client_came_is_not_given)
{
    CaptureBench bench{Clocks{}};
    bench.client_on = false;
    bench.run(2.0);  // the device fills the ring and then drops its blocks
    EXPECT_EQ(bench.ring.counts().overruns, itc::Count{0});
    EXPECT_EQ(bench.rate, realtime::RateOffset{});
    EXPECT_EQ(bench.ring.rate(), realtime::RateOffset{});
    float const written_at_return = bench.next_written();
    bench.client_on = true;
    bench.run(1.0);
    EXPECT_TRUE(bench.ring.running());
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{1});
    EXPECT_EQ(bench.reader.breaks, int64_t{0});
    EXPECT_TRUE(bench.reader.run_began_with >= written_at_return);
    EXPECT_TRUE(fill_within(bench, 12));
}

TEST(rate_matched_capture_ring, it_holds_the_target_against_a_fast_client)
{
    CaptureBench bench{Clocks{.client_ppm = 100.0, .late_seconds = 100e-6}};
    bench.run(60.0);
    EXPECT_TRUE(ran_clean(bench));
    EXPECT_EQ(bench.ring.rate(), bench.rate);
    EXPECT_TRUE(std::abs(ppm(bench.rate) - 100.0) < 2.0);
    EXPECT_TRUE(fill_within(bench, 40));
}

TEST(rate_matched_capture_ring, it_holds_the_target_against_a_slow_client)
{
    CaptureBench bench{Clocks{.client_ppm = -200.0, .late_seconds = 100e-6, .seed = 7}};
    bench.run(60.0);
    EXPECT_TRUE(ran_clean(bench));
    EXPECT_TRUE(std::abs(ppm(bench.rate) + 200.0) < 2.0);
    EXPECT_TRUE(fill_within(bench, 60));
}

TEST(rate_matched_capture_ring, short_device_cycles_are_held)
{
    CaptureBench bench{Clocks{.client_ppm = -100.0, .device_frames = 128, .late_seconds = 50e-6}};
    bench.run(60.0);
    EXPECT_TRUE(ran_clean(bench));
    EXPECT_TRUE(std::abs(ppm(bench.rate) + 100.0) < 2.0);
    EXPECT_TRUE(fill_within(bench, 40));
}

TEST(rate_matched_capture_ring, it_follows_a_change_of_the_clients_rate)
{
    CaptureBench bench{Clocks{.client_ppm = -100.0, .late_seconds = 100e-6}};
    bench.run(60.0);
    bench.set_client_ppm(100.0);
    bench.run(70.0);
    EXPECT_TRUE(ran_clean(bench));
    EXPECT_TRUE(std::abs(ppm(bench.rate) - 100.0) < 5.0);
    EXPECT_TRUE(fill_within(bench, 60));
}

TEST(rate_matched_capture_ring, a_device_that_stops_is_an_underrun_and_then_a_new_start)
{
    CaptureBench bench{Clocks{.client_ppm = 100.0}};
    bench.run(60.0);
    bench.device_on = false;
    bench.run(0.5);
    EXPECT_FALSE(bench.ring.running());
    EXPECT_EQ(bench.ring.counts().underruns, itc::Count{1});
    EXPECT_TRUE(is_error(bench.last_pop, AudioError::BufferUnderrun));
    bench.device_on = true;
    bench.run(1.0);
    EXPECT_TRUE(bench.ring.running());
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{2});
    EXPECT_EQ(bench.reader.runs, int64_t{2});
    EXPECT_EQ(bench.reader.breaks, int64_t{0});
}

TEST(rate_matched_capture_ring, the_rate_it_learned_outlives_an_underrun)
{
    CaptureBench bench{Clocks{.client_ppm = 100.0}};
    bench.run(60.0);
    bench.device_on = false;
    bench.run(0.5);
    bench.device_on = true;
    bench.run(1.0);
    EXPECT_TRUE(std::abs(ppm(bench.rate) - 100.0) < 5.0);
    EXPECT_TRUE(fill_within(bench, 20));
}

TEST(rate_matched_capture_ring, a_client_that_was_away_is_given_nothing_that_waited)
{
    CaptureBench bench{Clocks{}};
    bench.run(10.0);
    bench.client_on = false;
    bench.run(1.0);
    EXPECT_TRUE(bench.ring.counts().overruns > 0);
    float const written_at_return = bench.next_written();
    bench.client_on = true;
    bench.run(1.0);
    EXPECT_EQ(bench.ring.counts().too_full, itc::Count{1});
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{2});
    EXPECT_EQ(bench.reader.breaks, int64_t{0});
    EXPECT_TRUE(bench.reader.run_began_with >= written_at_return);
    EXPECT_TRUE(fill_within(bench, 12));
}

TEST(rate_matched_capture_ring, a_client_away_for_a_few_cycles_is_given_nothing_that_waited)
{
    // 70 ms away: three or four device cycles pile up, past twice the target but short of a full
    // ring. The client finds it too full, empties it, and starts on what comes next.
    CaptureBench bench{Clocks{}};
    bench.run(10.0);
    bench.client_on = false;
    bench.run(0.070);
    EXPECT_EQ(bench.ring.counts().overruns, itc::Count{0});
    float const written_at_return = bench.next_written();
    bench.client_on = true;
    bench.run(1.0);
    EXPECT_EQ(bench.ring.counts().too_full, itc::Count{1});
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{2});
    EXPECT_EQ(bench.reader.breaks, int64_t{0});
    EXPECT_TRUE(bench.reader.run_began_with >= written_at_return);
    EXPECT_TRUE(fill_within(bench, 12));
}

TEST(rate_matched_capture_ring, a_client_that_goes_away_does_not_move_the_rate)
{
    // The ring fills while the client is away. What the device's side answers by the end of that
    // second is still the rate it had found.
    CaptureBench bench{Clocks{.client_ppm = 100.0}};
    bench.run(60.0);
    bench.client_on = false;
    bench.run(1.0);
    EXPECT_TRUE(std::abs(ppm(bench.rate) - 100.0) < 3.0);
    EXPECT_EQ(bench.ring.rate(), bench.rate);
}

TEST(rate_matched_capture_ring, a_client_that_was_away_while_stopped_is_given_nothing_that_waited)
{
    // The device stops: an underrun, and the ring is emptied. Then the client goes too, and the
    // device comes back and fills the ring. None of that is given when the client returns.
    CaptureBench bench{Clocks{}};
    bench.run(10.0);
    bench.device_on = false;
    bench.run(0.5);
    bench.client_on = false;
    bench.device_on = true;
    bench.run(2.0);
    float const written_at_return = bench.next_written();
    bench.client_on = true;
    bench.run(1.0);
    EXPECT_EQ(bench.ring.counts().starts, itc::Count{2});
    EXPECT_EQ(bench.reader.breaks, int64_t{0});
    EXPECT_TRUE(bench.reader.run_began_with >= written_at_return);
}

TEST(rate_matched_capture_ring, a_device_block_that_is_not_as_the_plan_says_is_refused)
{
    RateMatchedCaptureRing ring{plan_of(two_channels())};
    Block const empty{0};
    Block const too_long{2049};
    Block const good{1024};
    Block const shorter{1023};
    EXPECT_EQ(ring.push(empty.inputs()), realtime::RateOffset{});
    EXPECT_EQ(ring.push(too_long.inputs()), realtime::RateOffset{});
    EXPECT_EQ(ring.push(std::array{good.inputs()[0]}), realtime::RateOffset{});
    EXPECT_EQ(ring.push(std::array{good.inputs()[0], shorter.inputs()[0]}), realtime::RateOffset{});
    EXPECT_EQ(ring.counts().refused, itc::Count{4});
}

TEST(rate_matched_capture_ring, a_client_block_that_is_not_as_the_plan_says_gets_silence)
{
    CaptureBench bench{Clocks{}};
    bench.run(1.0);
    Block too_long{TARGET + 1};
    too_long.left.assign(static_cast<size_t>(TARGET + 1), 9.0F);
    too_long.right.assign(static_cast<size_t>(TARGET + 1), 9.0F);
    EXPECT_TRUE(is_error(bench.ring.pop(too_long.outputs()), AudioError::InvalidConfig));
    EXPECT_EQ(too_long.left[0], 0.0F);
    EXPECT_EQ(too_long.right[static_cast<size_t>(TARGET)], 0.0F);
    EXPECT_EQ(bench.ring.counts().refused, itc::Count{1});
    EXPECT_TRUE(bench.ring.running());
}

// Test runner

TEST_MAIN(statusbar_audio, audio_rate_matched_ring_test)
