# Changelog

All notable changes to this project are listed here. Versions follow
[Semantic Versioning](https://semver.org/); before 1.0.0, minor versions may break things.

## 0.1.0 (unreleased)

First public release. Supports Apple Music for Windows 1.1792.39942.0 (x64).

### Engine and service

- `amd.exe`, a wrapper service that loads the app's services layer (`AMP.Services.dll`) without
  its WinUI front end and drives the app's engine `AMPLibraryAgent.exe` over COM.
- Sign-in with two-factor authentication through native prompts (`bin/amd-signin`); the first-run
  privacy notice is accepted by the provided scripts (`AM_ACCEPT_WELCOME`).
- Cloud Music Library enrolment and sync.
- Catalogue playback: AAC 256 kbps, lossless and hi-res lossless; quality, Dolby Atmos and crossfade
  settings kept by the engine.
- Local HTTP + JSON API on `127.0.0.1:7654` with a per-start bearer token (`docs/api.md`): status
  (with a long poll), play (a song in its album, alone, or an album), pause, resume, stop, next,
  previous, seek, volume, quality, atmos, crossfade, autoplay, shuffle, repeat, lyrics.
- Seamless playback through the engine's own queue: `/enqueue` (Play Next, Add to Queue), `/dequeue`,
  `/move`, `/queue`, `upNext` in the status, and `next=` on `/play`/`/next` so the change into the
  next song can crossfade. Gapless between tracks of the same format.
- Robustness: `/play` and `/next` answer once the song plays and replay a song the app skipped once;
  player commands keep their order; `/status`, `/quit` and transport commands are answered during an
  `/enqueue`; the last `/volume` survives restarts.
- Memory: JavaScript values the app leaves queued are freed (`wrapper/src/jsvalues.c`) and the app's
  C runtime heap is private (`wrapper/src/crtheap.c`, `AM_CRTHEAP=0` off).
- Audio: the stream is named "Apple Music" with `<artist> - <title>` and keeps its mute across tracks
  (`libampulse.so`), which also logs stream diagnostics (`AM_AUDIO_DIAG`) and refuses record streams
  (`AM_AUDIO_CAPTURE=1` allows them); `PULSE_LATENCY_MSEC=100` by default against clicks.
  `AM_AUDIO_RATE` (opt-in, e.g. `192000`) sets the agent's output rate for the run (by default
  Wine's mix format, usually 48 kHz), so hi-res can reach the DAC above 48 kHz;
  `AM_AUDIO_RATE=track` (ampkg) opens each track at its own rate instead; the rate comes from the
  queue CoreMedia just created for the engine (not the newest, often the next track's preload), a
  re-open after a rendition switch from the newest started queue, and the AAC player's output unit
  (crossfade) always opens at 44.1 kHz and is never re-opened by ampkg (never signalled).
- `bin/amd`: one service per prefix (`amd.lock`), restarts after a start-up crash (twice at most),
  keeps 5 runs of logs with wall-time stamps, a heartbeat and suspend detection, and ends the
  prefix's Wine session after `/quit`.
- `bin/amctl`, a command-line client for every endpoint (`AM_WAIT` retries during a restart).
- Diagnostics for silence after a long pause or suspend: `/status` `suspends`/`lastSuspend`, a reload
  detector in the log, `POST /debug/reset` (test aid).
- Automatic recovery from the silent loop after a host suspend: the first `/resume` of an item a suspend left
  (or once when the loop detector fires, for a playing item) queues the song
  again, skips to it and seeks back (new `queueItemId`, ~2 s gap). The service remembers the album of the
  last 64 songs it was sent. `/status` `recoveries`, `AM_SUSPEND_RECOVERY=0` turns it off.

### Compatibility shims

- `amshim.dll`: WinRT classes Wine lacks or stubs (HTTP on WinHTTP, XML on MSXML6, JSON, storage,
  settings persisted in the registry, dispatcher queues, resources, globalization helpers, the few
  WinUI types the services layer touches), generated from WinRT metadata with hand-written
  overrides.
- `ampkg.dll`: package identity for the unpackaged app, audio client fixes (no leaked streams,
  no signalled-after-close event handles, no permanent idle stream), the TLS client certificate
  fixes the push service needs, optional agent log.
- The app's resource strings follow Wine's user locale (`LANG`/`LC_ALL`), English as fallback.
- The agent's log in `amd.log` (`AM_AGENT_OSLOG=1|play`), with masked values.
- `amps.dll`: `IInspectable`/`IAsyncInfo` and `IAsyncOperation<HSTRING>` proxy/stubs.
- `amcertreq.dll`: the `X509_CERT_REQUEST_TO_BE_SIGNED` encoder missing from Wine's crypt32
  (push certificate provisioning).
- `webauthn.dll`, `bcp47mrm.dll`: small stubs.

### Setup

- `setup-prefix.sh` sets up a dedicated prefix in one run: verifies the MSIX (version and SHA-256,
  `.msix` or `.Msixbundle`; `AM_ALLOW_UNTESTED_MSIX=1` to try another version), unpacks it,
  patches the agent's imports and proxy DLL, registers its COM classes, installs the shims,
  downloads and verifies the Apple Root CA, disables Wine's Bluetooth driver and its desktop
  integration (`winemenubuilder`: no menu entries or file associations), and installs
  `vcrun2022`, `dxvk` and `sandbox` with winetricks. All downloads and builds happen before the
  first Wine command; on failure it names the step. Idempotent.
- A re-signed or re-packaged package with the tested build's code is accepted without
  `AM_ALLOW_UNTESTED_MSIX` (`tools/codehash.py`, `tools/known-build.txt`).
- `setup-prefix.sh --check` checks the requirements only (including a test compile with
  `winegcc`) and changes nothing.
- `tools/fetch-metadata.sh` downloads the Windows SDK and Windows App SDK metadata from nuget.org
  at pinned versions with SHA-256 checks. The interface table of the experiment program is
  generated at build time from your own copy of the app.
- XDG default paths for the prefix, logs and cache; `WINEPREFIX` is never used.
- `bin/` scripts work through symlinks, e.g. from `~/.local/bin`.

### Tooling

- `test/mock-daemon.mjs`: the API with a clock instead of audio, for testing UIs without Wine or
  sound.
- `dev/`: experiment program (`lab.exe`), agent run/debug helpers.
- `dev/gapmon.py` (dropouts), `dev/pausetest.sh` (silence after a long pause), `dev/longrun.sh`
  (hours-long runs with dropout and memory logging).
- Documentation: installation, configuration, API, architecture, shims, troubleshooting,
  development, known issues.
