# Architecture

This project runs the engine of Apple Music for Windows (the MSIX package
`AppleInc.AppleMusicWin`) under Wine, without its user interface. The WinUI 3 front end cannot
run under Wine (it needs in-process ALPC and a working DirectComposition), so you bring a UI and
talk to the engine through a small local HTTP API ([api.md](api.md)).

This page describes the processes, the start-up sequence, how the app's own object model is
driven, sign-in, audio, where state is kept, and the reasons behind the less obvious parts.
Installing is covered in [install.md](install.md), settings and environment variables in
[configuration.md](configuration.md), open problems in [KNOWN_ISSUES.md](../KNOWN_ISSUES.md).

## Components and processes

```
 your UI (Sidra fork, a script, ...)
        │  HTTP/1.1 + JSON, 127.0.0.1:$AM_PORT (7654), Bearer token
        ▼
┌─ Wine session of $AM_PREFIX ─────────────────────────────────────────────────────────┐
│                                                                                       │
│  amd.exe  (wrapper/src, "the service")                                                │
│   ├─ ampkg.dll          package identity, Wine fixes            (shim/ampkg)          │
│   ├─ AMP.Services.dll   the app's services layer + its deps                            │
│   │    (AMP.Utils, AuthKitWin, CoreFoundation, CFNetwork, ...)  ← from the MSIX        │
│   ├─ amshim.dll         WinRT classes Wine lacks                (shim/, via registry)  │
│   ├─ webauthn.dll       stub, probed by AuthKit during sign-in  (shim/webauthn)        │
│   └─ HTTP server thread → requests run on the main (UI) thread                         │
│        │                                                                               │
│        │ COM (out of process): CLSID {68E7097C-…} IAMPLibrary                          │
│        ▼    proxies: AMPLibraryAgent.Proxies.dll + amps.dll (shim/ps)                  │
│  AMPLibraryAgent.exe  -Embedding   (library, playback, FairPlay, cloud library, push)   │
│   ├─ ampkg.dll          first import (added at setup by tools/addimport.py)           │
│   ├─ amshim.dll, amcertreq.dll (push service certificate request)                     │
│   └─ audio: mmdevapi → winepulse.so ─────────────┐                                    │
└──────────────────────────────────────────────────│────────────────────────────────────┘
                                                   ▼
                          libampulse.so (LD_PRELOAD, names the stream, keeps its mute)  →  PulseAudio / PipeWire
```

- **`amd.exe`** is the wrapper service, built from `wrapper/src` with winegcc. `bin/amd` copies
  it next to the app in `C:\Program Files\AppleMusic` and runs `amd.exe serve [port]` in the
  prefix. It loads `AMP.Services.dll`, the same services layer the real `AppleMusic.exe`
  uses, brings it up the way the real executable does (next section), and answers the local
  API. `amd.exe signin` runs the same start-up and then an interactive sign-in
  (`bin/amd-signin`).
- **`AMPLibraryAgent.exe`** is the app's own out-of-process agent. AMP.Services starts it
  through COM (`CoCreateInstance` of `IAMPLibrary`; `LocalServer32` =
  `AMPLibraryAgent.exe -Embedding`). The registration comes from the package manifest and is
  written by `setup-prefix.sh` from the package's own `AppxManifest.xml`
  (`tools/genagentreg.py`) and imported, because nothing installs the MSIX under Wine. The
  prefix's copy of the agent has `ampkg.dll` added as its first import
  (`tools/addimport.py`), so the shim is loaded before any of the app's DLLs initialise.
- **Shims** fill Wine gaps ([shims.md](shims.md)): `ampkg.dll` (package identity and fixes by
  import patching), `amshim.dll` (WinRT runtime classes, registered over Wine's), `amps.dll`
  (proxy/stubs Windows ships and Wine does not), `amcertreq.dll` (a crypt32 encoder),
  `webauthn.dll` and `bcp47mrm.dll` (small stubs; the latter for the app's resource loader,
  MRT Core).
- **`libampulse.so`** is a Linux library (`wrapper/pulse/ampulse.c`), not a Windows DLL.
  `bin/amd` preloads it into the Wine session to give the agent's audio stream the name of the
  track, keep its mute across tracks, refuse record streams, set the output sample rate when
  `AM_AUDIO_RATE` is set, and log stream diagnostics (cork, underflows, write gaps, silence; see
  "Audio").

The service is single-instance per prefix (`bin/amd` holds `$AM_PREFIX/amd.lock` while it runs)
and is meant to be the only player: several UIs may
read its status, but one UI controls playback at a time (see "Design notes").

## Start-up order

`app_start()` in `wrapper/src/app.c` performs these steps in this order, mirroring what
`AppleMusic.exe` and WinUI do. Where a step's failure mode is known, it is given.

1. **`LoadLibrary("ampkg.dll")`, then `RoInitialize(STA)`.** ampkg must be in place before any
   of the app's DLLs ask for their package identity (they fail with "no package" otherwise).
   The main thread is the app's UI thread, a single-threaded apartment; the app's C++/WinRT
   code resumes on it with `co_await` on the UI context.
2. **Marshal a dummy object once.** Wine starts an apartment's remoting (and its `IRundown`
   stub) only when the apartment first marshals something. Until then, C++/WinRT's
   `co_await ui_context` reaches the STA through `IContextCallback` → `IRundown::DoCallback`
   and fails with `0x800706ba` (`RPC_S_SERVER_UNAVAILABLE`).
3. **`Microsoft.UI.Dispatching.DispatcherQueueController.CreateOnCurrentThread()`** (from
   amshim). WinUI's `Application.Start` would create this dispatcher queue; AMP.Services posts
   work to it.
4. **`OSLogInitialize("AppleMusic")`** from `AMP.Utils.dll`, as `AppleMusic.exe` does first
   thing in `wWinMain`. Just before, the wrapper loads `AMP.Services.dll` and installs its
   hooks: the app's log on stderr (`oslog.c`) and the AuthKit UI provider (`akui.c`). C++
   exception and crash reporting (`cxxdbg.c`) is installed first thing in step 1.
5. **`ServiceProvider.InitializeAppContext`, `Initialize(false, factory)`, `AutoStartAsync`.**
   `Initialize` requires a non-null `ICustomPageViewModelFactory` (the UI's XAML page factory);
   the wrapper passes one that creates nothing.
6. **Install the wrapper's `IDialogServiceImpl`** (`DialogService.Implementation`, after a
   query for `IDialogService` `{4e87acf0-…}`). Sign-in and message boxes go through it. The
   object must support `IWeakReferenceSource`: DialogService keeps only a weak reference to its
   implementation and assumes it can get one.
7. **`MainPageViewModel.TryLoadAsync(sp)`, `NavigatedTo()`, accept the first-run notice.** On a
   new prefix the app shows a welcome/privacy notice (`'gdpw'` notification,
   `GDPRWelcomeDialogViewModel`). Only after it has been accepted does the app launch the agent
   and start its library, playback and cloud library services. `bin/amd` and `bin/amd-signin`
   set `AM_ACCEPT_WELCOME=1`, which runs the notice's `AcceptAction` (slot 12). The app stores
   the answer in its LocalSettings (`GDPRWelcomeDialog_ShownContentVersion`), so later starts
   skip it.
8. **Pump messages on the main thread** (`pump()`): window messages, queued dialogs, API
   requests and the now-playing name, all on this one thread.

`serve` then waits up to 30 s for the playback service to report started, opens the play queue
("Queue" below), starts the HTTP server and writes the token. If no working agent turns up
it exits with code 4.

Exit codes of `amd.exe`: 0 normal (after `POST /quit`), 1 start-up failed, 2 bad arguments,
4 the agent is gone. On `/quit` the service stops playback and ends its process directly with
`TerminateProcess`: a normal exit runs the app DLLs' static destructors, and
AppleMediaServicesKit's teardown crashes under Wine. Nothing is left to save at that point.

## The app's model, as the wrapper drives it

AMP.Services has no public headers. The wrapper calls its WinRT interfaces by vtable slot
(`VT`/`CALL0`/`CALL1` in `wrapper/src/common.h`); slot = 6 + method index, and `tools/q`
prints the slots of any interface in the app's metadata ([development.md](development.md)).
Slots below are those of the tested package version.

### Actions and notifications

- **Actions are opaque objects; you run one by posting a `'disp'` notification** (fourcc
  `0x64697370`): the `NotificationArgs` factory `{9b1e00ef-…}` slot 6 creates
  `NotificationArgs('disp', action)`, then `NotificationCenter.PostAsync(args)`
  (ServiceProvider slot 32, method slot 6). `dispatch_action()` in `wrapper/src/page.c`.
- Requests from the app to its UI arrive as NotificationCenter events (`add_Notification`,
  slot 7; the event kind is a fourcc). The wrapper subscribes to the NotificationCenter and the
  PageNotificationCenter (slots 32, 33) and logs them (`dialogs.c`).

### ServiceProvider

| Slot | Member |
|---|---|
| 6 | `Initialize(bool, ICustomPageViewModelFactory)` |
| 11 | `AutoStartAsync` |
| 16 / 18 | `AgentPhase` / `AgentIsHung` (the agent watchdog, see [api.md](api.md)) |
| 20-26 | services: Activity, AgentDebug, Artwork, CloudLibrary, Library, Playback, VideoPlayback |
| 27 | AppSettings (→ slot 8 `IPlaybackSettings`: streaming quality) |
| 28 | DialogService |
| 30 | MenuPresenter (`IMenuPresenterService`: 6 `GetObjectMenuItemsAsync`, the context menus) |
| 31 | Navigation (→ slot 8 RootStack → slot 6 CurrentViewModel) |
| 32 / 33 | NotificationCenter / PageNotificationCenter |
| 34 | AccountViewModel (`IAccountViewModel` `{947f2669-…}`: 11 SignedIn, 12 IsEnrolledInMusic, 16 `SignInAsync`) |

`MainPageViewModel`: 16 `IsPlayQueueOpen` (put), 30 `NavigatedTo`, 31 `ProcessDeeplinkAsync`;
it also exposes NowPlaying, Sidebar, Transport, Volume and MiniPlayer view models.

### Content and pages

- Catalogue items are identified by a `ContentDescriptor`; its `AdamId` (slot 21) is the
  catalogue ID. The JSON form is
  `[{"kind":"album","identifiers":{"storeAdamID":"<albumId>"}}]` (`"song"` likewise), which
  `DeserializeContentDescriptors` accepts.
- A page (`IContentPageViewModel`: 9 error, 14 IsLoading, 18 page) has sections
  (`IPage.HasSectionAtIndex`/`TryGetSectionAtIndex`, 30/31); a section is an
  `IComponentModelContainer` with `Items`. Items answer `ITitledComponent`, `IPlayActionDriven`
  (their play action) and `IContentDescriptorDriven`. `page.c` walks them.

### How `/play` works

There is no "play catalogue item by ID" call (`IPlayer.StartOrQueueLibraryPlaybackAsync` takes
library items only), so the wrapper does what a link does (`wrapper/src/play.c`):

1. Open the album page by deep link:
   `MainPageViewModel.ProcessDeeplinkAsync("musics://music.apple.com/<cc>/album/<albumId>?i=<songId>", false)`.
   The page model navigates (typically 0.4-0.8 s).
2. Find the actions on the page: the header item (`AlbumDetailHeaderLockup`, AdamId = album ID)
   whose action queues the whole album, and the song's row (`AlbumTrackLockup`, AdamId = song
   ID) whose action queues that track alone, followed by autoplay. The track list is complete
   long before `IsLoading` clears, so the song is looked for right away. About one navigation in
   a dozen ends on a page without the item; the wrapper navigates again, and gives up after 10 s (404).
3. **Song in its album** (the default): run the header's action, wait until the song appears
   among the *new* play-queue items (IDs above the highest one before), then jump to it with
   `PlayQueue.PlayPlayQueueItemAsync(id)` (`IPlayQueue` slot 13). The jump comes 0.3-0.6 s
   after the album starts, while the player is still at 0 ms of the first track, so nothing
   of it is heard. Next/previous then follow the album. If the song turns up in the
   *currently playing* section (`IPlayQueueSection.SectionKind` 2: the album's first track,
   or a single), there is no jump: jumping to the item that is loading leaves the player
   stopped at 0 ms. If the song is not in the queue after 5 s, the row's own action is used.
4. `queue=single` runs the row's action (the song, then the app's autoplay). An album without
   a song uses `IPage.PlayAllAction` (slot 25, usually null; `UpdatePlayAllAction` slot 32 is
   tried) or else the header's action.

**Queue.** `PlayQueue.Current` → `IPlayQueue.Sections` (slot 9) stays empty until the "Up Next"
panel is open. `queue_open()` (`wrapper/src/queue.c`) does what opening the panel does: sets
`MainPageViewModel.IsPlayQueueOpen` and keeps a `PlayQueueViewModel` alive for the life of the
process. Sections (`IPlayQueueSection.SectionKind`, slot 6): 1 history, 2 now playing, 3 "Playing
Next" (Play Next and Add to Queue items), 4 the rest of the album, 5 autoplay; their items answer
`IPlayQueueItem` (6 `PlayQueueItemID`). `IPlayQueue`: 8 `AutoPlayActive` (7 `AutoPlayEnabled`
stays true), 12 `SetAutoPlayEnabledAsync`, 13 `PlayPlayQueueItemAsync`, 14
`MovePlayQueueItemsAsync(IVector<UINT64>, before)` (inserts the items before the given item; the `at=end` fallback below and `/move`, which turns `after=` into before-moves), 15
`DeletePlayQueueItemsAsync(IVector<UINT64>)` (`/dequeue`). `GET /queue` walks every section (`queue_list()`; of the history only the last `history` items, `container_walk_tail()`) into a heap-built reply (`json_init_heap()`, `sreq.big`). The status lists the items of
sections 3-5 (`queue_upcoming()`); with the walk the status still answers in 1-2 ms. The look-ups
of `/play` and `/enqueue` (`queue_find()`, `queue_max_id()`) also start at section 2, so the history,
which grows with every track, is never walked. Methods
that take a collection get `vec.c`'s small `IVector<T>` (with `IVectorView`, `IIterable` and
`IIterator`; the pinterface IIDs for UINT64 and objects are in the file).

### How `/enqueue` works (Play Next, Add to Queue)

There is no call that queues a catalogue song. `StartOrQueuePlaybackArgs` with `QueueNext` and a
catalogue `ContentDescriptor`, passed to `IPlayer.StartOrQueueLibraryPlaybackAsync`, completes
and adds nothing (library items only), and `IPlayQueueViewModel.InsertItemsIntoPlayQueue` takes
drag data that is a list of queue item IDs (`[2831]`), so it only moves items. What works is
the track's context menu, as the UI builds it (`wrapper/src/play.c`):

1. Open the album page by deep link and find the song's row, as `/play` does. Navigating the
   page model does not touch playback.
2. `MenuPresenter.GetObjectMenuItemsAsync(NULL, [row])` → an `IVector<Object>` of menu items:
   Add to Playlist (a submenu), Play "<title>", **Play Next**, Add to Queue, Create Station,
   Properties, Share. `IMenuItem`: 6 Id (empty for these), 9 Title (localised), 11 Segue.
3. Run the Play Next item's Segue like a play action (`dispatch_action()`). The song appears in
   section 3 about 0.5 s later, before earlier Play Next items. `at=end` runs the Add to Queue
   item's Segue instead; the song lands at the end of section 3.

   The item is picked by its title, in this order: the title in the app's UI language, the English
   title, and for Play Next only the item after the one naming the track. The localised titles come
   from the app's own resources, as its menu builder gets them:
   `ResourceLoader.GetForViewIndependentUse("AMP.Services/Resources").GetString(key)` with the keys
   `ObjectMenu_PlayNext/Title` and `ObjectMenu_AddToQueue/Title` (through amshim and MRT Core),
   looked up once per process. amshim's lookup (`mrt_lookup()` in `shim/ov_resources.c`) passes MRT
   Core a resource context whose `Language` is Wine's user locale followed by `en-US` (from `LANG` /
   `LC_ALL`, e.g. `de-DE;en-US`); MRT Core's default context would answer in English whatever the
   locale. A locale the app's `resources.pri` lacks falls back to `en-US`. Add to Queue has no positional fallback, because the
   item in its place would be Create Station, which may replace playback (not tried). Without an
   Add to Queue item, `at=end` runs Play Next and then moves the new item behind the last other
   item of section 3 (`IPlayQueue` slot 14, waited for up to 2 s); if the move fails, the item is
   deleted again and the move's HRESULT returned. `amd.log` shows which title matched
   (`enqueue: <command> matched by resource|English title|position`).

Building the menu calls `AMP::Utils::ClipboardContainsContentDescriptors()`, which asks WinRT's
`Windows.ApplicationModel.DataTransfer.Clipboard`; Wine has no such class, the call throws
`0x80040154` and the whole menu fails. `app.c` redirects AMP.Services' import of that function
to one that returns false.

**Player.** `Player.Instance` (`IPlayer`): 6 NowPlayingItem, 7 PlayerState, 12 Play, 13 Pause,
14 Stop, 16 SkipPrevious, 17 SkipNext, 19/20 shuffle/repeat mode, 22
`SetPositionAsync(TimeSpan, bool)`, 27 SetVolume, 28 SetMute. `IPlayerState`: 21 Volume,
16 ShuffleMode, 18 RepeatMode, 24 IsPaused, 25 IsPlaying. `INowPlayingItem`: 6 Subtitle, 7 Artist, 8 Album, 11 Artwork,
18 ISOReleaseDate, 19 Name, 21 Genre, 24 IsPlaceholder, 30 CurrentPosition, 31 Duration,
38 AudioFormat, 39/40 sample rate / bit depth (strings), 45 PlayQueueItemID. For catalogue
items Artist and Album are empty; the Subtitle reads `<artist> — <album>` and the wrapper
splits it. Quality: `IPlaybackSettings` 21/22 `LosslessAudio`, 23/24
`StreamingAudioQuality` (1 AAC 256, 2 lossless up to 48 kHz, 3 hi-res lossless up to
192 kHz). Crossfade: 11/12 `CrossfadeSongs`, 13/14 `CrossfadeValue` in seconds (the agent keeps
them as `crossfadeEnabled`/`crossfadeSeconds` in its preferences); the engine crossfades
only in its AAC player ([api.md](api.md), "Queue and seamless playback").

### How `/lyrics` works

`wrapper/src/lyrics.c`. The song is the now playing item's `ContentDescriptor`
(`IContentDescriptorDriven` slot 6), or one built from `song` with
`IContentDescriptorStatics` (slot 7 `DeserializeContentDescriptors`) from
`[{"kind":"song","identifiers":{"storeAdamID":"<id>"}}]`. Then `IPlayer` slot 50
`GetLyricsAsync(ContentDescriptor, LyricsSource)` (source 0 = Any; the values are `Any`/`None` 0, `UserCustom` 1,
`Store` 2, `StoreSyllable` 3), an `IAsyncOperation<LyricsInfo>` waited for 5 s with `await_async()`.
`ILyricsInfo` (`{8dc3ca60-b650-5649-b901-d152b6c110f4}`): 6 `LyricsState` (0 unknown, 1 none,
2 static, 3 TTML, 4 error, 5 no-lyrics placeholder), 7 `LyricsSource`, 12 `HaveLyrics`, 13
`GetStaticLyrics`, 14 `GetTTML`, 15 `GetLanguage`. TTML is tens of KB, so it goes through `ws_dup()`
(heap) and the reply through the request's heap body. `IPlayer` 51 `ReportLyricsAsync` (display metrics)
is never called.

### How the status long poll works

`status_build()` in `api.c` is the status without `duringEnqueue` and `rev`; its FNV-1a hash is
compared on every `/status` answer and, while a long poll waits (`server_waiters()`), every 100 ms
from `api_idle()` (the main loop pumps for 100 ms): a change bumps `rev` and `server_set_rev()`.
The waiting is in the connection thread (`srv_long_poll()` in `server.c`), which polls the revision every
20 ms and then queues an ordinary `/status`.

## Sign-in and AuthKit

- `bin/amd-signin` runs `amd.exe signin`, which calls `AccountViewModel.SignInAsync(true)`. The
  app then calls the wrapper's `ShowAuthDialogAsync` with a `SignInHandler`. `signin.c` shows a
  native prompt (`prompt.c`: a plain Win32 window, credentials never logged), calls
  `SignInHandler.Invoke(NULL, user, password, NULL)` → `SignInStatus` (0 success, 1 failure,
  2 silent failure) and completes the dialog with an `AuthResult`. A failure asks again with
  the name kept.
- The sign-in runs **in the wrapper process**: AuthKitWin → CFNetwork → Wine's secur32/schannel.
- Interactive steps (two-factor code, alerts) go through an `AKUIProvider`, a C++ class
  AuthKitWin exports and the real UI subclasses. `akui.c` constructs one with the base class
  constructor and swaps in its own vtable (slot 1 parent window, 3 alert, 4/5 server-provided
  web UI, 6 blocking "get 2FA code", 7 set code). AMP.Services installs the UI's provider with
  `SetUIProvider()` before authenticating; the wrapper redirects that import so its own
  provider stays installed. Server-provided web UI (which needs a WebView) is not supported and
  only logged.
- Apple's sign-in server (`gsa.apple.com`) chains to the **Apple Root CA**, which Linux CA
  bundles (and so Wine) do not contain. Without it the TLS connection is dropped before
  anything is sent. `setup-prefix.sh` downloads the certificate, checks its SHA-256 and adds it
  to the prefix's machine Root store with `tools/addroot.c`.
- The session persists in the prefix; signing in is needed once.
- AuthKit's own log is turned on at error level; see [troubleshooting.md](troubleshooting.md).

## Audio

The agent plays through Wine's mmdevapi and `winepulse.so` to PulseAudio or PipeWire's pulse
server; nothing in this project touches the decoded audio.

- **Names in the mixer.** Wine names the client after the executable's product name
  ("AMPLibraryAgent"); `bin/amd` overrides it through libpulse's environment
  (`PULSE_PROP_OVERRIDE_application.name`, `AM_AUDIO_NAME`). The stream gets the track:
  `wrapper/src/medianame.c` writes `<artist> - <title>` (empty when nothing is loaded) to
  `%LOCALAPPDATA%\AppleMusicWrapper\media-name` every 500 ms, replacing the file atomically.
  `libampulse.so`, preloaded by `bin/amd` with the file's Linux path in `AM_MEDIA_NAME_FILE`,
  wraps winepulse's `pa_stream_new` and its mainloop poll function and sets the stream's
  `media.name` from the file (`pa_stream_set_name`, at most every 250 ms, under winepulse's
  lock), or leaves Wine's own name when it is empty. Some mixers hide media names they consider
  generic (KDE Plasma hides names matching `playback|audio|stream|alsa|pulse|pipewire`), so an
  occasional title shows as the client name only. `AM_AUDIO_TRACK_NAME=0` turns the preload off.
- **Mute across tracks.** The agent opens a new stream for each track whose format differs, and
  winepulse connects it with `PA_STREAM_START_UNMUTED`, so the server (WirePlumber's stream
  restore) skipped the mute it keeps for "Apple Music": a stream muted in a mixer or a taskbar
  was unmuted on the next track. `libampulse.so` drops that flag in `pa_stream_connect_playback`.
  It is part of the same preload, so `AM_AUDIO_TRACK_NAME=0` turns it off too.
- **Sample rate.** The agent opens each track's audio client in shared mode at the device's mix
  format (`GetMixFormat`, then `Initialize` with that format; it never asks for the track's rate)
  and resamples in the app; the app has no exclusive-mode or output-rate setting. winepulse takes the mix format from a
  "format test stream" connected with `PA_STREAM_FIX_RATE`, once per process for each sink, so it
  is the rate the sink ran at when the agent first enumerated audio devices: usually 48 kHz, and
  192 kHz in runs that started while the sink was at 192 kHz. Hi-res tracks then reached PipeWire
  resampled to 48 kHz. With `AM_AUDIO_RATE` set, `libampulse.so` creates that probe at the given
  rate and drops `PA_STREAM_FIX_RATE`, so every device's mix format, and the agent's output, is
  that rate. Because the probe runs once per process, that rate cannot follow each track.
- **Per-track rate** (`AM_AUDIO_RATE=track`, `shim/ampkg/audio_rate.c`). The path is
  AVFoundationCF, CoreMedia (FigAudioQueue), CoreAudioToolbox (AudioQueue, AUWASAPI with its
  `CAWASAPIEngine`), IAudioClient. On a format change the engine is made anew: it reads
  `GetMixFormat` on a temporary client, then `Initialize`s the real client (another thread) with
  that format. CoreMedia creates the track's AudioQueue with the source format before that
  (`AudioQueueNewOutput`, which CoreMedia imports by name), so ampkg hooks it and answers
  `GetMixFormat` (IAudioClient vtable slot 8) with a queue's rate (below). ampkg's
  `Initialize` wrapper (slot 3) remembers each client's rate, because Wine's own `Initialize`
  compares the format with `GetMixFormat` of that client. A track that starts on a lower
  rendition (AAC at 48 kHz) and switches to lossless a few seconds in gets a second queue on the
  open device, with no new `GetMixFormat`: when that queue takes over (or starts on an engine kept
  open by a preload), ampkg calls the queue engines'
  `IMMNotificationClient::OnPropertyValueChanged(PKEY_AudioEngine_DeviceFormat)` (captured from
  `RegisterEndpointNotificationCallback`), and `CAWASAPIEngine` re-reads the mix format and
  re-opens its client on its own dispatch queue.

  Which rate `GetMixFormat` answers: a new engine registers its notification client and asks on the
  same thread, within a millisecond, right after CoreMedia created its queue there, so it gets that
  queue's rate (not the newest queue: CoreMedia creates the next track's preload queues, often a 48
  kHz rendition or another rate, 1 to 2 s into a track). A re-open after our signal comes on a
  dispatch thread and gets the newest *started* queue (unstarted ones only if none started). Each
  engine's last answer is remembered, and only engines whose answer differs from the playing queue's
  rate are signalled. `AM_AUDIO_RATE=trace` logs the same decisions without changing anything. Measured: 44.1/96 kHz tracks, skips, gapless within a format (one stream), a natural
  44.1 to 96 kHz transition and the rendition switch, all with `Initialize` succeeding, correct
  speed and no underflows. The AAC player (ITPlayer, in the agent exe) opens one AudioUnit at
  start-up, with no queue, and keeps it for the whole run: its mixer and converters run at the
  output unit's rate, and a crossfade mixes two tracks into that one stream. ampkg recognises its
  engine (`AudioComponentInstanceNew` called from the exe) and answers 44.1 kHz (Apple Music's AAC
  rate), so AAC is not resampled and does not follow the last lossless rate; that engine is never
  signalled, so a crossfade is never interrupted. Its stream is re-opened only when the player stops
  (pause, a switch to the lossless player).
- **Diagnostics.** `libampulse.so` also chains winepulse's stream callbacks and counts in
  `pa_stream_write` (one pass over the buffer for its peak, no allocation or I/O), and logs from the
  mainloop's poll function: connect, cork and uncork, underflows, write gaps, silence or no writes
  while uncorked, sink moves and suspends, per-stream totals and a summary every 10 minutes
  (`AM_AUDIO_DIAG`, [troubleshooting.md](troubleshooting.md), "Audio stream lines").
- **Taskbar.** Sidra starts `bin/amd` with `PULSE_PROP_OVERRIDE_application.process.id` set to
  its own PID, so taskbars that match streams to windows by PID (Plasma) put the mute and volume
  controls on Sidra's entry.
- **Buffering.** `bin/amd` sets `PULSE_LATENCY_MSEC=100` unless you set it (see "Design
  notes").
- **One stream.** The agent's silent start-up stream is answered by ampkg without a real stream,
  so only a loaded track has a stream ([shims.md](shims.md), ampkg).
- Video output is not available (no DirectComposition); audio does not need it.

## Where state is kept

Everything lives inside `$AM_PREFIX` (see [configuration.md](configuration.md) for the default
location); logs go to `$AM_LOG_DIR`.

| What | Where (inside the prefix) | Written by |
|---|---|---|
| API token, now-playing name | `%LOCALAPPDATA%\AppleMusicWrapper\{token,media-name}` | `amd.exe` |
| App settings (`ApplicationData` Local/Roaming and child containers) | `HKCU\Software\AppleMusicWrapper\Settings\{Local,Roaming}` | amshim, for every process of the prefix |
| Agent and app preferences (e.g. the streaming quality, `preferredStreamPlaybackAudioQuality`) | CFPreferences, one file per executable name: `%APPDATA%\Apple Computer\Preferences\<exe>.plist` (`AMPLibraryAgent.exe`, `amd.exe`, `lab.exe`) | the app's CoreFoundation |
| AuthKit log level | `HKCU\Software\Apple Inc.\Internet Services\Logging` | `amd.exe` sets `amd=error` if unset |
| The last `/volume` (REG_SZ `LastVolume`, e.g. `0.500`) | `HKCU\Software\AppleMusicWrapper` | `amd.exe`; read at start, set again before the server starts |
| One service per prefix (a `flock` lock file, Linux side) | `$AM_PREFIX/amd.lock` | `bin/amd` and the scripts that change the prefix |
| Library | `Music\Apple Music` in the prefix's user profile (see "The prefix is sandboxed") | the agent |
| Caches and logs of the app's components (e.g. AuthKit) | `%LOCALAPPDATA%\Packages\AppleInc.AppleMusicWin_nzyj5cx40ttqa\LocalCache` | the app |
| Sign-in session | the app's own storage in the prefix | the app |
| Push service certificate | `HKCU\Software\Microsoft\SystemCertificates\My` | the push service |

The in-prefix names `AppleMusicWrapper` are internal and kept for compatibility with existing
prefixes. Because CFPreferences follow the executable name, `amd.exe` and `lab.exe` keep
separate app preferences, while the ApplicationData settings (registry) are shared.

## Wrapper source files

| File (`wrapper/src/`) | What |
|---|---|
| `main.c` | `amd.exe serve [port]` / `amd.exe signin`, exit codes |
| `app.c` | start-up sequence above, `pump()` (message loop, queued dialogs, API requests) |
| `play.c` | `/play`: album page by deep link, song in its album (album action + queue jump); `/enqueue` (Play Next, Add to Queue from the context menu) |
| `page.c` | page model: deep links, walking a page's or container's items, `dispatch_action()` |
| `lyrics.c` | `/lyrics`: `IPlayer.GetLyricsAsync` and `ILyricsInfo` |
| `queue.c` | the play queue: open it, find, list and remove items, jump to one, autoplay |
| `vec.c` | a small `IVector<T>` for arguments the app wants as a collection |
| `player.c` | `IPlayer`, playback settings (quality, crossfade), the saved volume (`LastVolume`), status snapshot |
| `api.c` / `server.c` | API endpoints / HTTP server, token, JSON helpers |
| `dialogs.c` | the `IDialogServiceImpl`, the first-run notice, NotificationCenter subscription |
| `signin.c`, `akui.c`, `prompt.c` | sign-in flow, AuthKit UI provider (2FA, alerts), native prompt window |
| `oslog.c`, `cxxdbg.c` | the app's log on stderr (`oslog[n]:`, `asl[n]:`), C++ throws and crash backtraces |
| `medianame.c` | now-playing name for the mixer |
| `async.c`, `winrt.c`, `iat.c`, `log.c` | async objects, WinRT helpers, import patching, logging |
| `common.h` | `VT`/`CALL0`/`CALL1` vtable calls, shared declarations |
| `../pulse/ampulse.c` | `libampulse.so` (Linux, LD_PRELOAD): stream name from the media-name file, keeps a stream's saved mute, sets the rate of winepulse's mix format probe (`AM_AUDIO_RATE`), logs stream diagnostics (cork, underflows, write gaps, silence) |

`dev/lab/lab.c` builds `lab.exe` from the same sources minus `main.c`, for experiments
([development.md](development.md)). Wrapper log lines start with `wrapper: `.

## Design notes: why it works this way

### Recovery after a host suspend: queue the song again

After a host suspend, resuming a paused lossless/hi-res item (CMPlayer) plays ~1 s and then the agent reloads the item
every ~1.8 s with silent streams, for ever, while `/status` says playing (5 of 5 suspends of 18-21 min, item paused
33-38 min; pauses up to 10 min without a suspend are fine). Tried on the looping item, all in vain: pause and play, a
WM_POWERBROADCAST resume (7) to the agent's hidden window, `UpdateAlternateTracks`, suspend (4) then resume (7), and
suspend (4) *before* the host suspend with the resume after it (the agent never logged `cm> clearing item for sleep`).
`PlayPlayQueueItemAsync` on the same item stopped the player, and Sidra took that for the end of the song. What works is a
**new queue item** for the song: Play Next of the same song and album (the context menu, as `/enqueue`), SkipNext, wait
for the new item and its start, seek back to the saved position (only if that song is current). The player is muted
(IPlayer SetMuteAsync, slot 28) from before the SkipNext until the seek, or its first half second of the song's start is
heard (seen in the first live test). Audio is back ~2 s later,
the items queued after it stay, and Sidra follows because it matches the engine's track by `songId`.

`recover_current()` (api.c) does it, for `/debug/reset?how=reinsert` too. It needs the album, which the status does not
have: `song_remember()` keeps `song`, `album`, `storefront` of the last 64 songs from `/play`, `/enqueue` and `next=`,
all of which Sidra sends with the album. Without it nothing special happens. Triggers:

- **Suspend** (`api_idle()` notices it from `pump_gap_ms`): a paused current item becomes `stale_item`. The first
  `/resume` on it runs the recovery instead of Play (`resume_recover()`, in the request, so the answer waits for it),
  the new item is started playing. Not while an `/enqueue` runs (a nested `/resume` would re-enter the enqueue code): the
  plain resume runs and the mark stays. A playing item is not touched by the mark; whether it loops was not tested, so
  the detector decides. Another item clears the mark.
- **Loop** (the detector in `api_idle()`): the same recovery once per item, from `api_idle()` with `server_hold()` so that no
  request runs inside it (its waits pump, which serves requests); if the loop comes back on the item it made, it only logs.
  It seeks back to where the audio stopped (the position at the start plus 1 s), not to where the detector fired, and does
  not run within 10 s of the item's end. This also covers a long pause without a suspend.

Safety: the position is read again right before SkipNext, and nothing is skipped if the current item is no longer the
one being recovered (it ended while the song was being queued); a new item that did not become current is deleted
again, so a failure leaves no second copy. The recovery takes 3-6 s, up to ~30 s on a bad network; requests wait.

`AM_SUSPEND_RECOVERY=0` turns both off (they log what they would do). The enqueue failing, or the new item not being
next-added, means no skip: the song keeps playing as before.

### Audio client fixes for fast track switching

Without these, quick track switches killed the agent or the service within 5–30 switches.

1. **Event handle signalled after close** (`shim/ampkg/audio.c`). Wine's mmdevapi keeps calling
   `SetEvent` on the handle from `IAudioClient::SetEventHandle` until the client is destroyed; the app
   closes it earlier (fine on Windows, where the audio engine holds its own reference). The reused
   handle value then woke an unrelated COM call early. ampkg patches Wine's `IAudioClient` vtable and
   hands Wine a duplicate of the handle, closed with the client.
2. **A leaked audio client per switch** (same file). The app never releases the
   `IAudioSessionControl` from `GetService`, which in Wine (not Windows) holds a reference on the
   client. ampkg makes that reference weak.
3. **Store bag refreshed twice a second** (`shim/ov_httpheaders.c`). Without cache headers from amshim
   every bag counted as expired at once, and each refresh risked an app race (a dictionary finalized
   twice, `FATAL exception 80000003`). amshim implements `MaxAge`/`Expires`/`LastModified`, so the bag
   is fetched once.

### No idle audio stream

At start-up the agent opens a shared, event-driven audio client and writes silence into it for
as long as it runs; music uses a separate client per track. On Linux that was a permanent
second playback stream. ampkg (`shim/ampkg/audio_idle.c`) answers that first client itself
(Initialize, GetBufferSize, GetStreamLatency, GetCurrentPadding, Start/Stop/Reset, proxy
`IAudioRenderClient` and `IAudioStreamVolume`, a 10 ms thread signalling the event) and creates
no Wine stream. If non-silent audio is ever written to it, or another service is requested, the
real stream is created on the spot (log `ampkg: idle audio client … now has a real stream`).
`AM_AUDIO_IDLE_STREAM=1` restores the original behaviour. Result: no stream while idle, one
while a track is loaded.

### winebth.sys is disabled

Wine's Bluetooth driver records every device the host
sees under `HKLM\System\CurrentControlSet\Enum\WINEBTH` and never forgets one. With random
address BLE devices around and constant scanning, one prefix had recorded over two thousand
devices, 43 MB of `system.reg`. wineserver rewrites the registry every 30 s when HKLM changed
and blocks every Wine thread meanwhile (0.4–3.4 s), which empties the audio buffers: regular
dropouts. The agent needs no Bluetooth, so `setup-prefix.sh` disables
`winebth.sys` with a DLL override (setting `Services\winebth` `Start=4` does not stop it, it is
a PnP bus driver) and deletes the recorded devices. A registry save then costs well under 50 ms.

### PULSE_LATENCY_MSEC=100

Wine opens each track's pulse stream with a 25 ms target length; pipewire-pulse turns that into a
256-frame quantum for the whole graph, leaving ~20 ms of slack, so a late Wine thread means a click
(under CPU load: 10–70 gaps in 120 s). With `PULSE_LATENCY_MSEC=100` (target 70 ms) there were none.
`bin/amd` sets it unless you do; it costs ~70 ms of output delay.

### NdrStubCall3 is renamed to NdrStubCall2

`AMPLibraryAgent.Proxies.dll` (the proxy/stub DLL for `IAMPLibrary`) imports
`rpcrt4!NdrStubCall3`, which Wine does not export. `NdrStubCall2` has the same signature and
the DLL carries DCE format strings, so `setup-prefix.sh` patches the import name in the
prefix's copy. The IInspectable, IAsyncInfo and `IAsyncOperation<HSTRING>` proxy/stubs the
agent's interfaces build on come from `amps.dll` ([shims.md](shims.md)).

### The dialog implementation needs IWeakReferenceSource

DialogService keeps only a weak reference to its implementation and assumes it can get one, so
an implementation that does not answer `IWeakReferenceSource` does not work (and without a
dialog implementation there is no sign-in). The wrapper's implementation is a static singleton
whose weak reference resolves to itself (`wrapper/src/dialogs.c`).

### One player at a time

The engine has one queue and one now-playing item. Clients do not own playback: whatever the
engine plays is taken to belong to the UI in front of you. The Sidra fork, for example, pauses
the engine when its page is reloaded and stops it when it quits, whoever started the track.
Several players controlling the engine at once are not supported; several readers of
`/status` are fine.

### WINEPREFIX is ignored

The scripts use `AM_PREFIX` and set `WINEPREFIX` themselves, so this project never touches your
default Wine prefix. Many setups export `WINEPREFIX` for another prefix, and `bin/amd` restarts
the Wine session of its prefix (`wineserver -k`) before it starts: honouring `WINEPREFIX` would
end the programs you run there.

### Why the Wine session is restarted

If the agent was killed or crashed, Wine's rpcss keeps its stale COM class registration and the
next start gets a dead object (creating `IAMPLibrary` fails with `0x800706ba`, nothing plays).
So `bin/amd`, `bin/amd-signin` and `dev/lab.sh` end everything running in the prefix first,
which is why the prefix is dedicated to this app. `AM_KEEP_WINESERVER` (set to any value) skips
that at the start, and in `bin/amd` also after `/quit`. The prefix's lock (`$AM_PREFIX/amd.lock`)
keeps a new `bin/amd` from ending the session of one that is still shutting down: it waits for the
lock first (up to 30 s), and ends the old session only when the old `amd.exe` holds it and
answers no `/status`.

### The prefix is sandboxed

`setup-prefix.sh` runs `winetricks sandbox`: the prefix's Documents, Music and similar folders
stop being links into your home directory, and the `Z:` drive (your whole file system) is
removed. The agent creates its library under `Music\Apple Music`; in an unsandboxed prefix
that is your real `~/Music`. As a consequence Wine tools inside the prefix only see `C:` paths:
the scripts copy files into `C:\windows\temp` before importing them.

### Desktop integration is off

`setup-prefix.sh` disables `winemenubuilder.exe`, through `WINEDLLOVERRIDES` for every Wine program
it starts and as a disabled DLL override in the prefix for later runs. Otherwise Wine would add
menu entries, `wine-extension-*.desktop` files and MIME associations for this prefix to your
desktop: the app cannot be started from a menu here (its front end does not run under Wine),
and files of its types should not open in a prefix that exists only for the engine.
