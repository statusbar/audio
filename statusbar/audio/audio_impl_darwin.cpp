// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Audio Module - macOS CoreAudio Implementation
// Based on low-latency CoreAudio patterns

#if defined(__APPLE__)

#    include "statusbar/audio/audio.hpp"
#    include "statusbar/audio/audio_render_thread.hpp"
#    include "statusbar/itc/itc_published.hpp"
#    include "statusbar/itc/itc_rt_callback_slot.hpp"
#    include "statusbar/status/throw_or_abort.hpp"

#    include <pthread.h>

#    include <algorithm>
#    include <atomic>
#    include <cstring>
#    include <ctime>
#    include <expected>
#    include <memory>
#    include <optional>
#    include <string>
#    include <thread>
#    include <vector>

#    include <AudioUnit/AudioUnit.h>
#    include <CoreAudio/CoreAudio.h>
#    include <CoreFoundation/CoreFoundation.h>

namespace statusbar::audio {

// RT-safe callback ABI: plain function pointer + user context
using AudioCallbackFn =
    int (*)(void* user, float const* const* input, float* const* output, uint32_t frames, double stream_time) noexcept;

using AudioCallbackRT = statusbar::itc::RtCallbackSlot<AudioCallbackFn>;

// Adapter to wrap std::function for RT callback
struct CallbackHolder
{
    AudioCallbackFloat f;  // inplace_function with V2 signature

    // Scratch storage for building AudioCallbackParams (pre-allocated at stream start)
    std::vector<InputAudioBufferFloat> input_buffers;
    std::vector<OutputAudioBufferFloat> output_buffers;
    static auto thunk(void* user, float const* const* input, float* const* output, uint32_t frames, double t) noexcept -> int
    {
        auto* self = static_cast<CallbackHolder*>(user);
#    if __cpp_exceptions
        try {
#    endif
            // Build AudioCallbackParams from raw pointers
            AudioCallbackParams params{};
            params.stream_time = t;

            // Setup input buffers if present
            if ((input != nullptr) && (!self->input_buffers.empty())) {
                for (size_t i = 0; i < self->input_buffers.size(); ++i) {
                    self->input_buffers[i].sample = std::span<float const>(input[i], frames);
                }
                params.input_buffers = self->input_buffers;
            }

            // Setup output buffers if present
            if ((output != nullptr) && (!self->output_buffers.empty())) {
                for (size_t i = 0; i < self->output_buffers.size(); ++i) {
                    self->output_buffers[i].sample = std::span<float>(output[i], frames);
                }
                params.output_buffers = self->output_buffers;
            }

            // Call user callback and convert Status to int
            auto result = self->f(params);
            return result.has_value() ? 0 : -1;
#    if __cpp_exceptions
        } catch (...) {
            return -1;  // Signal error on exception
        }
#    endif
    }
};

// RAII guard to track callback execution (prevents dispose during callback)
struct CallbackGuard
{
    std::atomic<uint32_t>* counter;
    explicit CallbackGuard(std::atomic<uint32_t>* c)
        : counter(c)
    {
        counter->fetch_add(1, std::memory_order_acq_rel);
    }
    ~CallbackGuard() { counter->fetch_sub(1, std::memory_order_acq_rel); }

    // Non-copyable and non-movable (RAII guard)
    CallbackGuard(CallbackGuard const&) = delete;
    auto operator=(CallbackGuard const&) -> CallbackGuard& = delete;
    CallbackGuard(CallbackGuard&&) = delete;
    auto operator=(CallbackGuard&&) -> CallbackGuard& = delete;
};

// Utility Functions

namespace {

/// Zero all audio buffers in the buffer list
auto silence_audio_buffers(AudioBufferList* io_data) noexcept -> void
{
    for (UInt32 i = 0; i < io_data->mNumberBuffers; ++i) {
        if (io_data->mBuffers[i].mData != nullptr) {
            std::memset(io_data->mBuffers[i].mData, 0, io_data->mBuffers[i].mDataByteSize);
        }
    }
}

auto cfstring_to_std(CFStringRef s) -> std::string
{
    if (s == nullptr) {
        return {};
    }
    char buf[512];
    if (CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8) != 0) {
        return buf;
    }
    return {};
}

auto get_device_name(AudioDeviceID dev) -> std::string
{
    CFStringRef cfName = nullptr;
    UInt32 sz = sizeof(CFStringRef);
    AudioObjectPropertyAddress const pa{
        .mSelector = kAudioObjectPropertyName,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyData(dev, &pa, 0, nullptr, &sz, static_cast<void*>(&cfName)) != noErr) {
        return {};
    }
    // AudioObjectGetPropertyData returns +1 retained CF object - must CFRelease
    std::string out = cfstring_to_std(cfName);
    if (cfName != nullptr) {
        CFRelease(cfName);
    }
    return out;
}

auto get_device_uid(AudioDeviceID dev) -> std::string
{
    CFStringRef cfUID = nullptr;
    UInt32 sz = sizeof(CFStringRef);
    AudioObjectPropertyAddress const pa{
        .mSelector = kAudioDevicePropertyDeviceUID,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyData(dev, &pa, 0, nullptr, &sz, static_cast<void*>(&cfUID)) != noErr) {
        return {};
    }
    // AudioObjectGetPropertyData returns +1 retained CF object - must CFRelease
    std::string out = cfstring_to_std(cfUID);
    if (cfUID != nullptr) {
        CFRelease(cfUID);
    }
    return out;
}

auto get_device_channels(AudioDeviceID dev, bool isInput) -> UInt32
{
    AudioObjectPropertyAddress const pa{
        .mSelector = kAudioDevicePropertyStreamConfiguration,
        .mScope = isInput ? kAudioDevicePropertyScopeInput : kAudioDevicePropertyScopeOutput,
        .mElement = kAudioObjectPropertyElementMain};
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(dev, &pa, 0, nullptr, &sz) != noErr) {
        return 0;
    }
    std::vector<char> buf(sz);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    auto* abl = reinterpret_cast<AudioBufferList*>(buf.data());
    if (AudioObjectGetPropertyData(dev, &pa, 0, nullptr, &sz, abl) != noErr) {
        return 0;
    }
    UInt32 ch = 0;
    for (UInt32 i = 0; i < abl->mNumberBuffers; ++i) {
        ch += abl->mBuffers[i].mNumberChannels;
    }
    return ch;
}

/// The nominal sample rates a device lists as available, sorted and without
/// repeats. Empty when the device lists none.
auto available_sample_rates(AudioDeviceID dev) -> std::vector<uint32_t>
{
    AudioObjectPropertyAddress const pa{
        .mSelector = kAudioDevicePropertyAvailableNominalSampleRates,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    UInt32 sz = 0;
    if ((AudioObjectGetPropertyDataSize(dev, &pa, 0, nullptr, &sz) == noErr) && (sz > 0)) {
        size_t const count = sz / sizeof(AudioValueRange);
        std::vector<AudioValueRange> ranges(count);
        if (AudioObjectGetPropertyData(dev, &pa, 0, nullptr, &sz, ranges.data()) == noErr) {
            std::vector<uint32_t> rates;
            for (size_t i = 0; i < count; ++i) {
                // For discrete rates, mMinimum == mMaximum
                if (ranges[i].mMinimum == ranges[i].mMaximum) {
                    rates.push_back(static_cast<uint32_t>(ranges[i].mMinimum));
                } else {
                    // Range - add common rates within range
                    for (double rate : {44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0}) {
                        if ((rate >= ranges[i].mMinimum) && (rate <= ranges[i].mMaximum)) {
                            rates.push_back(static_cast<uint32_t>(rate));
                        }
                    }
                }
            }
            if (!rates.empty()) {
                // Dedupe and sort
                std::sort(rates.begin(), rates.end());
                rates.erase(std::unique(rates.begin(), rates.end()), rates.end());
                return rates;
            }
        }
    }
    return {};
}

/// The device's current nominal sample rate, when it can be read and is
/// positive.
auto current_nominal_sample_rate(AudioDeviceID dev) -> std::optional<uint32_t>
{
    AudioObjectPropertyAddress const sr_pa{
        .mSelector = kAudioDevicePropertyNominalSampleRate,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    Float64 current_rate = 0;
    UInt32 rate_sz = sizeof(current_rate);
    if ((AudioObjectGetPropertyData(dev, &sr_pa, 0, nullptr, &rate_sz, &current_rate) == noErr) && (current_rate > 0)) {
        return static_cast<uint32_t>(current_rate);
    }
    return std::nullopt;
}

auto get_device_sample_rates(AudioDeviceID dev) -> std::vector<uint32_t>
{
    // Try to get available nominal sample rates
    auto rates = available_sample_rates(dev);
    if (!rates.empty()) {
        return rates;
    }

    // Fallback: just return current nominal sample rate
    auto const current_rate = current_nominal_sample_rate(dev);
    if (current_rate.has_value()) {
        return {*current_rate};
    }

    // Last resort: assume 48kHz
    return {48000};
}

auto find_device_by_uid(std::string_view uid) -> AudioDeviceID
{
    AudioObjectPropertyAddress const pa{
        .mSelector = kAudioHardwarePropertyDevices,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &pa, 0, nullptr, &sz) != noErr) {
        return kAudioObjectUnknown;
    }
    UInt32 const n = sz / sizeof(AudioDeviceID);
    std::vector<AudioDeviceID> devs(n);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, nullptr, &sz, devs.data()) != noErr) {
        return kAudioObjectUnknown;
    }
    for (auto d : devs) {
        if (get_device_uid(d) == uid) {
            return d;
        }
    }
    return kAudioObjectUnknown;
}

// Shared AudioUnit Helper Functions
// These functions are used by both OutputStreamDarwin and InputStreamDarwin

/// Create a HAL AudioUnit component
/// @return noErr on success, error code on failure
auto create_hal_audio_unit(AudioUnit* audio_unit) -> OSStatus
{
    AudioComponentDescription const desc{
        .componentType = kAudioUnitType_Output,
        .componentSubType = kAudioUnitSubType_HALOutput,
        .componentManufacturer = kAudioUnitManufacturer_Apple,
        .componentFlags = 0,
        .componentFlagsMask = 0};
    AudioComponent const comp = AudioComponentFindNext(nullptr, &desc);
    if (comp == nullptr) {
        return kAudioUnitErr_InvalidElement;
    }
    return AudioComponentInstanceNew(comp, audio_unit);
}

/// Set the current device for an AudioUnit
auto set_audio_unit_device(AudioUnit audio_unit, AudioDeviceID device_id) -> OSStatus
{
    return AudioUnitSetProperty(
        audio_unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &device_id, sizeof(device_id));
}

/// Whether a device says a property of its can be set
auto is_property_settable(AudioDeviceID device_id, AudioObjectPropertyAddress const& pa) -> bool
{
    Boolean settable = 0;
    return (AudioObjectIsPropertySettable(device_id, &pa, &settable) == noErr) && (settable != 0);
}

/// The range of buffer sizes a device accepts, when it can be read
auto buffer_frame_size_range(AudioDeviceID device_id) -> std::optional<AudioValueRange>
{
    AudioValueRange range{.mMinimum = 0, .mMaximum = 0};
    AudioObjectPropertyAddress const range_pa{
        .mSelector = kAudioDevicePropertyBufferFrameSizeRange,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    UInt32 range_size = sizeof(range);
    if (AudioObjectGetPropertyData(device_id, &range_pa, 0, nullptr, &range_size, &range) != noErr) {
        return std::nullopt;
    }
    return range;
}

/// The requested buffer size, brought inside the range a device accepts
auto clamp_buffer_frames(uint32_t requested_frames, AudioValueRange const& range) -> UInt32
{
    UInt32 buffer_frames = requested_frames;
    if (buffer_frames < range.mMinimum) {
        buffer_frames = static_cast<UInt32>(range.mMinimum);
    }
    if (buffer_frames > range.mMaximum) {
        buffer_frames = static_cast<UInt32>(range.mMaximum);
    }
    return buffer_frames;
}

/// Try to set device buffer size (best-effort, may fail)
auto configure_device_buffer_size(AudioDeviceID device_id, uint32_t requested_frames) -> void
{
    AudioObjectPropertyAddress const pa{
        .mSelector = kAudioDevicePropertyBufferFrameSize,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};

    if (!is_property_settable(device_id, pa)) {
        return;
    }

    auto const range = buffer_frame_size_range(device_id);
    if (!range.has_value()) {
        return;
    }

    UInt32 buffer_frames = clamp_buffer_frames(requested_frames, *range);
    AudioObjectSetPropertyData(device_id, &pa, 0, nullptr, sizeof(buffer_frames), &buffer_frames);
}

/// Set maximum frames per slice hint (best-effort)
auto set_max_frames_per_slice(AudioUnit audio_unit, UInt32* max_frames_per_slice, uint32_t requested_frames) -> void
{
    *max_frames_per_slice = requested_frames;
    AudioUnitSetProperty(
        audio_unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, max_frames_per_slice, sizeof(UInt32));
}

/// Read actual maximum frames per slice; twice the fallback when it cannot
/// be read
auto read_max_frames_per_slice(AudioUnit audio_unit, UInt32* max_frames_per_slice, uint32_t fallback_frames) -> void
{
    UInt32 max_fps_size = sizeof(*max_frames_per_slice);
    OSStatus const err = AudioUnitGetProperty(
        audio_unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, max_frames_per_slice, &max_fps_size);
    if ((err != noErr) || (*max_frames_per_slice == 0)) {
        *max_frames_per_slice = fallback_frames * 2;
    }
}

/// Read actual device buffer size; three slices when it cannot be read
auto read_device_buffer_frames(AudioDeviceID device_id, UInt32 max_frames_per_slice, UInt32* device_buffer_frames) -> void
{
    UInt32 device_buffer_size = 0;
    UInt32 buffer_size_sz = sizeof(device_buffer_size);
    AudioObjectPropertyAddress const buffer_pa{
        .mSelector = kAudioDevicePropertyBufferFrameSize,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    if ((AudioObjectGetPropertyData(device_id, &buffer_pa, 0, nullptr, &buffer_size_sz, &device_buffer_size) == noErr) &&
        (device_buffer_size > 0)) {
        *device_buffer_frames = device_buffer_size;
    } else {
        *device_buffer_frames = max_frames_per_slice * 3;
    }
}

/// Read back actual buffer parameters after initialization
auto read_actual_buffer_parameters(
    AudioUnit audio_unit,
    AudioDeviceID device_id,
    UInt32* max_frames_per_slice,
    UInt32* device_buffer_frames,
    uint32_t fallback_frames) -> void
{
    read_max_frames_per_slice(audio_unit, max_frames_per_slice, fallback_frames);
    read_device_buffer_frames(device_id, *max_frames_per_slice, device_buffer_frames);
}

/// Setup callback holder and publish to RT thread
/// @param num_input_channels Number of input channels (0 for output-only streams)
/// @param num_output_channels Number of output channels (0 for input-only streams)
auto setup_audio_callback(
    std::unique_ptr<CallbackHolder>* holder,
    AudioCallbackRT* cb_rt,
    AudioCallbackFloat&& callback,
    uint32_t num_input_channels,
    uint32_t num_output_channels) -> void
{
    *holder = std::make_unique<CallbackHolder>();
    (*holder)->f = std::move(callback);

    // Pre-allocate buffer vectors to avoid allocation in RT callback
    if (num_input_channels > 0) {
        (*holder)->input_buffers.resize(num_input_channels);
    }
    if (num_output_channels > 0) {
        (*holder)->output_buffers.resize(num_output_channels);
    }

    cb_rt->publish(&CallbackHolder::thunk, holder->get());
}

/// Start the AudioUnit and update running state
/// @return noErr on success, error code on failure
auto start_audio_unit(AudioUnit audio_unit, std::atomic<bool>* running, bool* started) -> OSStatus
{
    running->store(true, std::memory_order_release);
    OSStatus const err = AudioOutputUnitStart(audio_unit);
    if (err != noErr) {
        running->store(false, std::memory_order_release);
        return err;
    }
    *started = true;
    return noErr;
}

/// The stream time at the start of a block: the timestamp's sample time when
/// it is valid, else the frames counted so far. Runs on the stream's
/// realtime thread.
auto stream_time_for_block(
    AudioTimeStamp const* timestamp, std::atomic<uint64_t> const& total_frames, Float64 effective_sample_rate) -> double
{
    if ((timestamp != nullptr) && ((timestamp->mFlags & kAudioTimeStampSampleTimeValid) != 0)) {
        return timestamp->mSampleTime / effective_sample_rate;
    }
    return static_cast<double>(total_frames.load(std::memory_order_relaxed)) / effective_sample_rate;
}

/// Count a block's frames and publish the stream time at the block's end.
/// Runs on the stream's realtime thread.
auto publish_block_end(
    std::atomic<uint64_t>* total_frames,
    statusbar::itc::Published<double>* stream_time,
    Float64 effective_sample_rate,
    UInt32 frames) -> void
{
    auto total_frames_after = total_frames->fetch_add(frames, std::memory_order_relaxed) + frames;
    stream_time->publish(static_cast<double>(total_frames_after) / effective_sample_rate);
}

/// Wait for in-flight callbacks to complete
/// Uses two-phase wait: quick yields first, then sleep with backoff
auto wait_for_callbacks_to_complete(std::atomic<uint32_t>* in_callback) -> void
{
    // Phase 1: Try a handful of yields (callback should exit immediately)
    for (int i = 0; (i < 20) && (in_callback->load(std::memory_order_acquire) != 0); ++i) {
        pthread_yield_np();
    }

    // Phase 2: wait-until-zero with backoff (correctness-first)
    timespec ts{.tv_sec = 0, .tv_nsec = 100000};
    int i = 0;
    while (in_callback->load(std::memory_order_acquire) != 0) {
        nanosleep(&ts, nullptr);
        ++i;
        if (i == 50) {
            ts.tv_nsec = 500000;
        }
        if (i == 200) {
            ts.tv_nsec = 1000000;
        }
    }
}

/// Centralized AudioUnit cleanup helper for consistent teardown
/// @param audio_unit Pointer to AudioUnit (will be set to nullptr)
/// @param running Atomic running flag
/// @param in_callback Atomic in-callback counter
/// @param destroying Atomic destroying flag (for idempotency)
/// @param initialized Pointer to initialized flag
/// @param started Pointer to started flag
/// @param holder Pointer to callback holder
/// @param cb_rt Pointer to RT callback struct
auto destroy_audio_unit(
    AudioUnit* audio_unit,
    std::atomic<bool>* running,
    std::atomic<uint32_t>* in_callback,
    std::atomic<bool>* destroying,
    bool* initialized,
    bool* started,
    std::unique_ptr<CallbackHolder>* holder,
    AudioCallbackRT* cb_rt) noexcept -> void
{
    if (*audio_unit == nullptr) {
        return;
    }

    // Prevent concurrent destroy_unit calls (make idempotent)
    bool expected = false;
    if (!destroying->compare_exchange_strong(expected, true, std::memory_order_acquire)) {
        return;  // Already being destroyed by another thread
    }

    // Signal callbacks to exit before stopping (reduces work during teardown)
    running->store(false, std::memory_order_release);

    // Only stop if actually started (avoids rare HAL device oddities)
    if (*started) {
        AudioOutputUnitStop(*audio_unit);
        AudioUnitReset(*audio_unit, kAudioUnitScope_Global, 0);  // Flush zombie callbacks
        *started = false;
    }

    // Wait for any in-flight callbacks to complete before disposing
    wait_for_callbacks_to_complete(in_callback);

    // Now safe to clear callback - no RT thread is accessing it
    cb_rt->clear();
    holder->reset();

    // Only uninitialize if actually initialized
    if (*initialized) {
        AudioUnitUninitialize(*audio_unit);
        *initialized = false;
    }

    AudioComponentInstanceDispose(*audio_unit);
    *audio_unit = nullptr;

    destroying->store(false, std::memory_order_release);
}

}  // namespace

// DeviceManagerDarwin Implementation

auto DeviceManagerDarwin::enumerate_devices_impl() -> std::vector<DeviceInfo>
{
    std::vector<DeviceInfo> result;

    AudioObjectPropertyAddress const pa{
        .mSelector = kAudioHardwarePropertyDevices,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &pa, 0, nullptr, &sz) != noErr) {
        return result;
    }

    UInt32 const n = sz / sizeof(AudioDeviceID);
    std::vector<AudioDeviceID> devs(n);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, nullptr, &sz, devs.data()) != noErr) {
        return result;
    }

    // Get default devices
    AudioObjectPropertyAddress const pa_def_out{
        .mSelector = kAudioHardwarePropertyDefaultOutputDevice,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    AudioObjectPropertyAddress const pa_def_in{
        .mSelector = kAudioHardwarePropertyDefaultInputDevice,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    AudioDeviceID def_out = kAudioObjectUnknown, def_in = kAudioObjectUnknown;
    UInt32 def_sz = sizeof(AudioDeviceID);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa_def_out, 0, nullptr, &def_sz, &def_out);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa_def_in, 0, nullptr, &def_sz, &def_in);

    for (auto d : devs) {
        DeviceInfo info;
        info.name = get_device_name(d);
        info.uid = get_device_uid(d);
        info.max_input_channels = get_device_channels(d, true);
        info.max_output_channels = get_device_channels(d, false);
        info.is_default_input = (d == def_in);
        info.is_default_output = (d == def_out);

        // Query actual supported sample rates from device
        info.supported_sample_rates = get_device_sample_rates(d);

        result.push_back(std::move(info));
    }

    return result;
}

auto DeviceManagerDarwin::default_output_device_impl() -> std::optional<DeviceInfo>
{
    AudioObjectPropertyAddress const pa{
        .mSelector = kAudioHardwarePropertyDefaultOutputDevice,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 sz = sizeof(dev);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, nullptr, &sz, &dev) != noErr) {
        return std::nullopt;
    }
    if (dev == kAudioObjectUnknown) {
        return std::nullopt;
    }

    DeviceInfo info;
    info.name = get_device_name(dev);
    info.uid = get_device_uid(dev);
    info.max_input_channels = get_device_channels(dev, true);
    info.max_output_channels = get_device_channels(dev, false);
    info.is_default_output = true;
    // Query actual supported sample rates from device
    info.supported_sample_rates = get_device_sample_rates(dev);

    return info;
}

auto DeviceManagerDarwin::default_input_device_impl() -> std::optional<DeviceInfo>
{
    AudioObjectPropertyAddress const pa{
        .mSelector = kAudioHardwarePropertyDefaultInputDevice,
        .mScope = kAudioObjectPropertyScopeGlobal,
        .mElement = kAudioObjectPropertyElementMain};
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 sz = sizeof(dev);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, nullptr, &sz, &dev) != noErr) {
        return std::nullopt;
    }
    if (dev == kAudioObjectUnknown) {
        return std::nullopt;
    }

    DeviceInfo info;
    info.name = get_device_name(dev);
    info.uid = get_device_uid(dev);
    info.max_input_channels = get_device_channels(dev, true);
    info.max_output_channels = get_device_channels(dev, false);
    info.is_default_input = true;
    // Query actual supported sample rates from device
    info.supported_sample_rates = get_device_sample_rates(dev);

    return info;
}

auto DeviceManagerDarwin::find_device_impl(std::string_view identifier, bool is_input) -> std::optional<DeviceInfo>
{
    // Handle "default" keyword
    if (identifier == "default") {
        return is_input ? default_input_device_impl() : default_output_device_impl();
    }

    // Search by UID or name
    auto devices = enumerate_devices_impl();
    for (auto const& dev : devices) {
        if ((dev.uid == identifier) || (dev.name == identifier)) {
            // Verify device has appropriate channels
            if (is_input && (dev.max_input_channels == 0)) {
                continue;
            }
            if ((!is_input) && (dev.max_output_channels == 0)) {
                continue;
            }
            return dev;
        }
    }

    return std::nullopt;
}

// DeviceManager Forwarding Implementation

auto DeviceManager::enumerate_devices() -> std::vector<DeviceInfo>
{
    return DeviceManagerDarwin::enumerate_devices_impl();
}

auto DeviceManager::default_input_device() -> std::optional<DeviceInfo>
{
    return DeviceManagerDarwin::default_input_device_impl();
}

auto DeviceManager::default_output_device() -> std::optional<DeviceInfo>
{
    return DeviceManagerDarwin::default_output_device_impl();
}

auto DeviceManager::find_device(std::string_view identifier, bool is_input) -> std::optional<DeviceInfo>
{
    return DeviceManagerDarwin::find_device_impl(identifier, is_input);
}

// OutputStreamDarwin Implementation

struct OutputStreamDarwin::Impl
{
    AudioUnit audio_unit{nullptr};
    AudioDeviceID device_id{kAudioObjectUnknown};
    AudioCallbackRT cb_rt;                   // RT-safe callback slot (coherent fn/ctx pair via triple buffer)
    std::unique_ptr<CallbackHolder> holder;  // Manages std::function lifetime
    AudioConfig config;
    DeviceInfo device_info;
    std::atomic<bool> running{false};
    std::atomic<uint32_t> in_callback{0};  // Guard: callback is executing
    RenderThreadMarker render_thread;      // Which thread the callback runs on (stop() from inside it must defer)
    std::atomic<bool> destroying{false};   // Guard: prevent concurrent destroy_unit calls
    bool initialized{false};               // AudioUnit has been initialized
    bool started{false};                   // AudioOutputUnitStart succeeded
    statusbar::itc::Published<double> stream_time{0.0};
    std::atomic<uint64_t> total_frames{0};
    Float64 effective_sample_rate{48000.0};  // Initialize to safe default, overwrite with actual
    UInt32 max_frames_per_slice{0};          // Maximum frames CoreAudio may request (period size)
    UInt32 device_buffer_frames{0};          // Actual device I/O buffer size (total buffer)

    // Channel pointer array for non-interleaved format (buffers provided by CoreAudio)
    std::vector<float*> channel_ptrs;

    // Non-copyable and non-movable (owns AudioUnit)
    Impl() = default;
    Impl(Impl const&) = delete;
    auto operator=(Impl const&) -> Impl& = delete;
    Impl(Impl&&) = delete;
    auto operator=(Impl&&) -> Impl& = delete;

    // Helper Functions forstart() =====

    /// Configure IO: enable output, disable input
    auto configure_output_io() const -> void
    {
        UInt32 on = 1, off = 0;
        AudioUnitSetProperty(audio_unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &on, sizeof(on));
        AudioUnitSetProperty(audio_unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &off, sizeof(off));
    }

    /// Configure stream format for output (non-interleaved float32)
    /// Returns noErr on success and updates effective_sample_rate
    auto configure_output_format() -> OSStatus
    {
        AudioStreamBasicDescription fmt{};
        fmt.mSampleRate = static_cast<Float64>(config.sample_rate);
        fmt.mFormatID = kAudioFormatLinearPCM;
        fmt.mFormatFlags = static_cast<AudioFormatFlags>(
            static_cast<unsigned>(kAudioFormatFlagsNativeFloatPacked) | static_cast<unsigned>(kAudioFormatFlagIsNonInterleaved));
        fmt.mBitsPerChannel = 32;
        fmt.mChannelsPerFrame = config.channels;
        fmt.mBytesPerFrame = 4;
        fmt.mFramesPerPacket = 1;
        fmt.mBytesPerPacket = 4;
        fmt.mReserved = 0;

        // For AUHAL output: set format on Input scope element 0
        OSStatus err =
            AudioUnitSetProperty(audio_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof(fmt));
        if (err != noErr) {
            return err;
        }

        // Query actual negotiated sample rate
        AudioStreamBasicDescription actual_fmt{};
        UInt32 fmt_size = sizeof(actual_fmt);
        err = AudioUnitGetProperty(audio_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &actual_fmt, &fmt_size);
        effective_sample_rate = (err == noErr) ? actual_fmt.mSampleRate : static_cast<Float64>(config.sample_rate);

        return noErr;
    }

    /// Set the render callback for output
    auto set_output_callback() -> OSStatus
    {
        AURenderCallbackStruct cb{.inputProc = Impl::render_entry, .inputProcRefCon = this};
        return AudioUnitSetProperty(audio_unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof(cb));
    }

    /// Initialize AudioUnit and verify format
    /// Returns noErr on success
    auto initialize_and_verify_format() -> OSStatus
    {
        OSStatus const err = AudioUnitInitialize(audio_unit);
        if (err != noErr) {
            return err;
        }
        initialized = true;
        return verify_format_after_initialize();
    }

    /// Re-verify format after initialize, and take the sample rate it
    /// reports
    auto verify_format_after_initialize() -> OSStatus
    {
        AudioStreamBasicDescription final_fmt{};
        UInt32 final_fmt_size = sizeof(final_fmt);
        OSStatus const err = AudioUnitGetProperty(
            audio_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &final_fmt, &final_fmt_size);
        if (err == noErr) {
            effective_sample_rate = final_fmt.mSampleRate;
            if (((final_fmt.mFormatFlags & kAudioFormatFlagIsNonInterleaved) == 0) ||
                (final_fmt.mChannelsPerFrame != config.channels)) {
                return kAudioUnitErr_FormatNotSupported;
            }
        }

        return noErr;
    }

    // Cleanup

    /// Centralized cleanup helper for consistent teardown
    auto destroy_unit() noexcept -> void
    {
        destroy_audio_unit(&audio_unit, &running, &in_callback, &destroying, &initialized, &started, &holder, &cb_rt);
    }

    ~Impl()
    {
        // Ensure audio is stopped and callback has finished before cleanup
        running.store(false, std::memory_order_release);
        destroy_unit();
    }

    /// CoreAudio's entry point: remember which thread renders (stop() from
    /// inside the callback must defer the teardown), then render.
    static auto render_entry(
        void* refcon,
        AudioUnitRenderActionFlags* flags,
        AudioTimeStamp const* timestamp,
        UInt32 bus,
        UInt32 frames,
        AudioBufferList* io_data) -> OSStatus
    {
        static_cast<Impl*>(refcon)->render_thread.mark_current();
        return render_callback(refcon, flags, timestamp, bus, frames, io_data);
    }

    static auto render_callback(
        void* refcon, AudioUnitRenderActionFlags*, AudioTimeStamp const* timestamp, UInt32, UInt32 frames, AudioBufferList* io_data)
        -> OSStatus
    {
        auto* self = static_cast<Impl*>(refcon);

        // Mark that we're in callback (prevent dispose while executing)
        CallbackGuard const guard{&self->in_callback};

        // Defensive null check
        if ((io_data == nullptr) || (io_data->mNumberBuffers == 0)) {
            return noErr;
        }

        self->render_if_running(timestamp, frames, io_data);
        return noErr;
    }

    /// Render one block when a callback is installed and the stream runs;
    /// silence the output otherwise. Runs on the render thread.
    auto render_if_running(AudioTimeStamp const* timestamp, UInt32 frames, AudioBufferList* io_data) -> void
    {
        // Load callback atomically from RT-safe storage
        auto const cb = cb_rt.load();

        if ((cb.fn == nullptr) || (!running.load(std::memory_order_acquire))) {
            // Silence output
            silence_audio_buffers(io_data);
            return;
        }
        render_block(cb, timestamp, frames, io_data);
    }

    /// Render one block through the user's callback. A buffer layout that
    /// does not match the configuration, or an error from the callback,
    /// silences the output and stops the stream. Runs on the render thread.
    auto render_block(AudioCallbackRT::Callback const& cb, AudioTimeStamp const* timestamp, UInt32 frames, AudioBufferList* io_data)
        -> void
    {
        if (!buffers_match_configuration(io_data, frames)) {
            silence_and_stop(io_data);
            return;
        }

        // Prepare channel pointers using buffers from CoreAudio (no allocation in callback)
        for (UInt32 i = 0; i < io_data->mNumberBuffers; ++i) {
            channel_ptrs[i] = static_cast<float*>(io_data->mBuffers[i].mData);
        }

        // Call user callback via RT-safe function pointer (noexcept, no std::function on RT thread)
        int const result = cb.fn(
            cb.ctx, nullptr, channel_ptrs.data(), frames, stream_time_for_block(timestamp, total_frames, effective_sample_rate));

        // CallbackHolder::thunk catches exceptions and returns -1
        if (result < 0) {
            silence_and_stop(io_data);
            return;
        }

        // Update stream time to end-of-block time (current time after processing this block)
        publish_block_end(&total_frames, &stream_time, effective_sample_rate, frames);
    }

    /// Whether a buffer cannot be rendered into: it must hold 1 channel, have
    /// valid data and be large enough for the frames
    static auto is_invalid_audio_buffer(AudioBuffer const& buf, UInt32 frames) -> bool
    {
        return (buf.mNumberChannels != 1) || (buf.mData == nullptr) || (buf.mDataByteSize < (frames * sizeof(float)));
    }

    /// Whether the buffers CoreAudio provides match the configuration
    /// (non-interleaved): one valid buffer per channel, and a channel
    /// pointer for each.
    ///
    /// frames is not checked against max_frames_per_slice for output: that
    /// property is best-effort and devices can legitimately request larger
    /// slices. CoreAudio provides the buffers, so mDataByteSize is the real
    /// capacity.
    auto buffers_match_configuration(AudioBufferList const* io_data, UInt32 frames) const -> bool
    {
        if (io_data->mNumberBuffers != config.channels) {
            return false;
        }
        for (UInt32 i = 0; i < io_data->mNumberBuffers; ++i) {
            if (is_invalid_audio_buffer(io_data->mBuffers[i], frames)) {
                return false;
            }
        }
        return channel_ptrs.size() == config.channels;
    }

    /// Silence the output and stop the stream
    auto silence_and_stop(AudioBufferList* io_data) -> void
    {
        silence_audio_buffers(io_data);
        running.store(false, std::memory_order_release);
    }
};

OutputStreamDarwin::OutputStreamDarwin(DeviceInfo device, AudioConfig config)
    : impl_(std::make_unique<Impl>())
{
    impl_->device_info = std::move(device);
    impl_->config = config;

    // Find device ID
    impl_->device_id = find_device_by_uid(impl_->device_info.uid);
    if (impl_->device_id == kAudioObjectUnknown) {
        statusbar::throw_or_abort(std::errc::no_such_device, "Device not found: " + impl_->device_info.uid);
    }
}

OutputStreamDarwin::~OutputStreamDarwin() noexcept = default;

auto OutputStreamDarwin::start(AudioCallbackFloat&& callback) -> statusbar::Status
{
    if (impl_->running.load(std::memory_order_acquire)) {
        return failure(AudioError::AlreadyRunning);
    }

    // Clean up any existing AudioUnit from previous start/stop cycle
    impl_->destroy_unit();

    // Reset stream state
    impl_->total_frames.store(0, std::memory_order_relaxed);
    impl_->stream_time.publish(0.0);
    impl_->channel_ptrs.resize(impl_->config.channels);

    // Stage 1: Create AudioUnit
    if (create_hal_audio_unit(&impl_->audio_unit) != noErr) {
        return failure(AudioError::InitializationFailed);
    }

    // Stage 2: Configure IO (enable output, disable input)
    impl_->configure_output_io();

    // Stage 3: Set device
    if (set_audio_unit_device(impl_->audio_unit, impl_->device_id) != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::DeviceNotFound);
    }

    // Stage 4: Configure stream format
    if (impl_->configure_output_format() != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::UnsupportedFormat);
    }

    // Stage 5: Set render callback
    if (impl_->set_output_callback() != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::InitializationFailed);
    }

    // Stage 6: Configure buffer sizes (best-effort)
    configure_device_buffer_size(impl_->device_id, impl_->config.buffer_frames);
    set_max_frames_per_slice(impl_->audio_unit, &impl_->max_frames_per_slice, impl_->config.buffer_frames);

    // Stage 7: Initialize and verify format
    if (impl_->initialize_and_verify_format() != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::UnsupportedFormat);
    }

    // Stage 8: Read actual buffer parameters
    read_actual_buffer_parameters(
        impl_->audio_unit,
        impl_->device_id,
        &impl_->max_frames_per_slice,
        &impl_->device_buffer_frames,
        impl_->config.buffer_frames);

    // Stage 9: Setup callback and start
    // Output stream: 0 input channels, config.channels output channels
    setup_audio_callback(&impl_->holder, &impl_->cb_rt, std::move(callback), 0, impl_->config.channels);

    if (start_audio_unit(impl_->audio_unit, &impl_->running, &impl_->started) != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::HardwareError);
    }

    return success();
}

void OutputStreamDarwin::stop()
{
    if (!impl_->running.exchange(false, std::memory_order_acq_rel)) {
        return;  // Already stopped
    }

    // Called from the render thread itself (inside the callback): AudioOutputUnitStop
    // would deadlock waiting for the caller, so leave running=false (done above),
    // the callback exits naturally and the destructor does the cleanup. Decided by
    // thread identity, not by in_callback > 0: another thread stopping while a
    // callback is in flight must still destroy the unit, and destroy_audio_unit
    // waits for that callback to return.
    if (stop_must_defer_teardown(impl_->render_thread)) {
        return;
    }

    // Destroy AudioUnit immediately to release device resources
    // (will be recreated on next start() call)
    impl_->destroy_unit();
}

auto OutputStreamDarwin::is_running() const noexcept -> bool
{
    return impl_->running.load(std::memory_order_acquire);
}

auto OutputStreamDarwin::config() const noexcept -> AudioConfig const&
{
    return impl_->config;
}

auto OutputStreamDarwin::stream_time() const noexcept -> double
{
    return impl_->stream_time.load();
}

auto OutputStreamDarwin::effective_sample_rate() const noexcept -> double
{
    return impl_->effective_sample_rate;
}

auto OutputStreamDarwin::effective_period_frames() const noexcept -> uint32_t
{
    return impl_->max_frames_per_slice;
}

auto OutputStreamDarwin::effective_buffer_frames() const noexcept -> uint32_t
{
    return impl_->device_buffer_frames;
}

auto OutputStreamDarwin::device() const noexcept -> DeviceInfo const&
{
    return impl_->device_info;
}

// OutputStream Factory

auto OutputStream::create(std::string_view device_uid, AudioConfig const& config)
    -> statusbar::StatusValue<std::unique_ptr<OutputStream>>
{
    auto device_info = DeviceManager::find_device(device_uid, false);
    if (!device_info) {
        return failure(AudioError::DeviceNotFound);
    }

#    if __cpp_exceptions
    try {
#    endif
        return std::make_unique<OutputStreamDarwin>(*device_info, config);
#    if __cpp_exceptions
    } catch (...) {
        return failure(AudioError::InitializationFailed);
    }
#    endif
}

// InputStreamDarwin Implementation

struct InputStreamDarwin::Impl
{
    AudioUnit audio_unit{nullptr};
    AudioDeviceID device_id{kAudioObjectUnknown};
    AudioCallbackRT cb_rt;                   // RT-safe callback slot (coherent fn/ctx pair via triple buffer)
    std::unique_ptr<CallbackHolder> holder;  // Manages std::function lifetime
    AudioConfig config;
    DeviceInfo device_info;
    std::atomic<bool> running{false};
    std::atomic<uint32_t> in_callback{0};  // Guard: callback is executing
    RenderThreadMarker render_thread;      // Which thread the callback runs on (stop() from inside it must defer)
    std::atomic<bool> destroying{false};   // Guard: prevent concurrent destroy_unit calls
    bool initialized{false};               // AudioUnit has been initialized
    bool started{false};                   // AudioOutputUnitStart succeeded
    statusbar::itc::Published<double> stream_time{0.0};
    std::atomic<uint64_t> total_frames{0};
    Float64 effective_sample_rate{0};                // Actual hardware sample rate
    UInt32 max_frames_per_slice{0};                  // Maximum frames CoreAudio may request (period size)
    UInt32 device_buffer_frames{0};                  // Actual device I/O buffer size (total buffer)
    std::atomic<uint32_t> oversized_slice_count{0};  // Count slices larger than max (device quirk detection)

    // Channel buffers for non-interleaved format - use FLAT buffer
    std::vector<float> input_scratch;  // Flat buffer: channels * maxFrames
    std::vector<float*> channel_ptrs;

    // Pre-allocated AudioBufferList storage to avoid allocation in callback
    std::vector<uint8_t> buffer_list_storage;

    // Non-copyable and non-movable (owns AudioUnit)
    Impl() = default;
    Impl(Impl const&) = delete;
    auto operator=(Impl const&) -> Impl& = delete;
    Impl(Impl&&) = delete;
    auto operator=(Impl&&) -> Impl& = delete;

    // Helper Functions forstart() =====

    /// Configure IO: enable input, disable output
    auto configure_input_io() const -> OSStatus
    {
        UInt32 on = 1, off = 0;
        OSStatus const err =
            AudioUnitSetProperty(audio_unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &on, sizeof(on));
        if (err != noErr) {
            return err;
        }
        return AudioUnitSetProperty(audio_unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &off, sizeof(off));
    }

    /// Query hardware sample rate
    auto query_hardware_sample_rate() -> OSStatus
    {
        Float64 hardware_sr = 0;
        UInt32 sr_size = sizeof(hardware_sr);
        AudioObjectPropertyAddress const sr_addr{
            .mSelector = kAudioDevicePropertyNominalSampleRate,
            .mScope = kAudioObjectPropertyScopeGlobal,
            .mElement = kAudioObjectPropertyElementMain};
        OSStatus const err = AudioObjectGetPropertyData(device_id, &sr_addr, 0, nullptr, &sr_size, &hardware_sr);
        if (err != noErr) {
            return err;
        }
        effective_sample_rate = hardware_sr;
        return noErr;
    }

    /// Configure stream format for input (non-interleaved float32)
    auto configure_input_format() const -> OSStatus
    {
        AudioStreamBasicDescription fmt{};
        fmt.mSampleRate = effective_sample_rate;  // Must match hardware
        fmt.mFormatID = kAudioFormatLinearPCM;
        fmt.mFormatFlags = static_cast<AudioFormatFlags>(
            static_cast<unsigned>(kAudioFormatFlagsNativeFloatPacked) | static_cast<unsigned>(kAudioFormatFlagIsNonInterleaved));
        fmt.mBitsPerChannel = 32;
        fmt.mChannelsPerFrame = config.channels;
        fmt.mBytesPerFrame = 4;
        fmt.mFramesPerPacket = 1;
        fmt.mBytesPerPacket = 4;
        fmt.mReserved = 0;

        // For HAL input: Set format on OUTPUT scope of element 1
        return AudioUnitSetProperty(audio_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &fmt, sizeof(fmt));
    }

    /// Set the input callback
    auto set_input_callback() -> OSStatus
    {
        AURenderCallbackStruct cb{.inputProc = Impl::input_entry, .inputProcRefCon = this};
        return AudioUnitSetProperty(
            audio_unit, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 1, &cb, sizeof(cb));
    }

    /// Initialize AudioUnit and verify format
    auto initialize_and_verify_format() -> OSStatus
    {
        OSStatus const err = AudioUnitInitialize(audio_unit);
        if (err != noErr) {
            return err;
        }
        initialized = true;
        return verify_format_after_initialize();
    }

    /// Re-verify format after initialize, and take the sample rate it
    /// reports
    auto verify_format_after_initialize() -> OSStatus
    {
        AudioStreamBasicDescription final_fmt{};
        UInt32 final_fmt_size = sizeof(final_fmt);
        OSStatus const err = AudioUnitGetProperty(
            audio_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &final_fmt, &final_fmt_size);
        if (err == noErr) {
            if (((final_fmt.mFormatFlags & kAudioFormatFlagIsNonInterleaved) == 0) ||
                (final_fmt.mChannelsPerFrame != config.channels)) {
                return kAudioUnitErr_FormatNotSupported;
            }
            effective_sample_rate = final_fmt.mSampleRate;
        }

        return noErr;
    }

    /// Allocate input buffers for the callback
    auto allocate_input_buffers() -> void
    {
        // Allocate flat scratch buffer
        input_scratch.resize(static_cast<size_t>(config.channels) * max_frames_per_slice);
        channel_ptrs.resize(config.channels);
        for (uint32_t i = 0; i < config.channels; ++i) {
            channel_ptrs[i] = &input_scratch[static_cast<size_t>(i) * max_frames_per_slice];
        }

        // Setup AudioBufferList storage
        size_t const buffer_list_size = sizeof(AudioBufferList) + ((config.channels - 1) * sizeof(AudioBuffer));
        buffer_list_storage.resize(buffer_list_size);

        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        AudioBufferList* buffer_list = reinterpret_cast<AudioBufferList*>(buffer_list_storage.data());
        buffer_list->mNumberBuffers = config.channels;
        for (UInt32 i = 0; i < config.channels; ++i) {
            buffer_list->mBuffers[i].mNumberChannels = 1;
            buffer_list->mBuffers[i].mDataByteSize = max_frames_per_slice * sizeof(float);
            buffer_list->mBuffers[i].mData = &input_scratch[static_cast<size_t>(i) * max_frames_per_slice];
        }
    }

    // Cleanup

    /// Centralized cleanup helper for consistent teardown
    auto destroy_unit() noexcept -> void
    {
        destroy_audio_unit(&audio_unit, &running, &in_callback, &destroying, &initialized, &started, &holder, &cb_rt);
    }

    ~Impl()
    {
        // Ensure audio is stopped and callback has finished before cleanup
        running.store(false, std::memory_order_release);
        destroy_unit();
    }

    /// CoreAudio's entry point: remember which thread renders (stop() from
    /// inside the callback must defer the teardown), then handle the input.
    static auto input_entry(
        void* refcon,
        AudioUnitRenderActionFlags* flags,
        AudioTimeStamp const* timestamp,
        UInt32 bus,
        UInt32 frames,
        AudioBufferList* io_data) -> OSStatus
    {
        static_cast<Impl*>(refcon)->render_thread.mark_current();
        return input_callback(refcon, flags, timestamp, bus, frames, io_data);
    }

    static auto input_callback(
        void* refcon, AudioUnitRenderActionFlags* flags, AudioTimeStamp const* timestamp, UInt32, UInt32 frames, AudioBufferList*)
        -> OSStatus
    {
        auto* self = static_cast<Impl*>(refcon);
        // Always use bus 1 for AUHAL input (matches element 1 configuration)

        // Mark that we're in callback (prevent dispose while executing)
        CallbackGuard const guard{&self->in_callback};

        // Load callback atomically from RT-safe storage
        auto const cb = self->cb_rt.load();

        if ((cb.fn == nullptr) || (!self->running.load(std::memory_order_acquire))) {
            return noErr;
        }
        return self->capture_block(cb, flags, timestamp, frames);
    }

    /// Capture one block and hand it to the user's callback. A sample rate
    /// that is not positive, storage that does not fit the configuration, a
    /// failed render or an error from the callback stops the stream. Runs on
    /// the stream's realtime thread.
    auto capture_block(
        AudioCallbackRT::Callback const& cb, AudioUnitRenderActionFlags* flags, AudioTimeStamp const* timestamp, UInt32 frames)
        -> OSStatus
    {
        // Defensive check: ensure effective_sample_rate is valid
        if (effective_sample_rate <= 0.0) {
            running.store(false, std::memory_order_release);
            return noErr;
        }

        // Bounds check: kAudioUnitProperty_MaximumFramesPerSlice is not a hard guarantee
        // (devices can send larger slices during transitions or with certain configurations).
        // Drop oversized slices and keep running - count them for diagnostics.
        if ((max_frames_per_slice > 0) && (frames > max_frames_per_slice)) {
            oversized_slice_count.fetch_add(1, std::memory_order_relaxed);
            return noErr;  // Drop this buffer, keep stream running
        }

        if (!input_storage_is_sized()) {
            running.store(false, std::memory_order_release);
            return noErr;
        }

        OSStatus const err = pull_input(flags, timestamp, frames);
        if (err != noErr) {
            running.store(false, std::memory_order_release);
            return err;
        }
        return deliver_block(cb, timestamp, frames);
    }

    /// Whether the scratch buffer and the buffer list storage are large
    /// enough for the configured channels
    [[nodiscard]] auto input_storage_is_sized() const -> bool
    {
        // Validate input_scratch buffer is properly sized
        if ((max_frames_per_slice == 0) || (input_scratch.size() < (static_cast<size_t>(config.channels) * max_frames_per_slice))) {
            return false;
        }

        // Validate buffer_list_storage size before dereferencing
        size_t const needed = sizeof(AudioBufferList) + ((config.channels - 1) * sizeof(AudioBuffer));
        return buffer_list_storage.size() >= needed;
    }

    /// The pre-allocated buffer list
    [[nodiscard]] auto input_buffer_list() -> AudioBufferList*
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        return reinterpret_cast<AudioBufferList*>(buffer_list_storage.data());
    }

    /// Pull audio data from the input device into the pre-allocated buffer
    /// list (bus 1 matches the element 1 configuration)
    auto pull_input(AudioUnitRenderActionFlags* flags, AudioTimeStamp const* timestamp, UInt32 frames) -> OSStatus
    {
        // Initialize the buffer list fully each callback
        // (Don't trust mNumberBuffers - just set it every time to avoid initialization race)
        AudioBufferList* const buffer_list = input_buffer_list();
        buffer_list->mNumberBuffers = config.channels;

        // Initialize all buffer fields for this callback
        for (UInt32 i = 0; i < buffer_list->mNumberBuffers; ++i) {
            buffer_list->mBuffers[i].mNumberChannels = 1;
            buffer_list->mBuffers[i].mDataByteSize = frames * sizeof(float);
            buffer_list->mBuffers[i].mData = &input_scratch[static_cast<size_t>(i) * max_frames_per_slice];
        }
        return AudioUnitRender(audio_unit, flags, timestamp, 1, frames, buffer_list);
    }

    /// Update channel_ptrs from the buffer list after AudioUnitRender
    /// (AudioUnitRender may have modified mData pointers)
    auto take_channel_pointers() -> void
    {
        AudioBufferList const* const buffer_list = input_buffer_list();
        for (UInt32 i = 0; i < buffer_list->mNumberBuffers; ++i) {
            channel_ptrs[i] = static_cast<float*>(buffer_list->mBuffers[i].mData);
        }
    }

    /// Hand the pulled block to the user's callback and count it
    auto deliver_block(AudioCallbackRT::Callback const& cb, AudioTimeStamp const* timestamp, UInt32 frames) -> OSStatus
    {
        // Validate channel_ptrs array size matches configuration
        if (channel_ptrs.size() != config.channels) {
            // Unexpected channel_ptrs size - stop stream
            running.store(false, std::memory_order_release);
            return noErr;
        }
        take_channel_pointers();

        // Call user callback via RT-safe function pointer (noexcept, no std::function on RT thread)
        int const result = cb.fn(
            cb.ctx, channel_ptrs.data(), nullptr, frames, stream_time_for_block(timestamp, total_frames, effective_sample_rate));

        // CallbackHolder::thunk catches exceptions and returns -1
        if (result < 0) {
            // Error from callback - stop stream
            running.store(false, std::memory_order_release);
            return noErr;
        }

        // Update stream time to end-of-block time (current time after processing this block)
        publish_block_end(&total_frames, &stream_time, effective_sample_rate, frames);
        return noErr;
    }
};

InputStreamDarwin::InputStreamDarwin(DeviceInfo device, AudioConfig config)
    : impl_(std::make_unique<Impl>())
{
    impl_->device_info = std::move(device);
    impl_->config = config;

    // Find device ID
    impl_->device_id = find_device_by_uid(impl_->device_info.uid);
    if (impl_->device_id == kAudioObjectUnknown) {
        statusbar::throw_or_abort(std::errc::no_such_device, "Device not found: " + impl_->device_info.uid);
    }
}

InputStreamDarwin::~InputStreamDarwin() noexcept = default;

auto InputStreamDarwin::start(AudioCallbackFloat&& callback) -> statusbar::Status
{
    if (impl_->running.load(std::memory_order_acquire)) {
        return failure(AudioError::AlreadyRunning);
    }

    // Clean up any existing AudioUnit from previous start/stop cycle
    impl_->destroy_unit();

    // Reset stream state
    impl_->total_frames.store(0, std::memory_order_relaxed);
    impl_->stream_time.publish(0.0);

    // Stage 1: Create AudioUnit
    if (create_hal_audio_unit(&impl_->audio_unit) != noErr) {
        return failure(AudioError::InitializationFailed);
    }

    // Stage 2: Configure IO (enable input, disable output)
    if (impl_->configure_input_io() != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::InitializationFailed);
    }

    // Stage 3: Set device
    if (set_audio_unit_device(impl_->audio_unit, impl_->device_id) != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::DeviceNotFound);
    }

    // Stage 4: Query hardware sample rate
    if (impl_->query_hardware_sample_rate() != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::HardwareError);
    }

    // Stage 5: Configure buffer sizes (best-effort)
    configure_device_buffer_size(impl_->device_id, impl_->config.buffer_frames);

    // Stage 6: Configure stream format
    if (impl_->configure_input_format() != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::UnsupportedFormat);
    }

    // Stage 7: Set input callback
    if (impl_->set_input_callback() != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::InitializationFailed);
    }

    // Stage 8: Set max frames per slice hint
    set_max_frames_per_slice(impl_->audio_unit, &impl_->max_frames_per_slice, impl_->config.buffer_frames);

    // Stage 9: Initialize and verify format
    if (impl_->initialize_and_verify_format() != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::UnsupportedFormat);
    }

    // Stage 10: Read actual buffer parameters
    read_actual_buffer_parameters(
        impl_->audio_unit,
        impl_->device_id,
        &impl_->max_frames_per_slice,
        &impl_->device_buffer_frames,
        impl_->config.buffer_frames);

    // Stage 11: Allocate input buffers
    impl_->allocate_input_buffers();

    // Stage 12: Setup callback and start
    // Input stream: config.channels input channels, 0 output channels
    setup_audio_callback(&impl_->holder, &impl_->cb_rt, std::move(callback), impl_->config.channels, 0);

    if (start_audio_unit(impl_->audio_unit, &impl_->running, &impl_->started) != noErr) {
        impl_->destroy_unit();
        return failure(AudioError::HardwareError);
    }

    return success();
}

void InputStreamDarwin::stop()
{
    if (!impl_->running.exchange(false, std::memory_order_acq_rel)) {
        return;  // Already stopped
    }

    // Called from the render thread itself (inside the callback): AudioOutputUnitStop
    // would deadlock waiting for the caller, so leave running=false (done above),
    // the callback exits naturally and the destructor does the cleanup. Decided by
    // thread identity, not by in_callback > 0: another thread stopping while a
    // callback is in flight must still destroy the unit, and destroy_audio_unit
    // waits for that callback to return.
    if (stop_must_defer_teardown(impl_->render_thread)) {
        return;
    }

    // Destroy AudioUnit immediately to release device resources
    // (will be recreated on next start() call)
    impl_->destroy_unit();
}

auto InputStreamDarwin::is_running() const noexcept -> bool
{
    return impl_->running.load(std::memory_order_acquire);
}

auto InputStreamDarwin::config() const noexcept -> AudioConfig const&
{
    return impl_->config;
}

auto InputStreamDarwin::stream_time() const noexcept -> double
{
    return impl_->stream_time.load();
}

auto InputStreamDarwin::effective_sample_rate() const noexcept -> double
{
    return impl_->effective_sample_rate;
}

auto InputStreamDarwin::effective_period_frames() const noexcept -> uint32_t
{
    return impl_->max_frames_per_slice;
}

auto InputStreamDarwin::effective_buffer_frames() const noexcept -> uint32_t
{
    return impl_->device_buffer_frames;
}

auto InputStreamDarwin::device() const noexcept -> DeviceInfo const&
{
    return impl_->device_info;
}

// InputStream Factory

auto InputStream::create(std::string_view device_uid, AudioConfig const& config)
    -> statusbar::StatusValue<std::unique_ptr<InputStream>>
{
    auto device_info = DeviceManager::find_device(device_uid, true);
    if (!device_info) {
        return failure(AudioError::DeviceNotFound);
    }

#    if __cpp_exceptions
    try {
#    endif
        return std::make_unique<InputStreamDarwin>(*device_info, config);
#    if __cpp_exceptions
    } catch (...) {
        return failure(AudioError::InitializationFailed);
    }
#    endif
}

}  // namespace statusbar::audio

#endif  // defined(__APPLE__)
