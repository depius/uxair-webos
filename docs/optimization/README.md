# UxAir 1.4 development optimization audit

The audit branch is `codex/optimization-1.4`, based on Direct Video Phase 4.6 at `594a3fe0050bac3a3465b568068fdde4a52d943f`. At branch creation, stable `main` and `v1.3.0` pointed to `d453a49cee41b0ce5e0f2d3654c3e658da776c73`. The branch uses its own worktree. The older working checkout contains user modifications, and the Direct Video checkout contains a local feasibility document. The audit used committed revisions from both histories and did its edits in the optimization worktree.

The original [baseline run](https://github.com/depius/uxair-webos/actions/runs/46203455839) and the [baseline rebuild](https://github.com/depius/uxair-webos/actions/runs/46583390470) passed the Linux host and ARM package gates. The equivalence criterion is the same committed source and pinned build inputs with the same test and ABI gates. The compressed archive hashes differ between builds. [Build and package analysis](build.md)

## Initial inventory

The baseline contains 295 tracked files and 5,921,552 Git blob bytes. Its 82 maintained C/C++ source and header files under `src/` contain 13,179 physical lines and 12,220 estimated non-comment lines. The test tree has 84 tracked files, the tools tree has 35 and the docs tree has 64. The per-file inventory records both text and binary bytes. The line and complexity measurements use lizard 1.17.31. Conditional branches and C++ lambdas affect its complexity estimates. [Per-file baseline](baseline-inventory.tsv) · [Inventory script](inventory.py)

Of the baseline Git content, screenshots use 3,124,328 bytes, maintained native sources use 709,237 bytes and tracked assets use 790,033 bytes. The 2,705,823-byte marketing screenshot contributes to checkout size. Build staging packages selected runtime assets only. The generated QR bitmap is 498,222 bytes and the CA bundle is 200,116 bytes.

| Largest native file | Physical lines | Main responsibilities |
| --- | ---: | --- |
| `src/main.cpp` | 1,464 | Launcher, receiver/UI coordination, mirror/audio pacing and teardown |
| `src/direct_hls.cpp` | 1,238 | Playlist ranking, TS/fMP4 probing, track timelines and PCM |
| `src/direct_bufferstream.cpp` | 915 | Segment workers, backend lifecycle, queueing, pacing and seek |
| `src/direct_video.cpp` | 776 | Authenticated ownership, command queue, feedback and reverse state |
| `src/shell.cpp` | 683 | SDL renderer, textures, screen layout, diagnostics and input |
| `src/hevc_probe.cpp` | 511 | Isolated firmware capacity and timing diagnostics |

| Largest estimated function | Non-comment lines | Estimated cyclomatic complexity |
| --- | ---: | ---: |
| Receiver `main` | 1,319 | 629 |
| `direct_demux_segment` | 455 | 260 |
| HEVC probe `main` | 286 | 131 |
| `DirectBufferstream::download` | 273 | 125 |
| `DirectSession::request` | 268 | 222 |
| `DirectBufferstream::tick` | 186 | 126 |

### Architecture and dependency review

| Boundary | Ownership, limits and validation reviewed |
| --- | --- |
| Build and UxPlay integration | CMake selects one LG backend. UxPlay 1.74, llhttp, PlayFair/RAOP and discovery live in the pinned upstream tree. Build scripts generate hashed-source allocation guards, lifecycle hooks and the Dev protocol dispatcher. Those generated C files and downloaded libraries are outside the 82-file maintained source count. CI builds from a fresh checkout. |
| Control and network | UxPlay callbacks hand audio/video to `Receiver`. The Dev dispatcher validates HTTP/RTSP framing and encrypted record size before the bridge constructs a session response. Session ownership binds authenticated controller identity, transport and generation. TCP tests exercise normal handoff, replay rejection, malformed framing and recovered connections. |
| Receiver and media | Ingress owns a bounded packet deque. Transport and audio epochs discard stale work. The foreground loop owns the pending packet and clocks, then feeds Starfish or NDL. Starfish/ACB and NDL callback retirement use separate implementations because firmware load, unload and window contracts differ. GStreamer is a firmware dependency in this stack. The packaged receiver has no direct GStreamer import. |
| Direct HLS | The relay validates URLs and redirects, pins resolved addresses, imposes transfer/deadline limits and rejects unsupported media protection. Demux checks container, codec and per-track fMP4 timing. Cancelled or replaced generations isolate loader work. Audio converts to PCM and the hardware path owns video decode. |
| UI and persistence | SDL input deduplicates wheel clicks, and shell tracks texture/cover lifetimes. Luna foreground/screen-saver work goes to its own GLib loop. Data-dir and log tests cover the B7 execution UIDs, pairing snapshots and settings. Existing sanitizer tests drive diagnostics, rendering, teardown and both media adapter mocks. |
| Package and release | Pinned SDK/third-party downloads, Node packager lockfile, app metadata and ELF verification control deployment. Compiler flags preserve symbol isolation with firmware OpenSSL/FFmpeg. License notices, CA bundle, icons and QR are tracked or staged by explicit rules. Debug probes have documented launch paths. [Attribution](../../THIRD_PARTY.md) |

The pinned UxPlay archive contains 63 C files and headers in its library tree, including 4 llhttp and 7 PlayFair files. These have 29,297 physical lines and 1,484,808 source bytes before build-time instrumentation. This count describes the archive library tree and includes platform alternatives. FFmpeg, OpenSSL, libplist and curl contribution is tracked as pinned static dependency inputs. The source archive includes their original archives. The ELF and package analysis covers the resulting linked binaries rather than attributing every final byte to a library.

The most frequently included project headers are `settings.h` (8 direct includes), `direct_video.h` (7), `identity.h` (6), and `media.h`, `shell.h` and `hls_relay.h` (5 each). Review used build membership, dynamic-symbol inspection, history, callbacks and tests in addition to lexical searches. In particular weak LG methods, Go exports, NDL callbacks and the native URI probe have runtime consumers.

## Implemented changes

| Change | Evidence and regression coverage |
| --- | --- |
| Reload authenticated pairing keys as one snapshot | A receiver restart previously inserted file contents into the existing in-memory set, retaining keys removed from disk. Replace the set on a successful read, and leave the receiver offline if the store cannot be read. The parser bounds reads using the existing 64-key registration cap. Tests alternate snapshots 128 times, cover LF and CRLF, and check removal and the limit. |
| Bound settings reads | The existing 16-line and 80-byte checks ran after a full line allocation. The fixed-size read includes the header, CRLF and all valid lines. Parse/validate before replacing settings. The test covers the full valid shape and a file that exceeds it. Pairing and settings share one complete-read helper. |
| Reuse audio decode objects and raw PCM storage | RAOP PCM already arrives in an owned packet. It keeps its original buffer through validation, gain and feed, avoiding one payload allocation/copy. The compressed path allocates packet and frame wrappers once per configuration and preserves FFmpeg padding and ownership. On a resampler initialization error the incomplete resampler is freed before re-use. Tests verify PCM pointer identity, repeated AAC decode and codec changes. Existing Direct HLS fMP4 uses its track-aware decoder. |
| Compact mixed audio/video queue once | Erasing audio one packet at a time moved deque elements repeatedly under the receiver mutex. A stable compaction touches each packet once. The test interleaves 512 packets and checks origin filtering, FLUSH, survivor order and byte accounting. Capacity and pacing rules are preserved. |
| Harden and simplify local probes | The NDL probe guessed an offset-table capacity from file size. It now walks the access unit delimiters with constant auxiliary memory and checks file sizing and timing arguments. Its host test covers first/last delimiter, truncated suffix and repeated traversal. The generic media probe closes both input files on initialization failure via RAII. |
| Remove four obsolete or unreachable paths | Removed the uncalled legacy MP4 AAC wrapper and two-category history helper after checking callers and history. Removed two branches whose surrounding condition made them unreachable in the main loop, preserving the existing audio-only Now Playing UI. The packet-retirement and state-file changes each consolidate a pair of previously separate implementations. |
| Validate full Direct session teardown repeatedly | The Direct session test creates and releases 128 reverse socket pairs, waits for worker teardown and verifies peer EOF to catch a descriptor retained by the worker. |
| Optimize Dev package and stage validation | Strip the private C++ runtime with the pinned SDK and verify its dynamic exports and version tables. The packager now requires the compiled variant marker, and read-only permission verification skips archive reconstruction. The debug artifact includes separate ELF symbols and link maps. [Build audit and host microbenchmark](build.md) |

## Static-analysis triage

Cppcheck 2.22.0 ran against both `src/` trees with `--enable=warning,performance,portability --std=c++11 --platform=unix32 --inline-suppr`. The raw diagnostic count went from 33 to 27. The six removed diagnostics cover two unreachable branches, two probe FILE ownership paths, and two local NDL probe analysis warnings. Review of the latter found the mis-sized allocation and replaced the indexed table. The other findings include three size-type formatting warnings on the modelled target, declaration-time initialization warnings in structs also populated on successful parse/admission, and firmware-call exception warnings. Cross-compiler logs and firmware behaviour are a separate source of evidence. A return-by-reference suggestion for a snapshot was left as a value to preserve ownership. Clang Static Analyzer and TSan results are unavailable. The baseline and candidate host suites use ASan/UBSan and include deterministic malformed-input tests.

## Remaining work in priority order

1. **High, hardware.** Observe Starfish first-frame and EOS behavior on the B7 and repeat the Phase 4.6 Safari scenarios. The hardware log established real, non-identical HEVC overlaps. The audit does not reinterpret those timestamps. Check real pause, seek and continuity after a Safari transport replacement.
2. **High, reliability.** Measure B7 4K60 HEVC over a matched long soak. Record queue depth, feed retries, A/V offset, CPU and peak RSS. The calculated payload-copy reduction and host packaging benchmark do not quantify TV CPU or memory.
3. **Medium, maintainability.** Extract a mirror/audio session coordinator from `main` behind existing ingress/lifecycle tests first. Separate Direct HLS fragment parsing from demux clock state only with the signed-PTS, discontinuity and alternate-track fixture corpus in place. Both changes should keep existing hardware API schedules and feature gates.
4. **Medium, robustness.** Exercise firmware exception and cleanup paths on the B7 and review all callback ownership under a Linux TSan fixture build. Keep early HEVC preroll and the optional firmware URI methods until their hardware dependency is understood.
5. **Medium, package and startup.** Profile cold and warm launcher time and map live pages before altering broad optimization flags, dynamic loading or optional probes. Review a separate source for firmware-linked dependency advisories alongside the pinned build process.
6. **Low, architecture.** Separate UI and diagnostics presentation incrementally. UI input de-duplication, OLED dimming and live-render cadence have distinct user-facing behavior and should continue to be verified on device.

## Physical LG B7 acceptance

Install the Dev app alongside stable UxAir. Record commit, package checksum, webOS version and test media. Use the same content, device, Wi-Fi and settings for the baseline and optimization build.

1. Cold-launch and relaunch via the TV launcher. Check discovery, PIN pairing, saved identity, navigation, diagnostics, Magic Remote and exit.
2. Mirror H.264 and HEVC at 720p, 1080p and 4K, including 30 and 60 FPS configurations. Confirm hardware decode, picture and sound, then rotate or switch resolution and reconnect. Run a longer 4K60 HEVC session and collect sanitized feed, CPU and RSS observations.
3. Play RAOP with PCM, AAC, AAC-ELD and ALAC using negotiated modes. Check volume, gapless transitions where available, pause/FLUSH, and switching between audio, mirroring and Direct Video.
4. Play clear H.264/AAC and Main8 HEVC HLS on Safari. Verify moving picture, synchronized sound, rapid and distinct seeks, pause, resume, stop, and natural EOS. Repeat against prior failing sites and check the recorded codec, transition and terminal reason.
5. Cancel pairing and interrupt and reconnect streams repeatedly, including an app restart during playback. Ensure the UI returns and resources settle after playback. Confirm usage history, settings and log rotation persist across launches.

## Candidate measurements

The final comparison is recorded in [validation.md](validation.md).
