# Baseline and candidate validation

The reference build comes from commit `594a3fe0050bac3a3465b568068fdde4a52d943f`. The candidate build comes from `dbd2ac0536acb2f5cce28c8302f1fee9dc5b1b02`. Both cross-builds use the Starfish Dev job, an Ubuntu 24.04 runner and the same pinned ARM SDK and dependency set. [Baseline rerun](https://github.com/depius/uxair-webos/actions/runs/46583390470) · [Candidate run](https://github.com/depius/uxair-webos/actions/runs/46688145078)

| Metric | Baseline | Candidate | Measurement |
| --- | ---: | ---: | --- |
| Maintained C/C++ source files | 82 | 84 | Git, tracked files in `src/` |
| Maintained physical source lines | 13,179 | 13,265 | Git blobs, excludes tests, build tools and generated upstream sources |
| Maintained non-comment source lines | 12,220 | 12,287 | Lizard estimate |
| Removed unused functions | 0 | 2 | obsolete MP4 AAC wrapper and two-category history summary |
| Additional unreachable branches removed | 0 | 2 | Compiler-independent condition review |
| Duplicate implementations consolidated | 0 | 2 | Paired input reads and audio queue filtering |
| Confirmed defect categories addressed | 0 | 6 | Pairing snapshot, oversized settings read, partial resampler initialization, NDL probe table/timing, probe FILE handles and ambiguous package marker |
| Security/authorization findings addressed | 0 | 1 | Stale pairing keys after restart, also counted above |
| ARM compiler warnings | 1 | 0 | Warning lines in full build log |
| Host compiler warning lines | 5 | 4 | Four repeated HEVC probe warnings remain in both native logs |
| Cppcheck diagnostics | 33 | 27 | Same configured warning, performance and portability checks |
| Receiver executable bytes | 6,287,260 | 6,287,260 | Regular member inside the IPK |
| Compressed IPK bytes | 7,118,970 | 6,967,330 | Actual length from the rerun and candidate |
| Uncompressed installed bytes | 16,014,677 | 15,237,981 | Sum of data archive regular-file sizes |
| Private C++ runtime bytes | 2,229,132 | 1,452,436 | Regular member inside the IPK |
| Receiver direct dependencies | 13 | 13, identical | ELF DT_NEEDED comparison |
| Maximum required GLIBC | 2.7 launcher, 2.4 optional DSO | 2.7 launcher, 2.4 optional DSO | ELF version requirements, with the control DSO gated at 2.19 |
| Package-check peak traced Python allocations | 44,555,115 bytes | 7,461,480 bytes | Median of three host runs on the same baseline package |
| Package-check host wall time | 1.352 s | 0.058 s | Median of three host runs, preloaded input |
| Queue moves, set mirror audio origin | 8,128 | 384 | Instrumented move assignment, 512 alternating packets |
| Queue moves, subsequent audio FLUSH | 13,632 | 128 | Same workload, 256 video survivors and 256 remaining payload bytes in both builds |
| Peak TV RSS, CPU and startup time | Unavailable | Unavailable | Requires matched physical runs |
| Automated validation | Passed | Passed | Native, encrypted TCP, ASan/UBSan and ARM ABI pipeline |

The host queue fixture compiles the baseline and candidate copies of `receiver_ingress.cpp` with the same test clock, stub RAOP header and Windows x64 Zig C++ compiler. Enqueue 512 one-byte packets with alternating audio and video and monotonically increasing timestamps from 1. Count packet move assignments during `set_mirror_audio_schedule(257, 1)` and then `flush_audio_packets(0)`. Reset the counter immediately before each operation. The production regression runs the same 512-packet shape through the actual queue without instrumentation, checking order, packet counts and byte accounting. These measurements quantify data-structure work and make no estimate of TV frame pacing.

The permissions microbenchmark loads the baseline IPK once, imports the baseline and candidate `tools/ipk_permissions.py` modules, and runs each module's read-only `process` three times with the Dev app ID. Each iteration starts a fresh `tracemalloc` session. Its values measure Python heap allocations and elapsed time on the packaging host.

The separate [host CI run](https://github.com/depius/uxair-webos/actions/runs/46685734547) also passed. The first ARM-gated run of this exact revision timed out while downloading Ubuntu package recommendations. A fresh runner executed the same validation gates and passed the native suite.

## Artifacts

The downloaded IPK and corresponding-source archive matched the published SHA-256 manifest. The IPK contains 28 regular files in both builds. The private C++ runtime accounted for the entire 776,696-byte decrease in installed file bytes (4.85%). The compressed IPK fell by 151,640 bytes (2.13%). The receiver and probe binaries each retain their previous byte size. ELF32 ARM EABI5 soft-float, the interpreter, all compared DT_NEEDED sets, and required GLIBC/GLIBCXX versions match the reference. The launcher retains GLIBCXX_3.4.29. The header's webOS Installed-Size metadata measured 16,051,541 and 15,274,845 respectively.

The stand-alone debug files matched their packaged ELFs' entry points and text extents, and the symbol table and source-line sections were checked separately. Debug checksums were verified. The debug artifact includes link maps and the code generation comparison.

- Dev IPK SHA-256 `1fb0c7e455fc69be5cfd2a32006565a133af6ddb361af301fba4f8b93dda6f74`. [GitHub Dev IPK and corresponding source](https://github.com/depius/uxair-webos/actions/runs/46688145078/artifacts/15511935864)
- [ARMv7 debug files and link maps](https://github.com/depius/uxair-webos/actions/runs/46688145078/artifacts/15511835928)

## ARM optimization comparison

| Translation unit | O2 text/read-only bytes | Os text/read-only bytes |
| --- | ---: | ---: |
| `audio.cpp` | 4,890 | 4,338 |
| `receiver_ingress.cpp` | 13,413 | 10,554 |
| `direct_bufferstream.cpp` | 38,437 | 28,963 |

The same ARM SDK compiled each source with the original build defines and includes and the named optimization level appended. The figures come from GNU size. These object sizes exclude final link behavior and do not measure throughput. The candidate kept the original shipped optimization flags.
