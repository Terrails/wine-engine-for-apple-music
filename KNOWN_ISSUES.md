# Known issues

Open issues and their workarounds. How the engine works: [docs/architecture.md](docs/architecture.md);
diagnosing problems: [docs/troubleshooting.md](docs/troubleshooting.md).

## Playback and API

### `/play` plays a song in its album

`/play` opens the song's album page and jumps to the song, so `next`/`previous` follow the album.
**Workaround:** keep the queue in the UI: `/play?...&queue=single`, then `/enqueue` each next item
while the current one plays, `/dequeue` when the UI's queue changes, `/autoplay?on=0` (Sidra does this).

### No library, playlists or search in the API

The app has interfaces for them; they are not wired up. **Workaround:** take them from another source
(music.apple.com via Sidra, the iTunes Search API).

### `volume` can be stale before the first `/volume`

The engine's own volume reading is unreliable while nothing plays, so the service keeps the last
`/volume` value (`LastVolume` in the prefix's registry) and reports that. In a prefix where `/volume`
was never sent the status shows the engine's reading. **Workaround:** set the volume once.

### Memory grows about 0.5 MB per album page

Each `/play` and `/enqueue` loads an album page. After the fixes in `wrapper/src/jsvalues.c` (makes
JavaScriptCore free released values) and `wrapper/src/crtheap.c` (the app's C runtime heap on a private
heap, avoiding Wine's heap fragmentation; `AM_CRTHEAP=0` turns it off), about 0.5 MB per page remains.
`AMPLibraryAgent.exe` also grows (~0.6 MB per `/enqueue`, ~1.3 MB per track change). In a 2-hour
playback soak `amd.exe` grew ~18 MB/h. **Workaround:** restart the service after very long sessions.

### `/enqueue` uses the song's context menu

There is no direct call to queue a catalogue song, so `/enqueue` builds the track's context menu like
the app's UI and runs "Play Next" (`at=end`: "Add to Queue"). Menu items have no IDs; they are found by
title in the UI language (Wine's locale from `LANG`/`LC_ALL`, via the app's resource keys), else in
English. Only English has been tried on the real engine. A 500 with `hresult` `80004001` means no
matching item was found. A later app version may change the menu.

### `/enqueue` holds up other requests

Requests run one at a time on the engine's thread; `/enqueue` takes 0.7–1.4 s, up to ~20 s.
`/status`, `/quit`, and (when nothing else is queued) `/pause`, `/resume`, `/volume` are answered
meanwhile (status field `duringEnqueue`); everything else waits. **Workaround:** enqueue 20–30 s
before the current track ends.

### A failed FairPlay lease request skips a song

The agent logs `lease request error` (instantly, cause unknown) and moves to the next item; seen mostly
with AAC, `queue=single` and autoplay on. `/play` notices and plays the song again once
(`"retried":true`); if that fails too it pauses and answers `"started":false`, and the client should
retry (Sidra does). Keep `amd.log` with `AM_AGENT_OSLOG=play` if it happens;
`AMD_WINEDEBUG=err,fixme,warn+amshim` shows whether the lease HTTP request failed in amshim.

### Silence after resuming from a long pause with a suspend

After a host suspend of 18-21 min in a pause of 33-38 min (5 of 5 times; pauses up to 10 min without a
suspend were fine) a resume plays about 1 s, then `positionMs` advances in silence: the agent reloads the item
every ~1.8 s (`ampulse: stream N ... peak 0.000`). A seek does not help; playing a song again does.
Recovered automatically (5 of 5 real suspends needed it): the service queues the song again, skips to
it and seeks back (`recovery:` log lines, `/status` `recoveries`; [docs/architecture.md](docs/architecture.md),
"Recovery after a host suspend"). The same recovery runs once when the loop detector fires, which also
covers a long pause without a suspend (untested). What remains: a gap of about 2 s at the resume, a new
`queueItemId` for the song, and no recovery when the song's album is unknown (the service has seen no
`/play`, `/enqueue` or `next=` with it) or with `AM_SUSPEND_RECOVERY=0`. See "No sound after resuming" in
[docs/troubleshooting.md](docs/troubleshooting.md).

### Audio clicks in long sessions are not ruled out

**Workaround:** keep the default `PULSE_LATENCY_MSEC`; look for `ampulse:` underflow lines in `amd.log`
or run `dev/gapmon.py`, and report them.

### Some tracks start on a lower rendition

With `lossless`/`hires` some tracks start as `other` and switch to lossless ~3 s in without a gap (the
app's own player). `format` is `unknown` until the first sound (with AAC for ~3 s); `bitDepth` is often
empty. Playback is not affected.

### Output sample rate: 48 kHz unless `AM_AUDIO_RATE` is set

The agent resamples every track to the device's mix format: by default the rate the sink had when the
agent started (usually 48 kHz), so hi-res is not heard above it. `AM_AUDIO_RATE=track` opens each
track at its own rate; a number fixes one rate for the run ([configuration.md](docs/configuration.md)).
With `track`, a track that starts on a lower rendition is re-opened at the lossless rate a few seconds
in (the stream is closed and opened again). AAC through the AAC player (the only player that crossfades)
always plays at 44.1 kHz, which is every catalogue AAC track's rate; an AAC track at another rate would be
resampled to 44.1 kHz. PipeWire still resamples when another stream holds the device at another rate.

## Engine

### Intermittent sign-in error -7005

The HTTPS request to Apple failed at the transport level; cause unknown. **Workaround:** run
`bin/amd-signin` again; if it keeps failing, check the AuthKit `didFail` line and that
`setup-prefix.sh` installed the Apple Root CA.

### `rootFeatureName.NotEmpty()` assertion on every play

Cosmetic: the name comes from the UI context a play starts from, which the wrapper has none of. Ignore it.

### No video

Needs DirectComposition, which Wine only stubs. Sidra leaves videos to the web page's player.

### No spatial audio device, no hardware DRM

Wine has no `SpatialAudioDeviceConfiguration` and `WMFCapabilities.exe` fails, so the app assumes
neither. Dolby Atmos output is untested.

### App settings in CFPreferences are per executable

E.g. the agent's quality in `AMPLibraryAgent.exe.plist`: `amd.exe` and `lab.exe` have separate ones.
`ApplicationData` settings are shared (the shim keeps them in the registry).

### Some `ApplicationData` values are not persisted

Arrays, `Point`/`Size`/`Rect` and composite values are memory-only (`fixme:amshim:settings_write`);
`ClearAsync` does nothing. None has been seen in use.

### Push notification delivery is unverified

The push client connects; whether pushes arrive and are acted upon is untested. **Workaround:** restart
the service to pick up library changes made elsewhere.

### Only one app build is supported

The code calls the app by vtable slot and interface ID, and `jsvalues.c` depends on a
`JavaScriptCoreV8.dll` layout, all from 1.1792.39942.0. `setup-prefix.sh` accepts that package or one
with identical engine code (`tools/codehash.py`). **Workaround:** `AM_ALLOW_UNTESTED_MSIX=1`, at your
own risk.

### Rare crashes

- `FATAL exception 80000003`: a race in the app's store bag code (a dictionary finalized twice).
- Exit code 5 or similar before `SERVE ready`: a C++/WinRT coroutine resumed twice after a
  cross-apartment call returned early (`err:ole:unmarshal_ORPCTHAT invalid flags 0x30000`). Seen with
  Wine's `vcruntime140_1.dll` (3 crashes in 150 starts, one of them exit 84 without that line);
  `setup-prefix.sh` now installs Microsoft's, and 150 starts with it had none. A prefix set up
  before that keeps Wine's until `setup-prefix.sh` runs again. `bin/amd` still restarts a start
  that fails this way (twice at most).
- Once in ~2,300 pages: a read of a released JavaScript value (`JSValueIsObject`).

**Workaround:** start the service again.

## Scripts

### A process whose memory map cannot be read counts as running

The "is it running" checks match this prefix's `amd.exe`/`lab.exe`/`AMPLibraryAgent.exe` by their
mapped app folder; if `/proc/<pid>/maps` is unreadable (`hidepid`), a name match counts. **Workaround:**
check `pgrep -af 'AMPLibraryAgen[t]|amd\.ex[e]|lab\.ex[e]'`.

## For UI authors

- **Retry after a restart:** keep showing the clicked track until `/status` reports it (1–3 s); if the
  service restarted meanwhile (connection refused, new token, 503 `player not ready`), send the `/play`
  again once it is ready. `bin/amctl` does this with `AM_WAIT=<seconds>`.
- **One player:** the service has no notion of clients; every UI or `amctl` controls the same playback.
