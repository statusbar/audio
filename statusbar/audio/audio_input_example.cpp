// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Audio input example - demonstrates audio capture using InputStream

#include "statusbar/audio/audio.hpp"
#include "statusbar/status/status.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <print>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

using namespace statusbar::audio;

namespace {

/// What the capture has seen: the frames in total, and the peak and the
/// sum of squares since the levels were last printed
struct CaptureState
{
    uint64_t total_frames{0};
    float peak_level{0.0f};
    float rms_sum{0.0f};
    uint64_t rms_count{0};

    /// Reset for next interval
    void reset_levels()
    {
        peak_level = 0.0f;
        rms_sum = 0.0f;
        rms_count = 0;
    }
};

/// Print the peak and RMS levels of the interval just ended and start the next
void print_levels(CaptureState& state, double stream_time)
{
    float rms = std::sqrt(state.rms_sum / state.rms_count);
    float peak_db = 20.0f * std::log10(state.peak_level + 1e-10f);
    float rms_db = 20.0f * std::log10(rms + 1e-10f);

    std::println("  [{:.1f}s] Peak: {:6.2f} dB  RMS: {:6.2f} dB", stream_time, peak_db, rms_db);

    state.reset_levels();
}

/// Audio callback that analyzes input
auto analyze_input(CaptureState& state, AudioCallbackParamsFloat const& params) -> statusbar::Status
{
    // Analyze input signal (1 channel)
    for (auto sample : params.input_buffers[0].sample) {
        float abs_val = std::abs(sample);

        // Update peak
        if (abs_val > state.peak_level) {
            state.peak_level = abs_val;
        }

        // Update RMS
        state.rms_sum += sample * sample;
        state.rms_count++;
    }

    state.total_frames += params.input_buffers[0].sample.size();

    // Print status every 100ms
    if ((state.total_frames % 4800) == 0) {
        print_levels(state, params.stream_time);
    }

    return statusbar::success();  // Continue
}

/// Print what the input device offers
void print_device(DeviceInfo const& device)
{
    std::println("Using input device: {}", device.name);
    std::println("  Channels: {}", device.max_input_channels);
    std::println("  Sample rates: {} Hz", device.supported_sample_rates.size());
}

/// Configure audio input - use 1 channel to match device capability
auto capture_config() -> AudioConfig
{
    return AudioConfig{
        .sample_rate = SampleRate::Rate_48000,
        .channels = 1,
        .format = SampleFormat::Float32,
        .buffer_frames = 512,
        .non_interleaved = true};
}

/// Capture for 5 seconds; false when the stream does not start
auto run_capture(InputStream& stream, CaptureState& state) -> bool
{
    // Start capture
    auto start_result = stream.start(
        [&state](AudioCallbackParamsFloat const& params) -> statusbar::Status { return analyze_input(state, params); });
    if (!start_result) {
        std::println(stderr, "Error: Failed to start input stream: {}", start_result.error().message());
        return false;
    }

    std::println("\nCapturing audio input... (will run for 5 seconds)\n");

    // Run for 5 seconds
    std::this_thread::sleep_for(std::chrono::seconds(5));

    // Stop capture
    stream.stop();
    return true;
}

/// Print what the capture saw in total
void print_summary(CaptureState const& state)
{
    std::println("\nCapture complete!");
    std::println("  Total frames captured: {}", state.total_frames);
    std::println("  Duration: {:.2f} seconds", state.total_frames / 48000.0);
}

/// Create an input stream on the device, capture from it and print the summary
auto capture_from(DeviceInfo const& device) -> int
{
    // Create input stream
    auto stream_result = InputStream::create(device.uid, capture_config());
    if (!stream_result) {
        std::println(stderr, "Error: Failed to create input stream: {}", stream_result.error().message());
        return 1;
    }

    CaptureState state;
    if (!run_capture(**stream_result, state)) {
        return 1;
    }
    print_summary(state);
    return 0;
}

}  // namespace

int main()
{
    std::println("Audio Input Capture Example\n");

    // Find default input device
    auto device = DeviceManager::default_input_device();
    if (!device) {
        std::println(stderr, "Error: No default input device found");
        return 1;
    }

    print_device(*device);
    return capture_from(*device);
}
