# CineBeam Direct Video preview — engineering and hardware notes

## Scope and provenance

- Contributor: [@shehatesdenis](https://github.com/shehatesdenis).
- Upstream: [depius/uxair-webos](https://github.com/depius/uxair-webos), experimental branch `codex/direct-video-regression-20261209`.
- Base commit: `f07be860181a7967686efa1270ce3a24e0ed39e2`.
- Manually tested local code commit (before documentation-only packaging changes): `8deebb80841e6cde1ee49627ae55bceeefdbbb85`.
- Hardware: LG CineBeam HF65LSR, ARMv7, Rockhopper release 4.1.0-2012 (goldilocks-glacier), Starfish; local build on macOS ARM64.
- Test date: 2026-12-14 (Direct Video Stage 6). Upstream's B7/NDL acceptance records do not validate this fork.

## Implementation overview

The branch retains upstream's development-only BUFFERSTREAM receiver and its original GPL notices. It adds firmware-specific Starfish ABI compatibility and dynamic PulseAudio output for music and 60 FPS mirroring. Direct Video continues using Starfish video and PCM rather than the mirroring audio worker.

For authenticated clear HLS sessions, it supports sender-mediated virtual manifests (`mlhls://localhost/`, not a local HTTP fetch), bounded manifest response handling, separate audio rendition selection, YouTube condensed segment URL expansion, MPEG-TS / packed ADTS AAC, and aligned HEVC/AAC fragmented MP4 with independent initialization segments. Decoder and network limits remain bounded. Media encryption and unsupported protected samples are rejected; no protected media decryption is added.

For the tested split streams, PCM feed lead is 550 ms; aligned HTTPS HEVC streams prefetch two segments before decoder startup. Pause/resume rebuilds the decoder to work around firmware audio corruption, then uses `ptsToDecode` and trims PCM to the requested point. Reference pictures are still supplied. The receiver reports the callback timestamp and has a timeout fallback to segment-start resume. The implementation is experimental and may behave differently on other firmware.

## Hardware observations

| Workflow | Manual result |
| --- | --- |
| YouTube clear HLS, H.264 / MPEG-TS + packed AAC | Full HD video and audio, pause/resume, seek; confirmed by tester |
| Kinopoisk clear HLS, HEVC / fMP4 + AAC / fMP4 | Full HD video and audio, pause/resume, seek; confirmed by tester |
| Music and H.264 mirroring at 30/60 FPS profiles | Earlier manual testing passed; repeat regression testing on release candidate is recommended |

The Stage 6 log recorded six successful exact-resume callbacks, without a target-timeout fallback in that test. Measurements below are callback timestamp differences, not optical display measurements or independent A/V latency measurements. A zero callback difference does not prove a sub-frame display guarantee.

| App | Requested position (s) | Observed position (s) | Callback delta (ms) |
| --- | ---: | ---: | ---: |
| Kinopoisk | 158.606 | 158.606 | 0 |
| Kinopoisk | 161.842 | 161.880 | +37.722 |
| Kinopoisk | 166.066 | 166.080 | +14.211 |
| YouTube | 174.901 | 174.901 | 0 |
| YouTube | 177.739 | 177.739 | 0 |
| YouTube | 180.264 | 180.264 | 0 |

Mean absolute callback deviation: 8.656 ms; maximum: 37.722 ms. The tester confirmed no perceptible rollback and clean, synchronized audio. At 25 FPS one frame is 40 ms. The session continued until another user pause. This is limited manual hardware evidence, not a long-duration soak or certification.

## Upstream review checklist (not yet complete)

- [ ] Scope the C++11 ABI change per firmware/build option; verify the B7 and other Starfish targets instead of globally assuming ABI 1. Review runtime library compatibility on non-CineBeam devices.
- [ ] Review the idle RAOP coexistence admission rule: enforce and test that the RAOP reservation and Direct Video session belong to the same authenticated sender. Review all network/redirect and URI boundaries, especially authenticated virtual manifests, against SSRF and cross-session response injection. The preview is intended only for trusted LAN testing until reviewed.
- [ ] Replace the narrow 163-byte `EVENT` compatibility heuristic with a fully understood, bounded authenticated message parser. Ensure ACK deadlines and ownership remain strict.
- [ ] Review PCM worker failure propagation, queue drops, timestamp synchronization, pause/flush and bounded teardown. Verify the exact-resume timeout path and seek near segment boundaries/end of stream.
- [ ] Investigate Starfish/GStreamer warnings and the previously observed persistent `video-sink-Queu` thread after teardown; repeated decoder recreation may exacerbate resource leaks.
- [ ] Add host regression tests for split HLS, malformed manifests, packed AAC, fMP4 audio, exact resume, and sender isolation; run full native sanitizers and both build targets. CI has not yet been verified for this branch.
- [ ] Run long-duration playback, repeated start/stop and seek, pause/resume, network delay and reconnect tests. Re-test music/mirroring and the separate dev/stable install paths.

## Diagnostics and reporting

Report device model, firmware, exact build commit, receiver mode, expected/observed behavior and sanitized logs. Useful log markers: `[cinebeam-exact]`, `[cinebeam-resume]`, `[cinebeam-prefetch]`, `[split-audio]`, `[packed-aac]`, `[split-fmp4]`, `[reverse-event]`, and `[direct-session]`. Never publish raw session logs, pairing keys, credentials, private network details or signed media URLs.

## Credits and distribution

This work extends the existing UxAir Direct Video development rather than implementing a new receiver. Credit to @depius, FDH2/UxPlay (including the FCUP/condensed HLS reference), Daniel Filho and upstream contributors. [Kodi's Starfish implementation](https://github.com/xbmc/xbmc/blob/21.3-Omega/xbmc/cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecStarfish.cpp) informed the decode-target investigation. All original GPL-3.0-or-later notices and dependency attribution are preserved. See [THIRD_PARTY.md](../THIRD_PARTY.md). Use `tools/source-package.py --direct` for the corresponding source distribution.

## CineBeam memory update

The RTP worker now releases superseded artwork and bounds artwork and text before allocation. The music view reuses repeated covers, samples tint from the decoded surface, scales large opaque square covers to their display size and releases textures at session end. Split HLS drops the compressed video response before downloading separate audio.

On an LG HF65LSR, a standalone SDL software-rendering harness replaced a 1024×1024 JPEG 40 times at 1920×1080. Peak process RSS fell from 22,448 to 14,880 KiB. This isolates artwork rendering and excludes live AirPlay, hardware video decoding and GPU memory. Idle receiver PSS remained about 13 MiB. Run `python3 tests/rtp_cover_ownership_test.py` after bootstrapping UxPlay to exercise the pending-buffer handoff under sanitizers.

The updated DEV executable started on the projector. Live music and Direct Video regression testing remain pending. The host MPEG-TS suite passed. The extended fMP4 suite failed the UHD HDR rejection check on macOS, where the demuxer reported unspecified transfer characteristics. HDR support is outside this preview.
