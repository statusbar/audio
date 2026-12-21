[← back to module index](README.md)

# audio

Cross-platform low-latency audio I/O: device enumeration, input and
output streams, sample-format conversion, lock-free ring and
presentation-time queues for bridging clock domains, WAV / RF64 / BW64
reading and BW64 writing, and a mock backend for tests. Native backends are CoreAudio HAL on
macOS and ALSA on Linux; everything above the backend is shared.

## Overview

The module header pulls in the common types, the device manager, the
abstract `OutputStream` / `InputStream` interfaces, the provider /
factory hooks, the SPSC ring and presentation queues, the BW64 reader,
the sample-format converters, the mock backend, and the timing / config
helpers. The BW64 writer is not in it: include
`statusbar/audio/audio_bw64_writer.hpp` yourself when you write files. The
platform-specific backend header (`audio_device_darwin.hpp` or
`audio_device_linux.hpp`) is selected by `__APPLE__` / `__linux__` and
supplies the concrete stream implementations behind PIMPL pointers.

Three layers cooperate:

1. **Platform backend.** On macOS, `OutputStreamDarwin` / `InputStreamDarwin`
   drive an `AudioUnit` (`kAudioUnitSubType_HALOutput`) through the
   Audio HAL; the callback fires on a CoreAudio real-time thread the
   system manages. On Linux, `OutputStreamLinux` / `InputStreamLinux`
   open an ALSA PCM device (`snd_pcm_*`) and run a dedicated thread
   whose priority follows `AudioConfig::thread_priority`. Both backends
   negotiate hardware parameters in `start()`, so the `effective_*`
   accessors are only meaningful after `start()` and may differ from what
   was requested (before `start()` they report defaults).
2. **Provider abstraction.** `IDeviceProvider` / `IStreamFactory` and the
   RAII `ProviderGuard` exist for dependency injection, but the current
   `OutputStream::create` / `InputStream::create` construct the platform
   backend directly rather than routing through the factory. Tests that
   need to run without hardware instantiate `MockOutputStream` /
   `MockInputStream` directly.
3. **In-callback helpers.** `AudioRing<T>` and `AudioPresentationQueue<T>`
   are SPSC, lock-free, and pre-sized via `std::pmr::memory_resource`
   so the audio thread never allocates. `AudioRing` is FIFO for
   bridging two clock domains; `AudioPresentationQueue` is time-indexed
   for AVB/TSN-style packet streams that arrive out of order with
   presentation timestamps.

Two clocks that are not locked to each other need more than a ring
between them: one runs a few parts per million fast, and the ring
slowly fills or drains. `RateMatchedPlaybackRing` and
`RateMatchedCaptureRing` put an `AudioRing` between a client's thread
and a device's, and a `RateMatchLoop` on the device's side. Once in
each device cycle the device's call answers with the client clock's rate
over the device clock's, as a `realtime::RateOffset`, for the device's
resampler. The rings convert nothing themselves. See "Rate-matched
rings" below.

Sample data is **non-interleaved float32 by default**
(`AudioConfig::non_interleaved = true`, `format = SampleFormat::Float32`).
The callback receives one `InputAudioBuffer<T>` / `OutputAudioBuffer<T>`
per channel, each wrapping a per-channel span; `audio_convert.hpp`
handles conversion to / from `Int16` / `Int32` when hardware needs it.
`AudioCallback<T>` is a `sg14::inplace_function<…, 64>` returning
`Status` — captures larger than 64 bytes won't fit; `failure()` stops
the stream.

## Key types

- `AudioConfig` — sample rate, channel count, sample format, period (`buffer_frames`), interleaving flag, and `ThreadPriority`. Built in `audio_types.hpp`; validated by helpers in `audio_config.hpp`.
- `SampleFormat` / `SampleRate` / `ThreadPriority` — strongly-typed enums for the supported formats (`Float32`, `Int16`, `Int32`), the four standard rates (44.1 / 48 / 96 / 192 kHz), and the three thread-priority levels (`Normal`, `Elevated`, `Realtime`).
- `DeviceInfo` — name, UID, channel counts, supported sample rates, default-input/output flags.
- `InputAudioBuffer<T>` / `OutputAudioBuffer<T>` / `AudioCallbackParams<T>` / `AudioCallback<T>` — per-channel span wrappers, the structured callback parameter pack (`stream_time` included), and the `inplace_function<Status(AudioCallbackParams<T> const&), 64>` callback type. `Float` aliases drop the template parameter.
- `DeviceManager` — static façade for `enumerate_devices()`, `default_input_device()`, `default_output_device()`, `find_device()`.
- `OutputStream` / `InputStream` — abstract stream interfaces with `create()` / `start()` / `stop()` / `is_running()` / `config()` / `stream_time()` / `device()` and `effective_sample_rate()` / `effective_period_frames()` / `effective_buffer_frames()`.
- `IDeviceProvider` / `IStreamFactory` / `ProviderGuard` — pluggable provider interfaces plus an RAII guard for temporarily swapping them.
- `AudioRing<T>` (+ `AudioRingBase`) — SPSC lock-free non-interleaved ring buffer with `push()` / `pop()` / `peek()` / `skip()` / `available_read()` / `available_write()`; storage comes from a `std::pmr::memory_resource`.
- `RateMatchConfig` / `RateMatchPlan` — what a rate match is asked to be (sample rate, channels, target fill, longest device cycle, loop bandwidth, rate limit), and the checked form of it. `RateMatchPlan::make()` answers `AudioError::InvalidConfig` for a value out of range or a loop too fast for the longest cycle; a plan that exists is always usable, and works out the ring's size.
- `RateMatchLoop` — the loop alone: `update(ahead_frames, cycle_frames)` once a device cycle, answering a `realtime::RateOffset`; `rejoin()` after the fill was put back by a jump. Two low-pass poles, then a proportional and integral stage that stops integrating at the rate limit. It reads no clock. `rate_ratio()` gives a `RateOffset` as the ratio a resampler takes.
- `RateMatchedPlaybackRing` / `RateMatchedCaptureRing` (+ `RateMatchedRingBase`) — the rings. Playback: the client's `push()` returns a `Status`, the device's `pop()` returns the rate. Capture: the device's `push()` returns the rate, the client's `pop()` returns a `Status`. `counts()`, `fill()`, `running()` and `rate()` are for any thread.
- `RateMatchCounts` / `RateMatchFill` — starts, underruns, times too full, blocks dropped and blocks refused; and the fill at the low point of the device's cycle (last, lowest, highest) since the last start.
- `AudioPresentationQueue<T>` (+ `AudioPresentationQueueBase`) — SPSC lock-free time-indexed queue. `write()` / `write_sample()` deposit samples at a presentation time, `read()` consumes a window starting at `center_time()` and advances, `peek()` looks without consuming, `read_sample()` reads one slot; missing slots read as zero. Each slot remembers the presentation time of the sample it holds (see the notes below).
- `AudioPresentationQueue<T>::ReadResult` — what `read()` / `peek()` found: `frames_read`, `frames_with_data`, `frames_dropped_racing` (the producer held the slot) and `frames_stale` (the slot held a sample for an earlier time). `frames_read - frames_with_data - frames_dropped_racing - frames_stale` is the count never written.
- `Bw64Writer` — streaming float32 RIFF/WAVE writer with a BWF `bext` chunk; `open()` / `write_samples()` / `close()`.
- `parse_bw64()` / `Bw64Info` / `Bw64Format` / `Bw64Bext` — reader for RIFF WAVE, RF64 and BW64 files held in memory (a `MappedFile`, say): the data chunk's offset, declared and available size and whole frames, the fmt chunk with an EXTENSIBLE SubFormat resolved to `Bw64Sample` (16/24/32-bit PCM, 32-bit float), `bext` field by field, and `chna` / `axml` / `iXML` raw; every view points into the span. `bw64_channel_label()` names a channel from the EXTENSIBLE mask.
- `AudioError` / `AudioErrorCategory` / `audio_error_category()` / `make_error_code()` — error enum registered as `std::is_error_code_enum`.
- `MockDeviceProvider` / `MockOutputStream` / `MockInputStream` / `MockStreamFactory` / `make_mock_device()` / `make_default_mock_provider()` — test doubles that simulate periodic callbacks on their own thread, capture output, optionally inject errors, and feed pre-recorded or generated input (e.g. `generate_sine_wave()`). With `MockConfig::manual_steps` set, `MockOutputStream::start()` runs no thread, and `step(n)` runs up to `n` periods on the caller's thread, stopping early if the stream stops: a unit test can drive a stream on synthetic time. The period whose callback ends the run is not captured, so a test that checks captured output should use a run length the period divides.

## Quick example

```cpp
#include "statusbar/audio/audio.hpp"

#include <atomic>
#include <chrono>
#include <numbers>
#include <print>
#include <thread>

using namespace statusbar;
using namespace statusbar::audio;

int main()
{
    AudioConfig const cfg{
        .sample_rate = SampleRate::Rate_48000,
        .channels = 2,
        .format = SampleFormat::Float32,
        .buffer_frames = 256,
    };

    auto stream_res = OutputStream::create("default", cfg);
    if (!stream_res) {
        std::println(stderr, "create failed: {}", stream_res.error().message());
        return 1;
    }
    auto stream = std::move(*stream_res);

    // Non-interleaved float32; one OutputAudioBuffer per channel.
    double phase = 0.0;
    double const step = 2.0 * std::numbers::pi * 440.0 / 48000.0;
    auto cb = [&phase, step](AudioCallbackParamsFloat const& p) -> Status {
        auto const frames = p.output_buffers[0].sample.size();
        for (size_t i = 0; i < frames; ++i) {
            float const s = static_cast<float>(0.2 * std::sin(phase));
            phase += step;
            for (auto const& ch : p.output_buffers) {
                ch.sample[i] = s;
            }
        }
        return success();  // failure() would stop the stream
    };

    if (auto st = stream->start(std::move(cb)); !st) {
        std::println(stderr, "start failed: {}", st.error().message());
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::seconds{2});
    stream->stop();
}
```

## Headers

- `statusbar/audio/audio.hpp` — module header; consumers `#include` this.
- `statusbar/audio/audio_types.hpp` — `SampleFormat`, `SampleRate`, `ThreadPriority`, `AudioConfig`, `DeviceInfo`, `InputAudioBuffer<T>` / `OutputAudioBuffer<T>`, `AudioCallbackParams<T>`, `AudioCallback<T>`.
- `statusbar/audio/audio_error.hpp` — `AudioError` enum, category, `make_error_code()`.
- `statusbar/audio/audio_config.hpp` — `validate_*` / `clamp_buffer_frames()` / `bytes_per_sample()` / `bytes_per_frame()` plus min/max channel and buffer constants.
- `statusbar/audio/audio_convert.hpp` — `clamp_sample()` plus scalar, span, and pointer converters between float and `s16` / `s32`.
- `statusbar/audio/audio_timing.hpp` — frames-to-time / latency / period helpers and `sample_rates::*` constants.
- `statusbar/audio/audio_device.hpp` — `DeviceManager` static façade for device enumeration / lookup.
- `statusbar/audio/audio_stream.hpp` — `OutputStream` / `InputStream` abstract base classes and `create()` factory entry points.
- `statusbar/audio/audio_provider.hpp` — `IDeviceProvider`, `IStreamFactory`, `get_*` / `set_*` provider hooks, `reset_providers()`, `ProviderGuard`.
- `statusbar/audio/audio_ring.hpp` — `AudioRingBase`, `AudioRing<T>` SPSC FIFO ring buffer.
- `statusbar/audio/audio_rate_match_loop.hpp` — `RateMatchConfig`, `RateMatchPlan`, `RateMatchLoop`, `rate_ratio()`.
- `statusbar/audio/audio_rate_matched_ring.hpp` — `RateMatchedPlaybackRing`, `RateMatchedCaptureRing`, `RateMatchedRingBase`, `RateMatchCounts`, `RateMatchFill`.
- `statusbar/audio/audio_presentation_queue.hpp` — `AudioPresentationQueueBase`, `AudioPresentationQueue<T>` time-indexed SPSC queue.
- `statusbar/audio/audio_bw64_writer.hpp` — `Bw64Writer` (BWF / RIFF WAVE writer with `bext` metadata).
- `statusbar/audio/audio_bw64_reader.hpp` — `parse_bw64()`, `Bw64Info`, `Bw64Format`, `Bw64Bext`, `Bw64Sample`, `Bw64Container`, `bw64_channel_label()`.
- `statusbar/audio/audio_mock.hpp` — `MockDeviceProvider`, `MockOutputStream`, `MockInputStream`, `MockStreamFactory`, `make_mock_device()`, `make_default_mock_provider()`.
- `statusbar/audio/audio_device_darwin.hpp` — macOS backend: `DeviceManagerDarwin`, `OutputStreamDarwin`, `InputStreamDarwin` (included only when `__APPLE__`).
- `statusbar/audio/audio_device_linux.hpp` — Linux backend: `DeviceManagerLinux`, `OutputStreamLinux`, `InputStreamLinux` (included only when `__linux__`).

## Dependencies

- **Statusbar modules:** `status` from `statusbar-core` (`Status` / `StatusValue<T>` thread through `create()` / `start()` / validation / BW64 / convert), `itc` from `statusbar-core` (`itc::Published<double>` exposes `stream_time` from the mock streams), `sg14` from `statusbar-core` (`inplace_function` backs `AudioCallback<T>`), `realtime` from `statusbar-core` (`realtime::RateOffset`, the rate a rate-matched ring answers with); [`dsp`](DSP_MODULE.md), a sibling module in this package (`dsp::lround` in `audio_timing.hpp`, `dsp::zero` in `audio_presentation_queue.hpp`).
- **System / external:**
  - macOS: `AudioUnit.framework`, `AudioToolbox.framework`, `CoreAudio.framework`, `CoreFoundation.framework`.
  - Linux: `libasound2` (ALSA).
  - C++23 standard library: `<atomic>`, `<thread>`, `<span>`, `<memory_resource>`, `<chrono>`, `<system_error>`, `<expected>`, `<cstdio>`, `<numbers>`.

## Notes & caveats

- **Callback is real-time.** On both backends the audio callback runs on a thread that must not block, allocate, take locks, log to stdio, or call APIs that page-fault. `AudioCallback<T>` caps capture state at 64 bytes (`inplace_function<…, 64>`); spilling allocates and will fail to compile-into the slot.
- **Non-interleaved float32 by default.** `AudioConfig::non_interleaved` is `true` and `format` is `SampleFormat::Float32`; the callback receives one `InputAudioBuffer<T>` / `OutputAudioBuffer<T>` per channel, each holding a per-channel `std::span`. Other formats require conversion via `audio_convert.hpp` before / after the callback.
- **`start()` / `stop()` are not thread-safe with each other.** Serialize from one thread (typically the owner). All read-only accessors are safe concurrently. `stop()` is idempotent.
- **Stopping from a control thread while a callback runs.** On macOS, `stop()` decides by thread identity whether it was called from the render thread (`RenderThreadMarker`, `audio_render_thread.hpp`). Only a call from the render thread itself defers the AudioUnit teardown, since stopping there would deadlock; any other thread tears the unit down and waits for the in-flight callback to return.
- **Restart after a self-stop.** A stream that stopped itself (the callback returned `failure()`, or RT priority was denied) can be started again. On Linux the new callback is published only after the old holder is gone (`replace_callback_holder()` in `audio_callback_holder.hpp`), so the restarted stream runs the new callback instead of silence.
- **`effective_*` may differ from `config()`.** Both ALSA and CoreAudio negotiate the actual rate, period, and buffer size with hardware. Use `effective_sample_rate()` / `effective_period_frames()` / `effective_buffer_frames()` after `start()` if any downstream code depends on the real values (they return placeholder defaults before `start()` negotiates).
- **Thread priority is best-effort.** `ThreadPriority::Elevated` tries SCHED_FIFO and silently falls back to normal if the process lacks `CAP_SYS_NICE`; `ThreadPriority::Realtime` requests SCHED_FIFO on the audio thread after `start()` returns; on Linux, if it cannot obtain RT priority the thread stops the stream rather than failing the original `start()` call. On macOS the CoreAudio thread is system-managed.
- **`AudioRing` and `AudioPresentationQueue` are strictly SPSC.** One producer thread for `push()` / `write()`, one consumer for `pop()` / `read()` / `advance()`; `available_*` / `center_time()` / `can_*` are safe from either side. Storage comes from a `std::pmr::memory_resource` — pass an arena-backed one to guarantee no heap activity in the callback. `AudioRing::push` of fewer channels than the ring holds fills the unspecified channels with silence (write_pos advances for all channels, so they would otherwise expose stale wrapped samples). `AudioPresentationQueue::read` zeros each slot as it consumes it, so late / missing samples appear as silence rather than as data from a previous wrap.
- **A presentation-queue slot knows which time it holds.** A producer that read `center_time()` before the consumer advanced it could land a sample for a time the consumer had already passed, into a slot that a time one window later maps to. Each slot now stores the presentation time of its sample, written while the producer owns the slot. The producer re-reads the center after taking a slot and gives it back clean if its time has fallen behind. The consumer treats a full slot whose time is not the one it is reading as never written: it drains it, outputs silence and counts it in `ReadResult::frames_stale`. A producer writing a later time takes over a stale full slot; one writing an earlier time never displaces a newer sample. `write()`, `write_sample()`, `read()`, `peek()`, `read_sample()` and `advance()` all follow these rules.
- **`AudioCallback` return value.** Returning `failure()` from the callback signals the stream to stop. The CoreAudio thread will not call again; the ALSA loop drops out after the current period.
- **Mocks run a real thread.** `MockOutputStream` / `MockInputStream` spawn a `std::thread` that calls the user callback every `callback_frames` worth of simulated time. Install them through `ProviderGuard` so the swap is undone on destruction. `wait_until_stopped()` blocks until the simulation has stopped by itself (`max_callbacks` reached, or the callback asked for the stop), so a test needs no sleep.
- **`parse_bw64()` copies nothing.** The result's views point into the span given and are good for as long as it is. A `data` chunk cut short by the end of the span is not an error: `frames` counts what is there and `complete()` is false, so a file still being written reads as far as it goes; every other chunk must be whole (`AudioError::MalformedFile`). 8-bit PCM, 64-bit float, A-law, mu-law and compressed tags are `AudioError::UnsupportedFormat`.
- **`Bw64Writer` is RIFF, not RF64.** Files larger than 4 GiB are rejected; the RF64 `ds64` extension is not implemented. Samples are channel-interleaved float32 even though stream callbacks are non-interleaved — convert on the way to the writer. `clamp_sample()` maps NaN to `0.0F`; the float-to-int converters rely on it, since propagating NaN through `static_cast<int32_t>` is undefined behaviour.

## Rate-matched rings

The client is whatever makes or takes audio on its own sample clock. The
device is whatever plays or captures it on another, with a resampler
that can be told a ratio. Each ring has one client thread and one device
thread.

```cpp
auto const plan = audio::RateMatchPlan::make(audio::RateMatchConfig{
    .sample_rate_hz = 48'000, .channels = 2, .target_frames = 1024, .max_device_frames = 2048});
audio::RateMatchedPlaybackRing ring{*plan};  // check plan first; it is a StatusValue

// client thread, at each of its ticks
auto const pushed = ring.push(block);        // BufferOverrun: no room, the block was dropped

// device thread, in each cycle
auto const rate = ring.pop(device_block);    // audio, or silence while the ring is not running
resampler.set_ratio(audio::rate_ratio(rate));
```

- **The rate is the client's over the device's.** It is the number of
  ring frames the resampler moves for each device frame, less one: above
  zero when the client's clock is the faster. That holds in both
  directions.
- **The target is the fill at the low point of each device cycle:** just
  after the device's pop in playback, just before its push in capture. A
  frame waits in the ring for the target and, on average, half a device
  cycle more. The target is the margin for a late wake of either thread,
  and it is the longest block the client may move at once.
- **The popping side starts and stops.** It starts when the ring holds
  the target and one device cycle, exactly on the target. With too few
  frames it counts an underrun and stops; with more than twice the target
  at the low point it counts the ring as too full and stops. A stop
  empties the ring, and so does the popping side's first look at it,
  so audio that waited while one side was away is never played. While
  stopped it gives silence.
- **The pushing side never waits.** A block the ring has no room for is
  dropped whole. Such drops are counted only while the other side is
  running.
- **A block is whole or refused.** One buffer for each channel, all of
  one length, at least one frame; a device block no longer than
  `max_device_frames`, a client block no longer than `target_frames`.
  Anything else is counted in `refused` and, on a pop, given silence.
- **The rate learned outlives a stop.** After an underrun the loop begins
  again from the rate it had, not from one.
- **Nothing here waits, locks, allocates after construction, or reads a
  clock.** The ring's samples come from the `std::pmr::memory_resource`
  given to the constructor.
- **How steady it is** depends on how evenly the device's thread wakes.
  In the unit tests' model (6-frame client ticks, 1024-frame device
  cycles at 48 kHz, the default 20 mHz loop) a device that wakes up to
  100 us late is answered within 0.3 ppm of the true rate once the loop
  has settled, about a minute after a start. One that wakes up to 1 ms
  late is answered within 30 ppm, and the fill stays within 60 frames
  of the target. Those are from a model, not from hardware.

## Tools and fuzzer

- `statusbar-audio-tool` (`audio_tool.cpp`, installed) records from an
  input device to a file, plays a file to an output device, or passes
  input through to output with an optional biquad. The file format is
  raw 32-bit float, native endian, non-interleaved. Options: `--mode`
  (`record`, `play`, `passthrough`), `--device`, `--output-device`,
  `--file`, `--sample-rate`, `--channels`, `--buffer-frames`,
  `--ring-frames`, `--duration`, and for passthrough `--filter`
  (`lowpass`, `highpass`, `bandpass`, `notch`, `peak`, `lowshelf`,
  `highshelf`, `gain`), `--cutoff`, `--q`, `--gain-db`. It is also the
  worked example of `AudioRing` between an audio callback and a file
  thread.
- `statusbar-audio-tone-tool` (`audio_tone_tool.cpp`, build tree only)
  lists the devices and plays a 2600 Hz sine at -12 dB on the default
  output until Ctrl-C.
- `statusbar-thread-priority-tool` (`thread_priority_tool.cpp`, build
  tree only) opens a stream at each `ThreadPriority` level and reports
  whether it ran; `Realtime` needs `CAP_SYS_NICE` or root on Linux.
- `statusbar-audio-input` (`audio_input_example.cpp`, build
  tree only) is a minimal `InputStream` capture example.
- `audio_bw64_reader_fuzzer` feeds arbitrary bytes to `parse_bw64()`.

## Further reading

- [LTC_MODULE.md](LTC_MODULE.md) — the timecode generator that plays through this module's streams.
- [AUDIO_PIPEWIRE_MODULE.md](AUDIO_PIPEWIRE_MODULE.md) — PipeWire streams behind this module's interfaces, and the rate-matched rings at work.
