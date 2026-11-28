#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
# Reproduce "silence after a pause": play to a null sink, pause, wait, resume, and measure whether
# sound comes back (the sink's level, the stream's cork state, the position).
# usage: dev/pausetest.sh <pause> [--left <s>] [--enqueue] [--suspend] [--quality aac|lossless|hires]
#                         [--song <id> --album <id>] [--storefront <cc>] [--attach]
#   <pause>      seconds, or minutes with an m suffix (120, 2m): wall-clock time from /pause to /resume,
#                time the machine spends suspended included
#   --left <s>   seek to <s> seconds before the end first (a pause shortly before the end)
#   --enqueue    queue the album's next song first, as Sidra's seamless mode does
#   --suspend    only PRINTS the command that suspends the machine (sudo rtcwake -m mem -s 120);
#                run it yourself once asked, the script notices the resume (the wall clock jumps
#                against the monotonic one)
#   --attach     use the service already running on $AM_PORT (the mock, test/mock-daemon.mjs, with
#                AM_TOKEN=mocktoken): no bin/amd, no null sink, no level checks ("n/a")
# Without --attach it starts bin/amd on a null sink (PULSE_SINK=am_pausetest, volume 0.5), refuses
# while the service or another script runs in $AM_PREFIX, and quits the service and unloads the
# sink on exit. If the level after /resume is silent it runs capture-silence.sh (AM_CAPTURE, default
# ../capture-silence.sh next to the checkout) and tries remedies until one brings sound back:
#   R1 /pause + /resume   R2 /seek to the position   R3 move the stream to a second sink and back
#   R4 /next then /previous (the item restarted through the queue)
# R3 is a client-side move: WirePlumber may remember am_pausetest as the target of "Apple Music"
# (restore-stream, ~/.local/state/wireplumber). The script says so; check it after a run that used R3.
# Output: one result line to stdout and $AM_LOG_DIR/pausetest.log, e.g.
#   2026-11-27T21:03 pause=120 suspend=yes left=19 enqueue=yes quality=aac L0=0.31 L1=0.00 remedy=R4
# Default song: AM_TEST_SONG / AM_TEST_ALBUM (a fresh engine may start the album's next track
# first: the result line has the song that played). Silent = peak below 1e-4. Needs curl, python3,
# pactl and parec (not with --attach). Logs hold account data: keep them here.
ROOT="$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)"
. "$ROOT/bin/amd-env.sh"

PORT=${AM_PORT:-7654}
SINK=am_pausetest
SINK2=am_pausetest2
PAUSE= LEFT= ENQUEUE=no SUSPEND=no QUALITY= OLDQ= ATTACH=no
SONG=${AM_TEST_SONG:-1874566419} ALBUM=${AM_TEST_ALBUM:-1874566412} STOREFRONT=${AM_STOREFRONT:-us}
usage() { sed -n '3,20s/^# \{0,1\}//p' "$0" | sed -n '1,/^Without/p' | sed '$d' >&2; exit 2; }
num() { case $1 in ''|*[!0-9]*) echo "error: $2 needs a whole number" >&2; exit 2 ;; esac; }
while [ $# -gt 0 ]; do
    case $1 in
        --left) LEFT=$2; num "$LEFT" --left; shift 2 ;;
        --enqueue) ENQUEUE=yes; shift ;;
        --suspend) SUSPEND=yes; shift ;;
        --quality) QUALITY=$2; shift 2 ;;
        --song) SONG=$2; shift 2 ;;
        --album) ALBUM=$2; shift 2 ;;
        --storefront) STOREFRONT=$2; shift 2 ;;
        --attach) ATTACH=yes; shift ;;
        -h|--help) usage ;;
        -*) usage ;;
        *) [ -z "$PAUSE" ] || usage; PAUSE=$1; shift ;;
    esac
done
case $PAUSE in
    *m) num "${PAUSE%m}" "<pause>"; PAUSE=$(( ${PAUSE%m} * 60 )) ;;
esac
[ -n "$PAUSE" ] || usage
num "$PAUSE" "<pause>"
case $QUALITY in ''|aac|lossless|hires) ;; *) echo "error: --quality is aac, lossless or hires" >&2; exit 2 ;; esac
for c in curl python3; do command -v $c >/dev/null || { echo "error: $c is missing" >&2; exit 1; }; done
if [ $ATTACH = no ]; then
    for c in pactl parec; do command -v $c >/dev/null || { echo "error: $c is missing" >&2; exit 1; }; done
    if am_busy || ! am_lock 0; then
        echo "the service, the agent or another script is running in $AM_PREFIX; stop it first: bin/amctl quit" >&2
        exit 1
    fi
    exec 9>&-    # bin/amd takes the lock itself
fi
am_logs
RLOG="$LOGS/pausetest.log"
CAPTURE="${AM_CAPTURE:-$ROOT/../capture-silence.sh}"

MOD= MOD2= AMD_PID= SLEEPER=
note() { printf '%s %s\n' "$(date +%T)" "$*" >&2; }
api() {   # api GET|POST <path>: the body; non-zero on an HTTP error
    curl -sS --fail-with-body -m 70 -X "$1" -H "Authorization: Bearer ${AM_TOKEN:-$(am_token)}" "http://127.0.0.1:$PORT$2"
}
# jget <json> <python expression on j>: one value (empty when missing)
jget() { printf '%s' "$1" | python3 -I -c 'import json,sys
try:
    j = json.load(sys.stdin); v = eval(sys.argv[1]); print("" if v is None else v)
except Exception:
    print("")' "$2"; }
now_playing() { jget "$1" "(lambda n: '%s %d/%d' % (n['songId'], n['positionMs'], n['durationMs']) if n else 'nothing')(j.get('nowPlaying'))"; }

cleanup() {
    trap '' INT TERM
    [ -n "$SLEEPER" ] && kill "$SLEEPER" 2>/dev/null
    if [ -n "$AMD_PID" ]; then
        note "quitting the service"
        api POST /pause >/dev/null 2>&1
        # a quality changed by --quality is persistent: put the old one back
        [ -n "$OLDQ" ] && [ "$OLDQ" != "$QUALITY" ] && [ "$OLDQ" != unknown ] && api POST "/quality?q=$OLDQ" >/dev/null 2>&1
        api POST /quit >/dev/null 2>&1
        i=0; while [ $i -lt 120 ] && kill -0 "$AMD_PID" 2>/dev/null; do sleep 0.5; i=$((i + 1)); done
        if kill -0 "$AMD_PID" 2>/dev/null; then
            # unloading a sink would move a playing stream to the speakers: leave the sinks
            note "amd (pid $AMD_PID) is still running: bin/amctl quit, then pactl unload-module ${MOD2:+$MOD2 }$MOD"
            return
        fi
    fi
    [ -n "$MOD2" ] && pactl unload-module "$MOD2" 2>/dev/null
    [ -n "$MOD" ] && pactl unload-module "$MOD" 2>/dev/null
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# the Apple Music stream: "<index> <corked 0|1> <sink name>" of the newest one, or nothing
stream() {
    [ $ATTACH = yes ] && return 0
    { pactl -f json list sink-inputs; echo '#'; pactl -f json list sinks; } 2>/dev/null | python3 -I -c 'import json,sys
a, b = sys.stdin.read().split("#\n", 1)
try:
    s = [x for x in json.loads(a) if x["properties"].get("application.name") == "Apple Music"]
    names = {x["index"]: x["name"] for x in json.loads(b)}
    if s: print(s[-1]["index"], int(s[-1]["corked"]), names.get(s[-1]["sink"], "?"))
except Exception:
    pass'
}
# peak of what the sink receives in 2 s (sink monitor, not the stream: attaching to the stream
# itself clicks); "n/a" with --attach
level() {
    [ $ATTACH = yes ] && { echo n/a; return; }
    timeout 2 parec -d "${1:-$SINK}.monitor" --format=float32le --rate=48000 --channels=2 --latency-msec=50 2>/dev/null |
        python3 -I -c 'import sys, array
d = sys.stdin.buffer.read(); a = array.array("f"); a.frombytes(d[: len(d) // 4 * 4])
print("%.4f" % max((abs(x) for x in a), default=0.0))'
}
silent() { case $1 in n/a) return 1 ;; esac; python3 -I -c 'import sys; sys.exit(0 if float(sys.argv[1]) < 1e-4 else 1)' "${1:-0}"; }
# wall clock minus the monotonic clock (which stands still in suspend): grows by the suspended time
skew() { python3 -I -c 'import time; print(int(time.time() - time.monotonic()))'; }
sleep_s() { sleep "$1" & SLEEPER=$!; wait $SLEEPER; SLEEPER=; }
state() {   # one line: wall time, state, position, quality/format, stream
    st=$(api GET /status 2>&1)
    printf '  %s playing=%s paused=%s %s %s/%s stream=%s\n' "$(date +%T)" "$(jget "$st" "j['playing']")" "$(jget "$st" "j['paused']")" \
        "$(now_playing "$st")" "$(jget "$st" "j['quality']")" "$(jget "$st" "(j.get('nowPlaying') or {}).get('format')")" "$(stream)"
}

# ---- start
if [ $ATTACH = no ]; then
    MOD=$(pactl load-module module-null-sink sink_name=$SINK) || { echo "error: no null sink" >&2; exit 1; }
    note "null sink $SINK (module $MOD); starting bin/amd on port $PORT"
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
if [ -n "$QUALITY" ]; then
    OLDQ=$(jget "$(api GET /status)" "j['quality']")
    api POST "/quality?q=$QUALITY" >/dev/null || exit 1
fi
note "play $SONG (album $ALBUM)"
api POST "/play?song=$SONG&album=$ALBUM&storefront=$STOREFRONT&queue=single" >/dev/null || { echo "error: /play failed" >&2; exit 1; }
if [ $ENQUEUE = yes ]; then
    NEXT=$(curl -sS -m 20 "https://itunes.apple.com/lookup?id=$ALBUM&entity=song&country=$STOREFRONT" | python3 -I -c 'import json,sys
r = [x for x in json.load(sys.stdin)["results"] if x.get("wrapperType") == "track"]
r.sort(key=lambda x: (x.get("discNumber", 1), x["trackNumber"]))
ids = [str(x["trackId"]) for x in r]
i = ids.index(sys.argv[1]) if sys.argv[1] in ids else -1
print(ids[i + 1] if 0 <= i < len(ids) - 1 else "")' "$SONG" 2>/dev/null)
    [ -n "$NEXT" ] || { echo "error: no song after $SONG on album $ALBUM to enqueue" >&2; exit 1; }
    note "enqueue $NEXT"
    api POST "/enqueue?song=$NEXT&album=$ALBUM&storefront=$STOREFRONT" >/dev/null || { echo "error: /enqueue failed" >&2; exit 1; }
fi
i=0; while [ $i -lt 20 ]; do   # the track may take a moment to show as now playing
    st=$(api GET /status); [ -n "$(jget "$st" "(j.get('nowPlaying') or {}).get('durationMs')")" ] && break
    sleep 0.5; i=$((i + 1))
done
if [ -n "$LEFT" ]; then
    dur=$(jget "$st" "j['nowPlaying']['durationMs']")
    [ -n "$dur" ] || { echo "error: nothing playing for --left" >&2; exit 1; }
    ms=$(( dur - LEFT * 1000 )); [ $ms -lt 0 ] && ms=0
    note "seek to $ms ms ($LEFT s left)"
    api POST "/seek?ms=$ms" >/dev/null || exit 1
fi
sleep_s 3
state
L0=$(level)
note "L0 (playing) = $L0"
if silent "$L0"; then note "WARNING: silent before the pause: the result says nothing (a silent passage, or the routing)"; fi
PLAYED=$(jget "$(api GET /status)" "(j.get('nowPlaying') or {}).get('songId')")

# ---- pause
api POST /pause >/dev/null || exit 1
T0=$(date +%s); K0=$(skew); K=$K0; SUSP=0
note "paused; $PAUSE s until /resume"
if [ $SUSPEND = yes ]; then
    note "NOW run, in another terminal (this script does not suspend the machine):"
    note "    sudo rtcwake -m mem -s 120"
fi
NEXTLOG=$((T0 + 60))
while :; do
    t=$(date +%s)
    [ $t -ge $((T0 + PAUSE)) ] && break
    k=$(skew)
    if [ $((k - K)) -gt 5 ] || [ $((K - k)) -gt 5 ]; then
        SUSP=$((SUSP + k - K)); K=$k
        note "host resumed: the machine was suspended for about $((k - K0)) s in total"
        state
    fi
    if [ $t -ge $NEXTLOG ]; then state; NEXTLOG=$((NEXTLOG + 60)); fi
    r=$((T0 + PAUSE - t)); [ $r -gt 5 ] && r=5
    sleep_s $r
done
[ $SUSPEND = yes ] && [ $((K - K0)) -le 5 ] && note "WARNING: no suspend seen (the wall clock never jumped): the result is for a plain pause"
SUSP_S=$((K - K0)); [ $SUSP_S -lt 0 ] && SUSP_S=0

# ---- resume
note "resuming after $(( $(date +%s) - T0 )) s"
api POST /resume >/dev/null || note "WARNING: /resume failed"
sleep_s 2
state
L1=$(level)
note "L1 (after resume) = $L1"
for _ in 1 2; do sleep_s 1; state; done
REMEDY=-
if silent "$L1"; then
    note "SILENT after resume"
    if [ -f "$CAPTURE" ]; then
        note "capture-silence.sh (a snapshot in the state directory)"
        AM_AGENT_DIR="$ROOT" AM_LOG_DIR="$LOGS" sh "$CAPTURE" 2>&1 | sed 's/^/  capture: /' >&2
    else
        note "no capture script at $CAPTURE (AM_CAPTURE)"
    fi
    REMEDY=none
    try() {   # try <name> <command...>: run it, wait, measure; success ends the remedies
        n=$1; shift
        note "remedy $n"
        "$@" >/dev/null 2>&1
        sleep_s 3
        l=$(level); note "level after $n = $l"
        silent "$l" || { REMEDY=$n; return 0; }
        return 1
    }
    r2() { p=$(jget "$(api GET /status)" "j['nowPlaying']['positionMs']"); api POST "/seek?ms=${p:-0}"; }
    r1() { api POST /pause; sleep 1; api POST /resume; }
    r3() {
        s=$(stream); idx=${s%% *}; [ -n "$idx" ] || return 1
        [ -n "$MOD2" ] || MOD2=$(pactl load-module module-null-sink sink_name=$SINK2) || return 1
        note "R3 moves the stream by hand: check ~/.local/state/wireplumber/restore-stream for an \"Apple Music\" target afterwards"
        pactl move-sink-input "$idx" $SINK2; sleep 1; pactl move-sink-input "$idx" $SINK
    }
    r4() { api POST /next; sleep 2; api POST /previous; }
    if [ $ATTACH = no ]; then
        try R1 r1 || try R2 r2 || try R3 r3 || try R4 r4 || note "no remedy worked"
    fi
fi

LINE="$(date +%Y-%m-%dT%H:%M) pause=$PAUSE suspend=$SUSPEND$([ $SUSPEND = yes ] && echo " suspended_s=$SUSP_S") left=${LEFT:--} enqueue=$ENQUEUE quality=${QUALITY:-default} song=${PLAYED:--} L0=$L0 L1=$L1 remedy=$REMEDY"
echo "$LINE"
echo "$LINE" >> "$RLOG"
