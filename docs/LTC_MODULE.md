[← back to module index](README.md)

# ltc

SMPTE Linear Timecode generation and playback — biphase-mark encoding,
drop-frame and non-drop-frame rates, and an audio-clock servo for keeping
generated samples in sync with an external reference clock.

## Overview

SMPTE 12M Linear Timecode packs HH:MM:SS:FF position into an 80-bit
frame emitted as a biphase-mark (Manchester) audio signal at 80 bits
per video frame. The module produces that signal as PCM `float`
samples at standard audio sample rates, suitable for writing to a file
or feeding an audio output stream.

The module is split into five small headers along the obvious seams:

- `ltc_timecode` — `Timecode` value type, `FrameRate` enum, and
  rate-aware arithmetic including drop-frame skip handling and
  HH:MM:SS:FF / HH:MM:SS;FF parse/format.
- `ltc_frame` — `LTCFrame`, the 80-bit packed wire form (BCD time
  fields, user bits, drop-frame and color flags, parity bit, sync
  word `0x3FFD`).
- `ltc_generator` — `Generator`, which biphase-mark-encodes one
  `LTCFrame` into one frame of samples with configurable SMPTE 12M
  rise/fall time, carrying the fractional sample from frame to frame
  so the stream keeps the exact rate.
- `ltc_servo` — `ServoGenerator`, a continuous-stream wrapper around
  `Generator` that runs a small PI controller and resamples the
  per-frame buffer to compensate for drift between the audio clock and
  an external reference.
- `ltc_playback` — audio-callback adapters that drive either
  `ServoGenerator` (wall-clock-locked) or `Generator` (fixed-duration)
  from an `audio::AudioCallbackParamsFloat` callback.
- `ltc_player` — the two whole playback runs `statusbar-ltc-gen --play`
  makes, on any `audio::OutputStream`: start the stream, report progress
  until done, stop.

All seven SMPTE rates are supported via the `FrameRate` enum: 23.976,
24, 25, 29.97 DF, 29.97 NDF, 30 DF, and 30 NDF. Drop-frame variants
follow the standard rule (skip frames 0 and 1 at the start of each
minute except 0, 10, 20, 30, 40, 50). The `Generator::SampleRate` enum
covers 44.1 kHz, 48 kHz, and 96 kHz.

### Frame length and the 29.97 cadence

An LTC frame is 80 bits, so the bit rate is 80 × the frame rate (2400
bit/s at 30 fps, 2000 at 25) and a bit lasts
`sample_rate / (80 × fps)` samples (`samples_per_bit()`, fractional in
general). A frame lasts `sample_rate / fps` samples, which is often not
a whole number: 1601.6 at 48 kHz / 29.97, 1837.5 at 44.1 kHz / 24.

The generator carries the frame rate as an exact ratio
(`frame_rate_ratio()`: 30000/1001 for 29.97, 24000/1001 for 23.976,
N/1 otherwise) and accumulates the sub-sample remainder from frame to
frame in integer arithmetic. At 48 kHz / 29.97 the frames alternate
between 1601 and 1602 samples, and 30 of them are exactly 48048
samples. So a file or a fixed-timecode stream, which has no servo,
keeps the clock's rate instead of drifting by about 0.9 s an hour.

- `samples_per_frame()` is the longest frame, the exact length rounded
  up. Every frame `generate_frame()` produces is that long or one
  sample shorter, so it is the right size to `reserve()`.
- `samples_for_frames(n)` is the exact total for `n` consecutive frames
  from a fresh generator, `floor(n × sample_rate / fps)`. Use it to size
  a file (the gen tool writes it into the WAV header).
- `reset()` clears both the biphase polarity and the carry. Call it when
  a new, non-contiguous stream starts.

### Rise/fall time

SMPTE 12M limits how fast the signal may switch, to keep high-frequency
content out of shared cables. The generator shapes each transition as a
linear ramp lasting the rise time: 40 µs by default, clamped to
25–250 µs. 25 µs is the fastest edge the standard allows, 250 µs the
slowest.

## Key types

- `FrameRate` — enum of the seven SMPTE rates plus free helpers
  `frames_per_second`, `is_drop_frame`, `actual_frame_rate`,
  `frame_rate_name`, `parse_frame_rate`.
- `Timecode` — `{hours, minutes, seconds, frames, user_bits, rate, color_frame}` with `is_valid`,
  `increment_frame` / `decrement_frame`, `to_frame_count` /
  `from_frame_count`, `to_string` / `from_string`, `from_realtime`, and
  `operator<=>` (compares by frame count).
- `LTCFrame` — immutable 80-bit packed view of a `Timecode`; queried
  via `get_bit(pos)` or `data()` (10-byte array). Encodes BCD time
  fields, user bits, drop-frame and color flags, polarity-correction
  parity bit, and the `0x3FFD` sync word.
- `Generator::SampleRate` — `Rate_44100`, `Rate_48000`, `Rate_96000`.
- `Generator` — turns one `Timecode` into one buffer of biphase-mark
  samples; carries sample-rate, frame-rate, and rise-time
  configuration; exposes `samples_per_frame()`,
  `samples_for_frames()`, `samples_per_bit()` and `reset()`.
- `FrameRateRatio` / `frame_rate_ratio(rate)` — the exact frame rate
  as numerator / denominator, for sample-count arithmetic.
- `ServoGenerator` — continuous-stream variant; owns a `Generator`,
  tracks the current `Timecode`, accepts `update_timing(actual,
  expected)` calls, and emits samples at a slightly adjusted rate via
  fractional-position interpolation.
- `ServoPlaybackState` / `process_servo_callback` and
  `FixedPlaybackState` / `process_fixed_callback` — state structs and
  callbacks that adapt the generator/servo to the `audio` module's
  `AudioCallbackParamsFloat` signature.
- `interpolate_sample(buffer, position)` — linear-interpolation helper
  used by the servo; returns `0.0f` for out-of-range positions.
- `parse_time_offset`, `get_realtime_timestamp`, `LocalTimeInfo` —
  wall-clock helpers used by realtime-clock playback.
- `utc_offset_seconds_at(epoch)` and `local_time_from_epoch(epoch,
  offset)` — the realtime-safe split of local-time conversion. The
  control thread calls `utc_offset_seconds_at` (it uses `localtime_r`)
  and publishes the result; the audio thread derives hours, minutes,
  seconds and milliseconds from the epoch instant arithmetically, with
  no lock and no allocation. `get_local_time_info()` still exists for
  non-realtime callers; it calls `localtime_r`.

## Quick example

```cpp
#include "statusbar/ltc/ltc.hpp"

#include <vector>

using namespace statusbar;

int main()
{
    // 48 kHz audio, 30 fps non-drop, default 40 us rise/fall time.
    ltc::Generator gen{
        ltc::Generator::SampleRate::Rate_48000,
        ltc::FrameRate::Rate_30_NDF};

    ltc::Timecode tc{
        .hours = 1, .minutes = 30, .seconds = 0, .frames = 15,
        .rate = ltc::FrameRate::Rate_30_NDF};

    // Render one video frame (1600 samples at 48 kHz / 30 fps; at
    // 29.97 the length alternates between 1601 and 1602).
    std::vector<float> samples;
    samples.reserve(gen.samples_per_frame());
    gen.generate_frame(tc, samples);

    // Advance to the next frame for the next call.
    tc.increment_frame();
    return samples.empty() ? 1 : 0;
}
```

## Playback runs (`ltc_player`)

`play_with_fixed_timecode(gen, start, total_frames, stream, timing, out)`
plays `total_frames` frames from `start` and returns when they have
played or the stream stops: 0, or 1 if the stream would not start.
`play_with_realtime_clock(options, stream, timing, out)` plays timecode
taken from local time (`ServoPlayerOptions::time_offset` maps a time of
day to 00:00:00:00), servo-locked to the wall clock, for
`options.duration_seconds`; `ServoPlayer` is the same run as an object,
whose `state()` and `generator()` a test can inspect afterwards.

They read no clock and never sleep on their own. `PlayerTiming` hands them
`now` (monotonic time), `wait_for` (the pause between progress reports),
`realtime` (epoch seconds, to refresh the UTC offset) and `local_time`
(for the servo's first timecode); `statusbar-ltc-gen` fills these with
`steady_clock`, `sleep_for`, `get_realtime_timestamp` and
`get_local_time_info`, and a test fills them with synthetic time.
`PlayerOutput` takes the lines: `info` for progress (dropped when `quiet`)
and `error` for errors (never dropped), stdout and stderr by default.

The progress loop runs on the control thread while the audio thread plays,
so it reads only what the audio thread publishes: the frame and sample
counts (atomics), and the timecode and servo phase through
`published_timecode()` and `published_phase`. `current_tc` and the servo
generator are the audio thread's own while the stream runs.

The tests drive these runs on `audio::MockOutputStream` with
`manual_steps` set, which runs the stream's periods on the caller's thread
when it calls `step(n)`: no audio device, no thread, no sleeping. A
functional test plays the fixed runs on the mock's own thread.

## Headers

- `statusbar/ltc/ltc.hpp` — module header; consumers `#include` this. Also exposes a `version` constant.
- `statusbar/ltc/ltc_timecode.hpp` — `FrameRate` enum, `FrameRateRatio` / `frame_rate_ratio()`, `Timecode` struct, rate predicates, parse/format helpers.
- `statusbar/ltc/ltc_frame.hpp` — `LTCFrame`, the 80-bit packed encoding of a `Timecode`.
- `statusbar/ltc/ltc_generator.hpp` — `Generator` (one frame → audio samples) and its `SampleRate` enum.
- `statusbar/ltc/ltc_servo.hpp` — `ServoGenerator` (continuous samples with drift compensation) and the `interpolate_sample` helper.
- `statusbar/ltc/ltc_player.hpp` — `play_with_fixed_timecode`, `ServoPlayer` / `ServoPlayerOptions` / `play_with_realtime_clock`, `PlayerTiming` and `PlayerOutput`.
- `statusbar/ltc/ltc_playback.hpp` — `ServoPlaybackState` / `FixedPlaybackState`, their atomic base classes, `process_servo_callback` / `process_fixed_callback`, and wall-clock helpers (`parse_time_offset`, `get_local_time_info`, `get_realtime_timestamp`, `utc_offset_seconds_at`, `local_time_from_epoch`, `LocalTimeInfo`).

## Dependencies

- **Statusbar modules:** [`audio`](AUDIO_MODULE.md) (`audio::AudioCallbackParamsFloat`, `audio::AudioError` — only via `ltc_playback.hpp`), `core::status` (`Status` / `success` / `failure` returned by the playback callbacks).
- **System / external:** `<array>`, `<atomic>`, `<chrono>`, `<cmath>`, `<compare>`, `<cstdint>`, `<ctime>`, `<expected>`, `<format>`, `<optional>`, `<span>`, `<string>`, `<string_view>`, `<system_error>`, `<vector>` from the C++23 standard library. `localtime_r` (POSIX) / `localtime_s` (Windows) for wall-clock conversion.

## Notes & caveats

- Sample output is always 32-bit `float` in `[-1.0, +1.0]`. No
  integer-PCM mode; convert at the call site if you need one.
- `Generator::generate_frame` clears and refills the caller's
  `std::vector<float>` each call — pre-`reserve(samples_per_frame())`
  and reuse the same vector so the allocation stays put. The
  `push_back` path makes the first call non-RT-safe.
- Frame lengths vary by one sample when `sample_rate / fps` is not
  whole (see "Frame length and the 29.97 cadence"). Do not assume
  every frame is `samples_per_frame()` long; use `samples.size()` or
  `samples_for_frames()`. Fractional bit timing is absorbed inside the
  frame.
- Rise/fall time is clamped to the SMPTE 12M range of 25–250 µs at
  construction; out-of-range arguments are silently clamped.
- Drop-frame rules are encoded in `Timecode::is_drop_frame_skip` and
  applied by `increment_frame` / `decrement_frame` / `to_frame_count` /
  `from_frame_count`. `Timecode::from_string` accepts both `:` and `;`
  as the final separator (the `;` convention indicates drop-frame in
  display form) but validates **format only** — call `is_valid()`
  afterwards to enforce range and drop-skip rules.
- The servo corrects drift by adjusting the **fractional read position**
  through the per-frame sample buffer (linear interpolation via
  `interpolate_sample`), **not** by inserting or dropping whole samples.
  The `phase_adjustment` factor is clamped to `[0.999, 1.001]` (≈ ±0.1 %,
  ≈ ±1000 ppm) — fine for normal audio-vs-wall-clock drift, not for
  large step corrections. `update_timing` is a fixed-gain PI controller
  (`kp = 0.01`, `ki = 0.001`); the integral term accumulates without
  leak, so `reset()` if the timing source becomes unreliable.
- `process_servo_callback` re-pins the timecode to the wall clock at
  most once per second and refills the output buffer from
  `ServoGenerator::get_samples` every callback. It returns
  `failure(AudioError::StreamNotRunning)` once `set_running(false)` is
  called — the audio layer's stop signal.
- **Realtime-safe servo playback.** Use the
  `process_servo_callback(state, epoch, params)` overload on the audio
  thread: it takes local time from `state.utc_offset_seconds` through
  `local_time_from_epoch`, so it never calls `localtime_r`. The older
  overload that takes a `std::tm` is for callers that already have
  local time. Before `start()`, call `state.prepare(max_period_frames)`
  to size the scratch buffer; the callback never grows it. A period
  longer than the prepared size is filled with silence past it and
  counted in `state.short_periods`. Refresh `utc_offset_seconds` from
  the control thread (`utc_offset_seconds_at`) about once a second so a
  daylight-saving change is followed. `statusbar-ltc-gen` prepares for
  four device periods or 4096 frames, whichever is larger.
- For `process_fixed_callback`, `reserve(samples_per_frame())` on
  `FixedPlaybackState::frame_buffer` before `start()` so the
  per-frame `generate_frame` call does not allocate on the audio
  thread.
- `process_fixed_callback` zero-fills the rest of the current callback
  when it runs out of frames and returns
  `failure(AudioError::StreamNotRunning)`; check `is_finished()` to
  distinguish clean completion from a real error.
- `ServoPlaybackState` and `FixedPlaybackState` hold **non-owning**
  pointers to their generator — the state must not outlive it.

## The `statusbar-ltc-gen` tool

`statusbar-ltc-gen` (`ltc_gen_tool.cpp`) writes LTC to a file or plays
it on an audio device. It is installed with the runtime package.

```bash
# 10 s of 30 fps LTC from 01:30:45:15 as raw float at 48 kHz
statusbar-ltc-gen --timecode=01:30:45:15 --rate=48000 --duration=10 --output=ltc.raw

# 25 fps as a WAV file
statusbar-ltc-gen --fps=25 --duration=5 --format=wav --output=ltc.wav

# Play on the default device
statusbar-ltc-gen --fps=25 --duration=10 --play

# Timecode from the system clock, servo-locked; 09:00:00 local = 00:00:00:00
statusbar-ltc-gen --play --realtime-clock --time-offset=09:00:00 --fps=30ndf
```

| Option | Default | Meaning |
|---|---|---|
| `--timecode` | `00:00:00:00` | Start timecode, HH:MM:SS:FF |
| `--fps` | `30ndf` | `23.976`, `24`, `25`, `29.97df`, `29.97`, `30df`, `30ndf` |
| `--rate` | `48000` | `44100`, `48000`, `96000` |
| `--duration` | `10.0` | Seconds to generate |
| `--output` | `ltc_output.raw` | Output file |
| `--format` | `raw` | `raw`: 32-bit float, little-endian, mono. `wav`: 16-bit PCM mono. |
| `--rise-time` | `40.0` | Rise/fall time in µs, 25–250 |
| `--play` | off | Play on an audio device instead of writing a file |
| `--device` | `default` | Audio device name for `--play` |
| `--realtime-clock` | off | Take the timecode from `CLOCK_REALTIME` (needs `--play`) |
| `--time-offset` | none | HH:MM:SS of local time that maps to 00:00:00:00 |
| `--quiet` | off | No generation info |

The standard statusbar config options (`--help`, `--config-load`,
`--config-save` and the others from core's config module) work too, so a
set of options can live in a TOML file. In `--realtime-clock` mode the
status line shows `short_periods`; anything above zero means a device
period was longer than the prepared buffer.

## Further reading

- [`audio`](AUDIO_MODULE.md) — `AudioCallbackParamsFloat`, `AudioError`,
  and the audio-stream callback contract that `ltc_playback` plugs into.
- SMPTE 12M (ST 12-1): Television, Audio and Film — Time and Control
  Code.
- IEC 60461: Time and control code.
- EBU Tech 3097: the EBU time-and-control-code specification.
- [history/LTC_DESIGN.md](history/LTC_DESIGN.md) — the original design
  plan, kept for the record.
