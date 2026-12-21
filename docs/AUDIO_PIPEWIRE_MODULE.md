[← back to module index](README.md)

# audio_pipewire

Audio to and from PipeWire on Linux: playback and capture streams behind
the audio module's `OutputStream` and `InputStream`, and rate-matched
playback and capture for a client that runs on its own sample clock.

Built only with `-DSTATUSBAR_ENABLE_PIPEWIRE=ON`, which is off by default.
It needs the PipeWire client library and headers (`libpipewire-0.3-dev` on
Debian), version 1.4.0 or later. The audio module itself has no PipeWire
dependency.

## Overview

A stream here is an ordinary client of the PipeWire graph. The session
manager links it to a sink or a source, and whatever clocks that device
clocks the graph and so the stream's callback. The callback runs on
PipeWire's realtime data thread, once in each graph cycle, with planar
32-bit float blocks.

Two layers:

1. **Streams.** `PipewireOutputStream` and `PipewireInputStream` are an
   `OutputStream` and an `InputStream`: `start()` with a callback, `stop()`,
   and the usual accessors. Code written against those interfaces plays
   through PipeWire unchanged.
2. **Rate-matched streams.** `PipewirePlayback` and `PipewireCapture` put a
   rate-matched ring (see [AUDIO_MODULE.md](AUDIO_MODULE.md), "Rate-matched
   rings") between a client thread and a stream. The client pushes or pops
   blocks at its own pace and never waits. The ring measures the two
   clocks against each other, and the stream's resampler, which is
   PipeWire's, is steered so the ring holds its fill.

PipeWire's C headers stay inside one source file.

## Key types

- `PipewireStreamOptions` — the stream's `node.name`, the sink or source to link to (empty for the default one), its `media.role`, and for a capture stream whether it records what a sink plays in place of a source.
- `PipewireOutputStream` / `PipewireInputStream` — the streams. `create()` checks the configuration and connects nothing; `start()` connects and waits, a few seconds at most, until PipeWire has taken the stream. Beyond the interfaces: `set_rate()`, `rate_refused()` and `timing()`.
- `PipewireStreamTiming` — what PipeWire last reported: the delay between the stream and the device, the frames held in the stream's resampler, and the frames moved in the last cycle.
- `PipewireRateMatchedConfig` — a `RateMatchConfig` for the ring, the graph cycle asked for, and the stream's options.
- `PipewirePlayback` — `push()` on the client's thread; `ring()` for the counts, the fill and the rate found; `stream()` for the timing.
- `PipewireCapture` — the same with `pop()`.
- `pipewire_playback_rate()` / `pipewire_capture_rate()` — the number PipeWire's rate call takes for a stream of each direction.

## Quick example

```cpp
#include "statusbar/audio_pipewire/audio_pipewire.hpp"

using namespace statusbar::audio;

PipewireRateMatchedConfig config;
config.match.channels = 2;
config.stream.node_name = "my-player";

auto playback = PipewirePlayback::create(config);   // StatusValue: check it
if (auto started = (*playback)->start(); !started) {
    return started.error();                          // no PipeWire to reach
}

// the client's own thread, at each of its ticks
auto const pushed = (*playback)->push(block);        // never waits

// any thread
auto const counts = (*playback)->ring().counts();    // starts, underruns, ...
auto const rate = (*playback)->ring().rate();        // client clock over the sink's
```

## Notes & caveats

- **What of `AudioConfig` is used.** `format` is `Float32` and `non_interleaved` is true; anything else is refused with `AudioError::InvalidConfig`. One to 64 channels. `buffer_frames` asks for a graph cycle of that length (`node.latency`) and PipeWire decides. `thread_priority` is not used: PipeWire gives its data thread its priority.
- **Channel names.** Up to eight channels take PipeWire's names for the usual layouts (stereo, 5.1 and 7.1 among them), so PipeWire mixes them up or down to what the device has. More than eight are numbered auxiliary channels.
- **The rate.** `set_rate()` takes the stream's frames for each frame of the graph, less one, as a `realtime::RateOffset`. Any thread may call it, the callback too, and it takes effect in the stream's next cycle. Until the first call the stream has no resampler of its own; from then on PipeWire's adaptive resampler is in the path and holds about 28 frames. An ordinary stream at the graph's own rate takes a rate with no special property (checked on PipeWire 1.6).
- **A named target is that target or none.** A stream whose options name a sink or a source is linked to that one only (`node.dont-fallback`). While the target is away, `start()` succeeds and the callback is not called; it begins when the target comes. A sink that is a filter in front of the real device may not be linkable by name; leave the target empty to follow the default.
- **`start()` waits and `stop()` joins.** Call neither from the callback, and neither from a realtime thread.
- **A callback that fails** stops the audio and not the stream's node: `is_running()` turns false, `last_error()` says `CallbackError`, playback goes silent, and `stop()` then `start()` runs it again.
- **PipeWire going away** is meant to turn `is_running()` false with `HardwareError`; that has not been tried against a PipeWire that stops. Nothing reconnects by itself.
- **A change in the graph** (another stream joining or leaving, the cycle length changing) can step the timing of the streams already there. A rate-matched ring shows it as a dip or a rise in its fill, which the loop takes back at no more than its rate limit: at the default 500 ppm, 24 frames a second. On one laptop the steps seen were from a quarter to a little over half of a 1024-frame cycle, so a ring with the default 1024-frame target rode through them. A step larger than the target is an underrun and a new start.
- **The first cycle after the first `set_rate()`** is followed at once by a short one of about 28 frames, which fills the resampler.
- **The delay reported** stops at the device. A converter or a display after it adds its own, which PipeWire does not know unless it is configured.
- **libpipewire allocates on its own threads** while a stream runs.

## Tools

- `statusbar-audio-pipewire-tone` (`audio_pipewire_tone_tool.cpp`, build
  tree only) plays a sine through a `PipewirePlayback` from a client
  thread whose sample clock is off from `CLOCK_MONOTONIC` by a chosen
  amount, and prints once a second what the ring measures. Options:
  `--ppm`, `--seconds`, `--frequency`, `--level-db`, `--channels`,
  `--block-frames`, `--target`. A steady tone, a rate that settles near
  the offset given, and no underruns show the rate match at work.

## Tests

The unit tests need no PipeWire: they check what a stream refuses to be,
what a stream that was never started reports, and the rate numbers. There
is no automated test against a running PipeWire yet.

## Headers

- `statusbar/audio_pipewire/audio_pipewire.hpp` — module header.
- `statusbar/audio_pipewire/audio_pipewire_stream.hpp` — `PipewireOutputStream`, `PipewireInputStream`, `PipewireStreamOptions`, `PipewireStreamTiming`, the two rate functions.
- `statusbar/audio_pipewire/audio_pipewire_rate_matched.hpp` — `PipewirePlayback`, `PipewireCapture`, `PipewireRateMatchedConfig`.

## Dependencies

- **Statusbar modules:** [`audio`](AUDIO_MODULE.md) (the stream interfaces, the callback holder, the rate-matched rings); `status`, `itc` and `realtime` from `statusbar-core`.
- **System:** `libpipewire-0.3`, 1.4.0 or later, found with pkg-config.
