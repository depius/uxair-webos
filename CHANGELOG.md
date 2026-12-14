# Changelog

## 1.4.0 CineBeam preview 1 (experimental, 2026-12-14)

- Adapted Starfish C++ ABI and standalone/60 FPS mirroring PCM output for LG CineBeam HF65LSR.
- Extended authenticated clear HLS playback to split H.264/HEVC video and AAC audio, including packed AAC and aligned fMP4.
- Added bounded FCUP manifest handling, condensed HLS URL expansion, segment timeout retries and two-segment HEVC prefetch.
- Added decoder restart on resume with experimental exact `ptsToDecode` positioning and PCM trimming; six hardware resume callbacks were within 37.72 ms of the request.
- Preserved development app ID and existing DRM rejection. Not production-ready: review ownership, ABI scope, reverse events, resource lifetime and full CI. See [CineBeam engineering notes](docs/CINEBEAM_DIRECT_VIDEO.md).

All notable changes to this project are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and this project follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.3.0] - 2026-11-17

### Fixed

- Prevent unintended Starfish mirroring disconnects when the 512-packet queue fills with future-dated audio; preserve due audio and progressing video using bounded pressure relief.
- Coalesce duplicate session resets, close receiver ingress atomically, and reject RTP callbacks from retired session epochs.
- Fix startup on older webOS 3.4 systems where jailed OpenSSL cannot access `/dev/random` (thanks to [afds](https://github.com/depius/uxair-webos/pull/13)).
- Avoid SDL symbols unavailable on SDL 2.0.3 so History and cover-art rendering work on older webOS 3.x systems (thanks to afds).

### Changed

- Add audio/video queue occupancy, timing, Feed activity, pressure-drop and reset-suppression diagnostics.
- Starfish webOS 3–4 remains Stable; NDL webOS 5+ remains Public Beta, without physical validation of the current NDL build.
- The owner reported three days of stable B7 mirroring after the queue fix and subsequently accepted the combined 1.3.0 TEST candidate. Under exceptional pressure, shedding far-future audio may cause brief audible gaps.

## [1.2.0]

Starfish is Stable for webOS 3–4. The owner accepted the exact Starfish build at `9af36d1b2e3902bfa26ab349140af394b3b95a3f` on an LG OLED B7 with webOS 3.9. NDL for webOS 5+ is Public Beta / Experimental with no current-build physical validation. The 1.1.0 development series and its [published GitHub release](https://github.com/depius/uxair-webos/releases/tag/v1.1.0) remain part of the project history.

### Compatibility and security

- One shared source tree with separate Starfish/ACB webOS 3-4 and NDL DirectMedia webOS 5+ packages. NDL remains physically unvalidated for this release.
- B7 private-state compatibility, RAOP FLUSH/resume and normal sender TEARDOWN classification, closing-generation ingress protection, split HEVC headers and bounded-preroll audio progress.
- Shared Now Playing cover/title/progress with corrected render scheduling; Starfish remote Exit and opt-in background policy retained.
- Bound production sender-controlled allocations before use, validate allocation failures, reduce package-internal writable permissions, lock packaging dependencies and disable npm lifecycle scripts.
- NDL-only callback retirement waits for active dispatch and rejects retired session identities; checked window binding/placement and partial Load cleanup; failed Unload/Quit prevents unsafe reuse. A finite 1024-Load callback-identity budget requires process restart rather than recycling identities without a vendor quiescence guarantee.
- Preserve the production app ID and existing settings/pairing paths and formats. Refuse silent NDL identity replacement when legacy app-local state needs migration.
- Security hardening and remaining technical limitations are documented in [SECURITY_HARDENING.md](docs/SECURITY_HARDENING.md).

### Added

- Dedicated History page with calendar-month and calendar-year playback charts, playback distribution, recent sessions, storage reporting and confirmed reset.
- Bounded usage history with a 64 KiB storage limit, up to 100 recent sessions and 365 days of aggregates; backward-compatible V1 history migration.
- Bundled Buy Me a Coffee icon on About.

### Changed

- Simplified Video and Audio menus and consolidated technical information in Diagnostics.
- New installations default to H.264 at 1080p/30 FPS, retaining valid saved preferences on upgrade.
- Calendar-based chart labels, readable duration units, clipping and TV-safe spacing.
- About identifies Matej Skuhala (@depius), while preserving UxPlay and uxplay-webOS upstream credits.

## [1.0.0] - 2026-10-20

### Added

- Final UI preparation: full-bleed slate-blue launcher artwork, metadata-controlled tile color, a matching 130 px large icon, and reproducible PNG exports from the vector master.
- Public README screenshots placeholder and exact GitHub repository description/topics/rename instructions; no release was published and no repository settings were changed.
- RC5: runtime APPID/ACB/Starfish identity diagnostics, media-open failure-stage reporting, actionable playback failure status, and baseline payload/identity regression tests.
- RC5: exact 1080p H.264/30 payload equivalence coverage plus sanitizer tests for the startup error-message mapping.
- RC4: atomic pairing-key persistence outside the UI-shared receiver lock, RAOP callback quiescence before receiver-state reset, and bounded PIN-free pairing lifecycle diagnostics.
- RC4: sanitizer-backed regression coverage for cancellation followed by successful pairing and immediate UI-state dismissal.
- UxAir application identity, launcher branding, and 80/256/512 px icon assets, packaged under a new app ID to preserve existing UxPlay installations and pairing data.
- Standalone RAOP audio playback using the existing Starfish BUFFERSTREAM and PCM output path for negotiated AAC-LC, AAC-ELD, ALAC, and PCM streams.
- Audio session negotiation and lifecycle diagnostics, volume/mute handling, existing RAOP pause/flush/reconnect handling, and focused audio-mode tests.
- A large pairing PIN overlay, success/cancel/reset lifecycle state, a dedicated Buy Me a Coffee QR panel, and deterministic QR asset checks.
- Confirmed Buy Me a Coffee profile integration in the About page, README badge, and GitHub funding metadata.
- UxAir release documentation, source-package instructions, ARMv7 RC artifact workflow, checksum generation, and separate Audio session history.

### Changed

- Final branding consistency: launcher title UxAir, subtitle AirPlay Receiver for webOS, concise app description, and `@depius` UI attribution without a personal name.
- Verified HEVC and 60 FPS options no longer carry obsolete experimental labels; sender codec/rate selection and unmeasured display FPS remain accurately described.
- Replaced the legacy UxPlay launcher identity with `com.github.depius.uxair`; old development installations are retained as a separate app and are never removed automatically.
- Updated public metadata, executable naming, packaging, and CI artifact names for UxAir.

### Limitations

- Standalone AirPlay music/audio-only playback was confirmed on the LG OLED B7 in the tested workflow. Individual negotiated codec variants were not tested separately; protected streams and AirPlay 2 remain outside the verified scope.
- The original owner-provided QR image was not present in the RC2 attachment or workspace; the bundled offline image is generated for the confirmed profile URL.
- HDR10/Main10, native 4K scanout, and output/display FPS measurement remain unavailable.

## [Unreleased]

### Fixed

- Compose pairing and donation dialogs over the active UI in a single SDL frame; pairing Back restarts the RAOP listener to abandon the pending authentication attempt.
- Preserve pairing overlays across redraws and avoid repeated presentation while a pairing PIN remains unchanged.

### Changed

- Offer 720p, 1080p and 4K independently of the selected codec, with valid atomic H.264/HEVC profile transitions.
- Simplify codec labels and use the UxAir navy/blue theme, updated launcher artwork and RC3 package branding.

### Added

- Configurable advertised maximum of 30 or experimental 60 FPS for H.264 720p/1080p and HEVC up to 4K.
- Separate diagnostics for advertised maximum, incoming rate, PTS cadence, accepted Feed rate and decoder callbacks.

### Changed

- Persist the selected frame rate; remove the obsolete HDR preference while ignoring it when loading existing settings.
- Lower the advertised rate to 30 FPS after a 60 FPS decoder failure, with restoration of the previous receiver profile if recovery fails.

## [0.1.0] - 2026-09-07

### Added

- Experimental native AirPlay receiver for rooted webOS TVs.
- H.264 mirroring, stereo PCM/AAC/ALAC audio handling, PIN pairing, AirPlay discovery, and adjustable audio delay.
- Reproducible local build, ABI verification, source-package generation, sanitizer-backed host tests, and release documentation.

### Known limitations

- Validated only on the LG 32LJ600B-SA with firmware 06.10.60.
- DRM/HLS, HEVC/HDR, recording, startup at boot, and broad-device compatibility are unsupported or unverified.
