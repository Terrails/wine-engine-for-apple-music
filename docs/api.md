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
| `POST /quit` | none | `{"ok":true}`, then the service exits |

`/crossfade`, `/enqueue`, `/dequeue`, `/autoplay` and the status fields `crossfade`,
`autoplay`, `upNext` and `nowPlaying.queueItemId` are newer than the rest. An older service
answers these endpoints with `404 {"error":"unknown endpoint"}` and lacks the fields, so a
client should feature-detect them (a 404 with that body, or `upNext` missing from the status).
The status field `duringEnqueue` is newer still: only a service that has it answers `/pause`,
`/resume` and `/volume` while an `/enqueue` runs (see "Concurrency"). `/queue`, `/move`, `/shuffle`,
`/repeat` and the status fields `shuffle` and `repeat` are newer again: a service whose status has
`shuffle` has them all (an older one answers 404, or 405 for the GET `/queue`). `/lyrics`, the long poll
(`wait`, `rev`) and the status field `rev` are newer again: a service whose status has `rev` has them.

Details:

- **`/play`**: `album` and `song` are numeric catalogue IDs.
  - `song` + `album`: plays the album starting at the song (the queue continues with the
    album). With `queue=single`: the song alone, then the app's autoplay.
  - `album` alone: the whole album from the first track (`queue` is ignored).
  - `storefront`: the two-letter country code of the catalogue, lowercase (`us`, `gb`, `jp`,
    ...). Default: the service's `AM_STOREFRONT`, else `us`. A value that is not all
    lowercase letters is replaced by `us`.
  - `loadMs`: milliseconds until playback was requested (after a retry: of the second attempt only).
  - `retried`: `true` when the app skipped the song and the engine played it again once
    (inside the same request). `started`: only `false`, when the final attempt did not play
    (skipped twice, or not started in time). After a skip the wrong song is paused, but it may
    have played for about 0.2 s first, and an item still at 0 ms is left as it is. Both also apply
    with `next=`.
  - `next` and `nextAlbum` (both numeric, only with a `song`): a song to queue right behind the
    played one ("Play Next", as `/enqueue`), so that its change into it can be crossfaded: the agent
    decides about a crossfade when it starts a track, and a song queued later only counts after a
    pause and a play. The engine pauses the played song as soon as it is the current item, queues
    the next one, then pauses and plays (see `/next`). The answer comes after that (the enqueue's
    0.7-2.6 s more; the song may play for a moment first) and adds `nextQueueItemId` (as
    `/enqueue`'s `queueItemId`, `""` if it did not show up in time), or `"nextQueued":false` when the
    next song could not be queued (the played one plays anyway). `amd.log` has an `API play next=` line.
  - The response comes when playback has been *requested*, not when sound starts; see
    "Timing".
- **`/pause`, `/resume`, `/stop`, `/previous`** call the player directly (`/next` too, see below). `ok` and
  `hresult` say whether the engine accepted the call, not that its effect is complete; read
  `/status` to see the result.
- **`/next`** also waits until the next item plays (3 s at most for the item to change; none
  when nothing is next). Right after a skip the agent can show the new item as playing and stay
  at 0 ms without sound (seen on every skip that came right after a `/pause`); the engine then
  pauses and plays it (once at once when it was paused before, else after 1.5 s at 0 ms; twice at
  most). So `/next` from a paused player plays the next item. It takes about the time of the
  item change, plus 0.2 s for a pause and play; `amd.log` has an `API next:` line for each.
  With `next` and `nextAlbum`: that song is queued behind the new item before it goes on, as with
  `/play` (while the pause holds; the answer has `loadMs`, `nextQueueItemId` or `"nextQueued":false`).
  Without it, a skip into an item with nothing queued behind it cannot crossfade at that item's
  end (measured: switched 0.6 s before the end with B queued right after the skip, 8.4 s with `next=`).
- **`/seek`**: `ms` is the position in milliseconds from the start of the track. A missing
  value seeks to 0. While a track that was just started is still at 0 ms, the seek waits until it
  plays (1.5 s at most): the app answers a seek before that and drops it.
- `/resume`, `/pause`, `/stop`, `/previous`, `/seek` and `/volume` answer once the app has run the
  command (`/next`: see above), after 0.5 s at the latest (measured 6-113 ms), so commands sent one after the other keep their order.
- **`/volume`**: `v` is clamped to 0..1. A missing value sets 0.
- **`/quality`**: the streaming quality setting. It applies to tracks started afterwards and
  survives restarts (the agent keeps it in its own preferences). `quality` in the response is
  the value read back.
- **`/atmos`**: the app's Dolby Atmos setting (`IPlaybackSettings` DolbyAtmosSetting: `auto` =
  Automatic, `on` = Always On, `off`). It survives restarts like the quality. With `auto` (the app's
  default) or `on`, a song that has an Atmos version plays on the app's CoreMedia player even at
  `aac`, and that player never crossfades: no crossfade out of such songs. With `off` they play on
  the AAC player and crossfade (measured: three such songs, 8 s early with 12 s set).
- **`/crossfade`**: the app's crossfade setting (`IPlaybackSettings` CrossfadeSongs and
  CrossfadeValue; the value is in seconds, the app's default is 6). `s` is optional and keeps
  the current length when missing. The response reads the setting back. It survives restarts
  like the quality. Only some transitions are crossfaded: see "Queue and seamless playback".
- **`/enqueue`**: "Play Next" (or, with `at=end`, "Add to Queue") of a catalogue song: by default it is added
  right after the current item (section `next-added`) and what plays is not interrupted. `song`, `album` and `storefront`
  are as for `/play`. `queueItemId` is the new item's ID in the queue (as in `upNext` and
  `nowPlaying.queueItemId`), or `""` if it did not show up in the queue within 5 s. Like the
  app's own Play Next, a later `/enqueue` goes **before** the earlier ones: to queue several
  songs in order, use `at=end`. Needs something playing or paused (409 otherwise).
  A `/play` replaces the queue and drops the enqueued items.
  - `at=end` (default `at=next`) runs the app's "Add to Queue": the song goes
    to the end of `next-added`, behind earlier items (measured after `queue=single`), so a UI can stay
    two items ahead and have AAC items crossfaded (see "Queue and seamless playback"). In an album context (`/play` without
    `queue=single`) it goes after the album rest and the autoplay items, about 20 tracks later.
  - The menu items have no IDs. The service finds them by their titles in the app's UI language
    (looked up once with the app's own resource keys `ObjectMenu_PlayNext/Title` and
    `ObjectMenu_AddToQueue/Title`), then by the English titles, and Play Next also by its position
    (the item after the one naming the track).
  - When the menu has no Add to Queue item, `at=end` runs Play Next and then moves the new item
    behind the last song added before it (`MovePlayQueueItemsAsync`, up to 2 s more; the call inserts before the given item, so the earlier added songs are moved before the new one). The answer
    has the same fields. If the move fails, the song is taken out again and the answer is a 500
    with the move's `hresult` and `queueItemId` `""`.
  - 500 `80004001` means that the menu had neither item that could be used: no Play Next (or, with
    `at=end`, neither Add to Queue nor Play Next).
  - `upNext` shows only 5 items, so follow the item by `queueItemId`. With `""` the song may still
    have been added, so do not resend blindly.
- **`/dequeue`**: with `id`, removes that queue item; without, every item after the current
  one in the `next-added` and `next` sections (not autoplay, not history). `removed` is the
  number of items asked to be removed. It does not touch what plays: the current item is never
  removed, also when its `id` is given (`removed` 0) or when the sections still list it as up
  next just after a track change. The app switches tracks in another process, so an item can
  become current between the last check and the delete: the delete races when it reaches the app
  after it started the next item, so only right at a track change. The app then drops its
  current item and stops, even with items left in the queue or autoplay on (measured 35 of 35:
  nothing plays, `/queue` still lists the rest), so the client has to `/play` again. The answer
  then has `"raced":true` and `queueItemId` `""` (in theory the deleted item if it still plays;
  never seen), and comes up to 1 s later (the engine checks that the app stays stopped). A delete
  that leaves nothing to play (no items left, autoplay off) is not reported as raced: the app
  stops then anyway. Deleting the last item in the final second of a track can end that track
  up to about 0.8 s early (the app's timing; not heard).
- **`/queue`**: every item of the engine's queue in play order: the last `history` history items
  (oldest of those first; none by default, as the history grows with every track), the current
  item, `next-added` (Play Next and Add to Queue), `next` (the rest of the album) and `autoplay`.
  Each section lists at most 500 items. An item has `songId` (catalogue ID, `""` while the engine
  resolves it), `queueItemId`, `section` (`history`, `current`, `next-added`, `next`, `autoplay`) and
  `title` (`""` if the item has none). Like `upNext`, the list leaves out an item of the next
  sections that is the playing one (the sections follow a track change a moment later than the
  now-playing item); `nowPlayingId` (`""` when nothing plays) lets a client reconcile that.
  `historyCount` is the number of items in the history, not the number listed. Nothing queued:
  `items` is `[]`. It also answers before the player exists and after `/quit`. Whether the
  history is listed oldest first (so that the tail is the latest) and what `title` holds for every
  kind of item are not verified on the real engine yet.
- **`/move`**: moves the items right before (`before`) or right after (`after`) another one, in the
  given order. Only items of `next-added` and `next` can be moved or be the target; `after` may
  also be the current item (the items go to the front of the up next list), `before` may not. The
  app's move call inserts **before** the given item (measured); `after` is translated: the items go
  before the first remaining item behind the target, or, when the target is the last one, in two
  moves. `placed` says whether the queue shows the items right where asked: `false` with
  `ok:true` means the app put them somewhere else. Across sections, measured once: a `next-added` item
  moved before the first `next` item landed right there and stayed `next-added`; a `next` item moved
  before the first `next-added` item landed there (`placed:true`) and became `next-added`; a `next-added`
  item moved before the 3rd `next` item landed there (`placed:true`), and the `next` items in front of
  it were relabelled `next-added`. The current item and autoplay items are refused. `moved` is 0
  when `after=<current>` names every movable item in the order they already have (nothing to do). IDs have at most 20 digits, a
  trailing comma is refused. Both IDs come from `/queue` or `upNext`. The app applies a move about
  150 ms after its call returns, so the answer waits for the queue to show it (up to 1 s). `/status`
  `upNext` can still lag by up to ~1-2 s after a `/move`.
- **`/shuffle`, `/repeat`**: the app's shuffle mode (`off`, `tracks`, `albums`) and repeat mode
  (`off`, `all`, `one`) of the engine's own queue; a client that keeps its own queue (as Sidra)
  should leave both `off`. The answer reads the mode back (waits up to 1 s): 202 with
  `"pending":true` when the call succeeded but the mode did not show. `forceoff` appears in the
  status (the app's own "cannot shuffle") but cannot be set. `albums` on an album or catalogue
  queue reads back `tracks` (202 `pending`, `shuffle:"tracks"`). Changing shuffle or repeat rebuilds
  `next` and `autoplay` with new `queueItemId`s (a `/move` order is lost); `next-added` items are
  kept. `shuffle=tracks` also lists the already-played tracks again. `repeat=one` makes `next` 20
  copies of the song current when it was set, each with a new `queueItemId` (next-added items still
  play first, once); `repeat=all` wraps the album to its start with no autoplay. Both modes survive
  a service restart (measured). After a restart with nothing loaded, `/queue` lists the restored
  queue with `nowPlayingId` `""` while `/status` `upNext` is `[]`.
- **`/lyrics`**: the lyrics of the playing song, or of the catalogue song `song` (any, playing or
  not; the app's own call, `IPlayer.GetLyricsAsync`, source "any"). `state` is `ttml` (time-synced
  lyrics as TTML in `ttml`, possibly tens of KB, with `language`) or `static` (plain text in `text`).
  No lyrics: 404 `{"ok":false,"songId":"…","state":"none"}` (`placeholder` and `unknown` likewise;
  `error` is a 500). The call waits for the app up to 5 s and, like `/play`, holds up every other request meanwhile
  (nothing is answered inside it, the `/status` too). It is refused while the agent is hung. The
  service never sends the app's "report lyrics" call (display metrics only). Not nested ("Concurrency").
  Whether lyrics of a song that is not in the account's storefront, or word-by-word TTML, come
  through is not verified on the real engine yet.
- **`/autoplay`**: the engine's autoplay (similar songs after the end of the queue). Off: the
  `autoplay` section empties and playback stops after the last queued item. Kept across
  restarts. `autoplay` in the response is read back. A service that has played nothing yet keeps the setting
  as it was: the answer is then 202 with `"pending":true` (and the old `autoplay`), and the setting
  takes effect once something plays.
- **`/quit`**: answers first, then stops playback (about 1.5 s) and ends the service. During an
  `/enqueue` it is answered at once; the `/enqueue` then stops waiting (up to 5 s for a context menu
  it has asked for), answers 503 `the service is quitting`, and playback stops after it.
  `bin/amd` then ends the prefix's Wine session, including the agent.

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
  "duringEnqueue": false,
  "rev": 482113
}
```

| Field | Type | Meaning |
|---|---|---|
| `ready` | boolean | the engine has a player object; POST commands work. `false` again once `/quit` is accepted (the old service answers GET `/status` for 1-2 s more, while every POST gets `503 {"error":"the service is quitting"}`) |
| `signedIn` | boolean | an account is signed in |
| `playing` | boolean | the player is playing |
| `paused` | boolean | the player is paused (`playing` and `paused` are both false when stopped or loading) |
| `volume` | number 0..1 | the engine's volume. While nothing plays: the last value `/volume` set (the engine's own reading can be stale then). The service keeps that value across restarts (`LastVolume` in the prefix's registry), sets it again at start and when a track plays at another level, and reports it from the first status on; only in a prefix where `/volume` was never sent is it the engine's reading |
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
| `rev` | integer | a counter that changes whenever any other field except `duringEnqueue` changes (the position moves while playing, so a long poll then ends at the next tick, about once a second on the real engine); a client hands the last one back to long-poll (below). It starts at a time-based value after a restart. Its presence says that the service has `/lyrics` and the long poll |
| `duringEnqueue` | boolean | `true` in a status answered while an `/enqueue` runs, else `false`. Its presence (either value) also says that the service answers `/pause`, `/resume` and `/volume` during an `/enqueue` ("Concurrency") |

`nowPlaying` fields:

| Field | Type | Meaning |
|---|---|---|
| `title` | string | track name, in the app's localisation for the storefront and the system language |
| `songId` | string | catalogue ID of the track (`ContentDescriptor.AdamId`), `""` if it has none. Use it to match the track you asked for and to look up artwork |
| `artist`, `album` | string | from the item's subtitle `<artist> — <album>`; if the subtitle has no ` — `, all of it is in `artist` and `album` is `""` |
| `genre` | string | primary genre |
| `releaseDate` | string | ISO 8601, may be `""` |
| `format` | string | what is **decoded now**: `other` (= AAC), `lossless`, `hires`, `atmos`, `spatial`, `surround`; `unknown` while the app reports no sample rate yet (the first seconds of a track, while it loads) |
| `sampleRate` | string | in kHz as the app reports it, e.g. `"44.1"`; `""` while `format` is `unknown` |
| `bitDepth` | string | e.g. `"24"` for hi-res; often `""` for 16-bit and 48 kHz lossless; `""` while `format` is `unknown` |
| `positionMs`, `durationMs` | integer | position and duration in milliseconds. The engine updates the position about once a second |
| `queueItemId` | string | the item's ID in the engine's queue (`PlayQueueItemID`, decimal), `""` if it has none. It changes when the same song is queued again |

Text is UTF-8; names are the app's localised ones and can differ from what the public iTunes
Search API returns for the same ID. Artwork is not in the status (the app has only an internal
`amp-artwork-id://` URI): look it up by `songId`, for example with the iTunes Search API
`lookup?id=<songId>`.

**`quality` vs `format`.** `quality` is what you asked for; `format` is what the engine is
playing. Until the app reports a sample rate the status shows `format: "unknown"` with `sampleRate`
and `bitDepth` `""`. Measured (2026-11-30, 100 ms polls): with `lossless` and `hires` that is the first
0.4-0.8 s, before any audio, and the format shows as the stream opens. Some tracks then really start on
a lower rendition (reported `other` with `44.1`) and change to lossless about 3 s in, in the same
stream (the app's CoreMedia player, HLS); others are lossless or hi-res from the first note. With `aac`
the app never reports a rate: only the first 3 s of a track are `unknown`, then `other` with
`sampleRate` `""`. `bitDepth` is often `""` (seen for 24-bit and hi-res tracks; `16` for some 16-bit
ones). A track that is not available in the requested quality stays on a lower format.

**Agent watchdog.** AMP.Services arms a 5 s timer around every call to the agent. If it fires,
`agentHung` becomes true and `agentPhase` names the call; when the call returns, `agentHung`
goes back to false. A UI should show something like "player engine not responding" meanwhile.
If the agent dies, the service exits (code 4) and a UI that started it should start it again.

### Long poll

`GET /status?wait=<ms>&rev=<n>` answers like `GET /status`, but not before the status has changed
from revision `n` (the `rev` of an earlier answer) or `wait` ms have passed. The client takes the
`rev` of each answer and sends it with the next request, so it hears of a pause, a track change
or a queue change within about 100 ms, without polling. Both parameters must be numbers, else the
request is a plain status. `wait` is capped at 25000 (25 s): allow a bit more for the client's
timeout. A `rev` that is not the current one (a stale one, or one of a service that has restarted) is
answered at once, and so is every long poll beyond four waiting at once (each also holds one of the
16 connection slots). The service looks for a change every 100 ms while a long poll waits, so
`rev` moves with the position: about one answer a second while a track plays, none while paused
or idle (`wait` ends them). `/quit` ends every wait at once (`"ready":false`). Not nested, not
queued while waiting: only once the wait is over does the status take its place among the requests
(so, as any status, it is answered inside an `/enqueue` and waits for a `/play`). While a `/play`,
`/enqueue` or `/lyrics` runs the service does not look, so a wait then ends at its `wait`; the change is in the next
answer. `duringEnqueue` and `rev` are not part of what is compared.

## Timing

- **`/play` takes about 1-4 s** until it responds: the album page loads by deep link
  (typically 0.4-0.8 s), then the play action runs and, for a song in its album, the queue
  jump follows 0.3-0.6 s later. About one play in a dozen needs a second navigation and takes
  3.5 s or more. One attempt takes at most about 21 s (up to 10 s for the page, up to 5 s for
  the album to reach the queue, up to 6 s for the song to start); with a retry after a skip
  (below) about 40 s by the code (longest measured: 4.9 s). Use a client timeout of more than
  60 s (the server's own limit) for `/play`.
- Without `next=`, `/play` answers once the song plays (position above 0 ms), so a `/pause` sent
  right after the answer is not lost: AAC about 0.2-0.7 s after the page work, lossless and
  hi-res 1.0-1.6 s. Posting the play action does not wait for the agent, which starts the item
  5-400 ms later; a pause before that went to the old state and the song played anyway. A song
  that sits at 0 ms for 1.5 s is paused and played once. The app skips a song whose FairPlay
  lease request fails (16 of 40 with AAC `queue=single` right after `/stop`, autoplay on; cause
  unknown; a jump back does not work, the app removes the item). The engine then plays the
  skipped song again once (about 2-3 s more, up to 4 s, `"retried":true`; 19 of 19 played). A client may try once more on `"started":false`.
- With `next=`, the answer comes when the song has been queued behind and started. Poll `/status`
  until `nowPlaying.songId` is the song you asked for and `playing` is true; until then the status
  may still show the previous track or `null`.
- `format` reads `unknown` for the first seconds of every track (see above).
- Instead of polling, `GET /status?wait=250&rev=<last rev>` (long poll, above) gives an answer
  when something changed and at least every 250 ms, with the same single-digit-millisecond cost.
- Polling `/status` every 250-500 ms is fine; the status path does not leak (3000 requests in
  a row, the queue included: no growth of the service's memory) and answers in a few
  milliseconds.
- **`/enqueue` takes about 0.7-1.4 s** (the album page loads, then the queue shows the item
  about 0.5 s after Play Next). The worst case is about 20 s (up to 10 s for the page, up to
  5 s for the context menu, up to 5 s for the item to reach the queue); a song that is not on
  the page answers 404 after about 11-13 s. Like every request it holds up the others, except `/status`
  and `/quit`, which are answered meanwhile, and `/pause`, `/resume` and `/volume`, which are answered
  meanwhile when no other POST waits ahead of them ("Concurrency"); allow more than 20 s for the
  `/enqueue` itself. Send it well before the current track ends
  (20-30 s ahead). `at=end` takes as long (0.9-1.6 s, eight calls); its Play Next fallback
  (no Add to Queue in the menu) adds the move, up to 2 s.
- `/play` and `/enqueue` look the song up in the queue from the current item on: the play history,
  which grows with every track, is not walked (nor by `/status`).
- A UI that advances its own queue with one `/play` per item has a gap of the deep-link load
  time between tracks. With `/enqueue` the engine continues by itself (next section).

## Queue and seamless playback

The engine plays its own queue: history, the current item, `next-added` (Play Next, Add to Queue), `next`
(the rest of the album) and `autoplay`. When an item ends, the engine starts the next one by
itself; a UI that wants seamless transitions enqueues its next track with `/enqueue` while the
current one plays and then follows `nowPlaying` instead of sending `/play`.

- `nowPlaying.songId` and `queueItemId` switch to the next item when its audio starts, i.e.
  when the previous item has ended (measured: within about 0.1 s of the first sound of the new
  item, polling every 100 ms). `upNext` follows a moment later; the current item is not listed
  in it meanwhile.
- **Gapless**: tracks of the same audio format play from the same audio stream without a break, in
  an album (Pink Floyd, "Brain Damage" into "Eclipse": no digital silence of 5 ms or more) and
  across albums (Nirvana, "Territorial Pissings", into Daft Punk, "Get Lucky", both 24-bit ALAC at
  44.1 kHz: 13 ms). With the `aac` quality the four pairs of different albums tried all shared one stream.
- Between lossless tracks of different formats (seen: 44.1 and 48 kHz, and 16 and 24 bit) the engine
  closes the track's audio stream and opens a new one: measured 0.16-0.9 s of digital silence, what
  the songs themselves have included.
- **Crossfade** happens only with the `aac` quality, when the next item is a catalogue item (not
  autoplay; the next track of the same album is crossfaded, measured; the current song must not have a
  Dolby Atmos version unless `atmos` is `off`) that was queued **before
  the current track started**: the agent decides then, and an `/enqueue` during the track comes too late
  for that track's end. Measured, one transition each: the next track started (`songId` switched) 6 s
  before the other's end with 8 s set and 8 s before with 12 s, in one stream and without a
  silence. To have the item after next queued in time, stay two items ahead with `at=end`:
  items added so before the current one started switched about 6.9 s and 5.6 s early (8 s set, one
  transition each, by the last reported position); one added while the current track played switched
  about 1 s before the end. With `lossless`
  (measured) and `hires` (same player) the engine does not crossfade
  (its CoreMedia player never reads the setting). Songs with a Dolby Atmos version also play on that
  player at `aac` unless `atmos` is `off`, so they are not crossfaded out of either.

## Concurrency

The engine may only be called from its UI thread. Connections are accepted concurrently (one
short-lived thread each, at most 16 at once, more wait in the listen backlog; a request head that is
not complete within 5 s gets a 400, see "Transport"), but the requests are handed to the main thread,
which runs them **one at a time, in arrival order**. While a `/play` or any other request runs, a
`/status` from another client waits until it is done. The exception is **`/enqueue`**: while one
runs, its own message pump answers queued requests, one at a time and never from inside another of
them:

- `GET /status` and `POST /quit`, from anywhere in the queue;
- `POST /pause`, `/resume` and `/volume`, but only when no other POST is queued ahead of them: a
  `/play` (or `/stop`, `/seek`, a second `/enqueue`, ...) sent before a `/pause` runs first, after
  the `/enqueue`, and the `/pause` after it, so commands keep their order.

Everything else (`/queue`, `/lyrics`, `/move`, `/shuffle`, `/repeat` included) keeps its place until the `/enqueue` ends. A status sent while one of these nested
commands runs waits for it (up to 0.5 s, as the command waits for the app). Statuses answered during
an `/enqueue` have `"duringEnqueue":true`. `/seek` is not among them, as a seek can change the
current item the `/enqueue` is adding behind. Nothing is answered during `/play`, `/next` (also with
`next=`) and the rest: `/status` must not show the previous track while a play changes it, and
their own pause and play must not meet a client's. A request that waits
more than 60 s gets a 503 (it no longer runs if it had not started); one whose client has gone away still runs. Once a
`/quit` has been handled, other POSTs get a 503. Keep requests short and
do not poll from several timers in one client.

A long poll (`GET /status` with `wait` and `rev`) waits outside this queue, in its own connection
thread (one of the 16, at most four waiting), and joins it as an ordinary `/status` when the wait
ends; it never holds a request up.

There is one player. Several clients may read `/status`, but only one should control playback
(see [architecture.md](architecture.md), "One player at a time").

## Mock service

`test/mock-daemon.mjs` is a silent stand-in with the same API: a clock instead of audio, no
Wine. Use it to develop and test a UI.

```sh
node test/mock-daemon.mjs 7699            # port, default 7699
curl -s -H 'Authorization: Bearer mocktoken' http://127.0.0.1:7699/status
```

- The token is always **`mocktoken`**.
- Like the service it handles **one request at a time**: a `/status` sent while a `/play` runs
  waits for it, but one sent while an `/enqueue` runs is answered at once, and so is a `/quit`
  (the `/enqueue` then answers 503). `/pause`, `/resume` and `/volume` are answered during an
  `/enqueue` too when no other POST is queued ahead of them, and the status has
  `"duringEnqueue":true` meanwhile (as the service; unlike it, the mock does not wait for one
  nested request before it starts the next).
- `/play` waits 0.9 s, looks the song up in the public iTunes Search API (network access
  needed; `storefront` default `AM_STOREFRONT`, else `us`) and starts it 0.4 s later. A song the
  lookup does not know gives the 404 of the real service (at once, not after about 10 s).
  `/play` needs `song`: the mock has no album-only playback. It replaces the queue, as with
  `queue=single`, and drops enqueued items.
- `/enqueue` checks its parameters like the service (400, 409 `nothing playing`), then takes
  about 0.75 s plus the lookup (0.4 s for the page, 0.35 s until the item is in the queue) and
  answers with a numeric `queueItemId`. The new item goes first in `upNext` (`next-added`),
  before earlier ones. With `at=end` it goes last. `MOCK_ENQUEUE_NO_ID=1` makes it answer
  `queueItemId` `""` (as the service does when the item did not show up in time) while it still
  queues the item. `POST /mock/enqueue-delay?ms=<n>` makes every `/enqueue` take `n` ms longer
  (`loadMs` too), for testing what a client does during a slow one. `POST /mock/dequeue-race?on=1`
  makes the next `/dequeue` of `upNext[0]` (or of everything) lose the race once while something plays: that item becomes current first,
  then the engine stops (as the real one does; `/queue` still lists the rest), and the answer has
  `raced:true` and `queueItemId` `""`. Unlike the service it races at any position, so it reports
  the race also when nothing is left to play. `POST /mock/lease-skip?n=<0..9>` makes the next `n` `/play` attempts fail
  like a skipped song: the autoplay item plays (autoplay on) or the mock stops; the mock then plays
  once more as the engine does (`retried:true`), and with `n` 2 answers `started:false` too (the
  autoplay item is left paused; it lasts 180000 ms). With `&undetected=1` the mock gives the answer of the real engine for a skip before the song was
  ever current with autoplay off: nothing plays, the attempt is not retried, and after about 6 s (3 s
  with `next=`, then also `nextQueued:false`) `/play` answers `started:false` without `retried`.
- `/dequeue`, `/crossfade` and `/autoplay` take and check the parameters of the service and
  answer with the same fields and errors (`removed` counts the items asked for). The crossfade
  setting is kept and reported but, as with lossless on the engine, has **no effect**: the next
  item starts at the end of the current one, and `nowPlaying.songId` switches then.
- `GET /lyrics` answers a canned TTML (`Mock lyrics`, language `en`) after 0.3 s for the playing
  song or any `song`, 404 `none` for song `1` (the autoplay item), and checks like the service (400,
  409; 503 while `/mock/hang` is on). The status has `rev` and `GET /status?wait=&rev=` is a long
  poll: re-evaluated every 50 ms, at most 4 waiters, 25 s cap, logged once as `status long-poll in use`.
- `/queue`, `/move`, `/shuffle` and `/repeat` check their parameters and answer as the service
  does (they stay available with `MOCK_NO_SEAMLESS`). `/queue` lists the current item, `upNext` and
  the autoplay item, with no history (`historyCount` 0). `/move` works on `upNext` only (`placed`
  is always `true`). The status always has `shuffle` and `repeat`, starting at `MOCK_SHUFFLE` /
  `MOCK_REPEAT` (default `off`) and kept across `/quit` and `/mock/restart`. Shuffle has no
  effect. Repeat `one` restarts the current item (same `queueItemId`) at its end instead of moving
  on; a `/next` still skips it. `all` has no effect (no history).
- `nowPlaying.positionMs` advances in steps of a second after a play, seek or resume, as the
  engine's does, and stops at `durationMs`. At the end the next queued item starts at once
  (playing throughout, as the engine's status shows a gapless transition), else the autoplay
  item, else playback stops (`nowPlaying` null).
- `format` is `unknown` (`sampleRate` and `bitDepth` `""`) for the first 2 s of a track (mock
  clock, so `MOCK_SPEED` shortens it), then `lossless`, 44.1 kHz / 16 bit.
- `volume` starts at `MOCK_VOLUME` (default 0.05) and, like the service's saved volume, is kept
  across `/quit` and `/mock/restart`.
- `MOCK_READY_AFTER_MS=<n>`: for `n` ms after the start the status has `"ready":false` and every
  POST except `/quit` and `/mock/*` answers `503 {"error":"player not ready"}`, as a service that
  is still starting.
- `POST /mock/restart?ms=<n>` acts as a service restart: the queue and the current item are gone (a
  `/play` still starting is dropped), the agent-hang state is cleared, and the mock is not ready for
  `n` ms (default `MOCK_READY_AFTER_MS`, else 5000). Settings (quality, atmos, crossfade, autoplay) and the
  volume are kept. Queue item IDs go on counting from where they were, so the mock never hands out
  an ID the old process used (a restarted service may).
- `POST /mock/hang?call=<phase>` makes `/status` report `agentHung: true` with that
  `agentPhase`; `POST /mock/hang` without `call` recovers.
- `MOCK_SPEED=<factor>` makes the clock run faster (for end-of-track tests).
- `MOCK_AUTOPLAY=1` starts with the engine's autoplay on (default off; `/autoplay` changes it):
  `upNext` then ends with one `autoplay` item (song ID `1`), which plays after the last queued
  item.
- `MOCK_NO_SEAMLESS=1`, or `POST /mock/seamless?on=0` at run time (`on=1` back), makes it an
  older service: `/crossfade`, `/enqueue`, `/dequeue` and `/autoplay` answer
  `404 {"error":"unknown endpoint"}`, and the status has no `crossfade`, `autoplay`, `upNext`
  or `nowPlaying.queueItemId`.
- `/next` goes on to the next queued item (or the autoplay item, or stops); `/previous` is
  accepted but changes nothing (no history).
- `/quit` resets the mock but keeps it running, so one mock can serve several tests.
- The mock does not check methods, or the parameters of the older commands, as strictly as the
  service: those answer `{"ok":true,"hresult":"00000000"}` (`/quality` without its `quality`
  field), any method is accepted, and unknown paths answer `404 {"error":"unknown endpoint"}`
  whatever the method.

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
