// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/midi/midi_file_reader.hpp"

#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/midi/midi_detail.hpp"
#include "statusbar/midi/midi_error.hpp"
#include "statusbar/midi/midi_meta.hpp"
#include "statusbar/midi/midi_types.hpp"
#include "statusbar/safe_arith/safe_arith.hpp"
#include "statusbar/status/status.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace statusbar::midi {

namespace {

// SMF multi-byte fields are big-endian; ieee::doublet_t / quadlet_t convert to
// host on read, span_load fills their bytes. Bounds are checked first (span_load
// asserts on a short span).
/// Whether @p count bytes from @p offset end at or before @p end. No sum is
/// formed: a count read from the file can be anything up to 2^32 - 1.
auto has_bytes(size_t offset, size_t count, size_t end) -> bool
{
    return (offset <= end) && (count <= (end - offset));
}

auto read_u16(std::span<uint8_t const> data, size_t& offset) -> StatusValue<uint16_t>
{
    if (!has_bytes(offset, 2, data.size())) {
        return failure(MidiError::unexpected_eof);
    }
    statusbar::ieee::doublet_t d{};
    span_load(d, data.subspan(offset, 2));
    offset += 2;
    return static_cast<uint16_t>(d);
}

auto read_u32(std::span<uint8_t const> data, size_t& offset) -> StatusValue<uint32_t>
{
    if (!has_bytes(offset, 4, data.size())) {
        return failure(MidiError::unexpected_eof);
    }
    statusbar::ieee::quadlet_t q{};
    span_load(q, data.subspan(offset, 4));
    offset += 4;
    return static_cast<uint32_t>(q);
}

/// Read a variable-length quantity that counts an event's body, then the
/// body, and step past both. Reports the error and gives nothing when the
/// quantity is malformed or the body runs past the track's end.
auto read_event_body(std::span<uint8_t const> data, size_t& offset, size_t track_end_offset, auto const& on_error)
    -> std::optional<std::span<uint8_t const>>
{
    auto const len = detail::read_vlq(data, offset);
    if (!len.has_value()) {
        on_error(MidiError::invalid_vlq);
        return std::nullopt;
    }
    if (!has_bytes(offset, len.value(), track_end_offset)) {
        on_error(MidiError::unexpected_eof);
        return std::nullopt;
    }
    auto const body = data.subspan(offset, len.value());
    offset += len.value();
    return body;
}

/// Deliver a meta event, and after an end-of-track event the track's end.
auto deliver_meta_event(MidiTick abs_time, int trk, MetaEvent const& ev, auto const& on_meta, auto const& on_track_end) -> void
{
    on_meta(abs_time, ev);
    if (ev.type == meta::end_of_track) {
        on_track_end(abs_time, trk);
    }
}

// Track-event handlers. Caller has already advanced `offset` past the
// status byte for meta / sysex; channel-message handles both fresh
// status and running-status forms itself. Each returns true to continue
// the track loop, false when a fatal parse error has been reported and
// the caller should break out.

auto handle_meta_event(
    std::span<uint8_t const> data,
    size_t& offset,
    size_t track_end_offset,
    MidiTick abs_time,
    int trk,
    auto const& on_meta,
    auto const& on_track_end,
    auto const& on_error) -> bool
{
    if (offset >= track_end_offset) {
        on_error(MidiError::unexpected_eof);
        return false;
    }
    auto const meta_type = data[offset++];
    auto const meta_data = read_event_body(data, offset, track_end_offset, on_error);
    if (!meta_data.has_value()) {
        return false;
    }
    deliver_meta_event(abs_time, trk, MetaEvent{.type = meta_type, .data = *meta_data}, on_meta, on_track_end);
    return true;
}

auto handle_sysex_event(
    std::span<uint8_t const> data,
    size_t& offset,
    size_t track_end_offset,
    MidiTick abs_time,
    uint8_t event_byte,
    auto const& on_sysex,
    auto const& on_error) -> bool
{
    auto const body = read_event_body(data, offset, track_end_offset, on_error);
    if (!body.has_value()) {
        return false;
    }
    on_sysex(abs_time, SysexEvent{.status = event_byte, .body = *body});
    return true;
}

/// Deliver a channel message once its data bytes are known to be 7-bit. A
/// data byte with the top bit set is a status byte out of place; consumers
/// such as MidiMatrix index 128-entry tables by note and controller number.
auto emit_channel_message(MidiTick abs_time, uint8_t status, uint8_t d1, uint8_t d2, auto const& on_message, auto const& on_error)
    -> bool
{
    if ((d1 >= 0x80) || (d2 >= 0x80)) {
        on_error(MidiError::unexpected_byte);
        return false;
    }
    on_message(abs_time, MidiMessage(status, d1, d2));
    return true;
}

/// Take the data bytes a fresh status byte announces, zero for each one it
/// does not carry, and step past them.
auto take_data_bytes(std::span<uint8_t const> data, size_t& offset, int count, uint8_t& d1, uint8_t& d2) -> void
{
    d1 = count >= 1 ? data[offset] : 0;
    d2 = count >= 2 ? data[offset + 1] : 0;
    offset += count;
}

auto handle_channel_message(
    std::span<uint8_t const> data,
    size_t& offset,
    size_t track_end_offset,
    MidiTick abs_time,
    uint8_t event_byte,
    uint8_t& running_status,
    auto const& on_message,
    auto const& on_error) -> bool
{
    uint8_t status = running_status;
    uint8_t d1 = 0;
    uint8_t d2 = 0;
    if (event_byte >= 0x80) {
        status = event_byte;
        ++offset;
        auto const count = data_byte_count(event_byte);
        if ((count < 0) || ((offset + count) > track_end_offset)) {
            on_error(MidiError::unexpected_eof);
            return false;
        }
        take_data_bytes(data, offset, count, d1, d2);
        // Channel-voice status (0x80-0xEF) enables running status; a
        // system-common status (0xF1-0xF6) cancels it per the MIDI spec.
        running_status = event_byte < 0xF0 ? event_byte : 0;
    } else {
        if (running_status == 0) {
            on_error(MidiError::invalid_status);
            return false;
        }
        auto const count = data_byte_count(running_status);
        d1 = event_byte;
        if (count >= 2) {
            if ((offset + 1) >= track_end_offset) {
                on_error(MidiError::unexpected_eof);
                return false;
            }
            d2 = data[offset + 1];
            offset += 2;
        } else {
            offset += 1;
        }
    }
    return emit_channel_message(abs_time, status, d1, d2, on_message, on_error);
}

/// The callbacks of a read, with a function that does nothing in place of
/// each one the caller left empty.
auto with_defaults(MidiFileCallbacks const& cb) -> MidiFileCallbacks
{
    return MidiFileCallbacks{
        .on_header = cb.on_header ? cb.on_header : decltype(cb.on_header){[](int, int, int) {}},
        .on_track_start = cb.on_track_start ? cb.on_track_start : decltype(cb.on_track_start){[](int) {}},
        .on_track_end = cb.on_track_end ? cb.on_track_end : decltype(cb.on_track_end){[](MidiTick, int) {}},
        .on_message = cb.on_message ? cb.on_message : decltype(cb.on_message){[](MidiTick, MidiMessage const&) {}},
        .on_sysex = cb.on_sysex ? cb.on_sysex : decltype(cb.on_sysex){[](MidiTick, SysexEvent const&) {}},
        .on_meta = cb.on_meta ? cb.on_meta : decltype(cb.on_meta){[](MidiTick, MetaEvent const&) {}},
        .on_error = cb.on_error ? cb.on_error : decltype(cb.on_error){[](MidiError) {}}};
}

/// Read a four-byte chunk id and check that it is the expected one.
auto expect_chunk_id(std::span<uint8_t const> data, size_t& offset, uint32_t expected, MidiError mismatch) -> Status
{
    auto const id = read_u32(data, offset);
    if (!id.has_value()) {
        return failure(MidiError::unexpected_eof);
    }
    if (id.value() != expected) {
        return failure(mismatch);
    }
    return success();
}

/// Read the MThd chunk's id and its length, which covers at least the six
/// bytes of the chunk's three fields.
auto read_mthd_length(std::span<uint8_t const> data, size_t& offset) -> StatusValue<uint32_t>
{
    auto const id = expect_chunk_id(data, offset, 0x4D546864u, MidiError::invalid_header);
    if (!id.has_value()) {
        return failure(id.error());
    }
    auto const mthd_len = read_u32(data, offset);
    if (!mthd_len.has_value()) {
        return failure(MidiError::unexpected_eof);
    }
    if (mthd_len.value() < 6) {
        return failure(MidiError::invalid_header);
    }
    return mthd_len.value();
}

/// The three fields of an MThd chunk.
struct MthdFields
{
    uint16_t format;
    uint16_t ntrks;
    uint16_t division;
};

/// Read one two-byte field of an MThd chunk into @p field; false when the
/// data ends before it.
auto read_mthd_field(std::span<uint8_t const> data, size_t& offset, uint16_t& field) -> bool
{
    auto const value = read_u16(data, offset);
    if (!value.has_value()) {
        return false;
    }
    field = value.value();
    return true;
}

/// Read the three two-byte fields of an MThd chunk.
auto read_mthd_fields(std::span<uint8_t const> data, size_t& offset) -> StatusValue<MthdFields>
{
    MthdFields fields{};
    if (!read_mthd_field(data, offset, fields.format)) {
        return failure(MidiError::unexpected_eof);
    }
    if (!read_mthd_field(data, offset, fields.ntrks)) {
        return failure(MidiError::unexpected_eof);
    }
    if (!read_mthd_field(data, offset, fields.division)) {
        return failure(MidiError::unexpected_eof);
    }
    return fields;
}

/// Step past the bytes an MThd chunk of @p mthd_len bytes, six or more, holds
/// beyond its three fields; false when the data ends before the chunk does.
auto skip_mthd_extra(std::span<uint8_t const> data, size_t& offset, uint32_t mthd_len) -> bool
{
    size_t const extra = mthd_len - 6;
    if (!has_bytes(offset, extra, data.size())) {
        return false;
    }
    offset += extra;
    return true;
}

/// Read the MThd chunk and step past any bytes it holds beyond its three
/// fields.
auto read_mthd(std::span<uint8_t const> data, size_t& offset) -> StatusValue<MthdFields>
{
    auto const mthd_len = read_mthd_length(data, offset);
    if (!mthd_len.has_value()) {
        return failure(mthd_len.error());
    }
    auto const fields = read_mthd_fields(data, offset);
    if (!fields.has_value()) {
        return failure(fields.error());
    }
    if (!skip_mthd_extra(data, offset, mthd_len.value())) {
        return failure(MidiError::unexpected_eof);
    }
    return fields;
}

/// Read an MTrk chunk's id and length and give the offset one past the
/// track's last byte.
auto read_track_end(std::span<uint8_t const> data, size_t& offset) -> StatusValue<size_t>
{
    auto const id = expect_chunk_id(data, offset, 0x4D54726Bu, MidiError::malformed_file);
    if (!id.has_value()) {
        return failure(id.error());
    }
    auto const mtrk_len = read_u32(data, offset);
    if (!mtrk_len.has_value()) {
        return failure(MidiError::unexpected_eof);
    }
    if (!has_bytes(offset, mtrk_len.value(), data.size())) {
        return failure(MidiError::unexpected_eof);
    }
    return offset + mtrk_len.value();
}

/// Where the read of one track stands.
struct TrackState
{
    size_t end_offset;
    int number;
    MidiTick abs_time{0};
    uint8_t running_status{0};
};

/// Hand the event at the offset to the handler for its kind. Gives false
/// when the event could not be parsed and the error has been reported.
auto dispatch_track_event(std::span<uint8_t const> data, size_t& offset, TrackState& track, MidiFileCallbacks const& cb) -> bool
{
    auto const event_byte = data[offset];
    if (event_byte == 0xFF) {
        ++offset;  // consume 0xFF status byte
        return handle_meta_event(
            data, offset, track.end_offset, track.abs_time, track.number, cb.on_meta, cb.on_track_end, cb.on_error);
    }
    if ((event_byte == 0xF0) || (event_byte == 0xF7)) {
        ++offset;  // consume F0 / F7 status byte
        return handle_sysex_event(data, offset, track.end_offset, track.abs_time, event_byte, cb.on_sysex, cb.on_error);
    }
    return handle_channel_message(
        data, offset, track.end_offset, track.abs_time, event_byte, track.running_status, cb.on_message, cb.on_error);
}

/// Read one event's delta time and then the event. Gives false when either
/// could not be parsed and the error has been reported.
auto read_track_event(std::span<uint8_t const> data, size_t& offset, TrackState& track, MidiFileCallbacks const& cb) -> bool
{
    auto const delta = detail::read_vlq(data, offset);
    if (!delta.has_value()) {
        cb.on_error(MidiError::invalid_vlq);
        return false;
    }
    // A tick total past what MidiTick holds ends the track's read: no later
    // event is given an earlier time.
    if (!can_add(track.abs_time, delta.value())) {
        cb.on_error(MidiError::malformed_file);
        return false;
    }
    track.abs_time += delta.value();

    if (offset >= track.end_offset) {
        cb.on_error(MidiError::unexpected_eof);
        return false;
    }
    return dispatch_track_event(data, offset, track, cb);
}

/// Read a track's events and leave the offset at the track's end. An event
/// that cannot be parsed ends the track's read early.
auto read_track_events(std::span<uint8_t const> data, size_t& offset, TrackState track, MidiFileCallbacks const& cb) -> void
{
    while (offset < track.end_offset) {
        if (!read_track_event(data, offset, track, cb)) {
            break;
        }
    }
    offset = track.end_offset;
}

/// Read one MTrk chunk and deliver its events.
auto read_track(std::span<uint8_t const> data, size_t& offset, int trk, MidiFileCallbacks const& cb) -> Status
{
    auto const track_end_offset = read_track_end(data, offset);
    if (!track_end_offset.has_value()) {
        return failure(track_end_offset.error());
    }

    cb.on_track_start(trk);
    read_track_events(data, offset, TrackState{.end_offset = track_end_offset.value(), .number = trk}, cb);
    return success();
}

/// Read the MTrk chunks that follow the header.
auto read_tracks(std::span<uint8_t const> data, size_t offset, int ntrks, MidiFileCallbacks const& cb) -> Status
{
    for (int trk = 0; trk < ntrks; ++trk) {
        auto const track = read_track(data, offset, trk, cb);
        if (!track.has_value()) {
            return failure(track.error());
        }
    }
    return success();
}

}  // namespace

auto read_midi_file(std::span<uint8_t const> data, MidiFileCallbacks const& cb) -> Status
{
    auto const callbacks = with_defaults(cb);
    size_t offset = 0;
    auto const mthd = read_mthd(data, offset);
    if (!mthd.has_value()) {
        return failure(mthd.error());
    }
    callbacks.on_header(static_cast<int>(mthd->format), static_cast<int>(mthd->ntrks), static_cast<int>(mthd->division));
    return read_tracks(data, offset, static_cast<int>(mthd->ntrks), callbacks);
}

}  // namespace statusbar::midi
