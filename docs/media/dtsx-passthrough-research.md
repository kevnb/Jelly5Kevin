# How EVO-PLAYER-PS5 passes DTS:X / DTS-HD MA through HDMI on the PS5

Researched 2026-12-14. Sources pinned to these commits:

| Repo | Commit |
|---|---|
| sainsaji/EVO-PLAYER-PS5 (main) | `b9d25e0916dbab4b432c92378cb512af7ff3b417` (2026-12-13) |
| EVO's DTS-HD commit (PR #251, fixes #248) | `42d510ea165ac9f7d030375d090f1ce1fe92ff5d` (2026-12-10) |
| sainsaji/PS5-Audio-Passthrough-Research (main) | `c3be9c2afcb8f7838784ead0fe1c12a2ceea965a` (2026-10-09; no commits since) |
| FFmpeg/FFmpeg (master, shallow) | `8fdceb9451fe09573f5af6fa2a41388a74a4e7b5` |
| videolan/vlc (master, shallow) | `d66d489aeb22029b3513313c5199dcdf7290ad83` |

Paths below are relative to each repo root. "EVO@b9d25e0" means EVO-PLAYER-PS5 at that commit.

---

## 1. Summary

**EVO-PLAYER does nothing special for DTS:X.** It has no DTS:X-specific carrier, port mode, IEC 61937 framing, EDID check or console call. DTS:X (`AV_PROFILE_DTS_HD_MA_X` = 61, `AV_PROFILE_DTS_HD_MA_X_IMAX` = 62) goes down the same path as DTS-HD HRA and MA. That path is the same one your two apps already use:

- Ex mode 4, a 192 kHz S16 stereo port with 1024-frame grains
- IEC 61937-9 Type IV bursts (Pc `0x0211` for 48 kHz / 512-sample frames, 8192 bytes)
- byte-identical to FFmpeg's spdif muxer with `dtshd_rate=192000`, including its 60 s core-only fallback

Before PR #251 (merged 2026-12-10), EVO sent only the DTS core for every DTS-HD stream.

The DTS:X object data is not handled separately. It travels inside the DTS-HD frame's extension substreams, which EVO copies whole into the burst. That last point is inferred from the code, which copies the core plus every EXSS; the repo never states it for DTS:X specifically.

### Delta checklist for your apps

- [ ] **Port / mode / API: no change.** EVO uses `sceAudioOutExOpen(0xFF, 4)` and `sceAudioOutExConfigureOutput(0, 0, 4, 1, 0)` for all DTS-HD, DTS:X included. This is what you already do.
- [ ] **Routing: check that profiles 61 and 62 count as HD.** EVO's test is `profile >= AV_PROFILE_DTS_HD_HRA && profile <= AV_PROFILE_DTS_HD_MA_X_IMAX`, so 50, 60, 61 and 62 qualify. DTS Express (70) is excluded because it has no core. You say MA_X and MA_X_IMAX are already mapped, so this is probably done; check that Express is excluded.
- [ ] **Route to DTS-HD only for a 48 kHz-family rate.** EVO requires `192000*512 % rate == 0` and the period to be one of 512..16384 frames. 44.1 / 88.2 kHz streams get the DTS core on mode 2 instead. FFmpeg's muxer errors out on those rates ("impossible repetition period"). The VLC tospdif equivalent also errors. Check that both apps fall back to the core / mode 2 rather than failing.
- [ ] **Route to DTS-HD only when the sink lists CEA-861 coding 11**, else the core. If the sink lists no formats at all, EVO sends the core. This is stricter than its policy for other codecs, where an empty list means "try it".
- [ ] **No EDID DTS:X flag check.** EVO reads only the coding type and channel count of each short audio descriptor. Nothing extra is needed to match EVO.
- [ ] **Overflow behaviour.** When a frame exceeds 8172 bytes (about 6.13 Mbit/s), send the core only for 60 s, as FFmpeg does. EVO additionally ends the fallback on seek, as mpv does by recreating the muxer.
  - The Stremio fork gets the 60 s fallback for free from FFmpeg. To end it on seek, recreate the muxer or reset `dtshd_skip`.
  - **The VLC fork differs.** In VLC's `tospdif`, one oversized frame sets `dtshd.b_skip` permanently, so the rest of the stream goes out core-only (`modules/audio_filter/converter/tospdif.c:495-507`@d66d489). Consider porting FFmpeg's timed fallback.
- [ ] **Flush the last frame.** EVO packs per demuxed packet: one DTS-HD packet is one whole frame. It does not wait for the next sync word, which otherwise loses the file's last frame. This matters only for a custom packer; FFmpeg's muxer is already per-packet.

### Is your existing 2ch/192 kHz MA path "wrong"?

EVO does not show it to be wrong. EVO adopted exactly that approach.

It is, however, **not guaranteed lossless**. A 2ch@192 kHz Type IV stream carries at most 8172 bytes of DTS frame per 512 samples (about 6.13 Mbit/s). Any frame larger than that triggers the core-only fallback, which is lossy DTS.

- FFmpeg's own comment says this "generally only happens if the caller is cramming a Master Audio stream into 192kHz IEC 60958 (which may or may not fit)" (`libavformat/spdifenc.c:227-231`@8fdceb9).
- The author of EVO's PR wrote that real MA usually uses the 768 kHz HBR carrier, which "no available mode offers". They also said 7.1 or 96 kHz MA may overflow, and they had no such file to test (issue #248 and PR #251 text, via WebFetch).

So for high-bitrate MA and DTS:X, which are typically 7.1 or 7.1.4, expect intermittent 60 s core-only stretches. A true fix needs an 8-channel 192 kHz (HBR, "768 kHz") DTS-HD carrier. Neither EVO nor the research repo has found one.

---

## 2. How EVO-PLAYER does it (code paths)

1. **The player decides to pass through.**
   - Where: `projects/evoplayer/core/src/services/PlaybackController.cpp:1533-1536`@b9d25e0
   - What: if passthrough is enabled, output is not forced to stereo, and `evo_pt_probe_sink_support(codec_id)` is true, it calls `evo_pt_open(codec_id, codecpar->profile, codecpar->sample_rate)`.
   - Note: the `profile` and `sample_rate` arguments were added by 42d510e.

2. **The DTS codec is turned into DTS core or DTS-HD.**
   - In `projects/evoplayer/core/src/audio/evo_pt.cpp:206-210`@b9d25e0, `AV_CODEC_ID_DTS` maps to `pt::Codec::dts`, and `dts_codec_for(profile, rate)` is then called.
   - That function (`evo_pt.cpp:138-150`) asks the sink whether it lists coding 11 and calls `pt::dts_route`.

3. **The route rule.**
   - Where: `projects/evoplayer/core/src/audio/iec61937.cpp:339-347`@b9d25e0
   - The rule is `hd && fits && sink_lists_dtshd ? Codec::dtshd : Codec::dts`, where:
     - `hd` means a profile in [HRA..MA_X_IMAX]. The code comment says: "HRA, MA, MA X and MA X IMAX carry a core to fall back to; DTS Express (70) has none".
     - `fits` means `dtshd_subtype(sample_rate, 512) >= 0`.
   - Host tests pin MA_X @48k and MA_X_IMAX @192k to `dtshd`, and 44.1 / 88.2 kHz to the core (`tests/test_dtshd.cpp:668-675`@b9d25e0).

4. **Choosing the carrier.**
   - Where: `iec61937.cpp:382-402`@b9d25e0, `carrier_for`.
   - `Codec::dtshd` gets `{4, 1024, 192000}`, with the comment: "Ex mode 4 (the console logs it as BITSTREAM DTS_HD_HR): a 192 kHz S16 stereo port of 1024-frame grains, like E-AC-3's mode 3".
   - Plain DTS gets `{2, 256, 48000}`.

5. **Opening the port and switching HDMI.**
   - Where: `evo_pt.cpp:227-255`@b9d25e0.
   - Steps: wait until at least 1 s has passed since the last reset; `sceAudioOutExOpen(0xFF, 4)`; `sceAudioOutExConfigureOutput(0, 0, 4, 1, 0)`; then 400 ms of IEC 61937 null bursts.

6. **Packing.**
   - Where: `iec61937.cpp:1018-1116`@b9d25e0, `Packer::next_dtshd_burst`.
   - The whole frame is the core plus every EXSS (sync `0x64582025`) after it, with the core size optionally padded to 4 bytes as FFmpeg's DTS parser does.
   - The frame is preceded by FFmpeg's 10-byte DTS-HD start code and a big-endian 16-bit size, then written as one Type IV burst.
   - Damaged-header handling is in the same function and in `dts_core_valid`.

7. **Pushing to the port.**
   - `evo_pt_push_packet` (`evo_pt.cpp:321-366`) appends each demuxed packet and calls `Packer::take_bursts` with `flush = packet_ends_frame(dtshd)`, which is true for DTS-HD (`iec61937.cpp:334-337`, `1118-1140`).
   - The bursts are then cut into port grains of 1024 frames × 4 bytes = 4096 bytes.

8. **Close and reset.**
   - Where: `evo_pt.cpp:273-307`.
   - Steps: 500 ms of null bursts; `sceAudioOutOutput(h, NULL)`; `sceAudioOutExClose`; 250 ms wait; `sceAudioOutExConfigureOutput(0, 0, 0xFF, 0xFF, 0)`; 400 ms wait.

9. **Seek.**
   - `evo_pt_reset` (`evo_pt.cpp:309-319`) clears the queues and calls `Packer::reset()`, which ends the core-only fallback (`iec61937.hpp`, added in 42d510e).

The commit message of 42d510e describes the change as: "each whole frame (core plus extension substreams) now goes out as an IEC 61937-9 Type IV burst (Pc 0x0211, 8192 bytes) on the 192 kHz Ex port in mode 4, as FFmpeg's spdif muxer does with dtshd_rate 192000. A frame too big for the burst sends its core, and the frames after it do too for 60 s".

The DTS-HD commit is the only one touching DTS passthrough beyond the original core support (`git log -- projects/evoplayer/core/src/audio/`: 02c6b09, 657b611, 9a39a78, cf54b08, 6ef0a49, 42d510e, 6af47b0). No remote branch changes the audio code relative to main (`git diff --stat main...<branch>` was empty for every branch).

---

## 3. Console API details

| Item | Value | Source |
|---|---|---|
| Open | `sceAudioOutExOpen(0xFF, 4)` (NID `6X6dp+07h4U`) | `evo_pt.cpp:23, 232-233`@b9d25e0 |
| HDMI switch | `sceAudioOutExConfigureOutput(0, 0, 4, 1 /*HDMI*/, 0)` (NID `VcE+gXSwFXI`) | `evo_pt.cpp:25-26, 243-244` |
| Write | `sceAudioOutOutput(h, grain)`; grain = 1024 frames × S16 stereo = 4096 bytes | `evo_pt.cpp:351-359`; `iec61937.cpp:402` |
| Drain / close | `sceAudioOutOutput(h, NULL)`, `sceAudioOutExClose(h)` (NID `0TfjSulCV2A`) | `evo_pt.cpp:285-288` |
| Reset | `sceAudioOutExConfigureOutput(0, 0, 0xFF, 0xFF, 0)` | `evo_pt.cpp:293` |
| Sink query | `sceAudioOutSysGetHdmiMonitorInfo(1, buf, 0x180)` (NID `Tf9-yOJwF-A`) | `bitstream.cpp:10, 73` |
| Rate / channels | 192000 Hz, 2ch S16 (1024 frames per grain) | `iec61937.cpp:399-402` |
| Timings | lead-in 400 ms, lead-out 500 ms, 250 ms after close, 400 ms after reset, at least 1000 ms between a reset and the next open | `evo_pt.cpp:45-49` |

**No new `sceAudioOut*` calls and no Sys mode are used for DTS.** Sys functions are used only for TrueHD (`carrier.sys`, mode 5).

**What mode 4 is, according to the research repo** (`docs/FINDINGS.md`@c3be9c2):

- `ExOpen` accepts modes in bitmask `0x61F`, that is modes 0-4, 9 and 10.
- Modes 3, 4 and 10 open a port of 1024 frames at 192000 Hz (lines 72-76).
- The kernel log names mode 4 `BITSTREAM DTS_HD_HR (192 kHz)` (line 137).
- In `ExConfigureOutput`'s descriptor table, mode 4 is "8 ch, codec index 5", and index 5 maps to the Sony-specific HDMI code `0xF0` (lines 51-65).
- An earlier attempt sent DTS-HD through mode 10. Mode 10 is `DDPLUS_JOC`, and the result was "clapping noises" (line 138).
- `sceAudioOutSysOpen` has its own larger table (modes 0..0x3a, `SysConfigureOutput` 0..0xff). Only mode 5 (MAT, the "768 kHz" port, 8ch S16, really consumed at 192 kHz) has been identified (line 142).
- **Neither repo has searched the Sys tables for a DTS-HD MA / HBR mode.**

---

## 4. Bitstream packing details

| Field | Value | Source |
|---|---|---|
| Pa / Pb | `0xF872` / `0x4E1F` | `iec61937.cpp:18-19`@b9d25e0 |
| Pc | `0x11 \| subtype << 8`; subtype = log2(period/512); for 48 kHz / 512-sample cores, period = 192000·512/48000 = 2048 frames, so subtype 2, Pc `0x0211` | `iec61937.cpp:31, 320-332, 1078, 1112` |
| Burst length | `(512 << subtype) * 4` = 8192 bytes for subtype 2 (10.67 ms at 192 kHz, i.e. 768 000 bytes/s) | `iec61937.cpp:1089` |
| Payload | `01 00 00 00 00 00 00 00 FE FE` + BE16 frame size + whole frame (core + EXSS) | `iec61937.cpp:37-40, 1102-1108` |
| Pd | bytes, rounded so `Pd % 16 == 8` (FFmpeg: "reportedly needed with some receivers") | `iec61937.cpp:44-45, 1110-1111`; FFmpeg `spdifenc.c:252-254` |
| Max frame | 8192 − 8 (burst header) − 12 (start code + size) = **8172 bytes** per 512 samples, about 6.13 Mbit/s | `iec61937.cpp:1090`; FFmpeg `spdifenc.c:232-233` |
| Overflow | core only for `rate*60/samples` frames (60 s), as FFmpeg's `dtshd_fallback_time` default; ended by seek | `iec61937.cpp:36, 997-1013`; FFmpeg `spdifenc.c:117, 227-248` |
| Core rate with no period | frame dropped, logged once | `iec61937.cpp:1078-1087` |

EVO's tests compare its output byte for byte with FFmpeg's spdif muxer at `dtshd_rate 192000` (commit message of 42d510e; vectors in `tests/data/dtshd/make_vectors.py`). The vectors are FFmpeg-encoded cores with synthetic EXSS of known sizes, not real MA or DTS:X content (`make_vectors.py` lines 8-11).

**The FFmpeg reference.**

- `dtshd_rate` accepts 0..768000 (`spdifenc.c:116`@8fdceb9).
- The period is `dtshd_rate*(blocks<<5)/sample_rate` (line 211). At 768000 the period is 8192 frames: subtype 4, 32768-byte bursts, and up to 32748 bytes of frame (about 24.6 Mbit/s).
- This is arithmetic from the code. EVO does not use it, and the stereo 192 kHz port could not carry 768000×4 bytes/s.

**VLC's reference** (relevant to your VLC fork).

- `write_buffer_dtshd` uses `period = fmt_out.i_rate * core.frame_length / core.rate` (`tospdif.c:484-485`@d66d489).
- On overflow it sends the core and sets `b_skip = true` with no timer: "Don't try to send substreams anymore" (`tospdif.c:495-507`).

---

## 5. EDID / sink detection

- **The buffer.** EVO reads `sceAudioOutSysGetHdmiMonitorInfo(1, buf, 0x180)`. It takes the sink name from offset 0x0B (13 bytes), the count from 0x94, and 8-byte entries from 0x98. It keeps `entry[0]` (coding) and `entry[1]` (channels) only (`bitstream.cpp:69-97`@b9d25e0).
  - FINDINGS describes the entries as `[coding type, channels, rate mask, 0, extra, 0, 0, 0]` (`docs/FINDINGS.md:88`@c3be9c2).
  - The research repo's example sink listed "DTS-HD (0x0B) 8ch ×2" (same line).
- **The DTS-HD check is coding 11 only** (`bitstream.cpp:38-39`; `evo_pt.cpp:141-145`).
- **No DTS:X check.** Nothing reads the rate mask or the "extra" byte (CEA-861 SAD byte 3, where DTS:X capability is signalled). DTS:X is sent to any sink that lists DTS-HD.
- **Empty format list.**
  - For DTS, an empty list means the core is sent. The code comment says "every DTS decoder plays the core, while DTS-HD needs both the decoder and the 192 kHz HDMI link" (`evo_pt.cpp:142-144`).
  - For other codecs, an empty list means "allow passthrough attempt" (`evo_pt.cpp:200-203`).

---

## 6. Verification status

- **The only hardware report for DTS-HD** is from PR #251 / issue #248, by contributor Arrdee81, read via WebFetch summaries of the GitHub pages; not verbatim, and the PR page was a stored copy from 2026-12-08.
  - Hardware: PS5 (not Pro), FW **12.02**, PS5 → Onkyo TX-NR7100 → LG C1.
  - A DTS-HD MA 5.1 file showed **"DTS-HD, 48 kHz, 5.1 ch"**, where it showed "DTS" before the change.
  - The receiver did not say "Master". The author could not confirm what it shows for MA from a known-good source.
  - The largest test payload was 5588 bytes, against 8172 bytes of room.
  - **DTS:X was not mentioned or tested.** The pages do not mention 7.1 or high-bitrate MA tests either; the author says they had no such file.
- **Maintainer status.** sainsaji (2026-11-28, PR #251): "Kept open for now: DTS-HD MA passthrough needs someone at the receiver". The PR was merged and #248 closed on 2026-12-10.
- **EVO's docs.**
  - The hardware note in `docs/hardware/audio.md:36-42`@b9d25e0 (PS5 Pro FW 12.70, soundbar, 2026-10-08) predates DTS-HD and covers DD, DD+ and DTS core.
  - The carrier table there (lines 66-71) still omits mode 4 / DTS-HD.
  - `docs/hardware/codec-support.md:65` and `README.md:74` list "DTS:X (bed)" as verified for **software decode to PCM**, not passthrough. `audio.md:19-21` says object audio is not rendered.
- **The research repo** (FW 12.70) confirmed the mode 4 name from the kernel log. Its line 123 lists DTS-HD Type IV 8192-byte bursts at 192 kHz, but it does not record a receiver result for DTS-HD.
- **Firmware range.** EVO's README supports FW ≤ 13.60 (`README.md` Install section). The mode tables were read from FW 12.70 `libSceAudioOut` (`iec61937.cpp:384`).

---

## 7. Open questions and uncertainties

1. **Is mode 4 really a 2ch, HRA-class link?** The kernel label `DTS_HD_HR` and the 192 kHz stereo port suggest so (inference). The descriptor table nonetheless says "8 ch" for mode 4. Whether the HDMI link actually carries 8ch HBR for this mode is unmeasured.
2. **Is there a Sys mode for DTS-HD MA over HBR?** It would be the analogue of TrueHD's `SysOpen(0xFF, 5)` / `SysConfigureOutput(1, 0, 5, 1, 0)`. `SysOpen` takes modes 0..0x3a, and only mode 5 has been mapped. Sony's Blu-ray player (`UHDBdPlayerCore` / `BdmvPlayerCore`) imports the Sys functions. If it bitstreams DTS-HD MA, its mode table holds the answer. **This is the most promising lead for lossless high-bitrate MA and DTS:X, and nobody has published it** (inference from FINDINGS line 142 and issue #248's "no available mode offers" HBR).
3. **Does the Onkyo's "DTS-HD" (not "DTS-HD Master Audio") mean the receiver sees the stream as HRA-class or MA?** The author left this unresolved.
4. **How often do real DTS:X / 7.1 MA frames overflow 8172 bytes?** No EVO data. Logging FFmpeg's "DTS-HD bitrate too high" warning, or EVO's notice line, on real discs would measure it.
5. **Whether a receiver shows "DTS:X"** when DTS:X EXSS is sent through the mode 4 / Type IV path is untested anywhere in these sources.

---

## 8. Sources

- EVO-PLAYER-PS5@b9d25e0:
  - `projects/evoplayer/core/src/audio/evo_pt.cpp` (1-441)
  - `projects/evoplayer/core/src/audio/iec61937.cpp` (18-50, 320-405, 997-1140)
  - `projects/evoplayer/core/include/evo/audio/iec61937.hpp`
  - `projects/evoplayer/core/src/audio/bitstream.cpp` (1-99)
  - `projects/evoplayer/core/src/services/PlaybackController.cpp` (1515-1545)
  - `tests/test_dtshd.cpp` (668-675)
  - `tests/data/dtshd/make_vectors.py`
  - `docs/hardware/audio.md` (1-111)
  - `docs/hardware/codec-support.md` (55-77)
  - `README.md` (60-90)
  - `CHANGELOG.md` (36)
- EVO commit `42d510ea165ac9f7d030375d090f1ce1fe92ff5d`: message and diff.
- EVO issue #248 and PR #251 on github.com (via WebFetch; the GitHub API was not available to this session).
- PS5-Audio-Passthrough-Research@c3be9c2: `docs/FINDINGS.md` (lines 45-88, 98-104, 121-142).
- FFmpeg@8fdceb9: `libavformat/spdifenc.c` (113-117, 170-264), `libavcodec/defs.h` (96-103).
- VLC@d66d489: `modules/audio_filter/converter/tospdif.c` (452-515).
