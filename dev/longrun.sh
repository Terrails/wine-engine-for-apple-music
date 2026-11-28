#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
# Hours-long listening run on a null sink: plays an album, lets the engine's autoplay carry on, and
# records dropouts (dev/gapmon.py --no-stream) and memory growth (RSS of amd.exe and
# AMPLibraryAgent.exe). The soak for "clicks in long sessions" and for the memory growth.
# usage: dev/longrun.sh <hours> [--load] [--enqueue] [--attach] [--song <id> --album <id>]
#                       [--storefront <cc>]
#   <hours>      the run's length, decimals allowed (0.5, 8)
#   --load       2 busy loops per core for the whole run (each bounded with timeout, killed on exit)
#   --enqueue    an /enqueue at every track change (Sidra's memory growth): the album's tracks in turn
#   --attach     use the service already running on $AM_PORT (the mock, test/mock-daemon.mjs, with
#                AM_TOKEN=mocktoken): no bin/amd; RSS shows n/a. Still loads the null sink for gapmon.
# Without --attach it starts bin/amd on the null sink am_longrun (volume 0.5), refuses while the
# service or another script runs in $AM_PREFIX, and on exit (also Ctrl-C) quits the service, stops
# the load and unloads the sink.
# Every AM_LONGRUN_SAMPLE_S (default 600) it logs one "sample" line: status, RSS in MB of amd.exe and
# AMPLibraryAgent.exe, size of system.reg and user.reg, CPU seconds of the prefix's wineserver. A
# track that stops without a successor (autoplay off or ended) is logged as NOT PLAYING and the
# album is started again. Tracks of --enqueue: AM_LONGRUN_TRACKS ("id id ...") or the album's, from
# the public iTunes lookup (the song itself if that finds none).
# Output: $AM_LOG_DIR/longrun.log (the samples and events), $AM_LOG_DIR/longrun-gapmon.log (gapmon's
# SILENCE/XRUN lines and its summary); the summary is repeated at the end. Logs hold account data
# (track names, paths): keep them here. Needs curl, python3 with numpy, pactl, parec; pw-top for XRUN.
ROOT="$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)"
. "$ROOT/bin/amd-env.sh"

PORT=${AM_PORT:-7654}
SINK=am_longrun
SAMPLE_S=${AM_LONGRUN_SAMPLE_S:-600}
HOURS= LOAD=no ENQUEUE=no ATTACH=no
SONG=${AM_TEST_SONG:-1874566419} ALBUM=${AM_TEST_ALBUM:-1874566412} STOREFRONT=${AM_STOREFRONT:-us}
usage() { sed -n '3,12s/^# \{0,1\}//p' "$0" >&2; exit 2; }
while [ $# -gt 0 ]; do
    case $1 in
        --load) LOAD=yes; shift ;;
        --enqueue) ENQUEUE=yes; shift ;;
        --attach) ATTACH=yes; shift ;;
        --song) [ $# -ge 2 ] || usage; SONG=$2; shift 2 ;;
        --album) [ $# -ge 2 ] || usage; ALBUM=$2; shift 2 ;;
        --storefront) [ $# -ge 2 ] || usage; STOREFRONT=$2; shift 2 ;;
        -h|--help|-*) usage ;;
        *) [ -z "$HOURS" ] || usage; HOURS=$1; shift ;;
    esac
done
[ -n "$HOURS" ] || usage
SECS=$(awk -v h="$HOURS" 'BEGIN { if (h ~ /^[0-9]+(\.[0-9]+)?$/ && h > 0) printf "%d", h * 3600 }')
[ -n "$SECS" ] && [ "$SECS" -gt 0 ] || { echo "error: <hours> must be a positive number" >&2; exit 2; }
case $SAMPLE_S in ''|*[!0-9]*|0) echo "error: AM_LONGRUN_SAMPLE_S must be a whole number of seconds" >&2; exit 2 ;; esac
for c in curl python3 pactl parec awk; do command -v $c >/dev/null || { echo "error: $c is missing" >&2; exit 1; }; done
python3 -I -c 'import numpy' 2>/dev/null || { echo "error: python3 needs numpy (for gapmon.py)" >&2; exit 1; }
if [ $ATTACH = no ]; then
    if am_busy || ! am_lock 0; then
        echo "the service, the agent or another script is running in $AM_PREFIX; stop it first: bin/amctl quit" >&2
        exit 1
    fi
    exec 9>&-    # bin/amd takes the lock itself
fi
am_logs
RLOG="$LOGS/longrun.log"
GLOG="$LOGS/longrun-gapmon.log"

MOD= AMD_PID= GAPMON= SLEEPER= LOADS= OLDAUTO=
note() { printf '%s %s\n' "$(date +%T)" "$*" | tee -a "$RLOG" >&2; }
api() {   # api GET|POST <path>: the body; non-zero on an HTTP error
    curl -sS --fail-with-body -m 70 -X "$1" -H "Authorization: Bearer ${AM_TOKEN:-$(am_token)}" "http://127.0.0.1:$PORT$2"
}
# jget <json> <python expression on j>: one value (empty when missing)
jget() { printf '%s' "$1" | python3 -I -c 'import json,sys
try:
    j = json.load(sys.stdin); v = eval(sys.argv[1]); print("" if v is None else v)
except Exception:
    print("")' "$2"; }

cleanup() {
    trap '' INT TERM
    [ -n "$SLEEPER" ] && kill "$SLEEPER" 2>/dev/null
    [ -n "$LOADS" ] && kill $LOADS 2>/dev/null
    if [ -n "$GAPMON" ]; then
        kill "$GAPMON" 2>/dev/null; wait "$GAPMON" 2>/dev/null   # SIGTERM: gapmon prints its summary
        note "gapmon summary (full log: $GLOG)"
        grep -E 'summary|^[0-9:.]+   SILENCE at' "$GLOG" | sed 's/^/  /' | tee -a "$RLOG" >&2
    fi
    if [ -n "$AMD_PID" ]; then
        note "quitting the service"
        api POST /pause >/dev/null 2>&1
        # autoplay is persistent: put it back as it was
        case $OLDAUTO in True) api POST "/autoplay?on=1" >/dev/null 2>&1 ;; False) api POST "/autoplay?on=0" >/dev/null 2>&1 ;; esac
        api POST /quit >/dev/null 2>&1
        i=0; while [ $i -lt 120 ] && kill -0 "$AMD_PID" 2>/dev/null; do sleep 0.5; i=$((i + 1)); done
        if kill -0 "$AMD_PID" 2>/dev/null; then
            # unloading the sink would move a playing stream to the speakers: leave it
            note "amd (pid $AMD_PID) is still running: bin/amctl quit, then pactl unload-module $MOD"
            return
        fi
    fi
    [ -n "$MOD" ] && pactl unload-module "$MOD" 2>/dev/null
}
trap cleanup EXIT
trap 'exit 130' INT TERM
sleep_s() { sleep "$1" & SLEEPER=$!; wait $SLEEPER; SLEEPER=; }

# the Apple Music stream: "<index> <corked 0|1> <sink name>" of the newest one, or nothing
stream() {
    { pactl -f json list sink-inputs; echo '#'; pactl -f json list sinks; } 2>/dev/null | python3 -I -c 'import json,sys
a, b = sys.stdin.read().split("#\n", 1)
try:
    s = [x for x in json.loads(a) if x["properties"].get("application.name") == "Apple Music"]
    names = {x["index"]: x["name"] for x in json.loads(b)}
    if s: print(s[-1]["index"], int(s[-1]["corked"]), names.get(s[-1]["sink"], "?"))
except Exception:
    pass'
}

# RSS in MB of all processes of a program of this prefix (am_pids), or n/a
rss() {
    [ $ATTACH = yes ] && { echo n/a; return; }
    p=$(am_pids "$1" | tr '\n' ',' | sed 's/,$//')
    [ -n "$p" ] || { echo gone; return; }
    ps -o rss= -p "$p" | awk '{ s += $1 } END { printf "%.0f", s / 1024 }'
}
# CPU seconds of the wineserver of this prefix (found by its WINEPREFIX), or n/a
wscpu() {
    for p in $(pgrep -u "$(id -u)" -x wineserver); do
        tr '\0' '\n' < "/proc/$p/environ" 2>/dev/null | grep -qxF "WINEPREFIX=$AM_PREFIX" || continue
        ps -o cputimes= -p "$p" | tr -d ' '; return
    done
    echo n/a
}
fsize() { if [ -f "$1" ]; then wc -c < "$1" | tr -d ' '; else echo n/a; fi; }
sample() {
    st=$(api GET /status 2>&1)
    n=$(jget "$st" "(lambda n: '%s %d/%d' % (n['songId'], n['positionMs']/1000, n['durationMs']/1000) if n else 'nothing')(j.get('nowPlaying'))")
    note "sample playing=$(jget "$st" "j['playing']") paused=$(jget "$st" "j['paused']") ${n:-?} rssMB amd=$(rss amd.exe) agent=$(rss AMPLibraryAgent.exe)" \
        "system.reg=$(fsize "$AM_PREFIX/system.reg") user.reg=$(fsize "$AM_PREFIX/user.reg") wineserver_cpu_s=$(wscpu)"
}
play() { api POST "/play?song=$SONG&album=$ALBUM&storefront=$STOREFRONT" >/dev/null && api POST "/autoplay?on=1" >/dev/null 2>&1; }

# tracks to enqueue in turn
TRACKS=
if [ $ENQUEUE = yes ]; then
    TRACKS=${AM_LONGRUN_TRACKS:-$(curl -sS -m 20 "https://itunes.apple.com/lookup?id=$ALBUM&entity=song&country=$STOREFRONT" | python3 -I -c 'import json,sys
r = [x for x in json.load(sys.stdin)["results"] if x.get("wrapperType") == "track"]
r.sort(key=lambda x: (x.get("discNumber", 1), x["trackNumber"]))
print(" ".join(str(x["trackId"]) for x in r))' 2>/dev/null)}
    [ -n "$TRACKS" ] || { echo "warning: no tracks of album $ALBUM found (offline? a single?): enqueueing $SONG each time" >&2; TRACKS=$SONG; }
fi

# ---- start
MOD=$(pactl load-module module-null-sink sink_name=$SINK) || { echo "error: no null sink" >&2; exit 1; }
: >> "$RLOG"
note "start: $HOURS h ($SECS s) load=$LOAD enqueue=$ENQUEUE attach=$ATTACH; null sink $SINK (module $MOD)"
if [ $ATTACH = no ]; then
    PULSE_SINK=$SINK AM_AGENT_OSLOG=play AM_AUDIO_IDLE_STREAM=1 "$ROOT/bin/amd" "$PORT" &
    AMD_PID=$!
fi
i=0; ready=
while [ $i -lt 360 ]; do
    [ -n "$AMD_PID" ] && ! kill -0 "$AMD_PID" 2>/dev/null && { echo "error: bin/amd ended; see $LOGS/amd.log" >&2; AMD_PID=; exit 1; }
    st=$(api GET /status 2>/dev/null) && [ "$(jget "$st" "j['ready']")" = True ] && { ready=1; break; }
    sleep 0.5; i=$((i + 1))
done
[ -n "$ready" ] || { echo "error: the service did not become ready in 180 s" >&2; exit 1; }
if [ $ATTACH = no ]; then
    s=$(stream)
    note "stream before playing: ${s:-none}"
    case $s in *" $SINK") ;; *) echo "error: the Apple Music stream is not on $SINK: not playing anything (is AM_AUDIO_IDLE_STREAM honoured?)" >&2; exit 1 ;; esac
fi
api POST "/volume?v=0.5" >/dev/null || exit 1
OLDAUTO=$(jget "$st" "j.get('autoplay')")
T0=$(date +%s); END=$((T0 + SECS))
if [ $LOAD = yes ]; then
    n=$(( $(nproc) * 2 ))
    note "load: $n busy loops for $SECS s"
    while [ $n -gt 0 ]; do
        timeout "$SECS" sh -c 'while :; do :; done' & LOADS="$LOADS $!"
        n=$((n - 1))
    done
fi
AM_PORT=$PORT AM_TOKEN=${AM_TOKEN:-$(am_token)} python3 -I "$ROOT/dev/gapmon.py" "$SECS" --sink $SINK --no-stream > "$GLOG" 2>&1 &
GAPMON=$!
note "play $SONG (album $ALBUM)"
play || { echo "error: /play failed" >&2; exit 1; }
sleep_s 3
sample

# ---- run: poll every 5 s, sample every $SAMPLE_S
LASTSONG=$(jget "$(api GET /status 2>/dev/null)" "(j.get('nowPlaying') or {}).get('songId')")
NEXTSAMPLE=$((T0 + SAMPLE_S)); TRACKN=0; IDLE=0; ENQN=0; FAILS=0
while [ "$(date +%s)" -lt $END ]; do
    sleep_s 5
    st=$(api GET /status 2>/dev/null) || {
        FAILS=$((FAILS + 1))
        [ $FAILS -eq 1 ] || [ $((FAILS % 12)) -eq 0 ] && note "WARNING: no status for $((FAILS * 5)) s"
        continue
    }
    FAILS=0
    if [ $ATTACH = no ]; then
        s=$(stream)
        case $s in ''|*" $SINK") ;; *)
            api POST /pause >/dev/null 2>&1
            note "ABORT: the Apple Music stream moved off $SINK ($s); paused"; exit 1 ;;
        esac
    fi
    song=$(jget "$st" "(j.get('nowPlaying') or {}).get('songId')")
    if [ -z "$song" ]; then
        IDLE=$((IDLE + 1))
        if [ $IDLE -ge 3 ]; then note "NOT PLAYING: starting the album again"; play || note "WARNING: /play failed"; IDLE=0; fi
    else
        IDLE=0
        if [ "$song" != "$LASTSONG" ]; then
            LASTSONG=$song; TRACKN=$((TRACKN + 1))
            note "track $TRACKN: $song"
            if [ $ENQUEUE = yes ]; then
                next=$(printf '%s\n' $TRACKS | sed -n "$(( ENQN % $(printf '%s\n' $TRACKS | wc -l) + 1 ))p"); ENQN=$((ENQN + 1))
                api POST "/enqueue?song=$next&album=$ALBUM&storefront=$STOREFRONT" >/dev/null 2>&1 && note "enqueued $next" || note "WARNING: /enqueue $next failed"
            fi
        fi
    fi
    if [ "$(date +%s)" -ge $NEXTSAMPLE ]; then sample; NEXTSAMPLE=$((NEXTSAMPLE + SAMPLE_S)); fi
done
sample
note "done after $(( $(date +%s) - T0 )) s, $TRACKN track changes"
