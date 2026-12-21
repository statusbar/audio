# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT

# Audio through PipeWire. Built only with STATUSBAR_ENABLE_PIPEWIRE=ON; the base
# audio module has no PipeWire dependency. pw_stream_set_rate(), which the
# rate-matched streams steer the resampler with, is in PipeWire 1.4.0 and later.
find_package(PkgConfig REQUIRED)
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3>=1.4.0)

statusbar_add_module(
  NAME
  audio_pipewire
  SOURCES
  audio_pipewire_rate_matched.cpp
  audio_pipewire_stream.cpp
  DEPS
  statusbar-audio
  statusbar::status
  statusbar::itc
  statusbar::realtime
  PRIVATE_DEPS
  PkgConfig::PIPEWIRE
  TESTS
  audio_pipewire_stream_test.cpp)

add_executable(audio_pipewire_tone_tool audio_pipewire_tone_tool.cpp)
target_link_libraries(audio_pipewire_tone_tool PRIVATE statusbar
                                                       statusbar-audio_pipewire)
set_target_properties(audio_pipewire_tone_tool
                      PROPERTIES OUTPUT_NAME statusbar-audio-pipewire-tone)
