# ARMv7 build and distribution audit

## Baseline and growth

The Linux x86-64 SDK, target CPU, glibc ABI, dependency pins, FFmpeg demuxers/decoders, private OpenSSL symbol visibility, Go version and CLI lockfile come from the existing Starfish Dev pipeline. A fresh checkout builds with `tools/build.sh --media=starfish --development` on its supported host. The baseline passed native/ASan/UBSan, encrypted TCP and packaged ARM ELF checks in [run 46203455839](https://github.com/depius/uxair-webos/actions/runs/46203455839). The downloaded package matches commit `594a3fe0050bac3a3465b568068fdde4a52d943f` and SHA-256 `51216537700bd1781c0d1462bf78c4586e4505a56809d8fd4c0116390f6037c3`. The table uses actual file bytes. Installed bytes sum regular members of the data tar including package metadata, excluding filesystem allocation/padding.

| Measured bytes | 1.3.0 Starfish | 1.4.0-dev baseline |
| --- | ---: | ---: |
| Compressed IPK | 2,765,810 | 7,118,972 |
| Installed file bytes | 6,985,359 | 16,014,677 |
| Installed regular files | 17 | 28 |
| Receiver executable | 4,110,212 | 6,287,260 |
| Native URI probe executable | — | 4,348,048 |
| Optional video control DSO | — | 2,234,356 |
| Private SDK C++ runtime | 2,229,132 | 2,229,132 |
| QR bitmap | 498,222 | 498,222 |

The optional probe and control library account for 6,582,404 of the 9,029,318 additional installed bytes. The receiver gained 2,177,048 bytes. Other additions include a 200,116-byte CA bundle and license notices. The Dev probe statically includes private network and TLS libraries, preserving the isolated hardware diagnostic and avoiding interposition with the firmware. The receiver links private FFmpeg for parsing and audio decoding. Starfish still handles video decoding. The 69,772,558-byte corresponding-source tarball is a separate download containing original dependency sources. The stable artifact matched its local SHA-256 manifest (`ec9e858d9e2034a4fc4954539b48f05cb1f6ec7444a0eb66feb5a46f58a20063`).

The baseline receiver ELF has 4,685,920 bytes of text, 1,005,752 of read-only data and 1,524,348 of BSS. BSS is virtual zero-initialized storage. The standalone probe contains 3,318,992 bytes of text. The private runtime contains a 365,776-byte ordinary symbol table and a 410,821-byte symbol-name table. Their removal has a direct installed-size benefit. The non-allocated sections do not predict a corresponding TV RSS improvement.

## Changes and checks

* Strip the staged Dev C++ runtime with the pinned SDK's `--strip-unneeded`. Compare its complete wide dynamic symbol and version-info output before and after stripping. The existing final package check verifies the receiver's runtime versions, weak Starfish imports, shared-library dependencies and ARM interpreter. The optimization run archives matching SDK symbols, receiver and probe symbols/line tables, link maps, commit and checksums outside the IPK. For manual symbolization use the debug ELF for the recorded commit with the SDK's addr2line and the module-relative instruction address.
* Package staging now requires both compiled backend and package-variant markers before creating/replacing staging files. Previously a missing variant marker fell through to the requested identity. The regression test removes that marker and checks that staging never starts.
* Permission verification previously decompressed, copied, recompressed and reconstructed the entire archive in read-only mode. It now walks the same member/path/mode/duplicate checks and returns the input unchanged. The write path still normalizes permissions. An integration test covers both identities, forbidden file types, unsafe modes, payload preservation and a read-only check that forbids compression.
* A repeatable Windows CPython host experiment ran `ipk_permissions.process(data, id, True)` three times on the same baseline IPK with data preloaded and `tracemalloc` restarted for each iteration. Median wall time fell from 1.394 s to 0.062 s and median peak traced Python allocations from 44,555,153 to 7,461,627 bytes. These measurements describe the packaging host.
* The audit workflow selects only the separately identified Starfish Dev target on this branch. It runs the same native and encrypted TCP gate as the original feature branch. Its debug artifact includes `ARM_CODEGEN.tsv`, an independent comparison of the SDK's `-O2` and `-Os` on audio decoding, ingress and BUFFERSTREAM. It recompiles only temporary objects using the original Ninja command. Per-object text/read-only-data sizes do not establish device CPU performance. The shipped code retains the existing speed/size flags.

## Build constraints and outstanding work

The receiver has 13 direct DT_NEEDED entries in the baseline, including the LG Starfish/ACB libraries, SDL2/SDL_ttf, Luna/GLib and the private C++ runtime. It loads optional firmware features at runtime. The launcher and private C++ runtime require at most GLIBC_2.7. The optional control DSO is separately checked against GLIBC_2.19, and all seven public entry points must remain exported. Removing apparently unused shared symbols by source-name search would break this ABI. Project configuration chooses one media backend per package. GStreamer does not appear among the receiver's mandatory imports.

* **Medium, build reproducibility.** Dependency archives and SDK are checksum pinned. Local dependency caches rely on configuration stamps. Incomplete unpacking or hand-edited cache contents warrant a clean build before publishing. The workflow runs from a fresh checkout. Git revision matching and content/ABI validation are distinct from a demonstration of bit-identical archives: ares, gzip, tar headers and build IDs can contribute differences.
* **Medium, throughput and startup.** Whole-program LTO, linker GC across private static dependencies, runtime sharing between the debug probe and receiver, and changing target-wide optimization flags require separate comparative builds and target measurements. The private runtime symbol reduction has a narrow ABI check. Preserve callback registries, weak firmware methods, unwind data and firmware-specific compiler defaults when considering broader changes.
* **Low, assets.** The two committed BMPs and launcher icons serve app/SDL entry points. QR reproducibility and exact art/layout are already tested. Fonts are selected from the platform. Removal of duplicated license text or the trusted CA bundle would affect attribution or HTTPS support.
* **Hardware.** Verify cold/warm DEV launches, pairing, direct HLS, secret-free diagnostics, native probe symbol loading, rapid re-entry and mirroring/RAOP after returning to the launcher. Inspect on-TV RSS and CPU under matched content and temperature. Host checks cannot measure B7 scheduler, dynamic loader or decoder performance.
