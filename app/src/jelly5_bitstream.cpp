/*
 * Jelly5 — Jellyfin for PS5
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * HDMI bitstream (see jelly5_bitstream.h). The port sequence (ExConfigureOutput,
 * ExOpen, ExClose, restore with mode 255), the modes and their carrier rates are
 * SlopFin's findings (Copyright (C) 2026 Brett, GPL-3.0-or-later; src/audio.cpp).
 * The settle times around a format change follow EVO Player e664fe3.
 *
 * Dolby TrueHD and DTS:X (kevnb, 2026-12-14) use the packer in pt_iec61937 (Stremio Plus's,
 * from EVO Player). TrueHD goes as MAT on the system port, sceAudioOutSysOpen and
 * SysConfigureOutput mode 5, 8-channel S16 frames, in the order Stremio Plus uses it
 * (sainsaji/PS5-Audio-Passthrough-Research; a receiver showed "Dolby TrueHD 7.1"). DTS:X goes
 * as whole DTS-HD frames in IEC 61937-9 Type IV bursts on Ex mode 4, the 192 kHz stereo port,
 * as EVO Player sends DTS-HD since 42d510e (PR #251) and FFmpeg's spdif muxer with
 * dtshd_rate=192000 writes it.
 */
#include "jelly5_bitstream.h"
#include "iec61937.hpp"
#include "pt_iec61937.h"

#include "evo_boot_trace.h"

extern "C" {
#include <libavcodec/codec_id.h>
#include <libavcodec/defs.h>
}

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>
#include <time.h>
#include <unistd.h>

extern "C" {
int sceAudioOutInit(void);
int sceAudioOutExConfigureOutput(int zero, long unused, int mode, int device, long unused2);
int sceAudioOutExOpen(int user, int mode);
int sceAudioOutExClose(int handle);
int sceAudioOutExGetMonitorInfo(int zero, long unused, void *buf, int size);
int sceAudioOutOutput(int handle, const void *buf);
/* The system port, for TrueHD's MAT: its own open, close and mode table. */
int sceAudioOutSysOpen(int user, int mode);
int sceAudioOutSysClose(int handle);
int sceAudioOutSysConfigureOutput(int type, unsigned flags, int mode, int target, uint64_t unused);
}

namespace {

using jelly5::iec61937::Format;

std::atomic<int> s_allowed{0};
std::atomic<int> s_active{0};
const char *s_name = "";
Format s_format = Format::ac3;
unsigned s_carrier = 48000;   /* port frames per second the bursts ride on */
int s_grain = 256;            /* frames per sceAudioOutOutput on that port */
int s_frame_words = 2;        /* 16-bit words per port frame: 2 (stereo), 8 (TrueHD's 8-channel port) */
bool s_sys = false;           /* TrueHD: the system port */
/* TrueHD and DTS:X: EVO's packer (pt_iec61937) on whole packets, instead of Jelly5's. */
bool s_pt = false;
pt::Packer s_pt_packer{pt::Codec::unknown};
std::vector<std::uint8_t> s_pt_pending, s_pt_burst;
unsigned long s_pt_core_logged = 0;

/* Decode thread only (and open, before the threads start). */
jelly5::iec61937::Packer s_packer;
std::atomic<unsigned> s_gen{0};   /* bumped by a reset: the packer and a waiting feed start over */
unsigned s_packer_gen = 0;
uint64_t s_dropped_at_open = 0;

/* The bursts, as 16-bit words: one writer (decode), one reader (output). 1 M words
 * is 2.7 s of E-AC-3's 192 kHz carrier, 10.9 s of AC-3's or DTS's 48 kHz. */
constexpr size_t kRing = size_t{1} << 20;
int16_t s_ring[kRing];
size_t s_read = 0, s_write = 0, s_count = 0;
std::mutex s_lock;
int16_t s_out[1024 * 8];   /* the largest grain: TrueHD's 1024 8-channel frames */
const int16_t s_zero[1024 * 8] = {};

/* A receiver follows a format change slowly: switched back to back (another
 * audio track, the next episode, bitstream to PCM) it stayed on the last format,
 * silent or with PCM labelled as Dolby (EVO Player e664fe3). So a stream is
 * bracketed by IEC 61937 null bursts, and the next port opens no sooner than a
 * second after HDMI went back to the system's output. */
constexpr int kLeadInMs = 400;      /* null bursts after the switch, before the first frame */
constexpr int kLeadOutMs = 500;     /* after the last frame, before the port closes */
constexpr int kAfterCloseMs = 250;  /* between the close and the restore */
constexpr int kSettleMs = 1000;     /* from the restore to the next open */
std::atomic<int64_t> s_restored_ms{-1};   /* when HDMI went back; -1: not since start */

int64_t now_ms()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Null data (data type 0): the preamble, then zeros, a grain at a time. */
void send_null_bursts(int handle, int ms)
{
    static int16_t grain[1024 * 8];
    std::memset(grain, 0, sizeof grain);
    grain[0] = (int16_t)jelly5::iec61937::kSync1;
    grain[1] = (int16_t)jelly5::iec61937::kSync2;
    for (long n = (long)ms * s_carrier / 1000 / s_grain; n > 0; n--)
        sceAudioOutOutput(handle, grain);   /* s_grain frames of s_frame_words words: within the array */
}

/* What the TV or receiver lists. The system returns its EDID audio part: a
 * count at 0x98, then 8-byte entries from 0xa0 led by the CEA-861 audio format
 * code (2 AC-3, 7 DTS, 10 E-AC-3, 12 MAT) and the channel count. Read from a
 * Samsung TV (2026-10-07); anything that does not look like that is "unknown". */
int parse_sink(const uint8_t *b, int n)
{
    uint32_t count = 0;
    std::memcpy(&count, b + 0x98, 4);
    if (count == 0 || count > 32 || 0xa0 + (int)count * 8 > n)
        return -1;
    int mask = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t format = b[0xa0 + i * 8], channels = b[0xa0 + i * 8 + 1];
        if (format < 1 || format > 15 || channels < 1 || channels > 8)
            return -1;
        if (format == 2)
            mask |= JELLY5_BS_AC3;
        else if (format == 7)
            mask |= JELLY5_BS_DTS;
        else if (format == 10)
            mask |= JELLY5_BS_EAC3;
        else if (format == 11)
            mask |= JELLY5_BS_DTSX;     /* DTS-HD: what DTS:X rides on */
        else if (format == 12)
            mask |= JELLY5_BS_TRUEHD;   /* MAT */
    }
    return mask;
}

void push(const uint16_t *words, size_t n, unsigned gen, volatile int *running)
{
    for (;;) {   /* wait for room: the output thread drains a grain every 5 ms */
        if ((running && !*running) || s_gen.load() != gen)
            return;
        {
            std::lock_guard<std::mutex> g(s_lock);
            if (s_gen.load() != gen)
                return;   /* a seek came between the check and the lock: this burst is from before it */
            if (kRing - s_count >= n) {
                for (size_t i = 0; i < n; i++)
                    s_ring[(s_write + i) % kRing] = (int16_t)words[i];
                s_write = (s_write + n) % kRing;
                s_count += n;
                return;
            }
        }
        usleep(2000);
    }
}

} // namespace

extern "C" {

void jelly5_bs_set_allowed(int mask) { s_allowed = mask; }

void jelly5_bs_settle(void)
{
    const int64_t at = s_restored_ms.load();
    if (at < 0)
        return;
    const int64_t wait = kSettleMs - (now_ms() - at);
    if (wait > 0) {
        evo_bt("bitstream: %lld ms for the TV/receiver to settle before the next open", (long long)wait);
        usleep((useconds_t)wait * 1000);
    }
}

int jelly5_bs_sink_formats(void)
{
    static uint8_t info[0x400];
    std::memset(info, 0, sizeof info);
    const int rc = sceAudioOutExGetMonitorInfo(0, 0, info, sizeof info);
    return rc < 0 ? -1 : parse_sink(info, sizeof info);
}

int jelly5_bs_open(int codec_id, int profile, int sample_rate, int channels)
{
    const int allowed = s_allowed.load();
    if (!allowed || sample_rate != 48000)
        return -1;
    int want = 0, mode = -1;
    s_pt = false;
    s_sys = false;
    pt::Codec pt_codec = pt::Codec::unknown;
    if (codec_id == AV_CODEC_ID_AC3) {
        want = JELLY5_BS_AC3, mode = 0, s_format = Format::ac3, s_name = "Dolby Digital";
    } else if (codec_id == AV_CODEC_ID_EAC3) {
        want = JELLY5_BS_EAC3, mode = 3, s_format = Format::eac3, s_name = "Dolby Digital Plus";
    } else if (codec_id == AV_CODEC_ID_TRUEHD || codec_id == AV_CODEC_ID_MLP) {
        want = JELLY5_BS_TRUEHD, mode = 5, s_name = "Dolby TrueHD";
        s_pt = s_sys = true, pt_codec = pt::Codec::truehd;
    } else if (codec_id == AV_CODEC_ID_DTS) {
        /* DTS-HD (HRA, MA, DTS:X) goes whole, core and extensions, for the receiver to decode
         * (DTS:X verified on a Samsung HW-Q990F, 2026-12-14). On this 192 kHz carrier a frame over
         * ~6.1 Mbit/s goes as its core alone for 60 s, as FFmpeg's muxer does. A receiver that
         * does not list DTS-HD gets it decoded here to lossless PCM, as before. Express decodes:
         * it has no core to send. */
        if (profile == AV_PROFILE_DTS_HD_MA_X || profile == AV_PROFILE_DTS_HD_MA_X_IMAX ||
            profile == AV_PROFILE_DTS_HD_MA || profile == AV_PROFILE_DTS_HD_HRA) {
            want = JELLY5_BS_DTSX, mode = 4;
            s_name = profile == AV_PROFILE_DTS_HD_MA ? "DTS-HD MA"
                     : profile == AV_PROFILE_DTS_HD_HRA ? "DTS-HD HRA" : "DTS:X";
            s_pt = true, pt_codec = pt::Codec::dtshd;
        } else if (profile == AV_PROFILE_DTS_EXPRESS) {
            return -1;
        } else {
            want = JELLY5_BS_DTS, mode = 2, s_format = Format::dts, s_name = "DTS";
        }
    } else {
        return -1;
    }
    if (!(allowed & want))
        return -1;
    sceAudioOutInit();
    const int sink = jelly5_bs_sink_formats();   /* unreadable (-1): nothing is assumed, decoded here */
    if (sink < 0 || !(sink & want)) {
        evo_bt("bitstream: %s not listed by the TV/receiver (formats %#x): decoded here", s_name, sink);
        return -1;
    }
    int cfg = 0, h = -1;
    if (s_sys) {
        /* The system port opens first, then HDMI switches to it (output type 1, HDMI target 1),
         * as Sony's Blu-ray player and Stremio Plus do it. */
        h = sceAudioOutSysOpen(0xff, mode);
        cfg = h >= 1 ? sceAudioOutSysConfigureOutput(1, 0, mode, 1, 0) : -1;
        if (h >= 1 && cfg < 0) {
            sceAudioOutSysClose(h);
            h = -1;
        }
    } else {
        cfg = sceAudioOutExConfigureOutput(0, 0, mode, 255, 0);
        h = cfg >= 0 ? sceAudioOutExOpen(0xff, mode) : -1;
    }
    if (h < 1) {
        if (cfg >= 0 || s_sys) {
            sceAudioOutExConfigureOutput(0, 0, 255, 255, 0);   /* also ends a system-port mode */
            s_restored_ms = now_ms();
        }
        evo_bt("bitstream: %s refused (configure %#x, open %#x): decoded here", s_name, (unsigned)cfg,
               (unsigned)h);
        return -1;
    }
    if (s_pt) {
        const pt::Carrier c = pt::carrier_for(pt_codec);
        s_grain = c.grain_frames;
        s_carrier = (unsigned)c.frame_rate();   /* TrueHD's "768 kHz" port takes 192 000 frames a second */
        s_frame_words = c.frame_bytes / 2;
    } else {
        s_carrier = s_format == Format::eac3 ? 192000 : 48000;
        s_grain = s_format == Format::eac3 ? 1024 : 256;
        s_frame_words = 2;
    }
    send_null_bursts(h, kLeadInMs);
    jelly5_bs_reset();
    s_packer.reset(s_format);
    s_pt_packer.set_codec(pt_codec);
    s_pt_pending.clear();
    s_pt_core_logged = 0;
    s_packer_gen = s_gen.load();
    s_dropped_at_open = s_packer.dropped();
    s_active = 1;
    evo_bt("bitstream: %s %dch to HDMI (mode %d, %u Hz carrier, handle %#x)", s_name, channels, mode, s_carrier,
           (unsigned)h);
    return h;
}

void jelly5_bs_close(int handle)
{
    if (!s_active.exchange(0))
        return;
    send_null_bursts(handle, kLeadOutMs);
    sceAudioOutOutput(handle, nullptr);   /* waits for what is queued to play */
    const int c = s_sys ? sceAudioOutSysClose(handle) : sceAudioOutExClose(handle);
    usleep(kAfterCloseMs * 1000);
    const int r = sceAudioOutExConfigureOutput(0, 0, 255, 255, 0);
    s_restored_ms = now_ms();
    if (s_packer.dropped() > s_dropped_at_open)
        evo_bt("bitstream: the packer skipped %llu bytes it could not frame",
               (unsigned long long)(s_packer.dropped() - s_dropped_at_open));
    evo_bt("bitstream: closed (close %#x, restore %#x)", (unsigned)c, (unsigned)r);
    jelly5_bs_reset();
}

int jelly5_bs_active(void) { return s_active.load(); }
const char *jelly5_bs_name(void) { return s_active.load() ? s_name : ""; }

void jelly5_bs_feed(const uint8_t *data, int size, volatile int *running)
{
    if (!s_active.load() || !data || size <= 0)
        return;
    const unsigned gen = s_gen.load();
    if (s_packer_gen != gen) {   /* a seek: the next frame starts a fresh burst */
        s_packer.reset(s_format);
        s_pt_packer.set_codec(s_pt_packer.codec());   /* also ends a DTS-HD core-only stretch */
        s_pt_pending.clear();
        s_packer_gen = gen;
    }
    if (s_pt) {
        /* One demuxed packet: TrueHD access units (24 make a MAT frame), or one whole DTS-HD frame,
         * which goes out at the packet's end (FFmpeg's muxer sends the packet as it is). */
        const bool whole = s_pt_packer.codec() == pt::Codec::dtshd;
        s_pt_pending.insert(s_pt_pending.end(), data, data + size);
        size_t cursor = 0;
        const char *error = nullptr;
        for (;;) {
            s_pt_burst.clear();
            if (!s_pt_packer.next_burst(pt::Span<std::uint8_t>(s_pt_pending), &cursor, &s_pt_burst, &error, whole))
                break;
            /* Little-endian bytes as the port's 16-bit words. */
            const size_t words = s_pt_burst.size() / 2;
            static std::vector<uint16_t> w;
            w.resize(words);
            std::memcpy(w.data(), s_pt_burst.data(), words * 2);
            push(w.data(), words, gen, running);
        }
        if (error)
            evo_bt("bitstream: %s framing: %s", s_name, error);
        if (s_pt_packer.dtshd_core_frames > s_pt_core_logged && !s_pt_core_logged)
            evo_bt("bitstream: a DTS-HD frame is too big for the 192 kHz port: the DTS core alone for 60 s");
        s_pt_core_logged = s_pt_packer.dtshd_core_frames;
        s_pt_pending.erase(s_pt_pending.begin(), s_pt_pending.begin() + (long)std::min(cursor, s_pt_pending.size()));
        if (s_pt_pending.size() > (1u << 20))
            s_pt_pending.clear();   /* never framed: don't grow for ever */
        return;
    }
    s_packer.feed(data, (size_t)size, -1, [&](const uint16_t *words, size_t n, int64_t) {
        push(words, n, gen, running);
    });
}

void jelly5_bs_gap(double seconds, volatile int *running)
{
    if (!s_active.load())
        return;
    static const uint16_t zero[1024 * 8] = {};
    const unsigned gen = s_gen.load();
    /* Whole grains of zero carrier: the media samples they stand for (see pop). */
    long grains = (long)(seconds * 48000.0 / jelly5_bs_media_samples() + 0.5);
    evo_bt("bitstream: a %.0f ms gap in the stream, played as silence", seconds * 1000.0);
    while (grains-- > 0)
        push(zero, (size_t)s_grain * s_frame_words, gen, running);
}

int jelly5_bs_buffered_ms(void)
{
    std::lock_guard<std::mutex> g(s_lock);
    return (int)((long long)(s_count / s_frame_words) * 1000 / s_carrier);
}

const int16_t *jelly5_bs_pop(void)
{
    const size_t n = (size_t)s_grain * s_frame_words;
    std::lock_guard<std::mutex> g(s_lock);
    if (s_count < n)
        return nullptr;
    for (size_t i = 0; i < n; i++)
        s_out[i] = s_ring[(s_read + i) % kRing];
    s_read = (s_read + n) % kRing;
    s_count -= n;
    return s_out;
}

int jelly5_bs_media_samples(void) { return (int)((long long)s_grain * 48000 / s_carrier); }
const int16_t *jelly5_bs_silence(void) { return s_zero; }

void jelly5_bs_reset(void)
{
    std::lock_guard<std::mutex> g(s_lock);
    s_read = s_write = s_count = 0;
    s_gen++;
}

} // extern "C"
