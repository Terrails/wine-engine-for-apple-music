# Troubleshooting

Find your symptom below. Each section says what to look at and what the usual causes are. Known
open problems are listed in [KNOWN_ISSUES.md](../KNOWN_ISSUES.md); how the parts fit together is
in [architecture.md](architecture.md).

The commands on this page assume `AM_PREFIX` and `AM_LOG_DIR` are set. With the defaults
([configuration.md](configuration.md)):

```sh
: "${AM_PREFIX:=${XDG_DATA_HOME:-$HOME/.local/share}/wine-engine-for-apple-music/prefix}"
: "${AM_LOG_DIR:=${XDG_STATE_HOME:-$HOME/.local/state}/wine-engine-for-apple-music/logs}"
APPDIR="$AM_PREFIX/drive_c/Program Files/AppleMusic"
PROFILE="$AM_PREFIX/drive_c/users/$USER"
```

Wine commands on this page run in the project's prefix only: always with
`WINEPREFIX="$AM_PREFIX"`, and with the service stopped (`bin/amctl quit`) unless a section says
otherwise.

## Logs and privacy

| Log | Where | What |
|---|---|---|
| service | `$AM_LOG_DIR/amd.log`; the four runs before it in `amd.1.log` (the last) to `amd.4.log` | everything `bin/amd` runs: `wrapper:` lines from `amd.exe`, `oslog[n]:` and `asl[n]:` lines from the app, `applog[n]:` lines from the agent (optional), `ampulse:` lines from the audio stream, Wine's own `err:`/`fixme:` lines |
| sign-in | `$AM_LOG_DIR/signin.log` | the same for `bin/amd-signin` |
| AuthKit | `$PROFILE/AppData/Local/Packages/AppleInc.AppleMusicWin_nzyj5cx40ttqa/LocalCache/Local/Logs/AuthKitWin.<date>_<time>.log` | AuthKit's own log; created only when something is logged |
| app's system log | `$PROFILE/AppData/Roaming/Apple Computer/Logs/asl.*.log` | ASL messages of the agent (e.g. the push service) |
| experiments | `$AM_LOG_DIR/lab.log`, `$AM_LOG_DIR/<name>.log` | `dev/lab.sh`, `dev/run-agent.sh` ([development.md](development.md)) |

`bin/amd` rotates the logs after it has taken the prefix's lock (below), so a second start never
moves the log of a service that still runs.

Lines from `amd.exe` (`wrapper:`, `oslog[n]:`, `asl[n]:`), from the agent (`applog[n]:`) and from
`libampulse.so` (`ampulse:`) start with the local time, `HH:MM:SS.mmm`. Wine's own `err:`/`fixme:`
lines are not stamped. The UI's log helps with the same incident: the Sidra fork's `main.log`
(`[agent]` lines) has each engine command with its HTTP status and time, the engine's state changes,
and the system's suspend and resume with the last engine state before them.

**Privacy.** Read this before you share a log.

- `amd.log` and `signin.log` contain the app's request lines, including cookies. Remove the
  lines containing `Submitting the HTTP request` and read the rest before sharing. With the
  default settings the wrapper masks anything in the app's log arguments that looks like an
  e-mail address or a long number, and writes no arguments of ordinary messages at all.
- The defaults never record what you type: `bin/amd-signin` runs with Wine tracing at `err`,
  and both `bin/amd` and `bin/amd-signin` remove `AM_OSLOG_ARGS`, `AM_TEST_USER`,
  `AM_TEST_PASS` and `AM_DIALOG_AUTO` from the environment.
- Each switch below that logs more says what it exposes. As a rule, **do not turn on
  `AM_OSLOG_ARGS`, `CFNETWORK_IO_LOG*`, AuthKit above `error` or the push log at `debug` with
  your real account** unless you filter the output yourself.

## The service does not start or the API does not answer

`bin/amd` runs in the foreground; the API is ready when `amd.log` shows

```
12:00:01.234 wrapper: SERVE ready on http://127.0.0.1:7654 (token in C:\users\…\AppleMusicWrapper\token)
```

Cold start takes a few seconds plus Wine's own start. If that line does not come:

- **`SERVE cannot start the server on port …`**: the port is in use, usually by a service that is
  still running. `bin/amctl status` answers if it is; `bin/amctl quit` stops it. Or use another
  port (`AM_PORT`).
- **Exit code 4, `SERVE no working agent`** or **`playback service started=0`**: the agent did
  not come up within 30 s. Look further up for `create_instance(` … `IAMPLibrary` … `failed`
  or `0x800706ba`:
  - **Stale COM registration after a crash.** If the agent was killed or crashed, Wine's rpcss
    keeps its class registration and the next start gets a dead object. `bin/amd` normally
    ends the prefix's Wine session first; if you run with `AM_KEEP_WINESERVER=1`, end it
    yourself: `bin/amctl quit`, then `WINEPREFIX="$AM_PREFIX" wineserver -k`, then start again.
  - The prefix is incomplete: run `setup-prefix.sh` again (it is safe to repeat and keeps your
    sign-in and library).
- **`welcome dialog pending: yes`** and nothing after it: the first-run notice is waiting.
  `bin/amd` accepts it (`AM_ACCEPT_WELCOME=1`); if you started `amd.exe` some other way, set that
  variable.
- **`Failed to find library for <class>`** or crashes right after `AMP.Services` loads: the
  shims are missing or stale. Stop the service and run `shim/install.sh` (it refuses while the
  service or the agent runs).
- **`the service, the agent or another script is running in <prefix>; stop it first`** from
  `bin/amd-signin`, `dev/*.sh`, `shim/install.sh` or `setup-prefix.sh`: only one program may drive
  the engine, and these refuse at once while `amd.exe`, `lab.exe` or `AMPLibraryAgent.exe` of this
  prefix runs, or while another of these scripts or `bin/amd` holds the prefix's lock
  (`$AM_PREFIX/amd.lock`); `bin/amctl quit` first. The checks see only this prefix's processes.
- **`waiting for another script in <prefix> (up to 30 s)`** from `bin/amd`: one `bin/amd` per
  prefix. A second one (for example started by a UI right after a `/quit`) waits for the first to
  finish its shutdown, then starts. If after 30 s the lock is still held by an `amd.exe` of this
  prefix that accepts connections but answers no `/status` within 15 s (a stuck shutdown), it ends
  the prefix's Wine session (`does not answer: ending the Wine session`) and waits up to 15 s more.
  Otherwise, or with `AM_KEEP_WINESERVER` set, it exits 1 with `another bin/amd or script is running
  in <prefix>`; if that hangs, end the session yourself:
  `WINEPREFIX="$AM_PREFIX" wineserver -k`.
- **401 from every request**: your client holds the token of an earlier start. Re-read the token
  file ([api.md](api.md)).
- **Exit code 5 (or another code above 2) before `SERVE ready`**, with `err:ole:unmarshal_ORPCTHAT
  invalid flags` in the log: the start-up crash (about 1 start in 50 with Wine's
  `vcruntime140_1.dll`, none seen with Microsoft's, see [KNOWN_ISSUES.md](../KNOWN_ISSUES.md)).
  `bin/amd` ends the prefix's Wine session and starts `amd.exe` again, twice at most (the crashed
  run's log becomes `amd.1.log`). With `AM_KEEP_WINESERVER` set it does not; start it again
  yourself.
- **Exit code 4 later on** (`SERVE the agent is gone`): the agent died. Start the service again;
  the log before that line shows why (see "Nothing plays").

## Sign-in fails

`bin/amd-signin` shows native prompts for the account and the two-factor code, and prints
`exit=0 (0 = signed in)` on success. The sign-in runs inside the service process, through
AuthKit and CFNetwork ([architecture.md](architecture.md), "Sign-in and AuthKit").

The alert text identifies the error (`AKAuthenticationError` codes):

- **-7005, "There was an error connecting to the Apple Account server."** The HTTPS request to
  Apple failed at the transport level: network, proxy or TLS. A wrong password gives a
  different message. Check:
  - The Apple Root CA is in the prefix's Root store (`setup-prefix.sh` adds it; without it the
    connection to `gsa.apple.com` is dropped before anything is sent). Re-run
    `setup-prefix.sh` if in doubt.
  - No proxy is configured in the prefix's Internet Settings.
  - Then read the AuthKit log (below) for the `didFail Request did fail: …` line before
    retrying.
- **-7006**: wrong account name or password.
- **-7003**: the two-factor prompt was cancelled.
- `AuthKit wants server-provided web UI (unsupported)` in the log: Apple asked for a web page
  (for example an account repair flow). That needs a WebView and is not supported in this
  setup.
- `ADIOTPRequest failed with error -45061` before the first successful sign-in is the machine
  not being provisioned yet. Harmless.

**AuthKit log.** AuthKitWin writes its own log (not through the app's log) when the registry
value `HKCU\Software\Apple Inc.\Internet Services\Logging`, named after the executable without
`.exe` (`amd`), is set to `none`, `error`, `warn`, `info`, `debug` or `verbose`. `amd.exe` sets
`amd=error` at start unless the value exists. The file appears only when something is logged
(path in "Logs and privacy").

- `error` holds the HTTP failure and the `LoginFSM` result, without account data.
- `info` **can** and `debug` **does** log the Apple Account name. Raise it only with a test
  account, and set it back afterwards:

```sh
WINEPREFIX="$AM_PREFIX" wine reg add 'HKCU\Software\Apple Inc.\Internet Services\Logging' /v amd /d info /f
WINEPREFIX="$AM_PREFIX" wine reg add 'HKCU\Software\Apple Inc.\Internet Services\Logging' /v amd /d error /f
```

**Network trace.** `CFNETWORK_IO_LOG=1 CFNETWORK_IO_LOG_STDERR=1` dumps the app's socket I/O
into the log: a record type of only `0x16` (handshake) means the connection was dropped during
TLS, `0x17` means data flowed. This logs **everything** sent and received, credentials
included; use it only with a made-up account. `AM_TEST_USER`/`AM_TEST_PASS` submit such an
account without the prompt (development only; `bin/amd-signin` removes them, so run
`amd.exe signin` yourself for that).

## Nothing plays, or the engine stops responding

Check `bin/amctl status` first:

- `"signedIn": false`: sign in (`bin/amd-signin`, with the service stopped).
- `"ready": false` or 503 `player not ready`: the engine is still starting; wait a few seconds
  (`AM_WAIT=60 bin/amctl status` retries for up to 60 s).
- `"agentHung": true`: an agent call has not returned within 5 s; `agentPhase` names it. The log
  has `oslog[3]: **ERROR**: Agent reported as hung (<call>)`, and
  `Agent resumed after being reported as hung` when it comes back. If it does not recover,
  restart the service (`bin/amctl quit`, `bin/amd`).
- `/play` returns **404 `item not found on the album page`**: the album page did not contain the
  song within about 10 s. Check the IDs (song and album must belong together) and the
  storefront: an album that is not available in your storefront has no page there. The service
  defaults to `us` (`AM_STOREFRONT`, or `storefront=` per request).
- `/play` returns 200 but `nowPlaying` stays `null` or shows another track: watch the log for
  `play: …` lines (which way playback was started and how long it took) and for errors from
  the agent after them.
- The service exits with code 4: the agent died. The lines before
  `SERVE the agent is gone` show its last messages; a backtrace needs the agent's own log or
  `dev/dbg-agent.sh` ([development.md](development.md)).

To test a UI's "not responding" state against the real engine, pause the agent with
`kill -STOP` and make an agent call (for example `bin/amctl volume 0.5`); `kill -CONT` resumes
it. Find the process with `ps -eo pid=,comm= | grep AMPLibraryAgen` (not `pgrep -f`, see
[development.md](development.md), "Lessons"). `AM_POLL=<n> dev/lab.sh` prints the life-cycle
and agent state each second. Against the mock, `POST /mock/hang` does the same
([api.md](api.md)).

## Crackling, clicks or dropouts

Two known causes; check both.

1. **Registry saves block Wine (dropouts of a fraction of a second, at intervals of about 30 s,
   longer under load).** Wine's Bluetooth driver records every Bluetooth device the host sees in
   the prefix's registry, and wineserver blocks every Wine thread while it rewrites a large
   registry. `setup-prefix.sh` disables `winebth.sys` and deletes the recorded devices. Check:

   ```sh
   ls -lh "$AM_PREFIX/system.reg"                     # a few MB is normal; tens of MB is not
   grep -c 'Enum\\\\WINEBTH' "$AM_PREFIX/system.reg"  # should be 0
   grep '"winebth.sys"=""' "$AM_PREFIX/user.reg"      # the disabled DLL override
   ```

   If devices are there, stop the service and run `setup-prefix.sh` again.
2. **The pulse-side buffer is too small (clicks under CPU load).** `bin/amd` sets
   `PULSE_LATENCY_MSEC=100`. If you set it yourself to a smaller value, raise it again; if
   clicks remain under heavy load, try a larger one. Background:
   [architecture.md](architecture.md), "Design notes".

`amd.log` already has the stream's side of a click, without attaching anything (see "Audio stream
lines" below): look for `underflow`, `write gap` and `no writes` lines at the time you heard it, and
at the `underflows` and `write gaps` counts of the 10-minute summaries in long sessions.

To measure instead of listening, `dev/gapmon.py` follows the engine's stream and the default
sink's monitor and logs silent gaps inside music with the track position, and PipeWire's own xrun
counts (`XRUN` lines, from `pw-top`) ([development.md](development.md)). Attaching any monitor to
the stream causes one click itself (the graph changes), once per track; `--no-stream` leaves the
stream alone and watches only the sink.

For clicks that come only after hours, `dev/longrun.sh <hours>` plays to a null sink unattended
(`--load` adds CPU load) and logs gapmon's `SILENCE` and `XRUN` lines to
`$AM_LOG_DIR/longrun-gapmon.log`, with memory and registry size samples in
`$AM_LOG_DIR/longrun.log`. A `SILENCE` inside music, or an `XRUN` on the sink or the `Apple Music`
node, is the finding to report, with the `ampulse:` lines of `amd.log` at that time.

## No sound after resuming

The service now recovers from this by itself (`recovery:` log lines, `/status` `recoveries`, [architecture.md](architecture.md), "Recovery after a host suspend"); what follows is what it looks like when that did not run (`AM_SUSPEND_RECOVERY=0`, album unknown, failed).

Seen 5 of 5 times after a host suspend of 18-21 min in a pause of 33-38 min (pauses up to 10 min without
a suspend were fine; the suspend as the trigger is not proven): the stream is there and the position
advances, but nothing is heard. The agent keeps reloading the item: every ~1.8 s a new
`ampulse: stream N connected ... ended: ~130 writes, 1.7 s silent, peak 0.000`, and the service's own
`oslog[1]: play> HandleAlternateTracksUpdateDict` lines twice per cycle. A seek does not help; a new
`/play` does. `POST /debug/reset?how=...` ([api.md](api.md)) was used to try ways out: only `reinsert`
brought the player back (`pauseplay`, `wake`, `alttracks`, `sleepwake` failed 5 of 5; `replay` stops the player, and
Sidra skips the song). So `POST /debug/reset?how=reinsert` (`album=` optional) is the manual fix; read the `debug reset` log line. If it happens, before you skip or
restart anything:

1. Look at `amd.log` (or `amd.1.log` ... if the service was restarted since; `bin/amd` keeps five
   runs) around the resume: the `clock:` line of a suspend (and `bin/amctl status` `suspends`), the
   `state:` lines (with the pause length), and the `ampulse:` lines of the stream (`uncorked`, then `silent for 2 s while uncorked` means the agent writes
   zeros; `no writes for 2 s while uncorked` means it writes nothing; `sink suspended` points at the
   audio server).
2. Compare the stream with its sink: `pactl list sink-inputs` (corked? muted? which sink?) and a
   few seconds of each, `parec --monitor-stream=<index>` and `parec -d <sink>.monitor`. Sound on the
   stream but not on the sink points at the link or the device, not at the engine.
3. Try, and report which one brought it back: `POST /debug/reset?how=reinsert` (the others in api.md did not in the tests);
   moving the stream to another sink and back (`pactl move-sink-input`); `next` then `previous`.

`dev/pausetest.sh` reproduces the case on a null sink and runs these steps itself, including a
suspend that you start ([development.md](development.md)).

### Audio stream lines

`libampulse.so` (preloaded by `bin/amd`, so not with `AM_AUDIO_TRACK_NAME=0`) logs what each of the
agent's audio streams does, as `HH:MM:SS.mmm ampulse: stream <n> ...` lines in `amd.log` (the
10-minute summary has no stream number). They are written on events only, outside the audio path. `AM_AUDIO_DIAG` sets the level
([configuration.md](configuration.md)):

| Line | Meaning |
|---|---|
| `connected: <format> <rate> Hz <n> ch` | a new stream (one per track whose format differs). The short-lived streams when the agent first uses audio, one per sink, are Wine's mix format probes |
| `mix format rate <n> Hz (AM_AUDIO_RATE)`, `AM_AUDIO_RATE=<v> ignored ...` | the output rate was set, or the value was rejected ([configuration.md](configuration.md)) |
| `corked`, `uncorked` | paused / playing, with the wall time of the change. `corked (silent for the last N s)` when it was silent before |
| `underflow #k (N s after uncork)` | the server ran out of audio for this stream (winepulse's own handling goes on) |
| `write gap N ms`, `N write gaps, longest N ms` | two writes of a playing stream further apart than `AM_AUDIO_DIAG_GAP_MS` (default 60; winepulse writes about every 10 ms), at most one line a second |
| `no writes for 2 s while uncorked` | the stream plays but gets no audio at all |
| `silent for 2 s while uncorked`, `audio again after N s of silence` | everything written was below -80 dBFS: the agent writes zeros, so the silence comes from the agent, not from PipeWire |
| `moved to <sink>`, `sink suspended`, `sink resumed` | the server moved the stream, or suspended its sink |
| `peak <v>` | `AM_AUDIO_DIAG=2` only: the stream's peak level once a second |
| `ended: ...` | the stream's totals when it closes |
| `last N min, N streams (N new): ...` | every 10 minutes (while a stream exists): writes, seconds uncorked, underflows, write gaps and the longest, seconds of silence, peak |

## Hi-res reaches the DAC at 48 kHz

`python3 -I dev/audio-rates.py -w` shows every step at once: the decoded rate, the engine's stream,
the sink, the device's real rate and where it is resampled.

`status` shows the decoded rate (`sampleRate`, e.g. `"96"`), not the output rate. The agent resamples
to the mix format, which Wine fixes per run at the rate the sink had when the agent started (usually
48 kHz). Check the output with `pactl list sink-inputs` (`Sample Specification` of "Apple Music")
and the DAC's real rate in `/proc/asound/card*/pcm*p/sub*/hw_params` (or `pw-top`). To output above
48 kHz, set `AM_AUDIO_RATE=track` (each track at its own rate; `amd.log` shows
`ampkg: rate ... output <n> Hz`) or a fixed rate such as `192000` (`ampulse: mix format rate 192000 Hz`)
and restart the service. `AM_AUDIO_RATE=trace` logs, per queue and client, what `track` would do. With `track`, each engine
open logs one line, `ampkg: rate ... device format <n> Hz (<reason>; Wine <m> Hz; queues: ...)`, and a
rendition switch logs `takeover:` or `start:` with the engines signalled; a track at the wrong rate
shows there which queue was used. AAC (the AAC player) is always 44.1 kHz.
If the sink stays at another rate, another stream holds the PipeWire graph (a browser tab keeps one
open: `pw-top` lists it on the same device) or the rate is not in PipeWire's
`clock.allowed-rates` (`pw-metadata -n settings`; its `clock.rate` is only the default, not the
running rate).

## The mixer shows the wrong name

The client is named after `AM_AUDIO_NAME`, the stream after the track (`<artist> - <title>`)
through the preloaded `libampulse.so` ([architecture.md](architecture.md), "Audio"). If the
stream keeps Wine's name (`audio stream #n`): check that `AM_AUDIO_TRACK_NAME` is not `0`, that
`wrapper/build/libampulse.so` was built (it needs the libpulse headers), and that
`$PROFILE/AppData/Local/AppleMusicWrapper/media-name` changes while a track plays. Some mixers
hide stream names they consider generic (KDE Plasma: names matching
`playback|audio|stream|alsa|pulse|pipewire`), so a title containing such a word shows as the
client name only.

## Push service log

The push service (`ApplePushDirect.dll`, notifications about library changes made elsewhere)
logs through ASL into `$PROFILE/AppData/Roaming/Apple Computer/Logs/asl.*.log` when the
CFPreferences key `ShouldLog` in the process's domain (the executable name,
`AMPLibraryAgent.exe`) is a **string**: `none`/`no`/`false`/`0` (off), `error`, `warning`,
`debug`/`yes`/`true`/`1` (case-insensitive; read once per process start). Set it with the app's
own `defaults.exe` while the service is stopped:

```sh
cd "$APPDIR"
WINEPREFIX="$AM_PREFIX" wine defaults.exe write AMPLibraryAgent.exe ShouldLog -string debug
WINEPREFIX="$AM_PREFIX" wine defaults.exe delete AMPLibraryAgent.exe ShouldLog
```

**Never use `-bool` or `-int`**: the DLL passes the value straight to `CFStringCompare` and the
agent crashes at start (access violation in `objc.dll`). At `debug` the log contains push
tokens and user identifiers; do not share it. The key turns on only the push service's log, not
the agent's general logging.

Healthy push start-up: `Received connected response OK`, a public token, topics filtered, then
keep-alives.

## Agent log

The agent's own log (cloud library, database, playback) goes into `amd.log` as
`HH:MM:SS.mmm applog[n]:` lines with

```sh
AM_AGENT_OSLOG=1 bin/amd      # every message
AM_AGENT_OSLOG=play bin/amd   # only the playback ("play>") lines, light enough for long sessions
```

Each message is one line (line breaks in it become spaces), written whole up to about 3 KB. Most lines are format strings only: `bin/amd` removes
`AM_OSLOG_ARGS`, so no values are expanded. The exception are the playback lines about leases,
keys and stopping (`play> lease>`, `play> avcff>`, `play> cm>`, `play> stop>`, `play> license>`):
their values are shown, with anything that looks like an e-mail address and every number of 9 or
more digits replaced by `#`. Formats that mention a password, or take an object (`%@`), are never
expanded. With all values (`AM_OSLOG_ARGS=1`, which means running `amd.exe serve` from `$APPDIR` yourself
with `WINEPREFIX="$AM_PREFIX"`), the log holds account identifiers; mask them before sharing.

Useful lines: `db> Loaded: tracks = …` and `--- TrackData Totals ---` (library database),
`Cloud Library> Startup:` and `iCloud Library Client> … in sync with the server` (cloud
library).

The wrapper's own diagnostics are always on: `wrapper/src/cxxdbg.c` prints every C++ exception
the app throws (type, HRESULT or `what()`, a module+offset backtrace) and a backtrace for
crashes and breakpoints (`FATAL exception …`), and `oslog.c` shows the service's app log, with
the expression of failed assertions (`Assertion failure: (<expr>)`). For timing questions,
`AM_TS=1 bin/amd` appends `@<n>ms` (milliseconds since the first line) to every line from
`amd.exe`, after the local time every line starts with.

The service also logs, as `wrapper:` lines:

| Line | When |
|---|---|
| `API <command>[ <value>] -> <hresult> (<n> ms[, still running \| , async <status> <error>])[ during an enqueue]` | each `/pause`, `/resume`, `/stop`, `/previous`, `/next`, `/seek` (with `<ms> ms`) and `/volume` (with the value), once the app has run it. Quick `/volume` commands (a slider drag) are logged together, about 1 s after the last one, as `API volume <v> (the last of N quick ones)`; a failed or slow one, or one during an enqueue, gets its own line |
| `state: playing\|paused\|stopped, item <queueItemId> (song <id>) at <ms> ms` | each change of the player state or the current item, checked once a second |
| `heartbeat: tick <ms> ms, <state>, item <id> at <ms> ms, volume <v>` | at start, then every 10 minutes. The tick count (`GetTickCount64`, the clock Wine's `+timestamp` traces show) lets you match those traces to the wall time |
| `clock: no main-loop pass for N s (a host suspend?), <state>, item <id> at <ms> ms` | no message-loop pass (`pump()`, which also runs in the handlers' waits) for 90 s or more, by the tick count or the wall clock: usually a host suspend (a modal prompt or a forward clock step also counts). Counted in `/status` `suspends` |
| `clock: the wall clock went back N s against the tick count` | the wall clock stepped back by more than 10 s (NTP, manual change) |
| `state: ... , after N s paused, M suspend(s) meanwhile` | a pause ended: its length and the suspends in it |
| `play: item <id> reloads (N alternate-track updates in 6 s, ...): the silent loop?` | the agent reloads the playing item over and over (4 or more alternate-track updates in 6 s; counted from the service's own oslog hook, no `AM_AGENT_OSLOG` needed), as in "No sound after resuming" |
| `recovery: <suspend\|loop\|debug>, item <id> (song <id>) at <ms> ms -> new item <id> at <ms> ms (<n> ms)` | the song was queued again and skipped to after a suspend (the first `/resume` of an item paused at the suspend), after the loop line above (once per item), or by `/debug/reset?how=reinsert`. Counted in `/status` `recoveries`; the new item is a different `queueItemId` |
| `recovery: <why>, item <id> (song <id>) at <ms> ms: not run, <reason>` | `nothing playing`, `not a catalogue song`, `album of the song unknown` (no `/play`, `/enqueue` or `next=` named the song since the service started, or 64 songs ago), or `off (AM_SUSPEND_RECOVERY=0); would reinsert the song`. Plain playback goes on |
| `recovery: <why>, ...: failed, ...` | the song could not be queued (nothing skipped), or SkipNext went to another item. The new item is then taken out again (`the new item N was taken out again`); `a copy of the song may remain` when it never showed up. Also `not run, the item changed meanwhile`, `not run, the item ends in under 10 s` |
| `recovery: loop, item <id>: not run, already recovered once` | the loop came back on the recovered item (or one tried before): only logged |
| `recovery: suspend, item <id> plays without reloads: mark cleared` | the item paused at a suspend was resumed plainly (a `/resume` that arrived during an `/enqueue`) and played 6 s without the loop: its next resume is a plain one again |
| `API debug reset <how>: ...`, `debug reset <how>: ... still reloading\|no reloads` | a `/debug/reset` test and its verdict 9 s later |
| `SERVE volume <v> restored` | at start, the last `/volume` of an earlier run set again |
| `volume <v> set again after playback started (it was <x>, try <n>)` | a playing item at another level than the saved volume (up to 3 tries per item) |

## Silent tests on the real engine

To test playback without sound, route the engine to a null sink. The agent inherits the
service's environment, so `PULSE_SINK` reaches it:

```sh
MOD=$(pactl load-module module-null-sink sink_name=am_silent)
bin/amctl quit
PULSE_SINK=am_silent AM_AUDIO_IDLE_STREAM=1 bin/amd &
pactl list sink-inputs          # the engine's stream must be on am_silent before anything plays
# ... tests ...
bin/amctl quit
pactl unload-module "$MOD"
```

`AM_AUDIO_IDLE_STREAM=1` brings back the agent's silent start-up stream, so you can verify the
routing before anything audible plays. **Volume 0 is not a safe substitute**: with nothing
playing, the engine's own volume reading can be stale, and the next track may play at a different level.

## Resetting the app's settings

The app's `ApplicationData` settings (first-run notice, sidebar state, ...) live in the
prefix's registry ([shims.md](shims.md), "Settings"). With the service stopped:

```sh
WINEPREFIX="$AM_PREFIX" wine reg delete 'HKCU\Software\AppleMusicWrapper\Settings' /f
```

The next start shows (and `bin/amd` accepts) the first-run notice again. The streaming quality
is not among these settings: the agent keeps it in its own preferences
(`$PROFILE/AppData/Roaming/Apple Computer/Preferences/AMPLibraryAgent.exe.plist`); set it with
`POST /quality`. To start over completely, delete the prefix and run `setup-prefix.sh` again
([install.md](install.md)); you will have to sign in again.

## Finding what is missing (debugging Wine gaps)

When something new fails, grep the log for:

| Pattern | Meaning |
|---|---|
| `Failed to find library for` | a WinRT class nobody implements (candidate for `shim/classes.txt`) |
| `fixme:amshim:.* stub` | a generated amshim method that is now being called (candidate for an `OV_*` override) |
| `RoOriginateLanguageException`, `amlog[3]` | errors reported by the app's WIL error handling |
| `no interface`, `unset object property` | amshim objects asked for something they do not have |
| `FATAL exception` | crash or breakpoint, with backtrace |

Tracing: `AMD_WINEDEBUG=err,+amcall bin/amd` traces overridden amshim methods with their
results, `+amshim` the generated ones, `+ampkg` the package shim, `+mmdevapi` Wine's audio
clients. Traces can contain request data; treat them like the log.

How to add the missing piece: [development.md](development.md).
