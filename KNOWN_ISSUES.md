# Known issues

Open issues of the current release, with workarounds where there are any. Background on how the
engine is driven: [docs/architecture.md](docs/architecture.md). Diagnosing problems:
[docs/troubleshooting.md](docs/troubleshooting.md).

## Playback and API

### A song plays in its album, not in the playlist or search result it was started from

`POST /play` takes a song ID and an album ID. The service opens the album in the app's page model,
queues the album and jumps to the song, so `next`/`previous` follow the album, not the list the
song was picked from. `queue=single` plays the song alone, after which the engine continues with
its own autoplay.

**Workaround:** keep the queue in the UI: `/play?...&queue=single` for the first item, then
`/enqueue` each next item while the current one plays (the engine continues into it by itself),
and `/dequeue` when the UI's queue changes. `/autoplay?on=0` keeps the engine's autoplay from
sounding after the last item.

### No library, playlist browsing or search in the API

The API offers playback control, a status snapshot (also as a long poll), the whole queue
(`GET /queue`) with reordering (`/move`), Play Next and Add to Queue (`/enqueue`), removing items,
the autoplay switch, shuffle and repeat, and lyrics (`GET /lyrics`). There is no access to the
library or playlists. The app has interfaces for these; they are not wired up. The app's own
search is not used either.

**Workaround:** take catalogue, library and playlists from another source, e.g. music.apple.com
(the Sidra fork) or the public iTunes Search API.

### `volume` in the status can be stale before the first `/volume` in a prefix

The engine's own reading of the volume (`PlayerState.Volume`) can be stale while nothing plays (for
example `1.0` after `/volume?v=0`, or `0` after a restart although `1` had been set). The service
therefore keeps the last value `/volume` set, across restarts (`LastVolume` in the prefix's
registry): it sets it again at start and when a track plays at another level, and the status
reports it while nothing plays. Only in a prefix where `/volume` was never sent does the status show
the engine's reading, which can be wrong. Whether this removes every stale value after a restart
has not been checked on the real engine yet.

**Workaround:** set the volume once, or read it while a track plays.

### Memory still grows a little with every album page (`/play`, `/enqueue`)

The main cause is fixed: the app's `JavaScriptCoreV8.dll` queues released values and deletes one chunk
of 1500 per garbage collection, far fewer than a page queues; the service makes it catch up
(`wrapper/src/jsvalues.c`). Most of the rest was Wine's heap fragmentation (a group of 31 small blocks
that was full is reused only once all 31 are free); the app's C runtime heap now lives on a private heap
without that front end (`wrapper/src/crtheap.c`). What is left is about 0.5 MB per page after the first
20 or so (measured 2026-12-03, null sink, 160 pages: 327 to 397 MB; with `AM_CRTHEAP=0` 384 to 629 MB,
1.75 MB per page). The private heap has one lock: `/enqueue` took 0.71 s instead of 0.62 s (median) and up
to 1.8 s instead of 0.7 s, `/play` 0.75 s instead of 0.63 s. V8, the shim's objects and the page back stack were ruled out.
`AMPLibraryAgent.exe` grows too, about 0.6 MB per `/enqueue` and 1.3 MB per track change (200 `/next`: 660 to 926 MB, no plateau seen yet).
Once in about 2,300 pages the service crashed reading a released JavaScript value
(`JSValueIsObject`); it did not recur.

**Workaround:** restart the service after very long sessions.

### "Play Next" and "Add to Queue" go through the song's context menu

There is no direct call for queueing a catalogue song, so `/enqueue` opens the album page, builds
the track's context menu the way the app's UI does and runs its "Play Next" item (`at=end`: its
"Add to Queue" item). The menu items carry no IDs; the item is found by its title in the app's UI language (looked up
with the app's own resource keys), else by its English title, and Play Next also as the item after
the one naming the track. Without an Add to Queue item, `at=end` runs Play Next and moves the new
item behind the last added song (if that move fails, the song is taken out again and the answer is
a 500 with the move's HRESULT). The titles are looked up in Wine's user locale (from `LANG`/`LC_ALL`),
with English as the fallback; before, the lookup always gave the English titles. The lookup in other
UI languages has not been tried on the real engine yet. Building the menu needs a
clipboard check that Wine cannot answer; the service redirects it (nothing is ever on the
clipboard). A later app version may change the menu.

**Workaround:** none needed with the supported version; a 500 with `hresult` `80004001` means
the menu had no Play Next (and, for `at=end`, no Add to Queue either).

### `/enqueue` holds up the other requests (but not `/status`, `/quit`, `/pause`, `/resume` and `/volume`)

Requests are handled one at a time on the engine's thread, and `/enqueue` loads the album page
like `/play` and then builds a context menu (typically 0.7-1.4 s, up to about 20 s; 404 after
about 11-13 s for a song that is not on the page). `GET /status` is answered while it runs (from its
message pump; 9 ms or less, measured during `/enqueue` calls of up to 11 s), and so is `/quit` (the
`/enqueue` then stops waiting and answers 503). `/pause`, `/resume` and `/volume` are answered
meanwhile too, but only when no other POST is queued ahead of them, so the order of commands holds
(the status has `duringEnqueue` on such a service). Other requests, such as `/play`, `/stop`,
`/seek`, `/next` or a second `/enqueue`, wait for it. Answering the three commands during an
`/enqueue` has not been checked on the real engine yet.

**Workaround:** enqueue the next track 20-30 s before the current one ends, not at the last
moment, and allow for a slow answer from the other requests meanwhile. The Sidra fork sends
pause, resume and volume past its own command queue while only an `/enqueue` is in flight, when the
status has `duringEnqueue`.

### The app can skip a song whose FairPlay lease request fails

The agent logs `lease request error` for the song and goes on to the next item, so the wrong song
plays (or an autoplay item sits at 0 ms, or the agent stops). Measured: AAC with `queue=single` right
after `/stop`, 16 of 40 plays with autoplay on (earlier 3 of 8); once on a fresh first play.
With autoplay off it was not seen (0 of 30).
Lossless and AAC in album mode: 0 of 6. The request errors at once (about 25 ms), cause unknown. A
jump back to the skipped item does not work (the app has removed it, 0 of 5). `/play` notices the skip
and now plays the song again once, inside the same request (`"retried":true`; 19 of 19 retries
played, 2026-12-03). If that is skipped too, it answers `"started":false` and pauses the wrong
song (it may have played for about 0.2 s; an item still at 0 ms is left as it is); clients (Sidra) try once more on `started:false`. A song stuck at
0 ms is paused and played once. A skip before the song was ever current (a fresh first play) is
noticed from the autoplay item that follows it; with autoplay off no item ever appears, so `/play`
waits 6 s (3 s with `next=`) and answers `started:false` without `retried` (nothing plays; the client
tries again). Keep `amd.log` (`AM_AGENT_OSLOG=play`) if it happens.
Diagnostic: `AMD_WINEDEBUG=err,fixme,warn+amshim` shows whether the agent's lease HTTP request
fails in amshim (`ov_http_send.c`, "request failed").

### Audio clicks in long sessions are not ruled out

Short dropouts (a click and a moment of silence) may still occur in long listening sessions; this
has not been confirmed either way. The known causes are handled (the Bluetooth driver and the
audio buffer size, see [docs/architecture.md](docs/architecture.md), "Design notes").

**Workaround:** keep the default `PULSE_LATENCY_MSEC`. If you hear clicks, look for `ampulse:`
underflow and write-gap lines in `amd.log` around that time (logged by default, without attaching a
monitor), or run `dev/gapmon.py`, which logs dropouts with the track position
([docs/troubleshooting.md](docs/troubleshooting.md)); please report them.

### Some tracks start on a lower rendition

With `lossless` or `hires`, some tracks start on a lower rendition (the status shows `other`) and
change to lossless about 3 s in, without a gap; that is the app's own player (measured 2026-11-30).
Before the first sound the status shows `format` `unknown` for under a second. With `aac` the app
never reports a sample rate, so `unknown` lasts the first 3 s. `bitDepth` is often empty. Playback
is not affected. Details: [docs/api.md](docs/api.md) "`quality` vs `format`".

## Engine

### Intermittent sign-in error -7005

Sign-in occasionally fails with "There was an error connecting to the Apple Account server"
(AuthKit error -7005). That error means the HTTPS request to Apple failed at the transport level
(network, proxy or TLS); a wrong password gives a different message. The underlying cause of the
intermittent failures is unknown.

**Workaround:** run `bin/amd-signin` again. If it keeps failing, check the `didFail` line in the
AuthKit log ([docs/troubleshooting.md](docs/troubleshooting.md)) and that `setup-prefix.sh`
installed the Apple Root CA.

### `rootFeatureName.NotEmpty()` assertion on every play

`AMP.Services` logs a failed assertion `rootFeatureName.NotEmpty()` for every play request from
the wrapper. By the code of `AMP.Services.dll`, the root feature name comes from the page's metrics
topic or the UI context the play starts from (library, made for you, pins, sidebar), not from the
play action, and no settable property for it was found. The line is cosmetic: playback is not
affected.

**Workaround:** none needed; ignore the line.

### No video

Music videos cannot play through the engine: the video layer needs DirectComposition
(`AVCFPlayerLayerCreateWithAVCFPlayerForDirectComposition`), and Wine has only a stub
`dcomp.dll`. Audio playback does not use it.

**Workaround:** play videos elsewhere. The Sidra fork leaves music videos to the web page's own
player.

### No spatial audio device, no hardware DRM capabilities

The app's media stack asks once for `Windows.Media.Audio.SpatialAudioDeviceConfiguration`, which
Wine does not have, and carries on without a spatial audio device. Its `WMFCapabilities.exe` probe
fails under Wine (no `IMFExtendedDRMTypeSupport`), so the engine assumes no hardware DRM and no
audio passthrough. Both match what Wine offers; only video (PlayReady) would need more.
Dolby Atmos / spatial audio output has not been tested.

**Workaround:** none.

### App settings stored through CFPreferences are per executable

Settings the app keeps in its CFPreferences (for example the agent's streaming quality in
`AMPLibraryAgent.exe.plist`) are stored per program name. `amd.exe` and the experiment program
`lab.exe` therefore have separate app-side preferences. Settings stored through `ApplicationData`
are shared by all programs in the prefix (the shim keeps them in the registry).

**Workaround:** none needed for normal use; keep it in mind when comparing `lab.exe` runs with the
service.

### Some `ApplicationData` settings are not persisted

The shim persists strings, numbers, booleans and the other scalar types. Arrays,
`Point`/`Size`/`Rect` and `ApplicationDataCompositeValue` are kept in memory only (logged as
`fixme:amshim:settings_write`), and `ApplicationData.ClearAsync` does nothing. None of these has
been seen in use.

**Workaround:** none needed so far.

### Push notification delivery is unverified

The engine's push client provisions its certificate and connects to Apple's push service,
filters its topics and keeps the connection alive. Whether pushes actually arrive and are acted
upon (for example library changes made on another device) has not been checked.

**Workaround:** if changes made elsewhere do not show up, restart the service; the engine checks
its cloud library when it starts.

### Only one app build is supported

The wrapper and the shims call the app's interfaces by vtable slot and interface ID taken from
Apple Music for Windows 1.1792.39942.0, and `wrapper/src/jsvalues.c` depends on a layout detail of
its `JavaScriptCoreV8.dll`. `setup-prefix.sh` therefore accepts only that package (checksum checked),
or a package whose engine code is the same as that build's (`tools/codehash.py`, for example a
re-signed package; [docs/install.md](docs/install.md)). The package version `ampkg.dll` reports is
read from the installed `AppxManifest.xml`. A build with other code needs its vtable slots,
interface IDs and the `JavaScriptCoreV8` layout checked before it can be supported.

**Workaround:** `AM_ALLOW_UNTESTED_MSIX=1` accepts another build at your own risk
([docs/install.md](docs/install.md)).

### The service may exit with `FATAL exception 80000003`

The app has a race in its store bag code (a dictionary finalized twice). It has not been seen
since the shim returns proper cache headers, but it is still in the app and can end the service.

**Workaround:** start the service again.

### Start-up crash (about 1 in 30 starts)

`amd.exe` exits with code 5 before `SERVE ready`: a jump to address 0 in `AMP.Services.dll` (a
C++/WinRT coroutine resumed twice). Just before it Wine logs `err:ole:unmarshal_ORPCTHAT invalid
flags 0x30000`: a cross-apartment call from a worker thread to the UI thread returned early
(`RPC_E_INVALID_HEADER`) while the UI thread was still running it. The cause of the early return
is not found; a stray `SetEvent` on a reused event handle is suspected (an earlier crash of this
kind came from mmdevapi, see docs/architecture.md).

**Workaround:** none needed: `bin/amd` starts `amd.exe` again (twice at most) after a crash
before it was ready.

## Scripts

### A process whose memory map cannot be read counts as running

The "is it running" checks of the scripts count only this prefix's `amd.exe`, `lab.exe` and
`AMPLibraryAgent.exe` (the program must be mapped from this prefix's app folder). Where
`/proc/<pid>/maps` of a matching process cannot be read (for example with `hidepid`), a process of
yours with that name on its command line still counts, as before.

**Workaround:** if a script refuses although nothing of this project runs, look at
`pgrep -af 'AMPLibraryAgen[t]|amd\.ex[e]|lab\.ex[e]'` and end or wait for what it lists.

## For UI authors

### Keep the clicked track and retry after a restart

A UI should keep showing the track the listener picked until `/status` reports it (loading takes
1-3 s), and if the service was restarted in between (connection refused, new token, 503
`player not ready`), send the `/play` again once it is ready. The Sidra fork does this (once, up to
90 s after the click). `bin/amctl` shows no track, but with `AM_WAIT=<seconds>` it retries its
command while the service is (re)starting.

### One player at a time

The service has one engine and no notion of clients. Any UI or `bin/amctl` that sends a command
controls the same playback; UIs that assume they own playback (the Sidra fork does) will stop or
pause what another client started.
