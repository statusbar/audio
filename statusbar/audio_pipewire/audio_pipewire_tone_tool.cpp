// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// statusbar-audio-pipewire-tone: a tone played through PipeWire by a client whose sample clock is
// off from the system's by a chosen amount.
//
// The client is a thread that wakes on CLOCK_MONOTONIC and pushes a few frames at each wake, at
// 48 kHz plus the offset asked for. The sink runs on its own clock. Between them is a
// PipewirePlayback, and once a second this prints what its ring measures: the rate it found, the
// fill it holds and what it counted. A steady tone and a steady fill show the rate match at work.

#include "statusbar/audio/audio_rate_match_loop.hpp"
#include "statusbar/audio/audio_types.hpp"
#include "statusbar/audio_pipewire/audio_pipewire.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/text/text_number.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <numbers>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace statusbar;
using namespace statusbar::audio;

namespace {

constexpr int64_t NS_PER_SECOND = 1'000'000'000;
constexpr double SAMPLE_RATE = 48'000.0;
constexpr double MOST_CHANNELS = 64.0;
constexpr double MOST_BLOCK_FRAMES = 65'536.0;
constexpr double MOST_PPM = 100'000.0;

std::atomic<bool> g_interrupted{false};

void on_signal(int /*signal*/)
{
    g_interrupted.store(true);
}

struct Options
{
    double ppm{200.0};
    double seconds{10.0};
    double frequency{440.0};
    double level_db{-30.0};
    int32_t channels{2};
    int32_t block_frames{6};
    std::string target{};
    bool usage{false};
};

/// @p number as a count from 1 to @p most; nullopt for a number outside that, a NaN among them.
[[nodiscard]] auto count_of(double const number, double const most) -> std::optional<int32_t>
{
    if ((number >= 1.0) && (number <= most)) {
        return static_cast<int32_t>(number);
    }
    return std::nullopt;
}

/// Keep an option's count, or ask for the usage text when the option gave none.
void take_count(Options& options, int32_t& count, std::optional<int32_t> const given)
{
    count = given.value_or(count);
    options.usage = options.usage || (!given);
}

/// Whether the client's wake period can be worked out for an offset of @p ppm. A NaN is refused.
[[nodiscard]] auto ppm_allowed(double const ppm) -> bool
{
    return (ppm >= -MOST_PPM) && (ppm <= MOST_PPM);
}

void take_tone(Options& options, std::string_view const name, double const number)
{
    options.frequency = (name == "--frequency") ? number : options.frequency;
    options.level_db = (name == "--level-db") ? number : options.level_db;
    if (name == "--channels") {
        take_count(options, options.channels, count_of(number, MOST_CHANNELS));
    }
}

void take_number(Options& options, std::string_view const name, double const number)
{
    options.ppm = (name == "--ppm") ? number : options.ppm;
    options.seconds = (name == "--seconds") ? number : options.seconds;
    if (name == "--block-frames") {
        take_count(options, options.block_frames, count_of(number, MOST_BLOCK_FRAMES));
    }
    take_tone(options, name, number);
}

/// Keep one option. Every option but --target is a number; a value that is not one asks for the usage text.
void take(Options& options, std::string_view const name, char const* const value)
{
    if (name == "--target") {
        options.target = std::string{value};
        return;
    }
    auto const number = statusbar::text::real_number(value);
    if (!number) {
        options.usage = true;
        return;
    }
    take_number(options, name, *number);
}

[[nodiscard]] auto known(std::string_view const name) -> bool
{
    for (std::string_view const option :
         {"--ppm", "--seconds", "--frequency", "--level-db", "--channels", "--block-frames", "--target"}) {
        if (name == option) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] auto parse(int const argc, char** const argv) -> Options
{
    Options options;
    for (int i = 1; i < argc; i += 2) {
        std::string_view const name{argv[i]};
        if ((!known(name)) || ((i + 1) >= argc)) {
            options.usage = true;
            return options;
        }
        take(options, name, argv[i + 1]);
    }
    options.usage = options.usage || (!ppm_allowed(options.ppm));
    return options;
}

void print_usage()
{
    std::println(stderr, "usage: statusbar-audio-pipewire-tone [--ppm 200] [--seconds 10] [--frequency 440]");
    std::println(stderr, "           [--level-db -30] [--channels 2] [--block-frames 6] [--target <node name>]");
    std::println(stderr, "  --ppm           how far the client's sample clock is from CLOCK_MONOTONIC");
    std::println(stderr, "  --block-frames  frames the client pushes at each of its wakes");
    std::println(stderr, "  --target        the sink's node.name; the default sink when left out");
}

[[nodiscard]] auto now_ns() -> int64_t
{
    timespec time{};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (static_cast<int64_t>(time.tv_sec) * NS_PER_SECOND) + static_cast<int64_t>(time.tv_nsec);
}

void sleep_until(int64_t const due_ns)
{
    timespec const due{.tv_sec = static_cast<time_t>(due_ns / NS_PER_SECOND), .tv_nsec = static_cast<long>(due_ns % NS_PER_SECOND)};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &due, nullptr);
}

/// The client: a sine on every channel, a block at each wake.
class Client
{
  public:
    Client(Options const& options, PipewirePlayback& playback)
        : playback_(&playback)
        , samples_(static_cast<size_t>(options.block_frames))
        , buffers_(static_cast<size_t>(options.channels), InputAudioBuffer<float>{.sample = samples_})
        , step_((2.0 * std::numbers::pi * options.frequency) / SAMPLE_RATE)
        , level_(std::pow(10.0, options.level_db / 20.0))
        , wake_ns_((static_cast<double>(options.block_frames) * 1e9) / (SAMPLE_RATE * (1.0 + (options.ppm * 1e-6))))
    {}

    void run()
    {
        int64_t const began_ns = now_ns();
        for (int64_t wake = 1; !g_interrupted.load(); ++wake) {
            sleep_until(began_ns + std::llround(static_cast<double>(wake) * wake_ns_));
            fill();
            // A block the ring has no room for is dropped and counted by the ring; the report
            // shows it.
            static_cast<void>(playback_->push(buffers_));
        }
    }

  private:
    void fill()
    {
        for (float& sample : samples_) {
            sample = static_cast<float>(level_ * std::sin(phase_));
            phase_ += step_;
        }
        phase_ = std::fmod(phase_, 2.0 * std::numbers::pi);
    }

    PipewirePlayback* playback_;
    std::vector<float> samples_;
    std::vector<InputAudioBuffer<float>> buffers_;
    double step_;
    double level_;
    double wake_ns_;
    double phase_{0.0};
};

void report(PipewirePlayback const& playback, int const second)
{
    auto const counts = playback.ring().counts();
    auto const fill = playback.ring().fill();
    auto const timing = playback.stream().timing();
    double const ppm = (rate_ratio(playback.ring().rate()) - 1.0) * 1e6;
    std::println(
        "{:4} s  rate {:+8.2f} ppm  fill {} ({} to {})  starts {} underruns {} too full {} dropped {} refused {}",
        second,
        ppm,
        fill.last,
        fill.lowest,
        fill.highest,
        counts.starts,
        counts.underruns,
        counts.too_full,
        counts.overruns,
        counts.refused);
    std::println(
        "        cycle {} frames  graph delay {:.1f} ms  resampler {} frames{}",
        timing.cycle_frames,
        static_cast<double>(timing.graph_delay.count()) / 1e6,
        timing.resampler_frames,
        playback.stream().rate_refused() ? "  RATE REFUSED" : "");
}

void print_opening(Options const& options)
{
    char const* const sink = options.target.empty() ? "the default sink" : options.target.c_str();
    std::println("{} Hz at {} dB, client clock {:+} ppm, to {}", options.frequency, options.level_db, options.ppm, sink);
}

void play(Options const& options, PipewirePlayback& playback)
{
    Client client{options, playback};
    std::thread client_thread{[&client] { client.run(); }};
    for (int second = 1; (static_cast<double>(second) <= options.seconds) && (!g_interrupted.load()); ++second) {
        sleep_until(now_ns() + NS_PER_SECOND);
        report(playback, second);
    }
    g_interrupted.store(true);
    client_thread.join();
}

[[nodiscard]] auto config_of(Options const& options) -> PipewireRateMatchedConfig
{
    PipewireRateMatchedConfig config;
    config.match.channels = options.channels;
    config.stream.node_name = "statusbar-tone";
    config.stream.target = options.target;
    return config;
}

[[nodiscard]] auto run(Options const& options, PipewirePlayback& playback) -> int
{
    auto const started = playback.start();
    if (!started) {
        std::println(stderr, "cannot start a PipeWire stream: {}", started.error().message());
        return 1;
    }
    play(options, playback);
    playback.stop();
    return 0;
}

}  // namespace

auto main(int argc, char** argv) -> int
{
    Options const options = parse(argc, argv);
    auto playback = PipewirePlayback::create(config_of(options));
    if (options.usage || (!playback) || (options.block_frames < 1)) {
        print_usage();
        return 2;
    }
    std::signal(SIGINT, on_signal);
    print_opening(options);
    return run(options, **playback);
}
