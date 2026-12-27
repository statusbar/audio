// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/audio_pipewire/audio_pipewire_stream.hpp"

#include "statusbar/audio/audio_callback_holder.hpp"
#include "statusbar/audio/audio_error.hpp"
#include "statusbar/audio/audio_server_values.hpp"
#include "statusbar/audio/audio_types.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_scaled_rate.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <utility>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

namespace statusbar::audio {

namespace {

constexpr uint32_t MAX_CHANNELS = SPA_AUDIO_MAX_CHANNELS;
constexpr uint32_t SAMPLE_BYTES = sizeof(float);
constexpr int START_WAIT_SECONDS = 3;
constexpr int64_t RATE_NEVER_GIVEN = std::numeric_limits<int64_t>::min();
constexpr int64_t MOST_DELAY_TICKS = int64_t{1} << 31;
constexpr int64_t NS_PER_SECOND = 1'000'000'000;

/// Linked by the session manager, buffers mapped, and the callback on the realtime data thread.
constexpr auto CONNECT_FLAGS =
    static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS);

/// PipeWire's names for the channels of the usual layouts of up to eight. More channels than
/// that are numbered auxiliary channels.
using Layout = std::array<uint32_t, 8>;
constexpr uint32_t FL = SPA_AUDIO_CHANNEL_FL;
constexpr uint32_t FR = SPA_AUDIO_CHANNEL_FR;
constexpr uint32_t FC = SPA_AUDIO_CHANNEL_FC;
constexpr uint32_t LFE = SPA_AUDIO_CHANNEL_LFE;
constexpr uint32_t RL = SPA_AUDIO_CHANNEL_RL;
constexpr uint32_t RR = SPA_AUDIO_CHANNEL_RR;
constexpr uint32_t RC = SPA_AUDIO_CHANNEL_RC;
constexpr uint32_t SL = SPA_AUDIO_CHANNEL_SL;
constexpr uint32_t SR = SPA_AUDIO_CHANNEL_SR;
constexpr std::array<Layout, 9> LAYOUTS{
    Layout{},
    Layout{SPA_AUDIO_CHANNEL_MONO},
    Layout{FL, FR},
    Layout{FL, FR, LFE},
    Layout{FL, FR, RL, RR},
    Layout{FL, FR, FC, RL, RR},
    Layout{FL, FR, FC, LFE, RL, RR},
    Layout{FL, FR, FC, LFE, RC, SL, SR},
    Layout{FL, FR, FC, LFE, RL, RR, SL, SR}};

[[nodiscard]] auto position_of(uint32_t const channels, uint32_t const index) -> uint32_t
{
    return (channels < LAYOUTS.size()) ? LAYOUTS[channels][index] : (SPA_AUDIO_CHANNEL_AUX0 + index);
}

[[nodiscard]] auto config_allowed(AudioConfig const& config) -> bool
{
    bool const channels_allowed = (config.channels >= 1) && (config.channels <= MAX_CHANNELS);
    bool const format_allowed = (config.format == SampleFormat::Float32) && config.non_interleaved;
    return channels_allowed && format_allowed && (config.buffer_frames >= 1);
}

/// Where PipeWire says the samples it captured lie in a plane.
[[nodiscard]] auto captured_chunk(spa_data const& data) -> PlaneChunk
{
    return PlaneChunk{.maxsize = data.maxsize, .offset = data.chunk->offset, .size = data.chunk->size};
}

/// A whole plane, which is what a playback cycle may fill.
[[nodiscard]] auto whole_plane(spa_data const& data) -> PlaneChunk
{
    return PlaneChunk{.maxsize = data.maxsize, .offset = 0, .size = data.maxsize};
}

/// Holds a thread loop's lock for a scope.
class LoopLock
{
  public:
    explicit LoopLock(pw_thread_loop* const loop)
        : loop_(loop)
    {
        pw_thread_loop_lock(loop_);
    }
    ~LoopLock() { pw_thread_loop_unlock(loop_); }
    LoopLock(LoopLock const&) = delete;
    auto operator=(LoopLock const&) -> LoopLock& = delete;
    LoopLock(LoopLock&&) = delete;
    auto operator=(LoopLock&&) -> LoopLock& = delete;

  private:
    pw_thread_loop* loop_;
};

}  // namespace

/// One stream of either direction: the thread loop, the PipeWire stream and its callbacks.
class PipewireStreamEngine
{
  public:
    enum class Direction : uint8_t
    {
        playback,
        capture
    };

    PipewireStreamEngine(Direction direction, AudioConfig const& config, PipewireStreamOptions options);
    ~PipewireStreamEngine() noexcept;
    PipewireStreamEngine(PipewireStreamEngine const&) = delete;
    auto operator=(PipewireStreamEngine const&) -> PipewireStreamEngine& = delete;
    PipewireStreamEngine(PipewireStreamEngine&&) = delete;
    auto operator=(PipewireStreamEngine&&) -> PipewireStreamEngine& = delete;

    [[nodiscard]] auto start(AudioCallbackFloat&& callback) -> Status;
    void stop() noexcept;

    [[nodiscard]] auto is_running() const noexcept -> bool { return running_.load(); }
    [[nodiscard]] auto config() const noexcept -> AudioConfig const& { return config_; }
    [[nodiscard]] auto device() const noexcept -> DeviceInfo const& { return device_; }
    [[nodiscard]] auto last_error() const noexcept -> AudioError { return last_error_.load(); }
    [[nodiscard]] auto rate_hz() const noexcept -> uint32_t { return static_cast<uint32_t>(config_.sample_rate); }
    [[nodiscard]] auto stream_time() const noexcept -> double;
    [[nodiscard]] auto period_frames() const noexcept -> uint32_t;
    [[nodiscard]] auto buffer_frames() const noexcept -> uint32_t { return buffer_frames_.load(); }
    [[nodiscard]] auto rate_refused() const noexcept -> bool { return rate_refused_.load(); }
    [[nodiscard]] auto timing() const noexcept -> PipewireStreamTiming;
    void set_rate(realtime::RateOffset const rate) noexcept { wanted_rate_.store(rate.scaled()); }

  private:
    [[nodiscard]] auto capture() const noexcept -> bool { return direction_ == Direction::capture; }
    [[nodiscard]] auto open() -> Status;
    [[nodiscard]] auto connect() -> bool;
    [[nodiscard]] auto format_param(std::span<uint8_t> space) const -> spa_pod const*;
    [[nodiscard]] auto wait_until_taken() -> Status;
    [[nodiscard]] auto properties() const -> pw_properties*;
    [[nodiscard]] auto audio_info() const -> spa_audio_info_raw;
    void begin_run() noexcept;
    void fail(AudioError error) noexcept;

    // The data thread's side.
    static void on_process(void* user);
    void process() noexcept;
    [[nodiscard]] auto cycle_frames(pw_buffer const& buffer) const noexcept -> uint32_t;
    [[nodiscard]] auto map(spa_buffer const& buffer, uint32_t frames) noexcept -> uint32_t;
    [[nodiscard]] auto call(uint32_t frames) noexcept -> bool;
    void silence(uint32_t frames) noexcept;
    void give_back(pw_buffer& buffer, uint32_t frames) noexcept;
    static void say_filled(pw_buffer& buffer, uint32_t frames) noexcept;
    void after_cycle(uint32_t frames) noexcept;
    void apply_rate() noexcept;
    void read_time() noexcept;

    // The loop thread's side.
    static void on_state_changed(void* user, pw_stream_state old, pw_stream_state state, char const* error);
    void state_changed(pw_stream_state state) noexcept;

    static pw_stream_events const EVENTS;

    Direction direction_;
    AudioConfig config_;
    PipewireStreamOptions options_;
    DeviceInfo device_;
    AudioCallbackRT slot_;
    std::unique_ptr<CallbackHolder> holder_;
    pw_thread_loop* loop_{nullptr};
    pw_stream* stream_{nullptr};
    bool library_begun_{false};
    std::array<float*, MAX_CHANNELS> channels_{};  ///< data thread: where this cycle's blocks are
    int64_t applied_rate_{RATE_NEVER_GIVEN};       ///< data thread: the rate PipeWire was last given
    std::atomic<int64_t> wanted_rate_{RATE_NEVER_GIVEN};
    std::atomic<bool> rate_refused_{false};
    std::atomic<int> state_{PW_STREAM_STATE_UNCONNECTED};
    std::atomic<bool> running_{false};
    std::atomic<AudioError> last_error_{AudioError::None};
    std::atomic<int64_t> frames_done_{0};
    std::atomic<int64_t> cycle_frames_{0};
    std::atomic<int64_t> graph_delay_ns_{0};
    std::atomic<int64_t> resampler_frames_{0};
    std::atomic<uint32_t> buffer_frames_{0};
};

pw_stream_events const PipewireStreamEngine::EVENTS = [] {
    pw_stream_events events{};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.state_changed = &PipewireStreamEngine::on_state_changed;
    events.process = &PipewireStreamEngine::on_process;
    return events;
}();

PipewireStreamEngine::PipewireStreamEngine(Direction const direction, AudioConfig const& config, PipewireStreamOptions options)
    : direction_(direction)
    , config_(config)
    , options_(std::move(options))
{
    device_.name = options_.target.empty() ? std::string{"default"} : options_.target;
    device_.uid = device_.name;
    device_.max_input_channels = capture() ? config_.channels : 0;
    device_.max_output_channels = capture() ? 0 : config_.channels;
    device_.supported_sample_rates = {rate_hz()};
}

PipewireStreamEngine::~PipewireStreamEngine() noexcept
{
    stop();
    if (library_begun_) {
        pw_deinit();
    }
}

auto PipewireStreamEngine::start(AudioCallbackFloat&& callback) -> Status
{
    if (loop_ != nullptr) {
        return failure(AudioError::AlreadyRunning);
    }
    uint32_t const inputs = capture() ? config_.channels : 0;
    replace_callback_holder(holder_, std::move(callback), slot_, inputs, config_.channels - inputs);
    auto opened = open();
    if (!opened) {
        stop();
    }
    return opened;
}

void PipewireStreamEngine::stop() noexcept
{
    running_.store(false);
    if (loop_ != nullptr) {
        {
            LoopLock const lock{loop_};
            pw_stream* const stream = std::exchange(stream_, nullptr);
            if (stream != nullptr) {
                pw_stream_destroy(stream);
            }
        }
        pw_thread_loop_stop(loop_);
        pw_thread_loop_destroy(loop_);
        loop_ = nullptr;
    }
    holder_.reset();
}

auto PipewireStreamEngine::open() -> Status
{
    if (!std::exchange(library_begun_, true)) {
        pw_init(nullptr, nullptr);
    }
    begin_run();
    loop_ = pw_thread_loop_new("statusbar-audio", nullptr);
    if ((loop_ == nullptr) || (pw_thread_loop_start(loop_) < 0)) {
        return failure(AudioError::InitializationFailed);
    }
    LoopLock const lock{loop_};
    return connect() ? wait_until_taken() : failure(AudioError::InitializationFailed);
}

void PipewireStreamEngine::begin_run() noexcept
{
    applied_rate_ = RATE_NEVER_GIVEN;
    rate_refused_.store(false);
    last_error_.store(AudioError::None);
    frames_done_.store(0);
    cycle_frames_.store(0);
    state_.store(PW_STREAM_STATE_CONNECTING);
}

auto PipewireStreamEngine::connect() -> bool
{
    stream_ = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), options_.node_name.c_str(), properties(), &EVENTS, this);
    if (stream_ == nullptr) {
        return false;
    }
    std::array<uint8_t, 1024> space{};
    spa_pod const* format = format_param(space);
    auto const direction = capture() ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT;
    return pw_stream_connect(stream_, direction, PW_ID_ANY, CONNECT_FLAGS, &format, 1) == 0;
}

auto PipewireStreamEngine::format_param(std::span<uint8_t> const space) const -> spa_pod const*
{
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, space.data(), static_cast<uint32_t>(space.size()));
    spa_audio_info_raw info = audio_info();
    return spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info);
}

auto PipewireStreamEngine::properties() const -> pw_properties*
{
    pw_properties* const props = pw_properties_new(
        PW_KEY_MEDIA_TYPE,
        "Audio",
        PW_KEY_MEDIA_CATEGORY,
        capture() ? "Capture" : "Playback",
        PW_KEY_MEDIA_ROLE,
        options_.role.c_str(),
        PW_KEY_NODE_NAME,
        options_.node_name.c_str(),
        nullptr);
    if (props == nullptr) {
        return nullptr;
    }
    pw_properties_setf(props, PW_KEY_NODE_LATENCY, "%u/%u", config_.buffer_frames, rate_hz());
    if (!options_.target.empty()) {
        // A stream that names its target is linked to that one or to none: with the target away
        // it waits, and runs when the target comes.
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, options_.target.c_str());
        pw_properties_set(props, "node.dont-fallback", "true");
    }
    if (capture() && options_.capture_sink_monitor) {
        pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
    }
    return props;
}

auto PipewireStreamEngine::audio_info() const -> spa_audio_info_raw
{
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32P;
    info.rate = rate_hz();
    info.channels = config_.channels;
    for (uint32_t i = 0; i < config_.channels; ++i) {
        info.position[i] = position_of(config_.channels, i);
    }
    return info;
}

auto PipewireStreamEngine::wait_until_taken() -> Status
{
    // The loop's lock is held; a state change signals the loop.
    while (state_.load() == PW_STREAM_STATE_CONNECTING) {
        if (pw_thread_loop_timed_wait(loop_, START_WAIT_SECONDS) != 0) {
            break;
        }
    }
    int const state = state_.load();
    bool const taken = (state == PW_STREAM_STATE_PAUSED) || (state == PW_STREAM_STATE_STREAMING);
    running_.store(taken);
    return taken ? success() : failure(AudioError::InitializationFailed);
}

void PipewireStreamEngine::fail(AudioError const error) noexcept
{
    last_error_.store(error);
    running_.store(false);
}

void PipewireStreamEngine::on_state_changed(
    void* const user, pw_stream_state const /*old*/, pw_stream_state const state, char const* const /*error*/)
{
    static_cast<PipewireStreamEngine*>(user)->state_changed(state);
}

void PipewireStreamEngine::state_changed(pw_stream_state const state) noexcept
{
    state_.store(state);
    // PipeWire went away, or the stream was refused. A stop() of ours has already put running_
    // down, so this is only what happens to a stream that was running.
    bool const lost = (state == PW_STREAM_STATE_ERROR) || (state == PW_STREAM_STATE_UNCONNECTED);
    if (lost && running_.load()) {
        fail(AudioError::HardwareError);
    }
    pw_thread_loop_signal(loop_, false);
}

void PipewireStreamEngine::on_process(void* const user)
{
    static_cast<PipewireStreamEngine*>(user)->process();
}

void PipewireStreamEngine::process() noexcept
{
    pw_buffer* const buffer = pw_stream_dequeue_buffer(stream_);
    if (buffer == nullptr) {
        return;
    }
    uint32_t const frames = map(*buffer->buffer, cycle_frames(*buffer));
    if (!call(frames)) {
        silence(frames);
    }
    give_back(*buffer, frames);
    after_cycle(frames);
}

auto PipewireStreamEngine::cycle_frames(pw_buffer const& buffer) const noexcept -> uint32_t
{
    if (buffer.buffer->n_datas == 0) {
        return 0;
    }
    spa_data const& first = buffer.buffer->datas[0];
    uint32_t const room = first.maxsize / SAMPLE_BYTES;
    if (capture()) {
        // A chunk that does not lie inside its plane gives the cycle no frames.
        return chunk_frames(captured_chunk(first), SAMPLE_BYTES).value_or(0);
    }
    // What the resampler asks for this cycle; a stream with no suggestion fills the buffer.
    bool const asked = (buffer.requested != 0) && (buffer.requested < room);
    return asked ? static_cast<uint32_t>(buffer.requested) : room;
}

auto PipewireStreamEngine::map(spa_buffer const& buffer, uint32_t const frames) noexcept -> uint32_t
{
    if (buffer.n_datas != config_.channels) {
        return 0;
    }
    for (uint32_t i = 0; i < buffer.n_datas; ++i) {
        spa_data const& data = buffer.datas[i];
        PlaneChunk const chunk = capture() ? captured_chunk(data) : whole_plane(data);
        // Every plane has to hold the cycle's frames: the callback reads or writes that many in each.
        if ((data.data == nullptr) || (!chunk_holds(chunk, frames, SAMPLE_BYTES))) {
            return 0;
        }
        channels_[i] = static_cast<float*>(SPA_PTROFF(data.data, chunk.offset, void));
    }
    buffer_frames_.store(buffer.datas[0].maxsize / SAMPLE_BYTES, std::memory_order_relaxed);
    return frames;
}

auto PipewireStreamEngine::call(uint32_t const frames) noexcept -> bool
{
    auto const callback = slot_.load();
    if ((callback.fn == nullptr) || (frames == 0) || (!running_.load(std::memory_order_relaxed))) {
        return false;
    }
    float const* const* const inputs = capture() ? channels_.data() : nullptr;
    float* const* const outputs = capture() ? nullptr : channels_.data();
    if (callback.fn(callback.ctx, inputs, outputs, frames, stream_time()) != 0) {
        fail(AudioError::CallbackError);
        return false;
    }
    return true;
}

void PipewireStreamEngine::silence(uint32_t const frames) noexcept
{
    if (capture()) {
        return;
    }
    for (uint32_t i = 0; i < config_.channels; ++i) {
        std::fill_n(channels_[i], frames, 0.0F);
    }
}

void PipewireStreamEngine::give_back(pw_buffer& buffer, uint32_t const frames) noexcept
{
    if (!capture()) {
        say_filled(buffer, frames);
    }
    pw_stream_queue_buffer(stream_, &buffer);
}

void PipewireStreamEngine::say_filled(pw_buffer& buffer, uint32_t const frames) noexcept
{
    for (uint32_t i = 0; i < buffer.buffer->n_datas; ++i) {
        spa_chunk* const chunk = buffer.buffer->datas[i].chunk;
        chunk->offset = 0;
        chunk->stride = static_cast<int32_t>(SAMPLE_BYTES);
        chunk->size = frames * SAMPLE_BYTES;
    }
    buffer.size = frames;
}

void PipewireStreamEngine::after_cycle(uint32_t const frames) noexcept
{
    frames_done_.fetch_add(frames, std::memory_order_relaxed);
    cycle_frames_.store(frames, std::memory_order_relaxed);
    apply_rate();
    read_time();
}

void PipewireStreamEngine::apply_rate() noexcept
{
    int64_t const wanted = wanted_rate_.load(std::memory_order_relaxed);
    if (wanted == applied_rate_) {
        return;
    }
    applied_rate_ = wanted;
    // What set_rate() stored came from a RateOffset, so it is in the range of one.
    auto const rate = realtime::RateOffset::from_scaled(static_cast<int32_t>(wanted)).value_or(realtime::RateOffset{});
    double const value = capture() ? pipewire_capture_rate(rate) : pipewire_playback_rate(rate);
    if (pw_stream_set_rate(stream_, value) < 0) {
        rate_refused_.store(true, std::memory_order_relaxed);
    }
}

void PipewireStreamEngine::read_time() noexcept
{
    pw_time time{};
    if (pw_stream_get_time_n(stream_, &time, sizeof(time)) < 0) {
        return;
    }
    if ((time.rate.denom == 0) || (std::abs(time.delay) > MOST_DELAY_TICKS)) {
        return;
    }
    int64_t const delay_ns =
        (time.delay * NS_PER_SECOND * static_cast<int64_t>(time.rate.num)) / static_cast<int64_t>(time.rate.denom);
    graph_delay_ns_.store(delay_ns, std::memory_order_relaxed);
    resampler_frames_.store(static_cast<int64_t>(time.buffered), std::memory_order_relaxed);
}

auto PipewireStreamEngine::stream_time() const noexcept -> double
{
    return static_cast<double>(frames_done_.load(std::memory_order_relaxed)) / static_cast<double>(rate_hz());
}

auto PipewireStreamEngine::period_frames() const noexcept -> uint32_t
{
    return static_cast<uint32_t>(cycle_frames_.load(std::memory_order_relaxed));
}

auto PipewireStreamEngine::timing() const noexcept -> PipewireStreamTiming
{
    return PipewireStreamTiming{
        .graph_delay = realtime::Nanoseconds{graph_delay_ns_.load()},
        .resampler_frames = resampler_frames_.load(),
        .cycle_frames = cycle_frames_.load()};
}

namespace {

using Direction = PipewireStreamEngine::Direction;

[[nodiscard]] auto make_engine(Direction const direction, AudioConfig const& config, PipewireStreamOptions&& options)
    -> StatusValue<std::unique_ptr<PipewireStreamEngine>>
{
    if (!config_allowed(config)) {
        return failure(AudioError::InvalidConfig);
    }
    return std::make_unique<PipewireStreamEngine>(direction, config, std::move(options));
}

}  // namespace

// ---- PipewireOutputStream ----

auto PipewireOutputStream::create(AudioConfig const& config, PipewireStreamOptions options)
    -> StatusValue<std::unique_ptr<PipewireOutputStream>>
{
    auto engine = make_engine(Direction::playback, config, std::move(options));
    if (!engine) {
        return failure(engine.error());
    }
    return std::unique_ptr<PipewireOutputStream>{new PipewireOutputStream{std::move(*engine)}};
}

PipewireOutputStream::PipewireOutputStream(std::unique_ptr<PipewireStreamEngine> engine)
    : engine_(std::move(engine))
{}

PipewireOutputStream::~PipewireOutputStream() noexcept = default;

auto PipewireOutputStream::start(AudioCallbackFloat&& callback) -> Status
{
    return engine_->start(std::move(callback));
}
void PipewireOutputStream::stop()
{
    engine_->stop();
}
auto PipewireOutputStream::is_running() const noexcept -> bool
{
    return engine_->is_running();
}
auto PipewireOutputStream::config() const noexcept -> AudioConfig const&
{
    return engine_->config();
}
auto PipewireOutputStream::stream_time() const noexcept -> double
{
    return engine_->stream_time();
}
auto PipewireOutputStream::effective_sample_rate() const noexcept -> double
{
    return static_cast<double>(engine_->rate_hz());
}
auto PipewireOutputStream::effective_period_frames() const noexcept -> uint32_t
{
    return engine_->period_frames();
}
auto PipewireOutputStream::effective_buffer_frames() const noexcept -> uint32_t
{
    return engine_->buffer_frames();
}
auto PipewireOutputStream::device() const noexcept -> DeviceInfo const&
{
    return engine_->device();
}
auto PipewireOutputStream::last_error() const noexcept -> AudioError
{
    return engine_->last_error();
}
void PipewireOutputStream::set_rate(realtime::RateOffset const stream_over_graph) noexcept
{
    engine_->set_rate(stream_over_graph);
}
auto PipewireOutputStream::rate_refused() const noexcept -> bool
{
    return engine_->rate_refused();
}
auto PipewireOutputStream::timing() const noexcept -> PipewireStreamTiming
{
    return engine_->timing();
}

// ---- PipewireInputStream ----

auto PipewireInputStream::create(AudioConfig const& config, PipewireStreamOptions options)
    -> StatusValue<std::unique_ptr<PipewireInputStream>>
{
    auto engine = make_engine(Direction::capture, config, std::move(options));
    if (!engine) {
        return failure(engine.error());
    }
    return std::unique_ptr<PipewireInputStream>{new PipewireInputStream{std::move(*engine)}};
}

PipewireInputStream::PipewireInputStream(std::unique_ptr<PipewireStreamEngine> engine)
    : engine_(std::move(engine))
{}

PipewireInputStream::~PipewireInputStream() noexcept = default;

auto PipewireInputStream::start(AudioCallbackFloat&& callback) -> Status
{
    return engine_->start(std::move(callback));
}
void PipewireInputStream::stop()
{
    engine_->stop();
}
auto PipewireInputStream::is_running() const noexcept -> bool
{
    return engine_->is_running();
}
auto PipewireInputStream::config() const noexcept -> AudioConfig const&
{
    return engine_->config();
}
auto PipewireInputStream::stream_time() const noexcept -> double
{
    return engine_->stream_time();
}
auto PipewireInputStream::effective_sample_rate() const noexcept -> double
{
    return static_cast<double>(engine_->rate_hz());
}
auto PipewireInputStream::effective_period_frames() const noexcept -> uint32_t
{
    return engine_->period_frames();
}
auto PipewireInputStream::effective_buffer_frames() const noexcept -> uint32_t
{
    return engine_->buffer_frames();
}
auto PipewireInputStream::device() const noexcept -> DeviceInfo const&
{
    return engine_->device();
}
auto PipewireInputStream::last_error() const noexcept -> AudioError
{
    return engine_->last_error();
}
void PipewireInputStream::set_rate(realtime::RateOffset const stream_over_graph) noexcept
{
    engine_->set_rate(stream_over_graph);
}
auto PipewireInputStream::rate_refused() const noexcept -> bool
{
    return engine_->rate_refused();
}
auto PipewireInputStream::timing() const noexcept -> PipewireStreamTiming
{
    return engine_->timing();
}

}  // namespace statusbar::audio
