// SPDX-License-Identifier: LGPL-2.1-or-later
// Silent stand-in for the wrapper service: same API, a clock instead of audio.
// usage: node test/mock-daemon.mjs [port=7699]   token: "mocktoken" (Authorization: Bearer mocktoken)
// Environment: AM_STOREFRONT (default us: catalogue lookups for /play without &storefront=),
//              MOCK_SPEED (clock multiplier), MOCK_AUTOPLAY=1 (the engine's autoplay on at start:
//              an unrelated track follows the end of the queue), MOCK_NO_SEAMLESS=1 (an older
//              service: no /crossfade, /enqueue, /dequeue, /autoplay and none of their status fields;
//              POST /mock/seamless?on=0|1 switches at run time), MOCK_VOLUME (start volume, default
//              0.05; kept across /quit and /mock/restart, as the service keeps the last /volume),
//              MOCK_SHUFFLE=off|tracks|albums, MOCK_REPEAT=off|all|one (start values; kept across /quit and
//              /mock/restart; shuffle has no effect, repeat one restarts the current item at its end),
//              MOCK_READY_AFTER_MS (status ready:false and POSTs 503 "player not ready" for that long
//              after the start), MOCK_ENQUEUE_NO_ID=1 (/enqueue answers queueItemId "" but queues the item).
// GET /status?wait=<ms>&rev=<n> is a long poll (status field rev), GET /lyrics answers a canned TTML (song=1: none).
// Test controls: POST /mock/hang?call=<phase>, /mock/seamless?on=0|1, /mock/enqueue-delay?ms=<n>
// (every /enqueue takes n ms longer), /mock/restart?ms=<n> (a service restart: the queue and the
// current item are gone, not ready for n ms, default MOCK_READY_AFTER_MS or 5000; settings are kept).
// POST /mock/dequeue-race?on=1: the next /dequeue that names upNext[0] (or all) loses the race once: that item becomes
// current first, is dropped, the engine stops (as the real one does), and the answer has raced:true and queueItemId "".
// POST /mock/lease-skip?n=<0..9>: the next n /play attempts (queue=single or album, with or without next=) fail like a
// lease skip: the autoplay item plays (autoplay on) or the mock stops. As the engine does, a failed first attempt is
// followed by a second one ~600 ms later; the answer has retried:true, and started:false when both failed (the
// autoplay item is then left paused). The autoplay item lasts 180000 ms.
// POST /mock/lease-skip?n=<1..9>&undetected=1: the engine does not notice the skip (a fresh first play, the song was
// never current, autoplay off): the mock stops, the attempt is not retried, and /play answers after ~6000 ms (~3000 ms
// with next=, then also nextQueued:false) with started:false and no retried.
// Like the service it handles one request at a time (a /play holds up /status), except that while an
// /enqueue runs it answers a GET /status or POST /quit at once, and a POST /pause, /resume or /volume
// when no other POST is waiting ahead of it (status duringEnqueue: true meanwhile). It reports
// positionMs in steps of about a second, format "unknown" (sampleRate "") for the first 2 s of a
// track, and ignores crossfade: the setting is kept, but the next item starts at the end of the
// current one, as with lossless on the engine (which crossfades only AAC items queued in time, docs/api.md).
import http from 'http';
const PORT = +process.argv[2] || 7699;
const SPEED = +process.env.MOCK_SPEED || 1;
const STOREFRONT = process.env.AM_STOREFRONT || 'us';
let hung = null;   // POST /mock/hang?call=<phase> (empty: recovered): the agent watchdog's state
let quality = 'lossless', atmos = 'auto', vol = process.env.MOCK_VOLUME ? Math.min(1, Math.max(0, +process.env.MOCK_VOLUME || 0)) : 0.05, cur = null, playing = false, paused = false, pos = 0, at = 0;
let seamless = !process.env.MOCK_NO_SEAMLESS;
let shuffle = ['off', 'tracks', 'albums'].includes(process.env.MOCK_SHUFFLE) ? process.env.MOCK_SHUFFLE : 'off';
let repeat = ['off', 'all', 'one'].includes(process.env.MOCK_REPEAT) ? process.env.MOCK_REPEAT : 'off';
let autoplay = !!process.env.MOCK_AUTOPLAY, crossfade = { on: false, seconds: 6 };
let upNext = [], stranded = false, auto = null, qid = 1000, quits = 0, played = false, autoplayWanted = null;   // next-added items, the autoplay item; qid: the last queue item ID; quits: /quit count (an /enqueue that a /quit overtook answers 503)
const now = () => Date.now();
let epoch = 0;   // bumped by /quit and /mock/restart: a /play's start still pending then is dropped
let readyAt = now() + (+process.env.MOCK_READY_AFTER_MS || 0), enqueueDelay = 0, startedAt = 0, raceDequeue = false, leaseSkip = 0, leaseUndetected = false;
const NO_ID = !!process.env.MOCK_ENQUEUE_NO_ID;
const FORMAT_UNKNOWN_MS = 2000;   // the app reports no format for the first seconds of a track
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const elapsed = () => (now() - at) * SPEED;
const position = () => (cur && playing ? Math.min(cur.dur, pos + elapsed()) : pos);
// what /status shows: the engine updates the position about once a second after a play, seek or resume
const shown = () => (cur && playing ? Math.min(cur.dur, pos + Math.floor(elapsed() / 1000) * 1000) : pos);
const log = (...a) => console.log(new Date().toISOString().slice(11, 23), ...a);
const start = (t) => { played = true; stranded = false; if (autoplayWanted !== null) { autoplay = autoplayWanted; autoplayWanted = null; } cur = t; pos = 0; at = startedAt = now(); playing = true; paused = false; auto = null; };
const autoItem = () => (auto ??= { title: 'Unrelated Autoplay Track', dur: 180000, id: '1', artist: 'Someone', album: 'Something', qid: String(++qid) });
function advance(why) {
  if (repeat === 'one' && cur && why !== '/next') { log(why, 'repeat one:', cur.title); start(cur); }
  else if (seamless && upNext.length) { const n = upNext.shift(); log(why, 'into', n.title); start(n); }
  else if (autoplay) { log(why, 'AUTOPLAY kicks in'); start(autoItem()); }
  else { log(why, '-> stopped'); playing = paused = false; pos = 0; cur = null; }
}
function tick() {
  if (cur && playing && pos + elapsed() >= cur.dur) advance(crossfade.on ? 'end (crossfade on, no effect)' : 'end, gapless');
}
setInterval(tick, 50);
// the public iTunes lookup stands in for the album page; null when the song is not found
async function lookup(q) {
  const j = await (await fetch(`https://itunes.apple.com/lookup?id=${q.song}&country=${q.storefront || STOREFRONT}`)).json();
  const t = j.results[0];
  if (!t) return null;
  if (String(t.collectionId) !== q.album) log('!! album mismatch', q.album, t.collectionId);
  return { title: t.trackName, dur: t.trackTimeMillis, id: String(t.trackId), artist: t.artistName, album: t.collectionName, genre: t.primaryGenreName, date: t.releaseDate, qid: String(++qid) };
}
const digits = (v) => /^\d+$/.test(v ?? '');
const NOT_FOUND = (ms) => ({ ok: false, error: 'item not found on the album page', pageError: false, loadMs: ms });
function statusObject() {
  tick();
  const known = (now() - startedAt) * SPEED >= FORMAT_UNKNOWN_MS;
  const st = { ready: now() >= readyAt, signedIn: true, playing, paused, volume: vol, quality, atmos, shuffle, repeat,
    nowPlaying: cur ? { title: cur.title, songId: cur.id, artist: cur.artist, album: cur.album, genre: cur.genre, releaseDate: cur.date,
      format: known ? 'lossless' : 'unknown', sampleRate: known ? '44.1' : '', bitDepth: known ? '16' : '', positionMs: Math.round(shown()), durationMs: cur.dur } : null,
    agentHung: !!hung, agentPhase: hung, suspends: 0, lastSuspend: null, recoveries: 0 };
  if (seamless) {
    if (st.nowPlaying) st.nowPlaying.queueItemId = cur.qid || '';
    const up = cur ? [...upNext.map((t) => ({ t, section: 'next-added' })), ...(autoplay ? [{ t: autoItem(), section: 'autoplay' }] : [])] : [];
    Object.assign(st, { crossfade, autoplay, upNext: up.slice(0, 5).map(({ t, section }) => ({ songId: t.id, queueItemId: t.qid, section })) });
  }
  return st;
}
// rev: moves whenever the status (without duringEnqueue) changes; found by looking, as the service does
let revCount = now() % 1e6, revSig = '';
function revision(st = statusObject()) {
  const sig = JSON.stringify(st);
  if (sig !== revSig) { revSig = sig; revCount++; }
  return revCount;
}
let waiters = 0, longPollLogged = false;
// GET /status?wait=<ms>&rev=<n>: held until the rev is no longer n or wait ms (25 s at most) passed; 4 waiters at most
async function longPoll(req, u) {
  const wait = u.searchParams.get('wait'), rev = u.searchParams.get('rev');
  if (req.method !== 'GET' || !digits(wait) || !digits(rev) || wait.length > 9 || rev.length > 10 || waiters >= 4) return true;
  if (!longPollLogged) { longPollLogged = true; log('status long-poll in use (wait=' + wait + ')'); }
  const end = now() + Math.min(+wait, 25000); let gone = false;
  const onClose = () => { gone = true; };
  req.socket.once('close', onClose);
  waiters++;
  try { while (!gone && now() < end && revision() === +rev) await sleep(50); } finally { waiters--; req.socket.off('close', onClose); }
  return !gone;
}
async function handle(req, res) {
  const u = new URL(req.url, 'http://x');
  const send = (code, o) => { res.writeHead(code, { 'content-type': 'application/json' }); res.end(JSON.stringify(o)); };
  if (req.headers.authorization !== 'Bearer mocktoken') return send(401, { error: 'missing or wrong token' });
  if (u.pathname === '/status') { const st = statusObject(); return send(200, { ...st, duringEnqueue: seamless ? running === '/enqueue' : undefined, rev: revision(st) }); }
  log(req.method, req.url);
  const q = Object.fromEntries(u.searchParams);
  if ((req.method === 'POST' || (u.pathname === '/lyrics' && req.method === 'GET')) && now() < readyAt && u.pathname !== '/quit' && !u.pathname.startsWith('/mock/'))
    return send(503, { error: 'player not ready' });
  if (!seamless && ['/crossfade', '/enqueue', '/dequeue', '/autoplay'].includes(u.pathname)) return send(404, { error: 'unknown endpoint' });
  switch (u.pathname) {
    case '/lyrics': {   // GET: the playing song's, or song=<id>'s; song 1 (the autoplay item) has none
      if (req.method !== 'GET') return send(404, { error: 'unknown endpoint' });
      if (q.song !== undefined && q.song !== '' && (!digits(q.song) || q.song.length > 20)) return send(400, { ok: false, error: 'song must be a numeric catalogue ID' });
      if (hung) return send(503, { ok: false, error: 'the agent is not responding', agentPhase: hung });
      const id = q.song || cur?.id;
      if (!id) return send(409, { ok: false, error: 'nothing playing' });
      await sleep(300);
      if (id === '1') return send(404, { ok: false, songId: id, state: 'none' });
      return send(200, { ok: true, songId: id, state: 'ttml', language: 'en',
        ttml: '<tt xmlns="http://www.w3.org/ns/ttml"><body><div><p begin="0.0s" end="2.0s">Mock lyrics</p></div></body></tt>' });
    }
    case '/play': {
      await sleep(900);
      try {
        const t = await lookup(q);
        if (!t) return send(404, NOT_FOUND(900));
        // next=&nextAlbum=: that song queued behind it before it goes on (the service pauses, enqueues, plays)
        if ((q.next || q.nextAlbum) && !(digits(q.next) && digits(q.nextAlbum) && q.song))
          return send(400, { ok: false, error: 'next=<id> needs nextAlbum=<id> and a song, numeric' });
        const n = q.next ? await lookup({ song: q.next, album: q.nextAlbum, storefront: q.storefront }) : null;
        // queue=single: the song alone replaces the queue, enqueued items included
        const e0 = epoch;
        const attempt = () => {   // one play: false when the knob made it fail (the app skipped the song)
          if (leaseSkip > 0) {
            leaseSkip--;
            upNext = n ? [n] : [];
            if (autoplay) start(autoItem()); else { cur = null; playing = paused = false; pos = 0; }
            log('lease skip:', t.title, autoplay ? 'AUTOPLAY plays instead' : 'stopped');
            return false;
          }
          upNext = n ? [n] : []; start(t); log('now playing', cur.title, cur.dur, n ? `next ${n.title} ${n.qid}` : '');
          return true;
        };
        let retried = false, ok = true;
        if (!leaseSkip) setTimeout(() => { if (e0 === epoch) attempt(); }, 400);
        else {
          await sleep(400);
          if (e0 !== epoch) return send(503, { error: 'the service is quitting' });
          const first = attempt();
          if (!first && leaseUndetected) {   // not noticed (autoplay off on the engine): nothing plays, no retry
            cur = null; playing = paused = false; pos = 0; upNext = [];
            await sleep(q.next ? 2600 : 5600);
            if (e0 !== epoch) return send(503, { error: 'the service is quitting' });
            return send(200, { ok: true, hresult: '00000000', loadMs: 900, ...(q.next ? { nextQueued: false } : {}), started: false });
          } else if (!first) {
            retried = true;
            await sleep(600);
            if (e0 !== epoch) return send(503, { error: 'the service is quitting' });
            ok = attempt();
            if (!ok && cur && playing) { pos = position(); playing = false; paused = true; }   // the wrong (autoplay) item is left paused, as by /pause
          }
        }
        const extra = (retried ? { retried: true } : {}), fail = ok ? {} : { started: false };
        if (!q.next) return send(200, { ok: true, hresult: '00000000', loadMs: 900, ...extra, ...fail });
        await sleep(1150);   // paused, Play Next, paused and played
        return send(200, { ok: true, hresult: '00000000', loadMs: 900, ...(n ? { nextQueueItemId: n.qid } : { nextQueued: false }), ...extra, ...fail });
      } catch (e) { return send(500, { ok: false, error: String(e) }); }
    }
    case '/enqueue': {   // Play Next: right after the current item, before earlier ones; what plays goes on
                         // (at=end: Add to Queue, behind the earlier ones)
      if (!digits(q.song) || !digits(q.album)) return send(400, { ok: false, error: 'need song=<id>&album=<id>, numeric' });
      if (q.at && !['next', 'end'].includes(q.at)) return send(400, { ok: false, error: 'at must be next or end' });
      if (!cur) return send(409, { ok: false, error: 'nothing playing' });
      const q0 = quits;
      await sleep(400 + enqueueDelay);   // the album page
      try {
        const t = await lookup(q);
        if (quits !== q0) return send(503, { error: 'the service is quitting' });   // a /quit answered meanwhile
        if (!t) return send(404, NOT_FOUND(400));
        await sleep(350); // Play Next until the item shows in the queue
        if (quits !== q0) return send(503, { error: 'the service is quitting' });
        if (q.at === 'end') upNext.push(t); else upNext.unshift(t);
        log('enqueued', t.title, t.qid);
        return send(200, { ok: true, hresult: '00000000', queueItemId: NO_ID ? '' : t.qid, loadMs: 750 + enqueueDelay });
      } catch (e) { return send(500, { ok: false, error: String(e) }); }
    }
    case '/dequeue': {   // that item, or everything after the current one but autoplay; removed: how many were asked for
      if (q.id && !digits(q.id)) return send(400, { ok: false, error: 'id must be a numeric queueItemId' });
      if (raceDequeue && cur && upNext.length && (!q.id || q.id === upNext[0].qid)) {   // /mock/dequeue-race: the engine moved into upNext[0] first
        raceDequeue = false;
        const removed = q.id ? 1 : upNext.length;
        advance('/dequeue race');
        upNext = q.id ? upNext.filter((t) => t.qid !== q.id) : [];
        cur = null; playing = paused = false; pos = 0;   // the agent stops when its current item is dropped (real engine, 35 of 35)
        stranded = true;   // its /queue still lists the rest and the autoplay items
        return send(200, { ok: true, hresult: '00000000', removed, raced: true, queueItemId: '' });
      }
      const removed = q.id ? +(q.id !== cur?.qid) : upNext.length;   // never the current item
      upNext = q.id ? upNext.filter((t) => t.qid !== q.id) : [];
      return send(200, { ok: true, hresult: '00000000', removed });
    }
    case '/queue': {   // current, next-added and the autoplay item; no history
      if (q.history && !digits(q.history)) return send(400, { ok: false, error: 'history must be a number' });
      const item = (t, section) => ({ songId: t.id, queueItemId: t.qid, section, title: t.title });
      const items = cur || stranded ? [...(cur ? [item(cur, 'current')] : []), ...upNext.map((t) => item(t, 'next-added')), ...(autoplay ? [item(autoItem(), 'autoplay')] : [])] : [];
      return send(200, { ok: true, nowPlayingId: cur ? cur.qid : '', items, historyCount: 0 });
    }
    case '/move': {   // before= or after=; only items of the next-added list can move
      const bad = { ok: false, error: 'need id=<queueItemId>[,...] and before=<queueItemId> or after=<queueItemId>, numeric' };
      const ids = (q.id ?? '').split(',');
      const target = q.before ?? q.after;
      if (!q.id || (q.before === undefined) === (q.after === undefined) || !digits(target) || target.length > 20 || ids.length > 32 || !ids.every((v) => digits(v) && v.length <= 20)
        || new Set(ids).size !== ids.length || ids.includes(target)) return send(400, bad);
      if (cur && ids.includes(cur.qid)) return send(409, { ok: false, error: 'the current item cannot be moved' });
      if (q.before !== undefined && cur && target === cur.qid) return send(400, { ok: false, error: 'before cannot be the current item (use after=)' });
      const isAuto = (id) => cur && autoplay && id === autoItem().qid;
      for (const id of [...ids, ...(q.after !== undefined && cur && target === cur.qid ? [] : [target])]) {
        if (isAuto(id)) return send(409, { ok: false, error: 'autoplay items cannot be moved' });
        if (!upNext.some((t) => t.qid === id)) return send(404, { ok: false, error: 'queue item not found', id });
      }
      const moving = ids.map((id) => upNext.find((t) => t.qid === id));
      const before = upNext.map((t) => t.qid).join();
      upNext = upNext.filter((t) => !ids.includes(t.qid));
      const at = q.after !== undefined && cur && target === cur.qid ? 0 : upNext.findIndex((t) => t.qid === target) + (q.after !== undefined ? 1 : 0);
      upNext.splice(at, 0, ...moving);
      const same = upNext.map((t) => t.qid).join() === before;   // the engine reports 0 only for an after=<current> that changes nothing
      return send(200, { ok: true, hresult: '00000000', moved: same && at === 0 && q.after !== undefined ? 0 : ids.length, placed: true });
    }
    case '/shuffle':
    case '/repeat': {
      const isShuffle = u.pathname === '/shuffle', modes = isShuffle ? ['off', 'tracks', 'albums'] : ['off', 'all', 'one'];
      if (!modes.includes(q.mode)) return send(400, { ok: false, error: `need mode=${modes.join('|')}` });
      // as the real engine: for an album or catalogue queue the app turns albums into tracks (202, pending)
      if (isShuffle && q.mode === 'albums') { shuffle = 'tracks'; return send(202, { ok: true, hresult: '00000000', shuffle, pending: true }); }
      if (isShuffle) shuffle = q.mode; else repeat = q.mode;
      return send(200, { ok: true, hresult: '00000000', [isShuffle ? 'shuffle' : 'repeat']: q.mode });
    }
    case '/crossfade': {
      if ((q.on !== '0' && q.on !== '1') || (q.s && !(digits(q.s) && +q.s >= 1 && +q.s <= 12)))   // s= empty: kept, as the service does
        return send(400, { ok: false, error: 'need on=0|1 and optionally s=<seconds 1..12>' });
      crossfade = { on: q.on === '1', seconds: q.s ? +q.s : crossfade.seconds };
      return send(200, { ok: true, hresult: '00000000', crossfade });
    }
    case '/autoplay':
      if (q.on !== '0' && q.on !== '1') return send(400, { ok: false, error: 'need on=0|1' });
      // as the engine: before anything played the setting stays, and takes effect when something plays
      if (played || autoplay === (q.on === '1')) { autoplay = q.on === '1'; autoplayWanted = null; return send(200, { ok: true, hresult: '00000000', autoplay }); }
      autoplayWanted = q.on === '1';
      return send(202, { ok: true, hresult: '00000000', autoplay, pending: true });
    case '/pause': if (playing) { pos = position(); playing = false; paused = true; } break;
    case '/resume': if (cur && !playing) { at = now(); playing = true; paused = false; } break;
    case '/stop': cur = null; stranded = false; playing = paused = false; pos = 0; break;
    case '/next': {   // next=&nextAlbum=: that song queued behind the new item before it goes on
      if ((q.next || q.nextAlbum) && !(digits(q.next) && digits(q.nextAlbum)))
        return send(400, { ok: false, error: 'next=<id> needs nextAlbum=<id>, numeric' });
      if (!cur) break;
      advance('/next');
      if (!q.next) break;
      const n = await lookup({ song: q.next, album: q.nextAlbum, storefront: q.storefront }).catch(() => null);
      if (n && cur) { upNext.unshift(n); log('/next queued', n.title, n.qid); }
      return send(200, { ok: true, hresult: '00000000', loadMs: 1200, ...(n && cur ? { nextQueueItemId: n.qid } : { nextQueued: false }) });
    }
    case '/previous': break;   // no history in the mock: accepted, nothing changes
    case '/quit': quits++; epoch++; cur = null; playing = paused = false; pos = 0; upNext = []; stranded = false; break;   // the mock keeps running for the next test
    case '/seek': pos = +q.ms || 0; at = now(); break;
    case '/volume': vol = Math.min(1, Math.max(0, +q.v || 0)); break;   // clamped; missing: 0, as the service does
    case "/quality": quality = q.q; break;
    case "/atmos":
      if (!['auto', 'on', 'off'].includes(q.mode)) return send(400, { ok: false, error: 'need mode=auto|on|off' });
      atmos = q.mode;
      return send(200, { ok: true, hresult: '00000000', atmos });
    case '/mock/hang': hung = q.call || null; break;
    case '/mock/seamless': seamless = q.on !== '0'; if (!seamless) upNext = []; break;
    case '/mock/lease-skip': leaseSkip = Math.min(9, Math.max(0, +q.n || 0)); leaseUndetected = q.undetected === '1'; break;
    case '/mock/dequeue-race': raceDequeue = q.on !== '0'; break;
    case '/mock/enqueue-delay': enqueueDelay = Math.max(0, +q.ms || 0); break;
    case '/mock/restart':   // a new process: nothing queued or playing, settings and volume kept
      epoch++; cur = null; playing = paused = false; pos = 0; upNext = []; stranded = false; auto = null; played = false; autoplayWanted = null; hung = null;
      readyAt = now() + (q.ms !== undefined ? Math.max(0, +q.ms || 0) : +process.env.MOCK_READY_AFTER_MS || 5000);
      log('restart, ready in', readyAt - now(), 'ms');
      break;
    default: return send(404, { error: 'unknown endpoint' });
  }
  send(200, { ok: true, hresult: '00000000' });
}
// one request at a time, like the service's single dispatch thread. While an /enqueue runs, the
// service's message pump takes a GET /status or POST /quit from anywhere in its queue, and a POST
// /pause, /resume or /volume only when no other POST is queued ahead of it (the order between
// commands holds). During /play and every other request everything waits its turn.
const NESTED = new Set(['/pause', '/resume', '/volume']);
const queue = [];
let running = null;
function nestedPick() {
  let blocked = false;   // a request outside the set waits ahead: the commands behind it keep their place
  for (let i = 0; i < queue.length; i++) {
    const { path, req } = queue[i];
    if ((path === '/status' && req.method === 'GET') || (path === '/quit' && req.method === 'POST')) return i;
    if (req.method !== 'POST') continue;
    if (NESTED.has(path) && !blocked) return i;
    blocked = true;
  }
  return -1;
}
function pump() {
  if (running === '/enqueue') {
    for (let i; (i = nestedPick()) >= 0;) { const r = queue.splice(i, 1)[0]; handle(r.req, r.res).catch((e) => log('!!', e)); }
    return;
  }
  if (running || !queue.length) return;
  const r = queue.shift();
  running = r.path;
  handle(r.req, r.res).catch((e) => log('!!', e)).finally(() => { running = null; pump(); });
  pump();   // an /enqueue just started: let waiting nested requests through
}
http.createServer(async (req, res) => {
  if (req.url.startsWith('/status?') && req.headers.authorization === 'Bearer mocktoken' && !(await longPoll(req, new URL(req.url, 'http://x')))) return;
  queue.push({ req, res, path: req.url.split('?')[0] });
  pump();
}).listen(PORT, '127.0.0.1', () => log('mock on', PORT));
