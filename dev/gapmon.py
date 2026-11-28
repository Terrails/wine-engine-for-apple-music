# SPDX-License-Identifier: LGPL-2.1-or-later
# usage: python3 -I dev/gapmon.py <seconds> [--sink <name>] [--no-stream]
#        (needs numpy, parec, pactl, pw-top; read-only, does not touch playback)
#   --sink <name>  watch that sink's monitor (default: the default sink), e.g. a null sink for a long run
#   --no-stream    do not attach to the Apple Music stream (no GAP lines): attaching a monitor to a
#                  stream causes a click itself, once per track. Use this for long runs.
# Reads the service's token from AM_PREFIX (default as in bin/amd-env.sh; AM_TOKEN overrides it, e.g.
# "mocktoken" for test/mock-daemon.mjs) and its port from AM_PORT.
# Logs, with timestamps:
#   SILENCE  digital silence >= 5 ms inside music in the default sink's output (its monitor, after
#            mixing), with the track and position from the service. This is what catches dropouts
#            of a second or so: a playback stream that runs dry for longer than a cycle or two does
#            not show it on its own monitor (it shows ~10 ms of zeros and then keeps delivering;
#            a test stream whose writer was stopped for 1 s showed a 10.7 ms GAP on the stream
#            and 864 ms SILENCE on the sink). Silence the song itself has (fades, breaks)
#            is reported too: the position tells them apart.
#   GAP      silence on the newest "Apple Music" (AM_AUDIO_NAME) sink input itself: short underruns (a cycle or two),
#            or silence that is in the song. A SILENCE without a GAP at the same moment is a
#            dropout: the stream ran dry (or something after it did).
#   XRUN     PipeWire's own xrun counter (pw-top -b, column ERR) rose on the sink or on the
#            Apple Music node, sampled every 60 s (AM_GAPMON_XRUN_S). Device-side xruns (the ALSA sink)
#            and stream underruns show up separately. Neither is counted if pw-top is missing.
#   stream   Apple Music sink inputs appearing, disappearing, corking and uncorking.
import atexit, re, json, os, signal, subprocess, sys, time, datetime, threading, urllib.request, numpy as np
SR, CH = 48000, 2
# the prefix: AM_PREFIX, default as in bin/amd-env.sh (WINEPREFIX is ignored on purpose)
PREFIX = os.environ.get("AM_PREFIX") or os.path.join(
    os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share"), "wine-engine-for-apple-music", "prefix")
AUDIO_NAME = os.environ.get("AM_AUDIO_NAME", "Apple Music")   # the client name bin/amd gives the stream
procs = []   # children (parec, pactl subscribe), killed on exit
atexit.register(lambda: [q.kill() for q in procs])
USAGE = "usage: python3 -I dev/gapmon.py <seconds> [--sink <name>] [--no-stream]"
args = sys.argv[1:]
SINK, NO_STREAM, DURATION = None, False, None
while args:
    a = args.pop(0)
    if a == "--sink" and args: SINK = args.pop(0)
    elif a == "--no-stream": NO_STREAM = True
    elif DURATION is None and a.replace(".", "", 1).isdigit(): DURATION = float(a)
    else: sys.exit(USAGE)
if DURATION is None: sys.exit(USAGE)
XRUN_S = float(os.environ.get("AM_GAPMON_XRUN_S", "60"))
silences = []   # (time, "artist - title @ position") of every SILENCE, for the summary
xruns = {}      # node name -> xruns counted since the start
def ts(): return datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]
def log(*a): print(ts(), *a, flush=True)

def apple_inputs():
    out = subprocess.run(["pactl", "-f", "json", "list", "sink-inputs"], capture_output=True, text=True).stdout
    try: return [s for s in json.loads(out) if s["properties"].get("application.name") == AUDIO_NAME]
    except Exception: return []

def now_playing():
    """'artist - title @ position/duration' from the service (bin/amctl status), or ''"""
    try:
        tok = os.environ.get("AM_TOKEN") or open(os.path.join(PREFIX, "drive_c/users", os.environ.get("USER", ""), "AppData/Local/AppleMusicWrapper/token")).read().strip()
        req = urllib.request.Request(f"http://127.0.0.1:{os.environ.get('AM_PORT', '7654')}/status", headers={"Authorization": f"Bearer {tok}"})
        n = json.load(urllib.request.urlopen(req, timeout=1)).get("nowPlaying")
        return f"{n['artist']} - {n['title']} @ {n['positionMs']/1000:.1f}/{n['durationMs']/1000:.0f} s" if n else "nothing playing"
    except Exception: return ""

def watch_streams():
    """Apple Music sink inputs as they appear, go, cork and uncork (pactl subscribe)"""
    seen = {}
    ev = subprocess.Popen(["pactl", "subscribe"], stdout=subprocess.PIPE, text=True); procs.append(ev)
    for line in ev.stdout:
        if "sink-input" not in line: continue
        now = {s["index"]: s["corked"] for s in apple_inputs()}
        for i in now.keys() - seen.keys(): log(f"stream {i} new{' (corked)' if now[i] else ''}")
        for i in seen.keys() - now.keys(): log(f"stream {i} gone")
        for i in now.keys() & seen.keys():
            if now[i] != seen[i]: log(f"stream {i} {'corked' if now[i] else 'uncorked'}")
        seen = now

def watch_sink():
    """digital silence inside music on the default sink's monitor"""
    sink = SINK or subprocess.run(["pactl", "get-default-sink"], capture_output=True, text=True).stdout.strip()
    log(f"watching {sink}.monitor")
    p = subprocess.Popen(["parec", "-d", sink + ".monitor", "--format=float32le", f"--rate={SR}", f"--channels={CH}", "--latency-msec=50"], stdout=subprocess.PIPE); procs.append(p)
    zrun = 0; lvl = 0.0
    while True:
        b = p.stdout.read(SR // 10 * CH * 4)
        if not b: log("sink monitor ended"); return
        m = np.abs(np.frombuffer(b, '<f4')[: len(b) // 8 * 2].reshape(-1, 2)).max(axis=1)
        for i, q in enumerate(m < 1e-6):
            if q: zrun += 1; continue
            if zrun >= SR // 200 and lvl > 0.005:
                np_ = now_playing()
                silences.append((ts(), np_))
                log(f"SILENCE {zrun/SR*1000:.0f} ms on the sink ({np_})")
            zrun = 0; lvl = 0.999 * lvl + 0.001 * float(m[i])

def pw_top():
    """(node id, name) -> ERR of the last pw-top -b sample"""
    out = subprocess.run(["pw-top", "-b", "-n", "2"], capture_output=True, text=True, timeout=30).stdout
    # rows after the last header line ("S ID QUANT ..."); "S" also starts the rows of suspended nodes
    hdr = list(re.finditer(r"^S\s+ID\s+QUANT", out, re.M))
    last = out[hdr[-1].end():].splitlines()[1:] if hdr else []
    res = {}
    for l in last:
        f = l.split()
        if len(f) < 9 or not f[1].isdigit() or not f[8].isdigit(): continue
        name = l.split(" + ", 1)[1].strip() if " + " in l else f[-1]
        res[(int(f[1]), name)] = int(f[8])
    return res

def watch_xruns(sink):
    """PipeWire's xrun counter (pw-top ERR) of the sink and the Apple Music node, as deltas"""
    prev = None
    while True:
        try: cur = pw_top()
        except Exception as e: log(f"pw-top failed ({e}); xrun sampling off"); return
        cur = {k: v for k, v in cur.items() if k[1] == sink or k[1] == AUDIO_NAME}
        if prev is not None:
            for k, v in cur.items():
                d = v - prev.get(k, 0)
                if d > 0:
                    xruns[k[1]] = xruns.get(k[1], 0) + d
                    log(f"XRUN +{d} on {k[1]} (node {k[0]}, ERR {v}) ({now_playing()})")
        prev = cur
        time.sleep(XRUN_S)

def stream_loop():
    while time.time() < end:
        l = sorted(apple_inputs(), key=lambda s: s["index"])   # newest last: the track's client
        if not l: time.sleep(1); continue
        sid, spec = l[-1]["index"], l[-1]["sample_specification"]
        log(f"attach stream {sid} ({spec})")
        p = subprocess.Popen(["parec", f"--monitor-stream={sid}", "--format=float32le", f"--rate={SR}", f"--channels={CH}", "--latency-msec=50"], stdout=subprocess.PIPE); procs.append(p)
        hist = np.zeros(0, np.float32)   # last 50 ms of mono abs for level context
        zrun, total, gaps = 0, 0, 0
        while time.time() < end:
            buf = p.stdout.read(SR // 10 * CH * 4)
            if not buf: break
            a = np.frombuffer(buf, '<f4')[: len(buf) // 8 * 2].reshape(-1, 2)
            m = np.abs(a).max(axis=1)
            for i, z in enumerate(m < 1e-6):        # the sink's threshold: silence in the song shows as both GAP and SILENCE
                if z: zrun += 1; continue
                if zrun >= 16:
                    ctx = np.concatenate((hist, m[:max(i - zrun, 0)]))[-2400:]
                    before = float(np.sqrt(np.mean(ctx ** 2))) if len(ctx) else 0
                    after = float(np.sqrt(np.mean(a[i:i+2400] ** 2)))
                    if before > 0.005 and after > 0.005:
                        gaps += 1
                        log(f"GAP {zrun} frames ({zrun/SR*1000:.1f} ms) at +{(total+i-zrun)/SR:.2f}s of stream, level {before:.3f}/{after:.3f}")
                zrun = 0
            hist = np.concatenate((hist, m))[-2400:]
            total += len(m)
        p.kill()
        log(f"detach stream {sid}: {total/SR:.0f} s analysed, {gaps} gaps")

start = time.time()
end = start + DURATION
signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
threading.Thread(target=watch_streams, daemon=True).start()
threading.Thread(target=watch_sink, daemon=True).start()
if subprocess.run(["which", "pw-top"], capture_output=True).returncode == 0:
    threading.Thread(target=watch_xruns, args=(SINK or subprocess.run(["pactl", "get-default-sink"], capture_output=True, text=True).stdout.strip(),), daemon=True).start()
else: log("pw-top not found: no xrun sampling")
try:
    if NO_STREAM:
        while time.time() < end: time.sleep(1)
    else: stream_loop()
except KeyboardInterrupt: log("interrupted")
h = max(time.time() - start, 1) / 3600
log(f"summary: {time.time()-start:.0f} s, {len(silences)} SILENCE ({len(silences)/h:.2f}/h), xruns {xruns or 0}")
for t, n in silences: log(f"  SILENCE at {t}: {n}")
