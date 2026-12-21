// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/audio_pipewire/audio_pipewire_rate_matched.hpp"

#include "statusbar/audio/audio_error.hpp"
#include "statusbar/audio/audio_rate_match_loop.hpp"
#include "statusbar/audio/audio_types.hpp"
#include "statusbar/audio_pipewire/audio_pipewire_stream.hpp"
#include "statusbar/status/status.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

namespace statusbar::audio {

namespace {

[[nodiscard]] auto sample_rate_of(int32_t const hz) -> std::optional<SampleRate>
{
    for (auto const rate : {SampleRate::Rate_44100, SampleRate::Rate_48000, SampleRate::Rate_96000, SampleRate::Rate_192000}) {
        if (static_cast<int32_t>(rate) == hz) {
            return rate;
        }
    }
    return std::nullopt;
}

/// The plan of a configuration and the stream configuration that goes with it.
struct Checked
{
    RateMatchPlan plan;
    AudioConfig audio;
};

[[nodiscard]] auto check(PipewireRateMatchedConfig const& config) -> StatusValue<Checked>
{
    auto plan = RateMatchPlan::make(config.match);
    auto const rate = sample_rate_of(config.match.sample_rate_hz);
    if ((!plan) || (!rate)) {
        return failure(AudioError::InvalidConfig);
    }
    AudioConfig const audio{
        .sample_rate = *rate, .channels = static_cast<uint32_t>(config.match.channels), .buffer_frames = config.cycle_frames};
    return Checked{.plan = *plan, .audio = audio};
}

}  // namespace

auto PipewirePlayback::create(PipewireRateMatchedConfig const& config) -> StatusValue<std::unique_ptr<PipewirePlayback>>
{
    auto const checked = check(config);
    if (!checked) {
        return failure(checked.error());
    }
    auto stream = PipewireOutputStream::create(checked->audio, config.stream);
    if (!stream) {
        return failure(stream.error());
    }
    return std::unique_ptr<PipewirePlayback>{new PipewirePlayback{checked->plan, std::move(*stream)}};
}

PipewirePlayback::PipewirePlayback(RateMatchPlan const& plan, std::unique_ptr<PipewireOutputStream> stream)
    : ring_(plan)
    , stream_(std::move(stream))
{}

auto PipewirePlayback::start() -> Status
{
    return stream_->start([this](AudioCallbackParamsFloat const& params) -> Status {
        stream_->set_rate(ring_.pop(params.output_buffers));
        return success();
    });
}

void PipewirePlayback::stop()
{
    stream_->stop();
}

auto PipewireCapture::create(PipewireRateMatchedConfig const& config) -> StatusValue<std::unique_ptr<PipewireCapture>>
{
    auto const checked = check(config);
    if (!checked) {
        return failure(checked.error());
    }
    auto stream = PipewireInputStream::create(checked->audio, config.stream);
    if (!stream) {
        return failure(stream.error());
    }
    return std::unique_ptr<PipewireCapture>{new PipewireCapture{checked->plan, std::move(*stream)}};
}

PipewireCapture::PipewireCapture(RateMatchPlan const& plan, std::unique_ptr<PipewireInputStream> stream)
    : ring_(plan)
    , stream_(std::move(stream))
{}

auto PipewireCapture::start() -> Status
{
    return stream_->start([this](AudioCallbackParamsFloat const& params) -> Status {
        stream_->set_rate(ring_.push(params.input_buffers));
        return success();
    });
}

void PipewireCapture::stop()
{
    stream_->stop();
}

}  // namespace statusbar::audio
