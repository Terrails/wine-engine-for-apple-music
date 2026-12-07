# SPDX-License-Identifier: LGPL-2.1-or-later
# usage: python3 -I dev/audio-rates.py [-w [seconds]]     (-w: refresh, default every 1 s; Ctrl-C stops)
#        (needs pactl with JSON output (-f json); read-only, does not touch playback)
# Shows the sample rate at each step from the engine to the audio device, and where it is resampled:
#   Engine    what the app decodes (bin/amctl status: format, sampleRate, bitDepth) and the
#             service's AM_AUDIO_RATE (read from the running amd.exe's environment)
#   Stream    the agent's audio stream (application.name AM_AUDIO_NAME, default "Apple Music"):
#             the rate the app outputs at
#   Sink      the sink it plays to (PipeWire: the graph rate while it runs)
#   Hardware  what ALSA runs the device at (/proc/asound/card*/pcm*p/sub*/hw_params)
#   Chain     decoded -> stream -> device, with "none" where nothing is resampled
# pw-metadata's clock.rate is only PipeWire's default, not the running rate. If the device stays at
# another rate, another stream holds it (pw-top lists the nodes on the same device).
# Uses bin/amctl, so AM_PREFIX and AM_PORT apply as there. See docs/troubleshooting.md,
# "Hi-res reaches the DAC at 48 kHz".
import json, os, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
AMCTL = os.path.join(ROOT, "bin", "amctl")
APP = os.environ.get("AM_AUDIO_NAME", "Apple Music")


def run(*cmd):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=5).stdout
    except (OSError, subprocess.TimeoutExpired):
        return ""


def pactl(kind):
    try:
        return json.loads(run("pactl", "-f", "json", "list", kind) or "[]")
    except ValueError:
        return []


def rate_of(spec):  # "float32le 2ch 192000Hz" -> 192000
    for part in spec.split():
        if part.endswith("Hz") and part[:-2].isdigit():
            return int(part[:-2])
    return 0


def khz(hz):
    return f"{hz / 1000:g} kHz" if hz else "?"


def service_rate_setting():
    """AM_AUDIO_RATE of the running amd.exe (one of the user's processes), or None."""
    for pid in run("pgrep", "-u", str(os.getuid()), "-f", r"amd\.exe serve").split():
        try:
            env = open(f"/proc/{pid}/environ", "rb").read().split(b"\0")
        except OSError:
            continue
        for e in env:
            if e.startswith(b"AM_AUDIO_RATE="):
                return e.split(b"=", 1)[1].decode(errors="replace") or "unset"
        return "unset"
    return None


def hw_params(card, dev, sub):
    try:
        text = open(f"/proc/asound/card{card}/pcm{dev}p/sub{sub}/hw_params").read().strip()
    except OSError:
        return None
    if text == "closed":
        return {}
    p = dict(line.split(": ", 1) for line in text.splitlines() if ": " in line)
    p["rate"] = int(p.get("rate", "0").split()[0] or 0)
    return p


def step(a, b, where):
    if not a or not b:
        return f"→({where}: ?)→"
    if a == b:
        return f"→({where}: none)→"
    r = b / a
    how = f"×{r:g}" if r == int(r) else (f"÷{a / b:g}" if a / b == int(a / b) else "non-integer ratio")
    return f"→({where} resamples, {how})→"


def snapshot():
    out = []
    decoded = 0
    try:
        st = json.loads(run(AMCTL, "status") or "null")
    except ValueError:
        st = None
    setting = service_rate_setting()
    setting = f", AM_AUDIO_RATE {setting}" if setting else ""
    if not st:
        out.append("Engine    not running (or no answer)")
    else:
        np = st.get("nowPlaying") or {}
        if np:
            sr = np.get("sampleRate") or ""
            decoded = int(float(sr) * 1000) if sr else 0
            bits = f" / {np['bitDepth']}-bit" if np.get("bitDepth") else ""
            state = "playing" if st.get("playing") else ("paused" if st.get("paused") else "stopped")
            out.append(f"Engine    {np.get('artist', '')} – {np.get('title', '')} ({state})")
            out.append(f"          decoded {np.get('format', '?')} "
                       f"{khz(decoded) if decoded else '(rate not reported yet)'}{bits}, "
                       f"quality {st.get('quality', '?')}{setting}")
        else:
            out.append(f"Engine    nothing loaded (quality {st.get('quality', '?')}{setting})")

    sinks = {s["index"]: s for s in pactl("sinks")}
    streams = [i for i in pactl("sink-inputs") if i.get("properties", {}).get("application.name") == APP]
    if not streams:
        out.append(f'Stream    no "{APP}" stream (the agent has none while idle)')
        return out
    for i in streams:
        srate = rate_of(i.get("sample_specification", ""))
        sink = sinks.get(i.get("sink"), {})
        props = sink.get("properties", {})
        name = props.get("alsa.card_name") or sink.get("description") or sink.get("name", "?")
        krate = rate_of(sink.get("sample_specification", ""))
        corked = " (corked)" if i.get("corked") else ""
        out.append(f"Stream    {i.get('sample_specification', '?')}{corked}  →  {name}")
        out.append(f"Sink      {sink.get('state', '?')} {sink.get('sample_specification', '?')}")
        hw = None
        if "alsa.card" in props:
            hw = hw_params(props["alsa.card"], props.get("alsa.device", "0"), props.get("alsa.subdevice", "0"))
        if hw is None:
            out.append("Hardware  ? (not an ALSA device, or no hw_params)")
            hwrate = 0
        elif not hw:
            out.append(f"Hardware  card{props['alsa.card']}: closed (sink suspended)")
            hwrate = 0
        else:
            hwrate = hw["rate"]
            out.append(f"Hardware  card{props['alsa.card']}: {hw.get('format', '?')} {hw.get('channels', '?')}ch "
                       f"{hwrate} Hz (period {hw.get('period_size', '?')}, buffer {hw.get('buffer_size', '?')})")
        grate = hwrate or krate     # the device rate while it runs, else the sink's
        out.append(f"Chain     {khz(decoded)} {step(decoded, srate, 'app')} {khz(srate)} "
                   f"{step(srate, grate, 'sound server')} {khz(grate)} device")
    return out


def main():
    args = sys.argv[1:]
    if args and args[0] in ("-h", "--help"):
        with open(__file__) as f:
            print("".join(l[2:] for l in f if l.startswith("# ") and "SPDX" not in l), end="")
        return
    if args and args[0] == "-w":
        every = float(args[1]) if len(args) > 1 else 1.0
        try:
            while True:
                sys.stdout.write("\033[H\033[J" + "\n".join(snapshot()) + "\n")
                sys.stdout.flush()
                time.sleep(every)
        except KeyboardInterrupt:
            print()
        return
    print("\n".join(snapshot()))


if __name__ == "__main__":
    main()
