# SPDX-License-Identifier: LGPL-2.1-or-later
# Sourced by the scripts (not run): default paths, the Wine prefix and the Wine session.
# The caller sets ROOT to the repository first, resolved through symlinks, e.g.
#   ROOT="$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)"; . "$ROOT/bin/amd-env.sh"
# so bin/ can be linked into ~/.local/bin.
#
# Defaults (override any of them in the environment):
#   AM_PREFIX     ${XDG_DATA_HOME:-~/.local/share}/wine-engine-for-apple-music/prefix
#   AM_LOG_DIR    ${XDG_STATE_HOME:-~/.local/state}/wine-engine-for-apple-music/logs
#   AM_CACHE_DIR  ${XDG_CACHE_HOME:-~/.cache}/wine-engine-for-apple-music
#                 (metadata/ from NuGet, msix/<version>/ unpacked package, applerootca/)
#   AM_METADATA_DIR  $AM_CACHE_DIR/metadata (Windows SDK + WinUI metadata for the shim build)
#   AM_PYTHON     python3 (needs dnfile: pip install -r requirements.txt)
# Relative paths are taken against the directory the script was started from.
# WINEPREFIX from the environment is ignored on purpose: these scripts never touch your default
# Wine prefix, only AM_PREFIX.
AM_NAME=wine-engine-for-apple-music
AM_PREFIX="${AM_PREFIX:-${XDG_DATA_HOME:-$HOME/.local/share}/$AM_NAME/prefix}"
AM_LOG_DIR="${AM_LOG_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/$AM_NAME/logs}"
AM_CACHE_DIR="${AM_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/$AM_NAME}"
AM_METADATA_DIR="${AM_METADATA_DIR:-$AM_CACHE_DIR/metadata}"
AM_PYTHON="${AM_PYTHON:-python3}"
# absolute, once, here: the scripts cd elsewhere (shim/build.sh, make -C, the app directory) and
# Wine needs an absolute prefix path
case $AM_PREFIX in /*) ;; *) AM_PREFIX="$PWD/$AM_PREFIX" ;; esac
case $AM_LOG_DIR in /*) ;; *) AM_LOG_DIR="$PWD/$AM_LOG_DIR" ;; esac
case $AM_CACHE_DIR in /*) ;; *) AM_CACHE_DIR="$PWD/$AM_CACHE_DIR" ;; esac
case $AM_METADATA_DIR in /*) ;; *) AM_METADATA_DIR="$PWD/$AM_METADATA_DIR" ;; esac
export WINEPREFIX="$AM_PREFIX"
# A WINEARCH from your profile (e.g. win32) would make wineboot create a prefix the x64 app cannot
# use; without it a new prefix gets Wine's default, 64-bit. Other Wine variables (WINE, WINESERVER,
# WINEDLLOVERRIDES, ...) are passed through as they are.
unset WINEARCH
WRAPPER="$ROOT/wrapper"
APPDIR="$WINEPREFIX/drive_c/Program Files/AppleMusic"
LOGS="$AM_LOG_DIR"

# the log directory (created on first use)
am_logs() { mkdir -p "$LOGS"; }

# AM_PYTHON must have dnfile (and pefile, which dnfile pulls in)
am_python() {
    if ! "$AM_PYTHON" -I -c 'import dnfile, pefile' 2>/dev/null; then
        echo "error: $AM_PYTHON cannot import dnfile/pefile." >&2
        echo "  pip install -r $ROOT/requirements.txt   (in a venv; then set AM_PYTHON=<venv>/bin/python)" >&2
        exit 1
    fi
}

# build wrapper/build/amd.exe + libampulse.so (default) or another make target, only what changed
am_build() { make -s -C "$WRAPPER" "${1:-all}" >&2; }

# copy a built program next to the app (only when it changed)
am_install() { cmp -s "$WRAPPER/build/$1" "$APPDIR/$1" || cp -f "$WRAPPER/build/$1" "$APPDIR/$1"; }

# PIDs of a program of this prefix (amd.exe, lab.exe, AMPLibraryAgent.exe): your processes with
# the name on their command line that have the file mapped from this prefix's app directory (Wine
# maps PE images by their Unix path), so other prefixes, a game's own amd.exe, an editor or a grep
# do not count. A process whose maps cannot be read counts (the old name-only check).
am_pids() {
    _dir="$(readlink -f "$APPDIR" 2>/dev/null)" || _dir="$APPDIR"
    [ -n "$_dir" ] || _dir="$APPDIR"
    # [a]md\.exe: the shell running this never matches its own pattern
    _pat="$(printf '%s' "$1" | sed 's/\./\\./g; s/^\(.\)/[\1]/')"
    for _pid in $(pgrep -u "$(id -u)" -f "$_pat" 2>/dev/null); do
        _rc=0; grep -qsF "$_dir/$1" "/proc/$_pid/maps" || _rc=$?
        case $_rc in
            0) echo "$_pid" ;;
            2) if [ -e "/proc/$_pid" ]; then echo "$_pid"; fi ;;
        esac
    done
    true
}

# is a program (amd.exe / lab.exe / AMPLibraryAgent.exe) running in this prefix?
am_running() { [ -n "$(am_pids "$1")" ]; }

# is the service, an experiment or the app's agent running in this prefix? The scripts that change
# the prefix or end its Wine session refuse to start then. It also catches an amd.exe started by
# hand, which takes no lock (am_lock).
am_busy() { am_running amd.exe || am_running AMPLibraryAgent.exe || am_running lab.exe; }

# Take the prefix's lock ($AM_PREFIX/amd.lock on fd 9) for the rest of the script, waiting up to
# <seconds> (0: refuse at once); fails if another script holds it. Two bin/amd at once, or a new one
# while the old one shuts down, would otherwise end each other's Wine session. Close fd 9 for every
# Wine program (wine ... 9>&-): a wineserver that inherits it would hold the lock after the script.
# AM_LOCK_HELD=1: a calling script holds it already.
am_lock() {
    [ "${AM_LOCK_HELD-}" = 1 ] && return 0
    command -v flock >/dev/null 2>&1 || { echo "error: flock (util-linux) is missing" >&2; exit 1; }
    mkdir -p "$AM_PREFIX"
    exec 9>"$AM_PREFIX/amd.lock"
    flock -n 9 && return 0
    [ "${1:-0}" -gt 0 ] || return 1
    echo "waiting for another script in $AM_PREFIX (up to $1 s)" >&2
    flock -w "$1" 9
}

# After am_lock <s> timed out: if the holder is an amd.exe of this prefix that accepts connections
# but answers no GET /status within 15 s (stuck in its shutdown, e.g. on a hung agent's Stop call),
# end this prefix's Wine session, as bin/amd did before it took a lock, and wait up to 15 s more.
# A service that answers, one still starting (port not open yet), or a holder that is not amd.exe
# (another script) is left alone: returns 1. So is everything with AM_KEEP_WINESERVER set.
am_unstick() {
    [ -z "$AM_KEEP_WINESERVER" ] || return 1
    _pid=$(am_pids amd.exe | head -n 1)
    [ -n "$_pid" ] || return 1
    _port=$(tr '\0' ' ' < "/proc/$_pid/cmdline" 2>/dev/null | sed -n 's/.*amd\.exe serve \([0-9][0-9]*\).*/\1/p')
    _rc=0
    curl -s -o /dev/null -m 15 -H "Authorization: Bearer $(am_token)" \
        "http://127.0.0.1:${_port:-${AM_PORT:-7654}}/status" || _rc=$?
    [ "$_rc" = 28 ] || return 1    # 0: it answered; 7: not listening (yet)
    echo "amd.exe (pid $_pid) does not answer: ending the Wine session in $AM_PREFIX" >&2
    wineserver -k 2>/dev/null 9>&-
    flock -w 15 9
}

# the app must be installed in the prefix (setup-prefix.sh)
am_need_app() {
    [ -f "$APPDIR/AMPLibraryAgent.exe" ] && return 0
    echo "error: no app in $APPDIR; run setup-prefix.sh first (AM_PREFIX=$AM_PREFIX)" >&2
    exit 1
}

# Start from a clean Wine session. If the agent was killed or crashed, Wine's rpcss keeps its
# stale COM class registration and the next start gets a dead object (IAMPLibrary creation fails
# with 0x800706ba, nothing plays). This stops everything running in the prefix, which is meant to
# be dedicated to this app. AM_KEEP_WINESERVER set to any value (even 0) skips it.
am_clean_session() {
    [ -n "$AM_KEEP_WINESERVER" ] && return 0
    for _ in 1 2 3 4 5 6; do am_running amd.exe || break; sleep 0.5; done   # a daemon that is quitting
    if wineserver -k 2>/dev/null 9>&-; then
        for _ in $(seq 20); do wineserver -k 2>/dev/null 9>&- || break; sleep 0.2; done
    fi
}

# keep the last <keep> runs' logs (default 5): <name>.log is the current one, <name>.1.log the
# one before, up to <name>.<keep-1>.log. Called after am_lock, so a starting script never moves
# the log of one that is still running.
am_rotate_log() {
    am_logs
    # the former single backup is the run before the current log
    [ -f "$LOGS/$1.prev.log" ] && [ ! -f "$LOGS/$1.1.log" ] && mv -f "$LOGS/$1.prev.log" "$LOGS/$1.1.log"
    rm -f "$LOGS/$1.prev.log"
    _i=$((${2:-5} - 1))
    while [ "$_i" -gt 1 ]; do
        [ -f "$LOGS/$1.$((_i - 1)).log" ] && mv -f "$LOGS/$1.$((_i - 1)).log" "$LOGS/$1.$_i.log"
        _i=$((_i - 1))
    done
    [ -f "$LOGS/$1.log" ] && mv -f "$LOGS/$1.log" "$LOGS/$1.1.log"
    true
}

# the API token written by the service
am_token() { cat "$WINEPREFIX"/drive_c/users/*/AppData/Local/AppleMusicWrapper/token 2>/dev/null; }
