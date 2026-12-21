# statusbar-audio documentation

The `statusbar-audio` package is a set of audio modules built on
`statusbar-core`. Each module is documented in its own overview file;
pick a module to get a two-minute orientation, then dive into its
headers under `statusbar/<module>/`.

## Module overviews

| Module  | Purpose                                                                              | Link                                 |
|---------|--------------------------------------------------------------------------------------|--------------------------------------|
| audio   | Cross-platform low-latency audio I/O — devices, streams, format conversion, BW64 read/write, mock backend. | [AUDIO_MODULE.md](AUDIO_MODULE.md)   |
| audio_pipewire | Audio through PipeWire on Linux — streams behind the audio module's interfaces, and rate-matched playback and capture. Optional. | [AUDIO_PIPEWIRE_MODULE.md](AUDIO_PIPEWIRE_MODULE.md) |
| dsp     | Real-time DSP primitives — biquads, smoothed gain, oscillator, levels, SIMD vec.     | [DSP_MODULE.md](DSP_MODULE.md)       |
| engine  | Tiered real-time DSP graph — Elements driven by a slow control tier via lock-free pipes. | [ENGINE_MODULE.md](ENGINE_MODULE.md) |
| ltc     | SMPTE Linear Timecode generation and playback with an audio-clock servo.             | [LTC_MODULE.md](LTC_MODULE.md)       |
| midi    | MIDI 1.0 messages, stream parser, SMF Type 0/1 read/write, processor pipeline.       | [MIDI_MODULE.md](MIDI_MODULE.md)     |
| osc     | Open Sound Control 1.0 wire-format codec — messages, bundles, typed arguments.       | [OSC_MODULE.md](OSC_MODULE.md)       |

The tools, fuzzers, benchmarks and build options are listed in the
package [README](../README.md). Build options shared by every statusbar
package (sanitizers, coverage, fuzzing, clang-tidy, toolchains) are in
statusbar-core's [docs/BUILD_SYSTEM.md](../../core/docs/BUILD_SYSTEM.md)
(path as in an umbrella checkout). Release notes are in the statusbar
umbrella repository, under `docs/releases/` (`../../docs/releases/` from
this folder in an umbrella checkout).

## History

Older notes kept for the record. They are not maintained and may be wrong
today.

- [history/LTC_DESIGN.md](history/LTC_DESIGN.md) — the May 2026 LTC design plan. Its current parts are folded into [LTC_MODULE.md](LTC_MODULE.md).
