# statusbar-audio

C++23 audio libraries on statusbar-core, in six modules:

- **audio**: device I/O on CoreAudio and ALSA, sample-format conversion,
  ring and presentation-time queues, WAV/RF64/BW64 reading and BW64
  writing, and a mock backend for tests.
- **dsp**: biquads, smoothed gain, oscillator and level math, with NEON and
  AVX vector types.
- **engine**: a tiered real-time processing graph with lock-free parameter
  updates.
- **ltc**: SMPTE timecode generation and playback, with an audio-clock
  servo.
- **midi**: MIDI 1.0 messages, a stream parser, and Standard MIDI Files.
- **osc**: an OSC 1.0 codec.

Build and test: `./local-build.sh` (needs a statusbar-core build in
`../core`; the script configures, builds and runs ctest).

Read next: [docs/README.md](docs/README.md), a page per module.

> Portions of this repository were developed with assistance from Claude,
> an AI model by Anthropic. All reference material used in this process
> came from my own original open source implementations of these audio
> and DSP modules, with Claude assisting in refactoring and in validating
> conformance against the relevant MIDI, Open Sound Control, SMPTE, and
> BW64 specifications. All architectural decisions, final implementations,
> and engineering judgments are my own, and any errors are mine alone.

## Overview

`statusbar-audio` sits on top of `statusbar-core` and reaches from the
hardware up to a real-time processing graph. Each module is its own static
library (`statusbar::audio`, `statusbar::dsp`, `statusbar::engine`,
`statusbar::ltc`, `statusbar::midi`, `statusbar::osc`), all in this one
package. It is aimed at developers building audio applications and devices,
and depends only on `statusbar-core` (plus ALSA on Linux).

## Quick start

```bash
# Local build + unit tests (Clang + libc++ toolchain, applied automatically)
./local-build.sh

# Reproducible Debian .deb in ../deb-output/ (statusbar-core .debs must already be there)
./container-build.sh

# A sanitizer build (one sanitizer per build directory)
./local-build.sh -DENABLE_ASAN=ON
```

## Modules

Per-module overviews live in [`docs/`](docs/README.md):

- [`audio`](docs/AUDIO_MODULE.md) — cross-platform low-latency audio I/O, sample-format conversion, BW64 reading and writing.
- [`dsp`](docs/DSP_MODULE.md) — real-time DSP primitives plus a SIMD vector abstraction (NEON, AVX).
- [`engine`](docs/ENGINE_MODULE.md) — tiered real-time DSP data-flow graph with lock-free parameter updates.
- [`ltc`](docs/LTC_MODULE.md) — SMPTE Linear Timecode generation and playback with an audio-clock servo.
- [`midi`](docs/MIDI_MODULE.md) — MIDI 1.0 messages, stream parser, SMF Type 0/1 read/write, processing pipeline.
- [`osc`](docs/OSC_MODULE.md) — Open Sound Control 1.0 wire-format codec.

## Tools

| Binary | Source | Installed | What it does |
|---|---|---|---|
| `statusbar-audio-tool` | `statusbar/audio/audio_tool.cpp` | yes | Record a device to a raw float file, play a file, or pass input to output through an optional biquad. |
| `statusbar-ltc-gen` | `statusbar/ltc/ltc_gen_tool.cpp` | yes | Write SMPTE LTC to a raw or WAV file, or play it, optionally locked to the system clock. |
| `statusbar-midi-show` | `statusbar/midi/midi_show_tool.cpp` | yes | Print a Standard MIDI File's events as text. |
| `statusbar-midi-copy` | `statusbar/midi/midi_copy_tool.cpp` | yes | Read a MIDI file, run it through the processing pipeline, write it out. |
| `statusbar-audio-tone-tool` | `statusbar/audio/audio_tone_tool.cpp` | no | List devices and play a 2600 Hz test tone on the default output. |
| `statusbar-thread-priority-tool` | `statusbar/audio/thread_priority_tool.cpp` | no | Check which audio thread priority levels work on this machine. |
| `statusbar-audio-input` | `statusbar/audio/audio_input_example.cpp` | no | Minimal audio capture example. |
| `statusbar-dsp-bench` | `statusbar/dsp/dsp_bench_tool.cpp` | no | DSP micro-benchmarks (see below). |
| `statusbar-engine-bench` | `statusbar/engine/engine_bench_tool.cpp` | no | Engine micro-benchmarks (see below). |

The four installed tools take `--help`; their options are on the audio,
LTC and MIDI module pages. The other five take no options.

## Building

This package depends on statusbar-core. Export the packages into one
directory so the trees sit side by side, and build core first:

    statusbar-core -> statusbar-audio

This package then finds core through its **local build tree**; nothing is
installed, so your system stays clean.

**Quick path:** run `./local-build.sh`. It looks for core's build directory
in a sibling checkout (`../statusbar-core/build/` or `../core/build/`),
falls back to `$STATUSBAR_CORE_DIR`, and passes `-Dstatusbar-core_DIR` to
cmake. It takes the toolchain file from `../core/cmake/` (or from an
installed core-dev package). Extra arguments go to cmake configure
(`./local-build.sh -DENABLE_ASAN=ON`). The script echoes its cmake command
with `set -x`, so you can copy the flags into an IDE.

**Manual / IDE configuration:**

```
cmake -S . -B build -G Ninja --toolchain ../core/cmake/toolchain-clang.cmake \
  -Dstatusbar-core_DIR=../core/build
cmake --build build
ctest --test-dir build
```

Use absolute paths if the packages are not siblings. In an IDE, add a
`statusbar-core_DIR` cache entry pointing at core's build directory.

### Build options of this package

| Option | Default | Effect |
|---|---|---|
| `STATUSBAR_ENABLE_ALSA` | `ON` | Linux only. `OFF` builds the audio module without libasound and without the ALSA backend, for slim containers and embedded targets. |
| `STATUSBAR_ENABLE_PIPEWIRE` | `OFF` | Linux only. `ON` builds the `audio_pipewire` module and its tone tool; needs `libpipewire-0.3-dev`, 1.4.0 or later. See [docs/AUDIO_PIPEWIRE_MODULE.md](docs/AUDIO_PIPEWIRE_MODULE.md). |

### Shared build machinery

The toolchain, sanitizer (`ENABLE_ASAN`, `ENABLE_UBSAN`, `ENABLE_TSAN`),
coverage (`ENABLE_COVERAGE`), fuzzing (`ENABLE_FUZZING`) and clang-tidy
options and targets come from statusbar-core's cmake files and work the same
in every statusbar package. They are documented once, in core's
[docs/BUILD_SYSTEM.md](../core/docs/BUILD_SYSTEM.md) (path as in an umbrella
checkout).

## Benchmarks

| Binary | Source | CMake target |
|---|---|---|
| `statusbar-dsp-bench` | `statusbar/dsp/dsp_bench_tool.cpp` | `run-dsp-bench` |
| `statusbar-engine-bench` | `statusbar/engine/engine_bench_tool.cpp` | `run-engine-bench` |

Run via CMake (rebuilds if stale, then executes), or directly after a build:

```
cmake --build build --target run-dsp-bench
cmake --build build --target run-engine-bench
./build/statusbar/dsp/statusbar-dsp-bench
./build/statusbar/engine/statusbar-engine-bench
```

The dsp bench covers biquads, gain, oscillators, and level meters; the
engine bench measures per-cycle and per-leg costs of the engine's Tier 0
elements and Tier 1 producers. Each reports mean / median / std-dev / min /
max / p95 / p99 for every named case.

## Fuzz testing

Four libFuzzer fuzzers cover the parsers that read untrusted bytes:

| Fuzzer | Module | Target |
|---|---|---|
| `midi_file_reader_fuzzer` | midi | Standard MIDI File reader |
| `midi_parser_fuzzer` | midi | byte-at-a-time MIDI stream parser |
| `osc_deserializer_fuzzer` | osc | OSC message and bundle decoder |
| `audio_bw64_reader_fuzzer` | audio | WAV / RF64 / BW64 reader (`parse_bw64()`) |

They build when `ENABLE_FUZZING` is on (the default with Clang on Linux)
and land in their module's build directory, e.g.
`./build/statusbar/midi/midi_parser_fuzzer`. Run one with libFuzzer flags:

```
./build/statusbar/osc/osc_deserializer_fuzzer -max_total_time=60 -max_len=4096
```

Or run them all: `cmake --build build --target fuzz-smoke` runs each fuzzer
once, and `--target fuzz-all` runs a short campaign of each, with its corpus
under `build/fuzz/`. In an umbrella checkout, `../scripts/container-fuzz.sh audio`
runs the campaigns in the Debian build container.

## Installing

```
cmake --install build --prefix <prefix>
```

## Packaging

A standalone build configures CPack (core's
`statusbar_package_cpack_defaults`): TGZ and ZIP archives everywhere, plus
DEB and, when `rpmbuild` is present, RPM on Linux. Run `cpack` in the build
directory. It produces:

- `statusbar-audio`: the installed tools (`statusbar-audio-tool`,
  `statusbar-ltc-gen`, `statusbar-midi-show`, `statusbar-midi-copy`).
- `statusbar-audio-dev` / `-devel`: headers, the static libraries and the
  CMake package config. It depends on `statusbar-core-dev`.

### Reproducible Debian packages

`./container-build.sh` builds this package's `.deb`s inside a Debian
container, with no local toolchain needed. Output lands in `../deb-output/`
(override with `DEB_OUTPUT`); `DEBIAN_VERSION` and `TARGET_PLATFORM` pick
the base image and architecture. On a trixie base the image takes the Linux
UAPI headers (`linux-libc-dev`) from trixie-backports, the same as the other
statusbar packages.

The statusbar-core `.deb`s must already be in `../deb-output/`: run
`./container-build.sh` in a sibling statusbar-core checkout first.

`STATUSBAR_ENABLE_PIPEWIRE=ON ./container-build.sh` builds the packages
with the `audio_pipewire` module. The build installs `libpipewire-0.3-dev`
in its container, and `statusbar-audio-dev` then depends on it; the runtime
package links no PipeWire library either way.
