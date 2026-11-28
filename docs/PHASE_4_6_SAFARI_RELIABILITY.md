# Phase 4.6 Safari Direct Video reliability

## Failure timeline

The primary B7 trace was `uxair-phase45.log`. The comparison trace available locally was `uxair-dev.log`, which matches the earlier report's 34 sessions. The exact filename `uxair-dev(2).log` was unavailable. The primary trace contains 13 terminal records and no normal EOS.

| Generation | Decoder | Play / reverse socket | Verified sequence and outcome |
| --- | --- | --- | --- |
| 1 | 1 | 4 / 5 | Play socket closed after 200. Two AV1 probes failed. Handoff expired during a third probe. Reverse event 1 timed out later. |
| 2 | 4 | 6 / 7 | Playback and sender seek. Reverse syntax failure after ACK of event 4. Playback continued after another seek until the Play socket closed. |
| 3 | 13 | 9 / 10 | H.264 playback outlived RAOP teardown and reverse framing failure. Eight seek restarts, explicit Pause requests and authenticated playlist removal followed. |
| 4 | 14 | 11 / 12 | Playlist removal during manifest fetch. Both sockets closed with Stop pending. |
| 5–6 | 15–16 | 13 / 14 and 16 / 17 | Same 1080p HEVC segment 9 exhibited an equal prior/current DTS at 35.966666667 s and different PTS values. Both reverse channels had failed syntax validation earlier. |
| 7 | 17 | 19 / 20 | One-shot Play socket close, first H.264 frame, two-second handoff expiration and then reverse ACK timeout. |
| 8 | 19 | 22 / 23 | Sender seek and explicit Pause. Both authenticated channels eventually closed while the decoder had resumed. |
| 9 | 20 | 25 / 26 | One-shot Play socket close, first HEVC frame, two-second handoff expiration and then reverse ACK timeout. |
| 10 | 22 | 27 / 28 | Reverse syntax failure after ACK of event 4. Play socket closed while decoder was playing after a sender seek. |
| 11 | 23 | 30 / 31 | Three actual AV1 probe results exhausted the provided candidates. The reverse loading event timed out later. |
| 12 | 25 | 32 / 33 | Playback after seek, reverse syntax failure after ACK of event 4, then Play socket closed. |
| 13 | 26 | 35 / 36 | 720p HEVC segment 2 started 208.333 ms before the previous decode interval ended. Reverse link was attached when the backend rejected the timeline. |

## Before implementation

- FFmpeg-generated 30 fps and 24 fps HEVC fMP4 samples reproduced the captured decode comparisons with respectively one and five frame durations subtracted from the next video track's `tfdt`. Both reached the old backward-DTS gate. The 1080p capture's different PTS values rule out deduplication on those log records alone.
- Two aliases of a real AV1 fMP4 fixture, one declaring AVC and one omitting `CODECS`, demonstrate why a manifest alone cannot identify the format. The captured 744-segment and 73-segment masters each supplied multiple actual AV1 candidates. Their private playlist contents were unavailable.
- The three handoff expirations show one authenticated Play exchange, a close, and no authenticated successor request or reverse ACK. The present trace establishes expiry, with Safari's reason for ending the connection unresolved.
- Syntax failure followed an already-resolved reverse event six times. The trace contains no failing response bytes or parser error name. Recorded pauses originated in authenticated sender commands.

## Confirmed causes and remaining questions

| Area | Confirmed behavior and change | Open evidence |
| --- | --- | --- |
| Reverse framing | The pinned parser rejected a 4,736-byte valid reply at byte 4,138 when fed one byte at a time. The same reply passed in a single chunk. Its header callback double-counted fragmentation overhead and reported the generic syntax reason with parser code `HPE_USER`. Reverse replies now use the dispatcher’s 8 KiB wire-byte limit. Status, body framing, session identity, timeouts and encrypted records still undergo their existing checks. Rejection logs now include the parser error name, buffered prefix length and record number. | The production trace lacks the reply bytes and parser codes, so the six observed failures may have a different syntax cause. An ID-less ACK arriving during another outstanding event is still ambiguous. |
| HEVC overlap | The 1080p sample timestamps have equal DTS and different PTS. The 720p raw `tfdt` goes back five sample durations. The receiver can discard one repeated compressed HEVC sample only when DTS, PTS, duration and access-unit bytes match the previous sample and the next distinct sample starts on the expected boundary. The audio clock is independent. An explicit discontinuity or initialization change continues to start a new epoch. | The source needs a corrected timeline or a declared transition when either captured overlap includes different samples. The receiver keeps rejecting those cases. |
| Control ownership | The prior handoff required a fresh `GET /playback-info` or another Play. A matching authenticated session can now claim ownership by supplying a valid rate, scrub or stop request during the existing grace. A read-only scrub can also identify its replacement connection. Rejected controls do not claim ownership. The last accepted command, decoder generation and socket roles appear in close diagnostics. | No qualifying successor or reverse ACK was recorded for generations 1, 7 or 9. The expiration remains appropriate when both continuity signals are absent. |
| Seeks and state | An authenticated seek reached the backend on each observed restart. The queue now replaces adjacent pending seeks in the same generation, the player applies the latest target after a short bounded quiet period, and an identical request during convergence reuses the current decoder. A seek keeps known VOD duration and reports the pending position while readiness remains false. Playback reports the actual decoder position once loaded. | The older capture lacks the original numeric targets and does not establish why Safari requested each seek or Pause. Seek landing still uses the HLS random-access interval. Explicit Pause is authoritative. |
| Variant selection | The master policy rejects declared AV1, unsupported profiles and HDR, incompatible audio declarations and separate audio-only renditions, and out-of-budget metadata. It prioritizes declared compatible candidates, peak-rate budget, picture size and cadence. Compatible AVC is preferred on a geometry/cadence tie, then effective average bandwidth orders equivalent choices. A bounded clear fMP4 init probe detects actual AV1 before fetching its media segment, and redirect aliases are probed only once. MPEG-TS and ambiguous fMP4 still use actual demux validation. | The older captured masters contain no evidence that a usable H.264 or HEVC variant was provided. The new selection logs identify the ranked and actual candidates without revealing URLs. |

References [RFC 9112 HTTP message framing](https://www.rfc-editor.org/rfc/rfc9112.html#name-message-body-length) · [llhttp callbacks](https://llhttp.org/) · [RFC 8216 HLS continuity and master playlists](https://www.rfc-editor.org/rfc/rfc8216.html).

## LG B7 acceptance

1. Launch the DEV app through the TV launcher. Replay the same failing Safari pages and a clear local H.264/AAC clip for at least 90 seconds. Confirm moving picture and synchronized sound.
2. Seek repeatedly, then seek to distinct forward and backward positions. Confirm the number of decoder restarts, loaded range and reported position. Pause and resume from Safari.
3. Repeat both HEVC websites and a known 4K30 SDR fixture. Capture previous/current DTS and PTS, raw boundary, duplicate-removal result and terminal state. A source reset or different overlapping pictures should produce the specific timeline diagnostic.
4. Try a master offering AV1 and AVC or Main8 HEVC, then an AV1-only master. Check the selected codec and geometry. Confirm reverse ACKs and any handoff in the sanitized log, then switch between Direct Video, H.264/HEVC mirroring, and RAOP. Check PIN pairing and Magic Remote operation.
