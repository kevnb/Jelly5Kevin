/*
 * Jelly5 — Jellyfin for PS5
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * IEC 61937 packing for Dolby TrueHD (as MAT) and DTS-HD (Type IV), copied from Stremio Plus
 * (kevnb/Stremio-Plus, src/player_iec61937.{h,cpp}, branch feature/dtshd-passthrough), which
 * adapted it from EVO Player (sainsaji/EVO-PLAYER-PS5, projects/evoplayer/core/.../iec61937,
 * GPL-3.0-or-later, by sainsaji and contributors). Its MAT timing follows FFmpeg's spdifenc.c
 * (LGPL-2.1-or-later). Jelly5's own packer (iec61937.hpp) still carries AC-3, E-AC-3 and DTS core.
 * Changes here: no exceptions (Jelly5's runtime has none), C++17.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pt
{

template <typename T>
struct Span
{
    const T *data_ = nullptr;
    std::size_t size_ = 0;

    constexpr Span() = default;
    constexpr Span(const T *data, std::size_t size) : data_(data), size_(size) {}
    constexpr Span(const std::vector<T> &v) : data_(v.data()), size_(v.size()) {}

    constexpr const T *data() const { return data_; }
    constexpr std::size_t size() const { return size_; }
    constexpr bool empty() const { return size_ == 0; }
    constexpr const T &operator[](std::size_t i) const { return data_[i]; }

    constexpr Span<T> subspan(std::size_t offset, std::size_t count = static_cast<std::size_t>(-1)) const
    {
        if (offset >= size_) return Span<T>(data_ ? data_ + size_ : nullptr, 0);
        std::size_t rem = size_ - offset;
        return Span<T>(data_ + offset, count < rem ? count : rem);
    }
};

enum class Codec : std::uint8_t
{
    ac3,
    eac3,
    dts,
    aac, // ADTS (MPEG-2/4 AAC with a header on every frame)
    truehd, // Dolby TrueHD access units, carried as MAT
    dtshd,  // DTS-HD (HRA, MA, DTS:X): whole frames, core plus extension substreams, as Type IV
    unknown,
};

const char *codec_name(Codec codec);

// Guesses the codec from the first bytes of an elementary stream.
Codec detect(Span<std::uint8_t> data);

// What the console needs to know to carry one codec.
struct Carrier
{
    int mode = -1;            // sceAudioOutExOpen / ExConfigureOutput mode
    int grain_frames = 0;     // stereo frames per sceAudioOutOutput call
    int sample_rate = 0;      // the port's rate, 48 kHz, 192 kHz or 768 kHz
    bool sys = false;         // open with sceAudioOutSysOpen / SysConfigureOutput (its own mode table)
    int frame_bytes = 4;      // bytes per port frame (stereo S16 = 4, 8-channel S16 = 16)
    // Port frames per second as the port really consumes them. The 768 kHz port is a
    // stereo-rate label: its 16-byte frames are taken at 192 kHz (a 16384-byte grain blocks 5.3 ms).
    int frame_rate() const { return frame_bytes == 16 && sample_rate == 768000 ? 192000 : sample_rate; }
};
Carrier carrier_for(Codec codec);

// DTS-HD as EVO Player sends it (sainsaji/EVO-PLAYER-PS5 42d510e, PR #251) and FFmpeg's spdif
// muxer with dtshd_rate=192000 writes it: IEC 61937-9 Type IV bursts on the 192 kHz port.
// The Type IV subtype for a core of `samples` at `sample_rate`, or -1 when that core has no
// Type IV period on a 192 kHz port (a 44.1 kHz-family core: then it goes as DTS core).
int dtshd_subtype(int sample_rate, int samples);

// One frame found in a stream.
struct Frame
{
    std::size_t offset = 0;
    std::size_t size = 0;
    int samples = 0;        // PCM samples per channel it decodes to (DTS, AC-3)
    int blocks = 0;         // E-AC-3: audio blocks (6 make one burst)
    bool dependent = false; // E-AC-3 dependent substream (7.1 extension)
    int bsmod = 0;          // AC-3 bitstream mode, goes into the burst header
    int sample_rate = 0;    // DTS core: its sampling frequency
};

// Size and kind of the frame at `at`, or size 0 if there is no valid frame.
Frame parse_frame(Codec codec, Span<std::uint8_t> data, std::size_t at);

// Splits an elementary stream into bursts, each exactly as long as the
// audio it holds, as little-endian S16 stereo samples ready for the port.
class Packer
{
  public:
    explicit Packer(Codec codec) : codec_(codec)
    {
    }

    void set_codec(Codec codec) {
        codec_ = codec;
        mat_.clear(); mat_filled_ = 0; mat_has_audio_ = false;
        truehd_previous_size_ = 0; truehd_previous_time_ = 0;
        truehd_samples_ = 0;
        startup_bytes_ = startup_units_ = startup_skipped_samples_ = 0;
        // A new stream or a seek ends a DTS-HD core-only stretch (mpv and EVO do the same).
        dtshd_core_only_ = 0;
    }
    Codec codec() const { return codec_; }
    unsigned take_startup_skipped_samples() {
        const unsigned samples = startup_skipped_samples_;
        startup_skipped_samples_ = 0;
        return samples;
    }

    // Appends the next burst built from `data` starting at *cursor to `out`
    // and advances *cursor. Returns false at the end of data or on an incomplete/
    // uncarriable frame (then *error says why if fatal). DTS-HD: `flush` also means
    // "`data` ends with a whole frame" (VLC's packetizer hands over one frame per block).
    bool next_burst(Span<std::uint8_t> data, std::size_t *cursor,
                    std::vector<std::uint8_t> *out, const char **error,
                    bool flush = false);

  private:
    Codec codec_;
    bool next_truehd(Span<std::uint8_t> data, std::size_t* cursor,
                     std::vector<std::uint8_t>* out, const char** error, bool flush);
    bool next_dtshd(Span<std::uint8_t> data, std::size_t* cursor,
                    std::vector<std::uint8_t>* out, const char** error, bool flush);
    long dtshd_core_only_ = 0; // DTS-HD frames still to send as core only, after one too big
  public:
    // DTS-HD frames sent as core only since the stream (or a seek) began: for the log.
    unsigned long dtshd_core_frames = 0;
  private:
    std::vector<std::uint8_t> mat_;
    std::size_t mat_filled_ = 0;
    bool mat_has_audio_ = false;
    int truehd_previous_size_ = 0, truehd_samples_ = 0;
    std::uint16_t truehd_previous_time_ = 0;
    unsigned startup_bytes_ = 0, startup_units_ = 0, startup_skipped_samples_ = 0;
};

// Writes one burst: header words Pa Pb Pc Pd, the payload as big-endian
// words, zero padding to burst_bytes.
void write_burst(std::uint16_t data_type, std::uint16_t length_code,
                 Span<std::uint8_t> payload, std::size_t burst_bytes,
                 std::vector<std::uint8_t> *out);

} // namespace pt
