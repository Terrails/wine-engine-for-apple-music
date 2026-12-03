# Changelog

All notable changes to this project are listed here. Versions follow
[Semantic Versioning](https://semver.org/); before 1.0.0, minor versions may break things.

## 0.1.0 (unreleased)

First public release. Supports Apple Music for Windows 1.1792.39942.0 (x64).

### Engine and service

- `amd.exe`, a wrapper service that loads the app's services layer (`AMP.Services.dll`) without
  its WinUI front end, brings it up in the order the app does, and drives the app's background
  engine `AMPLibraryAgent.exe` over COM.
- Sign-in to an Apple Account with two-factor authentication through native prompts
  (`bin/amd-signin`); the session persists in the prefix.
- The app's first-run privacy notice is accepted by the wrapper when started by the provided
  scripts (`AM_ACCEPT_WELCOME`), documented in `docs/install.md`.
- Cloud Music Library enrolment and sync.
- Catalogue playback, AAC 256 kbps and lossless (ALAC); quality setting `aac`, `lossless`,
  `hires`, kept by the engine across restarts.
- A song plays in its album (next/previous follow the album); album playback; pause, resume,
  stop, next, previous, seek, volume.
- JavaScript values the app leaves queued are freed (`wrapper/src/jsvalues.c`): memory grows by about
  1.7 MB per album page instead of about 15 MB, and long sessions no longer end in 404s.
- Local HTTP + JSON API on `127.0.0.1:7654` with a per-start bearer token: `GET /status` (state,
  now-playing metadata, decoded format, engine-hang flag) and `POST` endpoints for playback
  control and quality (`docs/api.md`). `bin/amctl` as a command-line client.
- Seamless playback through the engine's own queue: `POST /enqueue` (Play Next of a catalogue
  song without interrupting playback), `POST /dequeue`, `POST /autoplay`, and `upNext`,
  `autoplay` and `nowPlaying.queueItemId` in the status. Album tracks in the same format play
  gapless; tracks of different formats follow with under a second of silence.
- `POST /crossfade` and `crossfade` in the status: the app's crossfade setting (seconds). The
  engine acts on it only with AAC and a next item queued early (docs/api.md).
- `/enqueue` with `at=end`: Add to Queue instead of Play Next (behind the songs already queued).
- `/enqueue` finds the menu items by their titles in the app's UI language (the app's own resource
  keys), then by the English ones.
- `/enqueue` with `at=end` works without an Add to Queue item in the menu: Play Next, then the item
  is moved behind the other added songs (`MovePlayQueueItemsAsync`).
- The queue look-ups of `/play` and `/enqueue` leave the play history out.
- `bin/amctl enqueue`, `dequeue`, `crossfade`, `autoplay`.
- `POST /atmos?mode=auto|on|off` and `atmos` in the status: the app's Dolby Atmos setting. Songs with an
  Atmos version play on the app's CoreMedia player (no crossfade) unless it is `off`; `bin/amctl atmos`.
- `/seek` waits (1.5 s at most) for a track that was just started to leave 0 ms: a seek sent right
  after a `/play` was answered and lost.
- `/play` without `next=` answers once the song plays: a `/pause` right after the answer used to be
  lost (the agent starts the item after the action is posted). A song stuck at 0 ms is paused and
  played once; if the app skipped it (failed FairPlay lease), `/play` answers at once with
  `"started":false` (a jump back to the skipped item never worked: the app removes it).
- `/play` with `next=` pauses only once the song plays: a pause before its playback licence came made
  the player go on to the next song (seen once on a fresh start).
- `GET /status` and `POST /quit` are answered while an `/enqueue` runs (which then stops waiting), and
  so are `/pause`, `/resume` and `/volume` when no other POST is queued ahead of them; connections are accepted concurrently (at
  most 16 at once, slow or silent clients time out) and requests still run one at a time on the engine's
  thread. A request that timed out no longer leaks, and requests queued
  behind a `/quit` no longer run.
- `duringEnqueue` in the status: true while an `/enqueue` runs.
- A request head that is not complete within 5 s, or longer than 4 KB, is answered 400 and not run.
- Status lines carry the standard reason phrases (`202 Accepted`, `400 Bad Request`,
  `500 Internal Server Error`) instead of `Error`.
- Player commands (`/pause`, `/seek`, `/volume`, ...) answer once the app has run them, so that commands
  sent close together keep their order.
- `/next` waits until the next item plays, and pauses and plays it when the agent leaves it at 0 ms.
- `/play` of a song inside an album waits for the album's first track to start (its FairPlay lease;
  about 0.4 s, 0.9 s at hi-res, on a fresh start) before jumping to the song: an earlier jump made the
  AAC player skip to the following track. With `next=`, the pause waits for the song's own queue item.
- `/autoplay` on a service that has played nothing yet answers 202 `"pending":true`: the app keeps
  the old setting until something plays, then takes the new one (the service sets it again if not).
- `/play` and `/next` take `next=<id>&nextAlbum=<id>`: that song is queued behind the new item, so the
  change into it can be crossfaded (`nextQueueItemId` or `"nextQueued":false` in the answer).
- `/dequeue` checks the current item again right before deleting, and answers `raced:true` with
  `queueItemId` when an item it deleted became current meanwhile and the agent stopped.
- While nothing plays, `volume` in the status is the last value `/volume` set (the engine's own reading
  can be stale then).
- The last `/volume` is kept across restarts (`LastVolume` in the prefix), set again at start and
  when a track plays at another level, and reported from the first status on.
- `format` is `unknown` (`sampleRate` and `bitDepth` `""`) while the app reports no sample rate yet,
  instead of `other`.
- `amd.log` lines start with the local time (`AM_TS=1` still adds the milliseconds since start).
- `amd.log` has a line per player command with its result and time, a line per player state or item
  change, a heartbeat every 10 minutes, and a line when the wall clock jumps against the tick count
  (a host suspend).
- The mock service has the new endpoints and status fields, handles one request at a time like
  the service (`/status` and `/quit` are answered during `/enqueue`, and `/pause`, `/resume` and
  `/volume` when no other POST waits ahead), and can act as an older service (`MOCK_NO_SEAMLESS=1`, `POST /mock/seamless`).
- Mock: `duringEnqueue`, `format` `unknown` for the first 2 s of a track, `MOCK_VOLUME` (kept across
  `/quit`), `MOCK_READY_AFTER_MS`, `MOCK_ENQUEUE_NO_ID=1`, `POST /mock/enqueue-delay` and
  `POST /mock/restart`.
- `bin/amctl` retries while the service is (re)starting with `AM_WAIT=<seconds>`.
- The audio stream is named "Apple Music" with `<artist> - <title>` as its stream name in
  PulseAudio/PipeWire mixers (`libampulse.so`); a stream muted in a mixer stays muted on the next track.
- `PULSE_LATENCY_MSEC=100` by default against clicks under CPU load.
- The app's C runtime heap is moved to a private heap without Wine's low-fragmentation front end
  (`wrapper/src/crtheap.c`, `AM_CRTHEAP=0` turns it off), against Wine's heap fragmentation that
  made up most of the memory growth per album page.
- The JavaScript value queue is cut back to 4 chunks instead of 64 (about 38 MB less after 160
  pages; 0 to 64 measured the same otherwise).
- `libampulse.so` refuses record streams (`AM_AUDIO_CAPTURE=1` allows them): Wine's device probe at the
  first playback hung the service for 30 s on a microphone PipeWire had left in an error state.
- `libampulse.so` logs stream diagnostics in `amd.log`: cork/uncork, underflows, write gaps, silence
  while playing, sink changes and 10-minute summaries (`AM_AUDIO_DIAG`).
- One `bin/amd` per prefix (`$AM_PREFIX/amd.lock`, needs `flock`): a quick restart after `/quit`
  waits for the old instance instead of having its session ended by it.
- The scripts' "is it running" checks count only this prefix's processes (`lab.exe` included).
- `bin/amd` keeps the logs of the last 5 runs (`amd.log`, `amd.1.log` ... `amd.4.log`).
- `bin/amd` starts `amd.exe` again (twice at most) after a start-up crash before `SERVE ready`.
- The service ends the process directly on quit, avoiding a crash in the app's static
  destructors under Wine, and ends the prefix's Wine session after `/quit`.

### Compatibility shims

- `amshim.dll`: WinRT classes Wine lacks or stubs (HTTP on WinHTTP, XML on MSXML6, JSON, storage,
  settings persisted in the registry, dispatcher queues, resources, globalization helpers, the few
  WinUI types the services layer touches), generated from WinRT metadata with hand-written
  overrides.
- `ampkg.dll`: package identity for the unpackaged app, audio client fixes (no leaked streams,
  no signalled-after-close event handles, no permanent idle stream), the TLS client certificate
  fixes the push service needs, optional agent log.
- The app's resource strings (among them the menu titles `/enqueue` matches) follow Wine's user
  locale (`LANG`/`LC_ALL`), with English as the fallback, instead of always being English.
- `ampkg.dll` reports the package version from the installed `AppxManifest.xml` instead of a
  fixed one.
- The agent log (`AM_AGENT_OSLOG`) no longer ends the agent's logging on long messages; new
  `AM_AGENT_OSLOG=play` mode, wall-time stamps, and masked values in the lease/key `play>` lines.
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
- The app folder is installed with decoded file names (as the Windows installer does) and replaced
  on each setup, so nothing of an older package stays.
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
- `dev/`: experiment program (`lab.exe`), agent run/debug helpers, a dropout monitor.
- `dev/gapmon.py`: `--sink`, `--no-stream` for long runs, PipeWire xrun counts (`XRUN`) and a summary
  at the end.
- `dev/pausetest.sh`: reproduces silence after a long pause (or a suspend) on a null sink and tries
  remedies; `dev/longrun.sh`: hours-long unattended runs with dropout and memory logging.
- Documentation: installation, configuration, API, architecture, shims, troubleshooting,
  development, known issues.
