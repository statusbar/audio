// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#include "statusbar/audio/audio_bw64_writer.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <system_error>

namespace statusbar::audio {

namespace {

constexpr size_t BEXT_FIXED_SIZE = 602;  // per EBU Tech 3285
constexpr size_t FMT_CHUNK_BODY = 16;    // PCM / IEEE_FLOAT WAVEFORMAT
constexpr uint16_t WAVE_FORMAT_IEEE_FLOAT = 0x0003;
constexpr uint16_t BEXT_VERSION = 2;

auto fwrite_exact(std::FILE* f, void const* data, size_t n) -> bool
{
    return (n == 0) || (std::fwrite(data, 1, n, f) == n);
}

auto write_u32_le(std::FILE* f, uint32_t v) -> bool
{
    std::array<uint8_t, 4> buf{
        static_cast<uint8_t>(v & 0xff),
        static_cast<uint8_t>((v >> 8) & 0xff),
        static_cast<uint8_t>((v >> 16) & 0xff),
        static_cast<uint8_t>((v >> 24) & 0xff),
    };
    return fwrite_exact(f, buf.data(), buf.size());
}

auto write_u16_le(std::FILE* f, uint16_t v) -> bool
{
    std::array<uint8_t, 2> buf{
        static_cast<uint8_t>(v & 0xff),
        static_cast<uint8_t>((v >> 8) & 0xff),
    };
    return fwrite_exact(f, buf.data(), buf.size());
}

auto write_fourcc(std::FILE* f, char const (&id)[5]) -> bool
{
    return fwrite_exact(f, id, 4);
}

// Write `src` into a fixed-size ASCII field, zero-padded. Truncates
// silently if too long.
auto write_padded_ascii(std::FILE* f, std::string const& src, size_t field_size) -> bool
{
    size_t const copy_len = src.size() < field_size ? src.size() : field_size;
    if (!fwrite_exact(f, src.data(), copy_len)) {
        return false;
    }
    size_t const pad = field_size - copy_len;
    if (pad == 0) {
        return true;
    }
    std::array<uint8_t, 256> zeros{};
    size_t remaining = pad;
    while (remaining > 0) {
        size_t const chunk = remaining < zeros.size() ? remaining : zeros.size();
        if (!fwrite_exact(f, zeros.data(), chunk)) {
            return false;
        }
        remaining -= chunk;
    }
    return true;
}

struct DateTime
{
    char date_buf[11];  // "YYYY-MM-DD\0"
    char time_buf[9];   // "HH:MM:SS\0"
};

auto current_datetime() -> DateTime
{
    DateTime dt{};
    auto const now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm_buf{};
    gmtime_r(&now, &tm_buf);
    std::strftime(dt.date_buf, sizeof(dt.date_buf), "%Y-%m-%d", &tm_buf);
    std::strftime(dt.time_buf, sizeof(dt.time_buf), "%H:%M:%S", &tm_buf);
    return dt;
}

// Write the RIFF header with a placeholder for the RIFF size, and note the
// placeholder's offset.
auto write_riff_header(std::FILE* f, long& size_offset) -> bool
{
    if (!write_fourcc(f, "RIFF")) {
        return false;
    }
    size_offset = std::ftell(f);
    if (!write_u32_le(f, 0)) {  // placeholder
        return false;
    }
    return write_fourcc(f, "WAVE");
}

// Size of bext chunk body: 602 fixed bytes + coding_history, padded to
// even length (RIFF chunks are word-aligned).
auto bext_body_size(std::string const& coding_history) -> uint32_t
{
    size_t const coding_len = coding_history.size();
    size_t const coding_padded = coding_len + (coding_len & 1U);
    return static_cast<uint32_t>(BEXT_FIXED_SIZE + coding_padded);
}

// Write the bext chunk's text fields: description, originator, originator
// reference, and the date and time of origination, which is now.
auto write_bext_text_fields(std::FILE* f, Bw64Writer::Params const& params) -> bool
{
    DateTime const dt = current_datetime();
    if (!write_padded_ascii(f, params.description, 256)) {
        return false;
    }
    if (!write_padded_ascii(f, params.originator, 32)) {
        return false;
    }
    if (!write_padded_ascii(f, params.originator_ref, 32)) {
        return false;
    }
    if (!fwrite_exact(f, dt.date_buf, 10)) {
        return false;
    }
    return fwrite_exact(f, dt.time_buf, 8);
}

// Write the bext chunk's time reference and version, and the fields after
// them that stay zero.
auto write_bext_binary_fields(std::FILE* f, uint64_t time_reference) -> bool
{
    uint32_t const time_ref_low = static_cast<uint32_t>(time_reference & 0xFFFFFFFFU);
    uint32_t const time_ref_high = static_cast<uint32_t>((time_reference >> 32) & 0xFFFFFFFFU);
    if ((!write_u32_le(f, time_ref_low)) || (!write_u32_le(f, time_ref_high))) {
        return false;
    }
    if (!write_u16_le(f, BEXT_VERSION)) {
        return false;
    }
    // UMID (64 bytes), LoudnessValue/Range/Peaks (5 x 2 bytes), Reserved (180 bytes)
    // all zero.
    std::array<uint8_t, 64 + 2 + 2 + 2 + 2 + 2 + 180> bext_trailing{};
    return fwrite_exact(f, bext_trailing.data(), bext_trailing.size());
}

// Write the bext chunk's coding history, padded to even length.
auto write_coding_history(std::FILE* f, std::string const& coding_history) -> bool
{
    size_t const coding_len = coding_history.size();
    if (coding_len > 0) {
        if (!fwrite_exact(f, coding_history.data(), coding_len)) {
            return false;
        }
        if ((coding_len & 1U) != 0) {
            uint8_t const pad_byte = 0;
            if (!fwrite_exact(f, &pad_byte, 1)) {
                return false;
            }
        }
    }
    return true;
}

// Write the bext chunk.
auto write_bext_chunk(std::FILE* f, Bw64Writer::Params const& params) -> bool
{
    if (!write_fourcc(f, "bext")) {
        return false;
    }
    if (!write_u32_le(f, bext_body_size(params.coding_history))) {
        return false;
    }
    if (!write_bext_text_fields(f, params)) {
        return false;
    }
    if (!write_bext_binary_fields(f, params.time_reference)) {
        return false;
    }
    return write_coding_history(f, params.coding_history);
}

// Write the fmt chunk (WAVE_FORMAT_IEEE_FLOAT, 16-byte body).
auto write_fmt_chunk(std::FILE* f, uint32_t sample_rate, uint16_t channel_count) -> bool
{
    if (!write_fourcc(f, "fmt ")) {
        return false;
    }
    if (!write_u32_le(f, FMT_CHUNK_BODY)) {
        return false;
    }
    uint32_t const byte_rate = static_cast<uint32_t>(sample_rate) * channel_count * 4U;
    uint16_t const block_align = static_cast<uint16_t>(channel_count * 4U);
    if ((!write_u16_le(f, WAVE_FORMAT_IEEE_FLOAT)) || (!write_u16_le(f, channel_count)) || (!write_u32_le(f, sample_rate)) ||
        (!write_u32_le(f, byte_rate)) || (!write_u16_le(f, block_align)) || (!write_u16_le(f, 32))) {
        return false;
    }
    return true;
}

// Write the data chunk's header with a placeholder for the data size, and
// note the placeholder's offset.
auto write_data_header(std::FILE* f, long& size_offset) -> bool
{
    if (!write_fourcc(f, "data")) {
        return false;
    }
    size_offset = std::ftell(f);
    return write_u32_le(f, 0);  // placeholder
}

// Seek to an offset and write a 32-bit size there.
auto patch_u32_le(std::FILE* f, long offset, uint32_t v) -> bool
{
    return (std::fseek(f, offset, SEEK_SET) == 0) && write_u32_le(f, v);
}

}  // namespace

Bw64Writer::Bw64Writer()
    : file_(nullptr, [](std::FILE*) -> int { return 0; })
{}

Bw64Writer::~Bw64Writer() = default;

auto Bw64Writer::note_opened(std::string const& path, Params const& params) -> void
{
    path_ = path;
    sample_rate_ = params.sample_rate;
    channel_count_ = params.channel_count;
    total_sample_frames_ = 0;
}

auto Bw64Writer::write_header_chunks(Params const& params) -> bool
{
    if (!write_riff_header(file_.get(), riff_size_offset_)) {
        return false;
    }
    if (!write_bext_chunk(file_.get(), params)) {
        return false;
    }
    if (!write_fmt_chunk(file_.get(), sample_rate_, channel_count_)) {
        return false;
    }
    return write_data_header(file_.get(), data_size_offset_);
}

auto Bw64Writer::open(std::string const& path, Params const& params) -> Status
{
    if ((params.channel_count == 0) || (params.sample_rate == 0)) {
        return failure(std::make_error_code(std::errc::invalid_argument));
    }

    file_ = decltype(file_){std::fopen(path.c_str(), "wb"), +[](std::FILE* p) -> int { return p == nullptr ? 0 : std::fclose(p); }};
    if (!file_) {
        return failure(std::make_error_code(std::errc::permission_denied));
    }

    note_opened(path, params);
    if (!write_header_chunks(params)) {
        return failure(std::make_error_code(std::errc::io_error));
    }
    return success();
}

auto Bw64Writer::write_samples(std::span<float const> interleaved) -> Status
{
    if (!file_) {
        return failure(std::make_error_code(std::errc::bad_file_descriptor));
    }
    if ((channel_count_ == 0) || ((interleaved.size() % channel_count_) != 0)) {
        return failure(std::make_error_code(std::errc::invalid_argument));
    }
    if (interleaved.empty()) {
        return success();
    }

    if (!fwrite_exact(file_.get(), interleaved.data(), interleaved.size() * sizeof(float))) {
        return failure(std::make_error_code(std::errc::io_error));
    }
    total_sample_frames_ += interleaved.size() / channel_count_;
    return success();
}

auto Bw64Writer::write_sizes(uint32_t riff_bytes, uint32_t data_bytes) -> Status
{
    // Patch RIFF size
    if (!patch_u32_le(file_.get(), riff_size_offset_, riff_bytes)) {
        return failure(std::make_error_code(std::errc::io_error));
    }

    // Patch data size
    if (!patch_u32_le(file_.get(), data_size_offset_, data_bytes)) {
        return failure(std::make_error_code(std::errc::io_error));
    }
    return success();
}

auto Bw64Writer::patch_sizes() -> Status
{
    long const end_pos = std::ftell(file_.get());
    if (end_pos < 0) {
        return failure(std::make_error_code(std::errc::io_error));
    }

    uint64_t const data_bytes = total_sample_frames_ * channel_count_ * 4ULL;
    uint64_t const riff_bytes = static_cast<uint64_t>(end_pos) - 8ULL;

    if ((data_bytes > 0xFFFFFFFFULL) || (riff_bytes > 0xFFFFFFFFULL)) {
        return failure(std::make_error_code(std::errc::file_too_large));
    }
    return write_sizes(static_cast<uint32_t>(riff_bytes), static_cast<uint32_t>(data_bytes));
}

auto Bw64Writer::close() -> Status
{
    if (!file_) {
        return success();
    }

    auto const patched = patch_sizes();
    file_.reset();
    return patched;
}

}  // namespace statusbar::audio
