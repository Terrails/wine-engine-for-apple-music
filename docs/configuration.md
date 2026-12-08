# Configuration

Everything is configured through environment variables; there is no configuration file. Set them
for one command (`AM_PORT=7700 bin/amd`) or export them in your shell profile.

## Paths

The defaults follow the XDG base directory specification:

| What | Default | Variable |
|---|---|---|
| Wine prefix | `${XDG_DATA_HOME:-~/.local/share}/wine-engine-for-apple-music/prefix` | `AM_PREFIX` |
| Logs | `${XDG_STATE_HOME:-~/.local/state}/wine-engine-for-apple-music/logs` | `AM_LOG_DIR` |
| Cache: `metadata/` (NuGet), `msix/` (unpacked package), `applerootca/` | `${XDG_CACHE_HOME:-~/.cache}/wine-engine-for-apple-music` | `AM_CACHE_DIR` |
| WinRT metadata for the shim build | `$AM_CACHE_DIR/metadata` | `AM_METADATA_DIR` |

`WINEPREFIX` is never used: the scripts set it themselves from `AM_PREFIX`, so this project
never touches your default Wine prefix, whatever your profile sets. `WINEARCH` is unset too (a
`win32` from your profile would create a prefix the x64 app cannot use); other Wine variables
such as `WINEDLLOVERRIDES` are passed through. Relative paths in these variables are taken
against the directory the command was started from.

Inside the prefix (Windows paths; `%LOCALAPPDATA%` is
`drive_c/users/<you>/AppData/Local`):

| Path | What |
|---|---|
| `C:\Program Files\AppleMusic` | the app, `amd.exe`, `ampkg.dll` |
| `%LOCALAPPDATA%\AppleMusicWrapper\token` | the API token, new on every start |
| `%LOCALAPPDATA%\AppleMusicWrapper\media-name` | the current track's name for the mixer |
| `HKCU\Software\AppleMusicWrapper\Settings` | the app's `ApplicationData` settings (shim) |
| `HKCU\Software\AppleMusicWrapper`, value `LastVolume` | the last `/volume`, set again at the next start |

Next to the prefix's `drive_c`, `$AM_PREFIX/amd.lock` is the lock that keeps two `bin/amd` (or
`bin/amd` and a script that changes the prefix) from running in one prefix at once.

## Environment variables

All variables in one table. "Read by" names the script or component that reads the variable;
`amd.exe` is the wrapper service, `ampkg.dll`/`amshim.dll` are shims loaded into the wrapper
and/or the agent (`AMPLibraryAgent.exe`, which inherits the wrapper's environment). Variables
marked "dev" are for experiments and debugging ([development.md](development.md),
[troubleshooting.md](troubleshooting.md)). Switches described as "set to any value" are checked
only for being set: `0` turns them **on** as well; unset them to turn them off.

| Variable | Default | Read by | Effect | Privacy |
|---|---|---|---|---|
| `AM_PREFIX` | `$XDG_DATA_HOME/wine-engine-for-apple-music/prefix` | every script (`bin/*`, `setup-prefix.sh`, `shim/install.sh`, `dev/*`) | the Wine prefix to set up and run in | the prefix holds your sign-in session and library |
| `AM_LOG_DIR` | `$XDG_STATE_HOME/wine-engine-for-apple-music/logs` | `bin/amd`, `bin/amd-signin`, `dev/*` | where `amd.log` (and the four runs before it, `amd.1.log` to `amd.4.log`), `signin.log` and dev logs go | logs contain Apple request lines with cookies; do not share unfiltered |
| `AM_CACHE_DIR` | `$XDG_CACHE_HOME/wine-engine-for-apple-music` | `setup-prefix.sh`, `tools/fetch-metadata.sh`, `shim/build.sh`, `tools/q`, `tools/gen.py`, `make lab` (`dev/lab/iids.sh`) | NuGet metadata, the unpacked MSIX, the Apple Root CA download | none |
| `AM_METADATA_DIR` | `$AM_CACHE_DIR/metadata` | `tools/fetch-metadata.sh`, `shim/build.sh`, `tools/gen.py`, `tools/q` | where the Windows SDK and Windows App SDK metadata (`sdk/`, `winui/`) is downloaded to and read from | none |
| `AM_PYTHON` | `python3` | `setup-prefix.sh`, `shim/build.sh`, `tools/q`, `make lab` | Python interpreter with `dnfile` and `pefile` installed (`requirements.txt`) | none |
| `AM_ALLOW_UNTESTED_MSIX` | unset | `setup-prefix.sh` | `1`: accept an Apple Music package that is neither the tested `.msix` (version and SHA-256) nor a package with the tested build's code (`tools/codehash.py`), with a warning, instead of refusing it | none |
| `AM_PORT` | `7654` | `bin/amd` (when no port argument is given), `bin/amctl`, `dev/gapmon.py`, `dev/pausetest.sh`, `dev/longrun.sh`, the Sidra fork (passes it to `bin/amd` as its argument) | TCP port of the API on `127.0.0.1`; `bin/amd <port>` overrides it for the service. Set the same value for the service and its clients | the API needs the token; only local processes can reach it |
| `AM_STOREFRONT` | `us` | `amd.exe` (`/play` without `storefront=`), UIs, `test/mock-daemon.mjs` | default storefront (country code) for album links | none |
| `AM_KEEP_WINESERVER` | unset | `bin/amd`, `bin/amd-signin`, `dev/lab.sh` (`bin/amd-env.sh`) | set to any value (even `0`): do not end the prefix's Wine session before starting, and in `bin/amd` after `/quit`. `bin/amd-signin` and `dev/*.sh` still end it when they finish. Nor does `bin/amd` end a stuck old session it finds holding the prefix's lock. Without it, a stale session (a crashed agent's COM registration) can leave the engine unusable | none |
| `AMD_WINEDEBUG` | `err` | `bin/amd` | the `WINEDEBUG` channels for the service, e.g. `err,+mmdevapi` | traces can contain request data; `+amcall`/`+amshim` log shim calls with arguments |
| `WINEDEBUG` | ignored | `bin/amd` uses `AMD_WINEDEBUG`; `bin/amd-signin` always runs with `err`; `setup-prefix.sh` and `shim/install.sh` with `-all`; `dev/lab.sh` and `dev/run-agent.sh` take it as an argument | not passed through, so a `WINEDEBUG` from your profile cannot make the sign-in log record more | sign-in stays at `err` on purpose |
| `PULSE_LATENCY_MSEC` | `100` (set by `bin/amd` unless already set) | libpulse inside the Wine session | buffer target on the PulseAudio side. Smaller values (without it the PulseAudio target is about 25 ms) produce clicks under CPU load and pull the whole PipeWire graph down to 256-frame cycles; 100 ms costs ~70 ms of output delay | none |
| `AM_AUDIO_NAME` | `Apple Music` | `bin/amd` (as `PULSE_PROP_OVERRIDE_application.name`), `dev/audio-rates.py`, `dev/gapmon.py` (to find the stream and its `pw-top` row) | client name of the audio stream in mixers | none |
| `AM_AUDIO_TRACK_NAME` | `1` | `bin/amd` | `0`: do not preload `libampulse.so`: the stream keeps Wine's own name (`audio stream #n`) instead of `<artist> - <title>`, a stream muted in a mixer is unmuted again on the next track, there are no `ampulse:` stream diagnostics, record streams are no longer refused, and a numeric `AM_AUDIO_RATE` has no effect (`track` still works) | with `1`, the current track is visible to every local program that lists audio streams |
| `AM_AUDIO_RATE` | unset | `ampkg.dll` (agent) for `track`/`trace`; `libampulse.so` (Linux side; preloaded by `bin/amd`, so not with `AM_AUDIO_TRACK_NAME=0`) for a number | the sample rate of the agent's output, so Hi-Res Lossless reaches PipeWire at more than 48 kHz. Without it Wine fixes the mix format at the rate each sink ran at when the agent first probed it (usually 48 kHz) and the app resamples every track to that. **`track`**: each track's audio client is opened at the track's own rate (44.1, 48, 88.2, 96, 176.4 or 192 kHz), so the app does not resample; a track that starts on a lower rendition and switches to lossless a few seconds in is re-opened at the lossless rate then (the stream is closed and opened again). AAC through the AAC player (the only player that crossfades) plays at 44.1 kHz (ampkg never signals its output unit to re-open, so a crossfade is not interrupted). `amd.log` shows `ampkg: rate ... output <n> Hz` per change and a `device format` line (rate, reason, queues) per engine open. **`trace`**: logs what `track` would do and changes nothing. **A number** (e.g. `192000`): one fixed rate for the run and every device; lower-rate tracks are resampled up to it in the app; `amd.log` shows `ampulse: mix format rate <n> Hz (AM_AUDIO_RATE)`, or `AM_AUDIO_RATE=<v> ignored` for a value that is none of these (numbers 8000 to 768000). Either way PipeWire switches the sink to the stream's rate only when the sink supports it and no other stream holds the graph at another rate (else PipeWire resamples), and the rate is read at start (changing it needs a service restart). Costs CPU: at 192 kHz the agent used about 5 % of a core (one measurement). See [architecture.md](architecture.md), "Audio" | none |
| `AM_AUDIO_CAPTURE` | unset | `libampulse.so` (Linux side) | `1` lets Wine open record streams. By default they are refused: the app never records, and Wine's device probe at the first playback otherwise waited 30 s on a capture source PipeWire had left in an error state (the UI thread hangs that long) | none |
| `AM_AUDIO_DIAG` | `1` | `libampulse.so` (Linux side) | stream diagnostics in `amd.log` (`ampulse:` lines, [troubleshooting.md](troubleshooting.md)): `0` off; `1` events (cork, underflows, write gaps, silence while playing, sink changes) and 10-minute summaries; `2` also each stream's peak level once a second. Costs one pass over each buffer written | none |
| `AM_AUDIO_DIAG_GAP_MS` | `60` | `libampulse.so` | with `AM_AUDIO_DIAG`: two writes of a playing stream further apart than this many milliseconds are logged as a write gap | none |
| `AM_MEDIA_NAME_FILE` | set by `bin/amd` | `libampulse.so` (Linux side) | internal: the file `amd.exe` writes the track name to | none |
| `AM_ACCEPT_WELCOME` | set to `1` by `bin/amd`, `bin/amd-signin`, `dev/lab.sh` | `amd.exe`, `lab.exe` | presses the accept button of the app's first-run privacy notice on your behalf; without it the app does not start its services. See [install.md](install.md#sign-in) | running these scripts accepts Apple's notice |
| `AM_CRTHEAP` | unset (on) | `amd.exe` (`crtheap.c`) | `0`: leave the app's C runtime heap (`ucrtbase.dll`'s `malloc`) on Wine's process heap. By default its blocks under 256 KB go to a private heap without Wine's low-fragmentation front end, against memory growing with every album page ([KNOWN_ISSUES.md](../KNOWN_ISSUES.md)) | none |
| `AM_TS` | unset | `amd.exe` | set to any value (even `0`): milliseconds since start appended to every line from `amd.exe` (start-up timing). The lines start with the local time either way | none |
| `AM_AGENT_OSLOG` | unset | `ampkg.dll` (agent) | `play`: only the agent's playback (`play>`) lines; any other value (even `0`): the agent's whole own log (cloud library, database, playback). As `HH:MM:SS.mmm applog[n]:` lines in `amd.log`; format strings only, except the `play>` lines about leases, keys and stopping, whose values are shown masked | without `AM_OSLOG_ARGS`: no values except those masked ones (e-mail-like words and numbers of 9 or more digits become `#`); with it, account identifiers |
| `AM_OSLOG_ARGS` | unset; **removed by `bin/amd` and `bin/amd-signin`** | `amd.exe` (`oslog.c`), `ampkg.dll` | set to any value (**even `0`**): expand all arguments of the app's log messages (normally private ones are masked). Only takes effect when you run `amd.exe` yourself | **do not use with your real account** unless you filter the output: account data, tokens, request details |
| `CFNETWORK_IO_LOG`, `CFNETWORK_IO_LOG_STDERR` | unset | the app's CFNetwork, in every app process | `1`: dump socket I/O (`_STDERR`: to the log) | **everything** sent and received, including credentials and cookies; test accounts only |
| `AMSHIM_HTTP_DUMP` | unset | `amshim.dll` | `C:/some/dir` (a path inside the prefix): save every HTTP response body as `NNN.bin` | bodies contain account and library data; delete the directory afterwards |
| `AM_TEST_USER`, `AM_TEST_PASS` | unset; **removed by `bin/amd` and `bin/amd-signin`** | `amd.exe signin` | dev: submit these credentials instead of showing the prompt (for testing sign-in failures with a made-up account) | the password sits in the environment and shell history; never use real credentials |
| `AM_DIALOG_AUTO` | unset; removed by `bin/amd` and `bin/amd-signin` | `amd.exe` (`prompt.c`) | dev: presses a native prompt's last button after 1.5 s (unattended tests) | none |
| `AM_SUSPEND_RECOVERY` | unset (on) | `amd.exe` | `0`: do not recover an item after a host suspend or a silent loop by queueing the song again and skipping to it ([api.md](api.md), `/resume`); the `recovery:` log lines then say what would have been done. A resume after a suspend then plays ~1 s and loops in silence ([KNOWN_ISSUES.md](../KNOWN_ISSUES.md)) | none |
| `AM_AUDIO_IDLE_STREAM` | unset | `ampkg.dll` (agent) | set to any value (even `0`): let the agent keep its permanent silent start-up audio stream (by default the shim answers it without a real stream). Useful to check routing before anything plays | none |
| `AM_HANDLE_DEBUG` | unset | `ampkg.dll` | dev: set to any value (even `0`): reports `CloseHandle` calls that fail (double closes) | none |
| `AM_EXPLORE` | unset | `lab.exe` (`dev/lab.sh`) | dev: list the current view model and which known interfaces it answers to (needs `make lab` with the generated IID table) | none |
| `AM_SEARCH` | unset | `lab.exe` | dev: run the app's sidebar search with this query and list the page | none |
| `AM_PLAY_TITLE` | `SquareLockup` | `lab.exe` | dev: with `AM_SEARCH`, which item to pick (title or class part) | none |
| `AM_PLAY` | unset | `lab.exe` | dev: with `AM_SEARCH`, play the picked item for 35 s (**makes sound**) | none |
| `AM_DEEPLINK` | unset | `lab.exe` | dev: open a deep link (`musics://music.apple.com/us/album/<id>`) and list the page | none |
| `AM_DUMP` | unset | `lab.exe` | dev: with `AM_DEEPLINK`, every item of the page with its play action's class | none |
| `AM_PLAY_ITEM` | unset | `lab.exe` | dev: with `AM_DEEPLINK`, `s:i` runs the play action of item `i` in section `s` (**makes sound**) | none |
| `AM_QUEUE` | unset | `lab.exe` | dev: with `AM_PLAY_ITEM`, dump the play queue | none |
| `AM_JUMP` | unset | `lab.exe` | dev: with `AM_QUEUE`, jump to the queue item with this catalogue ID | none |
| `AM_NOWPLAYING` | unset | `lab.exe` | dev: with `AM_PLAY_ITEM`, every field of the now-playing item | none |
| `AM_CD_TEST` | unset | `lab.exe` | dev: round-trip `ContentDescriptor` JSON candidates (`a`, `b`, ...) | none |
| `AM_CD_DUMP` | unset | `lab.exe` | dev: with `AM_DEEPLINK`/`AM_SEARCH`, serialize the first catalogue item's descriptor | none |
| `AM_CLOUD`, `AM_CLOUD_ON` | unset | `lab.exe` | dev: report the cloud library state; `AM_CLOUD_ON=1` also turns syncing on | library state of your account in the log |
| `AM_SILENT` | unset | `lab.exe` | dev: engine volume 0 for the run | none |
| `AM_RESTORE_VOLUME` | `1` | `lab.exe` | dev: with `AM_SILENT`, the volume set at the end | none |
| `AM_WAIT` | `8000` | `lab.exe` | dev: milliseconds to let the app settle before the experiment | none |
| `AM_POLL` | `5` | `lab.exe` | dev: seconds of life-cycle/agent-state reports at the end; above 5 also makes a read-only agent call each second | none |
| `AM_TOKEN` | the prefix's token file | `dev/gapmon.py`, `dev/pausetest.sh`, `dev/longrun.sh` | dev: the API token to use instead of the prefix's, e.g. `mocktoken` for the mock service (with `--attach`) | it grants control of the service |
| `AM_TEST_SONG`, `AM_TEST_ALBUM` | `1874566419`, `1874566412` | `dev/pausetest.sh`, `dev/longrun.sh` | dev: the catalogue song and album to play (`--song`/`--album` override them) | none |
| `AM_CAPTURE` | `../capture-silence.sh` next to the checkout | `dev/pausetest.sh` | dev: a snapshot script to run when the sound does not come back after `/resume`; skipped if the file does not exist (none is shipped) | its output holds logs with account data |
| `AM_LONGRUN_SAMPLE_S` | `600` | `dev/longrun.sh` | dev: seconds between two `sample` lines (status, memory, registry size, wineserver CPU) | none |
| `AM_LONGRUN_TRACKS` | the album's tracks (iTunes lookup) | `dev/longrun.sh` | dev: with `--enqueue`, the song IDs to enqueue in turn (`"id id ..."`) | none |
| `AM_GAPMON_XRUN_S` | `60` | `dev/gapmon.py` | dev: seconds between two `pw-top` samples of PipeWire's xrun counter (`XRUN` lines) | none |
| `WINE_INCLUDE_DIR` | searched | `shim/ps/build.sh` | the directory holding Wine's IDL files (`inspectable.idl`) for `widl`, when the search next to `widl` and in the usual package locations does not find it | none |
| `AM_SHIMS_BUILT` | unset | `shim/install.sh`, `shim/build.sh`, `shim/ps/build.sh` | internal: set to `1` by `setup-prefix.sh`, which has just built the shims, so `shim/install.sh` only installs them | none |
| `AM_LOCK_HELD` | unset | every script that takes the prefix's lock (`bin/amd-env.sh` `am_lock`) | internal: `1` tells a script that its caller holds the lock already (`setup-prefix.sh` sets it for `shim/install.sh`) | none |
| `AM_WAIT` (`bin/amctl`) | `0` | `bin/amctl` | whole seconds to keep retrying while the service is (re)starting: no token file, connection refused, 503 `player not ready`, or 401 (a token from before the restart). `0`: fail at once. Not the same as `lab.exe`'s `AM_WAIT` below (milliseconds); do not export it for `dev/lab.sh` | none |
| `WINMD_DIR` | unset | `tools/q`, `make lab` (`dev/lab/iids.sh`) | dev: metadata directory to read instead of the default (`tools/q`: the SDK metadata; `make lab`: the installed app, then `$AM_CACHE_DIR/msix/<version>`), e.g. the app's own `.winmd` files ([development.md](development.md)) | none |
| `MOCK_SPEED`, `MOCK_AUTOPLAY`, `MOCK_NO_SEAMLESS`, `MOCK_VOLUME`, `MOCK_READY_AFTER_MS`, `MOCK_ENQUEUE_NO_ID` | `1`, unset, unset, `0.05`, `0`, unset | `test/mock-daemon.mjs` | dev: clock multiplier of the mock service; `MOCK_AUTOPLAY=1`: the engine's autoplay starts on (an unrelated track follows the end of the queue); `MOCK_NO_SEAMLESS=1`: the mock acts as an older service without the queue API; `MOCK_VOLUME`: the start volume; `MOCK_READY_AFTER_MS`: not ready (503 `player not ready`) for that long after the start; `MOCK_ENQUEUE_NO_ID=1`: `/enqueue` answers `queueItemId` `""` ([api.md](api.md), "Mock service") | none |
| `AM_AGENT_DIR`, `AM_WEBUI_*` | | the Sidra fork | where the fork finds this checkout, and the fork's own settings: see `README-agent.md` in the fork's `wine-engine` branch | see there |

Other variables that are useful here:

- `PULSE_SINK=<sink>` (libpulse) for `bin/amd`: route the engine to a specific PulseAudio sink,
  e.g. a null sink for silent tests ([troubleshooting.md](troubleshooting.md)). The agent
  inherits it.
- `DBG=<WINEDEBUG>` and `T=<seconds>` for `dev/dbg-agent.sh` (defaults `err` and 90).
- `XDG_DATA_HOME`, `XDG_STATE_HOME`, `XDG_CACHE_HOME`: the base directories of the default paths
  above.

## Logging levels that are not environment variables

Two of the app's components have their own log switches. Both log more than the default and are
**not for logs you intend to share** above `error`:

- **AuthKit (sign-in)**: registry value `HKCU\Software\Apple Inc.\Internet Services\Logging`,
  named after the program (`amd`), `none|error|warn|info|debug|verbose`. `amd.exe` sets `error`
  when the value does not exist. `info` can and `debug` does log your Apple Account name.
- **Push service** (`ApplePushDirect.dll`): the CFPreferences key `ShouldLog` of the agent, a
  **string** (`error`, `warning`, `debug`). At `debug` the log contains push tokens and user
  identifiers. Never set it as a boolean or number: the DLL expects a string and the agent
  crashes.

How to set them: [troubleshooting.md](troubleshooting.md).
