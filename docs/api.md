# Local API

The service (`amd.exe serve`, started by `bin/amd`) is controlled through a small HTTP API. This
page is for UI authors: transport, authentication, every endpoint as implemented in
`wrapper/src/api.c` and `wrapper/src/server.c`, the status fields, timing, and a mock service to
develop against without Wine.

`bin/amctl` is a ready-made shell client for every endpoint (`bin/amctl status`,
`bin/amctl play <songId> <albumId>`, ...).

## Transport

- HTTP/1.1, JSON responses, listening on **127.0.0.1 only**.
- Port: **7654** by default. `AM_PORT` selects another one for the service and the clients
  (see [configuration.md](configuration.md)); `bin/amd <port>` also takes it as an argument.
- One request per connection: every response carries `Connection: close`,
  `Cache-Control: no-store` and `Content-Type: application/json; charset=utf-8`.
- Parameters are passed in the **query string**; request bodies are ignored. Values are not
  URL-decoded, which is fine for the IDs, numbers and codes the API takes.
- The request line and headers must fit in 4 KB and arrive within 5 s in all. A head without
  its closing blank line by then (also when the client closes the connection early) gets
  `400 {"error":"incomplete request head"}`, a longer one `400 {"error":"request head too large"}`;
  neither is run.
- Status lines carry the standard reason phrases (`200 OK`, `202 Accepted`, `400 Bad Request`,
  `401 Unauthorized`, `500 Internal Server Error`, `503 Service Unavailable`, ...).

## Authentication

Every request needs `Authorization: Bearer <token>`.

- The token is 64 hex characters, **random on every start** of the service, and written (no
  trailing newline) to `%LOCALAPPDATA%\AppleMusicWrapper\token` inside the prefix, i.e.
  `$AM_PREFIX/drive_c/users/<your user name>/AppData/Local/AppleMusicWrapper/token` on the
  Linux side.
- A wrong or missing token gives `401 {"error":"missing or wrong token"}`. Because the token
  changes when the service restarts, **re-read the file on a 401** and retry once.
- The header name must be written `Authorization` or `authorization`, followed by exactly one
  space after the colon, and the scheme exactly `Bearer` (`Authorization: Bearer <token>`).
- The file has your user's normal file permissions: any program running as you can read it
  and control playback. That is the intended trust boundary.

### No CORS, on purpose

The server sends no CORS headers. A web page in a browser therefore cannot drive the service
cross-site: it cannot read the token, and the custom `Authorization` header forces a CORS
preflight (`OPTIONS` without a token), which is refused with 401. Programs that are not
browsers (Node, Electron's main process, curl, Python) are not subject to CORS. A UI that runs
in a browser engine should make its requests from a privileged context (for example Electron's
main process) and never hand the token to the page.

## Endpoints

`GET` is accepted for `/status`, `/queue` and `/lyrics`; everything else is `POST`.

| Endpoint | Parameters | Success response |
|---|---|---|
| `GET /status` | `wait=<ms>` + `rev=<n>` (long poll, below) | the status object (below) |
| `GET /queue` | `history=<n>` (the last n history items, default 0, at most 500) | `{"ok":true,"nowPlayingId":"2842","items":[{"songId":"…","queueItemId":"2842","section":"current","title":"…"},…],"historyCount":37}` |
| `GET /lyrics` | `song=<id>` (default: the playing song) | `{"ok":true,"songId":"…","state":"ttml","language":"en","ttml":"<tt …>…</tt>"}` or `"state":"static","text":"…"` |
| `POST /play` | `album=<id>` (required), `song=<id>`, `storefront=<cc>`, `queue=single`, `next=<id>` + `nextAlbum=<id>` | `{"ok":true,"hresult":"00000000","loadMs":812}` |
| `POST /pause` | none | `{"ok":true,"hresult":"00000000"}` |
| `POST /resume` | none | same |
| `POST /stop` | none | same |
| `POST /next` | `next=<id>` + `nextAlbum=<id>`, `storefront=<cc>` (optional) | same; with `next`: as `/play` with `next` |
| `POST /previous` | none | same |
| `POST /seek` | `ms=<position>` | same |
| `POST /volume` | `v=<0..1>` | same |
| `POST /quality` | `q=aac\|lossless\|hires` | `{"ok":true,"hresult":"00000000","quality":"lossless"}` |
| `POST /atmos` | `mode=auto\|on\|off` | `{"ok":true,"hresult":"00000000","atmos":"off"}` |
| `POST /crossfade` | `on=0\|1` (required), `s=<seconds 1..12>` | `{"ok":true,"hresult":"00000000","crossfade":{"on":true,"seconds":6}}` |
| `POST /enqueue` | `song=<id>`, `album=<id>` (both required), `storefront=<cc>`, `at=next\|end` | `{"ok":true,"hresult":"00000000","queueItemId":"3099","loadMs":1163}` |
| `POST /dequeue` | `id=<queueItemId>` | `{"ok":true,"hresult":"00000000","removed":1}` |
| `POST /move` | `id=<queueItemId>[,<id>…]` (1..32) and `before=<queueItemId>` or `after=<queueItemId>` | `{"ok":true,"hresult":"00000000","moved":2,"placed":true}` |
| `POST /shuffle` | `mode=off\|tracks\|albums` | `{"ok":true,"hresult":"00000000","shuffle":"tracks"}` |
| `POST /repeat` | `mode=off\|all\|one` | `{"ok":true,"hresult":"00000000","repeat":"one"}` |
| `POST /autoplay` | `on=0\|1` | `{"ok":true,"hresult":"00000000","autoplay":false}` |
| `POST /debug/reset` | `how`, see below | test only, see below |
| `POST /quit` | none | `{"ok":true}`, then the service exits |

Clients that must also work with an older service feature-detect: such a service answers the newer
endpoints with `404 {"error":"unknown endpoint"}` and lacks their status fields (`upNext` for
`/enqueue`/`/dequeue`/`/crossfade`/`/autoplay`; `duringEnqueue` for commands during an `/enqueue`;
`shuffle` for `/queue`/`/move`/`/shuffle`/`/repeat`; `rev` for `/lyrics` and the long poll; `suspends` for
`lastSuspend` and `/debug/reset`; `recoveries` for the recovery after a suspend (`/resume` may answer
`recovered:true`) and `reinsert` without `album=`).

Details:

- **`/play`**: `album` and `song` are numeric catalogue IDs.
  - `song` + `album`: the album from that song on; with `queue=single` the song alone, then autoplay.
    `album` alone: the whole album.
  - `storefront`: lowercase two-letter country code; default `AM_STOREFRONT`, else `us`.
  - It answers once the song plays (position above 0 ms), so a following `/pause` is not lost. A song
    stuck at 0 ms for 1.5 s is paused and played once.
  - `loadMs`: ms until playback was requested. `retried:true`: the app skipped the song (failed
    FairPlay lease) and it was played again once. `started:false`: the last attempt did not play; the
    wrong song is paused (it may have sounded for ~0.2 s). The client may retry once.
  - `next` + `nextAlbum` (with `song`): also queue that song right behind ("Play Next") so the change
    into it can crossfade. The agent decides on crossfade when a track starts, so the engine pauses
    the played song once it is current, enqueues, then pauses and plays it again. Adds
    `nextQueueItemId` (`""` if not seen in time) or `nextQueued:false`.
- **`/pause`, `/resume`, `/stop`, `/previous`, `/seek`, `/volume`** answer once the app ran the command,
  after 0.5 s at most, so successive commands keep their order. `ok`/`hresult` say the call was
  accepted; read `/status` for the effect.
- **`/next`** waits (≤ 3 s) for the next item. After a skip the agent can sit at 0 ms without sound
  (always after a `/pause`), so the engine pauses and plays it (at once if it was paused, else after
  1.5 s at 0 ms). From a paused player `/next` therefore plays. `next` + `nextAlbum` queue a song
  behind the new item as with `/play`, so its end can crossfade.
- **`/seek`**: `ms` from the start of the track (missing: 0). On a just-started track still at 0 ms it
  waits up to 1.5 s for playback, since the app drops earlier seeks.
- **`/volume`**: `v` clamped to 0..1 (missing: 0).
- **`/quality`, `/atmos`, `/crossfade`**: the app's `IPlaybackSettings`; they apply to tracks started
  afterwards, survive restarts and are read back in the answer. `/crossfade`'s `s` is optional (app
  default 6 s). With `atmos` `auto` (the app's default) or `on`, songs that have an Atmos version play
  on the CoreMedia player even at `aac`, which never crossfades.
- **`/enqueue`**: the app's "Play Next" (`at=end`: "Add to Queue") from the song's context menu,
  without interrupting playback. Needs something loaded (409 otherwise). `queueItemId` is the new
  item (`""` if not seen within 5 s; the song may still have been added, so don't resend blindly).
  - Play Next puts the item first in `next-added`, so later calls go before earlier ones; `at=end`
    appends to `next-added` (in an album context: after the album and autoplay items).
  - Menu items are found by their localised titles (app resource keys `ObjectMenu_PlayNext/Title`,
    `ObjectMenu_AddToQueue/Title`), then English, and Play Next also by position. Without Add to
    Queue, `at=end` runs Play Next and moves the item behind the last added song; if that move fails
    the item is removed and the answer is a 500 with the move's `hresult`. 500 `80004001`: no usable item.
  - A `/play` replaces the queue.
- **`/dequeue`**: with `id`, removes that item; without, every `next-added` and `next` item. `removed`
  counts the items asked for. The current item is never removed. The agent switches tracks in its own
  process, so a delete that reaches it right as the item became current makes the app drop that item
  and stop: the answer then has `raced:true` (after up to 1 s of checking) and the client must
  `/play` again.
- **`/queue`**: the queue in play order: the last `history` history items (oldest first), `current`,
  `next-added`, `next` (rest of the album), `autoplay`, at most 500 per section. Items have `songId`
  (`""` while resolving), `queueItemId`, `section`, `title`. The sections follow a track change a
  moment after the now-playing item, so the playing item is left out of the next sections;
  `nowPlayingId` lets a client reconcile. `historyCount` is the full history length.
- **`/move`**: moves `next-added`/`next` items before or after another one, in the given order
  (`after` may be the current item: front of the queue). The app's call inserts before an item;
  `after` is translated. Moving across sections can relabel items as `next-added`. The answer waits
  (≤ 1 s) for the queue to show the move; `placed:false` means the app put them elsewhere. `upNext`
  can lag 1–2 s.
- **`/shuffle`, `/repeat`**: modes of the engine's own queue; a client keeping its own queue (Sidra)
  leaves both `off`. The answer reads back (≤ 1 s; 202 `pending:true` if not shown yet; `albums` on an
  album queue reads `tracks`). Changing either rebuilds `next` and `autoplay` with new IDs
  (`next-added` is kept). `repeat=one` fills `next` with 20 copies of the song; `repeat=all` wraps the
  album with no autoplay. Both survive restarts; `forceoff` (the app's "cannot shuffle") can't be set.
- **`/lyrics`**: lyrics of the playing song or of any catalogue `song` (`IPlayer.GetLyricsAsync`).
  `state` `ttml` (time-synced, `ttml` + `language`) or `static` (`text`); none: 404. Waits up to 5 s and
  holds every other request meanwhile; refused while the agent is hung.
- **`/autoplay`**: similar songs after the queue ends. Off: the `autoplay` section empties. Kept across
  restarts. Before anything has played the answer is 202 `pending:true`; it applies once something plays.
- **After a host suspend** (`/resume`): resuming an item that was paused when a suspend was noticed
  (`suspends`) plays ~1 s and then loops in silence (the agent reloads it every ~1.8 s; [KNOWN_ISSUES.md](../KNOWN_ISSUES.md)).
  So the first `/resume` of that still-current item does not call Play but a recovery: the song is queued again
  as Play Next, skipped to, and sought back to where it was; it plays, with a **new `queueItemId`** (same
  `songId`, a gap of ~2 s, the queue after it kept). The answer is `{"ok":true,"hresult":"00000000","recovered":true}`
  after 3-6 s (up to ~30 s on a bad network; requests, `/status` too, wait meanwhile). If the recovery fails and the
  player ended on another item, the answer is 500 `{"ok":false,"recovered":false,"queueItemId":"..."}`: re-sync on the
  status. If it did not run or failed with the old item still current, `/resume` is the plain one; so it is during a
  running `/enqueue` (the mark stays). Once per item, the same recovery runs for an item the loop detector flags
  (a long pause without a suspend, or a playing item after a suspend), without a request, from the position that was heard;
  not within 10 s of the item's end. A copy of the song that did not become current is taken out of the queue again. It needs the song's album: the service remembers `song` + `album` (and `storefront`) of the last 64
  songs from `/play`, `/enqueue`, `next=`/`nextAlbum=`; with an unknown album, or a non-catalogue song, or
  `AM_SUSPEND_RECOVERY=0`, `/resume` is the plain one. Log lines: `recovery:` in [troubleshooting.md](troubleshooting.md).
- **`/debug/reset`**: a test aid that may change or go, not used by Sidra: ways to bring the player out of
  the silent loop seen after a host suspend ([KNOWN_ISSUES.md](../KNOWN_ISSUES.md)), lightest first;
  all keep the queue. In the tests only `reinsert` brought the player out of the loop; `replay` stops the player,
  which Sidra takes for the end of the song. `how=` `pauseplay`, `wake` (posts WM_POWERBROADCAST resume to the agent's hidden
  window), `alttracks`, `sleepwake` (the app's own suspend then resume messages, around a pause and play
  if playing), `replay` (the same queue item again, then a seek back; it stops the player), `stopplay`, `reinsert` (the
  recovery the service runs by itself, see "After a host suspend" under `/resume`: the song again as Play Next,
  then skip to it; `album=<id>` and `storefront` are optional when the song came with a `/play`, `/enqueue` or
  `next=` request earlier, else 409), `sleep` (only the suspend
  message, for before a host suspend; `wake` must follow after it). Answer: `steps` (each with
  `hresult`, or `result` for a posted message), `before` and `after` (`queueItemId`, `positionMs`,
  `state`) and `ms`; 409 with nothing playing (or, for `reinsert`, no catalogue `songId`), 400 for a bad
  `how` or a non-numeric `album`, 500 when the agent window is not found (`wake`,
  `sleepwake`, `sleep`). `ok:true` means the steps ran; for `reinsert` read them (`not run`, `no new item`, `SkipNext landed on another item`). `replay`, `stopplay` and `reinsert` seek back only when the same song is current again.
  The log line `debug reset <how>` follows 9 s later with `no reloads` or `still reloading` (4 or more
  of the service's `HandleAlternateTracksUpdateDict` lines in 6 s; always counted, no `AM_AGENT_OSLOG`
  needed; `not playing, no verdict` when paused). Never run by the service itself.
- **`/quit`**: answers, stops playback (~1.5 s), exits; a running `/enqueue` stops waiting and answers
  503. `bin/amd` then ends the prefix's Wine session.

### Errors

| Status | Body | When |
|---|---|---|
| 400 | `{"error":"bad request"}` | malformed request line |
| 400 | `{"error":"incomplete request head"}` | the headers did not end (blank line) within 5 s, or the client closed before they did |
| 400 | `{"error":"request head too large"}` | the request line and headers are longer than 4 KB |
| 400 | `{"ok":false,"error":"need album=<id> (and song=<id> for a single song), numeric"}` | `/play` without a numeric `album`, or a non-numeric `song`, or before the main page has loaded |
| 400 | `{"ok":false,"error":"need q=aac\|lossless\|hires"}` | `/quality` with another value, or before the playback settings exist |
| 400 | `{"ok":false,"error":"need mode=auto\|on\|off"}` | `/atmos` with another value, or before the playback settings exist |
| 400 | `{"ok":false,"error":"need on=0\|1 and optionally s=<seconds 1..12>"}` | `/crossfade` with another value, or before the playback settings exist |
| 400 | `{"ok":false,"error":"need song=<id>&album=<id>, numeric"}` | `/enqueue` without both IDs, or before the main page has loaded |
| 400 | `{"ok":false,"error":"at must be next or end"}` | `/enqueue` with another `at` |
| 400 | `{"ok":false,"error":"id must be a numeric queueItemId"}` | `/dequeue` |
| 400 | `{"ok":false,"error":"history must be a number"}` | `/queue` with a non-numeric `history` |
| 400 | `{"ok":false,"error":"song must be a numeric catalogue ID"}` | `/lyrics` |
| 400 | `{"ok":false,"error":"need id=<queueItemId>[,…] and before=<queueItemId> or after=<queueItemId>, numeric"}` | `/move` without them, with both `before` and `after`, a non-numeric or repeated ID, more than 32, or the target among the moved items |
| 400 | `{"ok":false,"error":"before cannot be the current item (use after=)"}` | `/move` |
| 400 | `{"ok":false,"error":"need mode=off\|tracks\|albums"}` / `"need mode=off\|all\|one"` | `/shuffle` / `/repeat` with another value |
| 400 | `{"ok":false,"error":"need on=0\|1"}` | `/autoplay` |
| 401 | `{"error":"missing or wrong token"}` | see "Authentication" |
| 404 | `{"ok":false,"error":"item not found on the album page","pageError":false,"loadMs":10012}` | `/play`, `/enqueue`: the album page did not contain the song (or the album) within about 10 s; `pageError` is the page's own error flag |
| 404 | `{"error":"unknown endpoint"}` | any other path (a POST, once the player is ready; a GET gets 405, a POST before then 503) |
| 404 | `{"ok":false,"error":"queue item not found","id":"3099"}` | `/move`: an item or the target is not in the up next sections |
| 404 | `{"ok":false,"songId":"1065973712","state":"none"}` | `/lyrics`: the song has no lyrics (`state` `none`, `placeholder` or `unknown`) |
| 405 | `{"error":"use POST (GET only for /status, /queue, /lyrics)"}` | a method other than POST (except `GET /status`, `/queue` and `/lyrics`) |
| 409 | `{"ok":false,"error":"nothing playing"}` | `/enqueue`, `/lyrics` with no current item (and no `song`) |
| 409 | `{"ok":false,"error":"the current item cannot be moved"}` / `"autoplay items cannot be moved"` | `/move` |
| 500 | `{"ok":false,"error":"reply too large"}` | `/queue` or `/lyrics` with a reply over 4 MB |
| 500 | `{"ok":false,"songId":"…","state":"error"}` | `/lyrics`: the app reports a lyrics error |
| 500 | `{"ok":false,"hresult":"8000ffff"}` (plus the fields of the success response) | the engine returned a failure HRESULT (`/enqueue`: `80004001` when the song's context menu has no Play Next, or for `at=end` neither Add to Queue nor Play Next; another HRESULT when the move of the `at=end` fallback failed) |
| 503 | `{"error":"player not ready"}` | any POST except `/quit`, and `/lyrics`, before the engine has a player |
| 503 | `{"ok":false,"error":"the agent is not responding","agentPhase":"…"}` | `/lyrics` while the agent is hung |
| 503 | `{"ok":false,"error":"lyrics did not load within 5 s"}` | `/lyrics` |
| 503 | `{"error":"the service is quitting"}` | any POST and `/lyrics` after `/quit` (amctl with `AM_WAIT` retries it), a POST that was waiting when `/quit` ran, or an `/enqueue` that a `/quit` overtook |
| 503 | `{"error":"timed out waiting for the player thread"}` | the request was not handled within 60 s |

## Status

`GET /status` returns:

```json
{
  "ready": true,
  "signedIn": true,
  "playing": true,
  "paused": false,
  "volume": 0.800,
  "quality": "lossless",
  "atmos": "auto",
  "shuffle": "off",
  "repeat": "off",
  "nowPlaying": {
    "title": "Song title",
    "songId": "1234567890",
    "genre": "Electronic",
    "releaseDate": "2001-03-07T12:00:00Z",
    "artist": "Artist name",
    "album": "Album name",
    "format": "lossless",
    "sampleRate": "44.1",
    "bitDepth": "",
    "positionMs": 73512,
    "durationMs": 320357,
    "queueItemId": "2842"
  },
  "crossfade": { "on": false, "seconds": 6 },
  "autoplay": true,
  "upNext": [
    { "songId": "1065973712", "queueItemId": "3099", "section": "next-added" },
    { "songId": "850583587", "queueItemId": "2871", "section": "autoplay" }
  ],
  "agentHung": false,
  "agentPhase": null,
  "suspends": 0,
  "lastSuspend": null,
  "recoveries": 0,
  "duringEnqueue": false,
  "rev": 482113
}
```

| Field | Type | Meaning |
|---|---|---|
| `ready` | boolean | the engine has a player object; POST commands work. `false` again once `/quit` is accepted |
| `signedIn` | boolean | an account is signed in |
| `playing` | boolean | the player is playing |
| `paused` | boolean | the player is paused (`playing` and `paused` are both false when stopped or loading) |
| `volume` | number 0..1 | the last value `/volume` set, kept across restarts (`LastVolume` in the prefix's registry) and reapplied at start and on each track; the engine's own reading only if `/volume` was never sent |
| `quality` | string | the **setting**: `aac`, `lossless`, `hires`, or `unknown` before the settings exist |
| `nowPlaying` | object or `null` | the current item; `null` when nothing is loaded, while the item is a placeholder, or while it has no title yet (the first moments of loading) |
| `atmos` | string | the Dolby Atmos **setting**: `auto`, `on`, `off`, or `unknown` before the settings exist |
| `shuffle` | string | the app's shuffle mode: `off`, `tracks`, `albums`, `forceoff` (the app's own "cannot shuffle"), or `unknown` before there is a player state |
| `repeat` | string | the app's repeat mode: `off`, `all`, `one`, or `unknown` |
| `crossfade` | object | the crossfade **setting**: `on` (boolean), `seconds` (integer); `{"on":false,"seconds":0}` before the settings exist |
| `autoplay` | boolean | the engine's autoplay is on (`PlayQueue.AutoPlayActive`) |
| `upNext` | array | the next items after the current one in play order, at most 5: `songId` (catalogue ID, `""` for an item the engine is still resolving), `queueItemId`, `section` (`next-added`: Play Next and Add to Queue items, `next`: the rest of the album, `autoplay`). `[]` when nothing is playing or nothing follows |
| `agentHung` | boolean | an agent call has not returned within 5 s (playback and library calls are stuck) |
| `agentPhase` | string or `null` | while hung: the call that is stuck, e.g. `MediaAppExecAgentCommandAsync(5045)`; `null` otherwise |
| `suspends` | integer | host suspends the service noticed (no message-loop pass for 90 s; usually a host suspend, a modal prompt or a forward clock step also counts) since it started |
| `lastSuspend` | string or `null` | ISO 8601 UTC time of the resume after the last one, `null` if none. `suspends` and `lastSuspend` change only when one is noticed |
| `recoveries` | integer | recoveries after a host suspend or a silent loop done since the service started (also a `/debug/reset?how=reinsert`), see "After a host suspend" under `/resume` |
| `rev` | integer | changes whenever another field (except `duringEnqueue`) changes; starts at a time-based value; used by the long poll |
| `duringEnqueue` | boolean | the status was answered while an `/enqueue` runs |

`nowPlaying` fields:

| Field | Type | Meaning |
|---|---|---|
| `title` | string | track name, in the app's localisation for the storefront and the system language |
| `songId` | string | catalogue ID of the track (`ContentDescriptor.AdamId`), `""` if it has none. Use it to match the track you asked for and to look up artwork |
| `artist`, `album` | string | from the item's subtitle `<artist> — <album>`; if the subtitle has no ` — `, all of it is in `artist` and `album` is `""` |
| `genre` | string | primary genre |
| `releaseDate` | string | ISO 8601, may be `""` |
| `format` | string | what is **decoded now**: `other` (= AAC), `lossless`, `hires`, `atmos`, `spatial`, `surround`; `unknown` while the app reports no sample rate yet (the first seconds of a track, while it loads) |
| `sampleRate` | string | in kHz as the app reports it, e.g. `"44.1"`; `""` while `format` is `unknown`. The rate of the source being decoded: the output reaches PulseAudio/PipeWire at the mix format's rate, usually 48 kHz (`AM_AUDIO_RATE` in [configuration.md](configuration.md)) |
| `bitDepth` | string | e.g. `"24"` for hi-res; often `""` for 16-bit and 48 kHz lossless; `""` while `format` is `unknown` |
| `positionMs`, `durationMs` | integer | position and duration in milliseconds. The engine updates the position about once a second |
| `queueItemId` | string | the item's ID in the engine's queue (`PlayQueueItemID`, decimal), `""` if it has none. It changes when the same song is queued again |

Text is UTF-8; names are the app's localised ones and can differ from what the public iTunes
Search API returns for the same ID. Artwork is not in the status (the app has only an internal
`amp-artwork-id://` URI): look it up by `songId`, for example with the iTunes Search API
`lookup?id=<songId>`.

**`quality` vs `format`.** `quality` is the setting; `format` is what is decoded. `format` is `unknown`
until the app reports a sample rate (lossless/hi-res: under a second; `aac`: the first 3 s, then
`other` with no rate). Some lossless tracks start as `other` and switch ~3 s in, gaplessly (the app's
HLS player). A track not available in the requested quality stays lower.

**Agent watchdog.** AMP.Services arms a 5 s timer around every call to the agent. If it fires,
`agentHung` becomes true and `agentPhase` names the call; when the call returns, `agentHung`
goes back to false. A UI should show something like "player engine not responding" meanwhile.
If the agent dies, the service exits (code 4) and a UI that started it should start it again.

### Long poll

`GET /status?wait=<ms>&rev=<n>` answers once the status differs from revision `n` or after `wait` ms
(capped at 25000). Pass each answer's `rev` to the next request to hear of changes within ~100 ms
without polling; while a track plays that is about once a second (the position). A stale `rev`, or a
fifth concurrent waiter, is answered at once; `/quit` ends all waits. The wait happens in the
connection's thread; the answer then queues like a plain `/status`. While `/play`, `/enqueue` or
`/lyrics` runs, changes are not looked for, so the wait ends at `wait`.

## Timing

- **`/play`** typically answers in 1–4 s (album page by deep link 0.4–0.8 s, the play action, the
  queue jump 0.3–0.6 s, then the start: AAC 0.2–0.7 s, lossless 1.0–1.6 s). The worst case is ~21 s per
  attempt, ~40 s with a retry: use a client timeout above 60 s (the server's limit).
- **`/enqueue`** takes 0.7–1.4 s, worst case ~20 s (404 after 11–13 s for a song not on the page). Send
  it 20–30 s before the current track ends.
- `/play` and `/enqueue` walk the queue from the current item on, never the growing history.
- Polling `/status` every 250–500 ms is fine (a few ms each, no memory growth); the long poll is better.
- `format` is `unknown` for the first moments of every track.

## Queue and seamless playback

The engine plays its own queue and starts the next item by itself. A UI that wants seamless
transitions `/enqueue`s its next track while the current one plays and follows `nowPlaying` instead of
sending `/play`.

- `nowPlaying.songId`/`queueItemId` switch when the new item's audio starts (within ~0.1 s); `upNext`
  follows a moment later.
- **Gapless** follows the audio format: tracks of the same format share one audio stream, across
  albums too (13 ms). Lossless tracks of different sample rate or bit depth get a new stream:
  0.16–0.9 s of silence (CoreMedia refuses the transition).
- **Crossfade** happens only at `aac` (the CoreMedia player used for lossless, hi-res and Atmos songs
  never reads the setting), into a catalogue item (not autoplay) that was queued **before the current
  track started**, because the agent decides when a track starts. The switch then comes about
  crossfade-minus-a-bit early (6 s with 8 s set). To keep that true for every track, stay two items
  ahead with `at=end`, or use `/play`/`/next` with `next=`.

## Concurrency

The engine may only be called from its UI thread. Connections are accepted concurrently (a thread
each, at most 16), but requests run on the main thread **one at a time, in arrival order**; a request
waiting more than 60 s gets a 503. A request whose client left still runs; after `/quit` POSTs get 503.

While an **`/enqueue`** runs, its message pump also answers, one at a time: `GET /status` and `/quit`
from anywhere in the queue, and `/pause`, `/resume`, `/volume` when no other POST is queued ahead of
them (so command order holds). Those statuses have `duringEnqueue:true`. `/seek` is excluded because
it can change the item being enqueued behind. Nothing is answered during `/play`, `/next` or
`/lyrics`, so a status never shows the old track mid-change and their own pause/play never meets a
client's.

There is one player: several clients may read `/status`, but only one should control playback.

## Mock service

`test/mock-daemon.mjs` is a silent stand-in with the same API (a clock instead of audio, no Wine),
for developing and testing UIs. Token: **`mocktoken`**.

```sh
node test/mock-daemon.mjs 7699            # port, default 7699
curl -s -H 'Authorization: Bearer mocktoken' http://127.0.0.1:7699/status
```

Behaviour as the service unless noted:

- `/play` needs `song`, looks it up in the iTunes Search API (network needed; unknown song: 404 at
  once), takes ~1.3 s and always behaves like `queue=single`. `/enqueue` takes ~0.75 s plus the lookup.
- Position advances in 1 s steps; at the end the next queued item starts at once, else the autoplay
  item (song ID `1`), else it stops. `format` is `unknown` for 2 s, then lossless 44.1/16.
- Crossfade is stored but has no effect. Shuffle and repeat `all` have no effect; repeat `one` restarts
  the item. `/previous` does nothing; `/queue` has no history; `/move` always `placed:true`.
- `/quit` resets the mock but keeps it running. Volume and settings survive `/quit` and restarts.

Environment: `MOCK_SPEED=<factor>` (faster clock), `MOCK_VOLUME` (start volume, default 0.05),
`MOCK_AUTOPLAY=1`, `MOCK_SHUFFLE`/`MOCK_REPEAT`, `MOCK_READY_AFTER_MS=<n>` (not ready for n ms, POSTs
503), `MOCK_ENQUEUE_NO_ID=1` (`queueItemId` `""`), `MOCK_NO_SEAMLESS=1` (acts as an older service
without the queue endpoints and fields).

Control endpoints:

| Endpoint | Effect |
|---|---|
| `POST /mock/restart?ms=<n>` | a service restart: queue and current item gone, not ready for n ms (default 5000); queue IDs keep counting |
| `POST /mock/hang?call=<phase>` | status reports `agentHung` with that phase; without `call`: recover |
| `POST /mock/enqueue-delay?ms=<n>` | every `/enqueue` takes n ms longer |
| `POST /mock/dequeue-race?on=1` | the next `/dequeue` loses the race once: the item becomes current, then playback stops, answer `raced:true` |
| `POST /mock/lease-skip?n=<0..9>[&undetected=1]` | the next n `/play` attempts are skipped like a failed lease (`retried`, `started:false`); `undetected=1`: the skip before the song was ever current, with autoplay off (no retry, `started:false` after ~6 s) |
| `POST /mock/seamless?on=0\|1` | as `MOCK_NO_SEAMLESS` at run time |

## Client examples

Find catalogue IDs with the public iTunes Search API (no account needed): `trackId` is the song
ID, `collectionId` the album ID.

```sh
curl -s 'https://itunes.apple.com/search?term=daft+punk+one+more+time&entity=song&limit=1&country=us' |
    python3 -c 'import json,sys; r=json.load(sys.stdin)["results"][0]; print(r["trackId"], r["collectionId"])'
```

### curl

```sh
TOKEN_FILE="$AM_PREFIX/drive_c/users/$USER/AppData/Local/AppleMusicWrapper/token"
api() { curl -sS -m 70 -X "$1" -H "Authorization: Bearer $(cat "$TOKEN_FILE")" "http://127.0.0.1:${AM_PORT:-7654}$2"; echo; }

api GET  /status
api POST "/play?song=<songId>&album=<albumId>"
api POST /pause
api POST "/volume?v=0.5"
api POST "/quality?q=lossless"
```

(`AM_PREFIX` must be the prefix the service runs in; see [configuration.md](configuration.md)
for its default.)

### JavaScript (Node 18+ or Electron's main process)

```js
import { readFile } from 'node:fs/promises';

const port = process.env.AM_PORT || 7654;
const tokenFile = `${process.env.AM_PREFIX}/drive_c/users/${process.env.USER}/AppData/Local/AppleMusicWrapper/token`;
let token = null;

async function api(method, path) {
  for (let attempt = 0; attempt < 2; attempt++) {
    token ??= (await readFile(tokenFile, 'utf8')).trim();
    const res = await fetch(`http://127.0.0.1:${port}${path}`, {
      method,
      headers: { Authorization: `Bearer ${token}` },
      signal: AbortSignal.timeout(70000),
    });
    if (res.status === 401 && attempt === 0) { token = null; continue; }  // service restarted
    return { status: res.status, body: await res.json() };
  }
}

// play a song in its album, then wait until the engine reports it
async function play(songId, albumId) {
  const r = await api('POST', `/play?song=${songId}&album=${albumId}`);
  if (r.status !== 200) throw new Error(`play failed: ${r.status} ${JSON.stringify(r.body)}`);
  for (let i = 0; i < 40; i++) {
    const { body: st } = await api('GET', '/status');
    if (st.playing && st.nowPlaying?.songId === String(songId)) return st;
    await new Promise((ok) => setTimeout(ok, 250));
  }
  throw new Error('track did not start');
}
```

A connection refused error means the service is not running; start it with `bin/amd` (it
takes several seconds until the API answers).
