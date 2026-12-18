#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Measure the hosted macOS's sound through a digital loop on the Linux host.

The sink's playback stream ("xnulinux", or "xnulinux-udp" for tools/hosted/xnu-audio) is linked to its own capture
stream ("xnulinux-mic", "xnulinux-udp-mic") in place of the host's microphone, so what macOS plays on its speakers
device comes back on its microphone device. XnuSoundLoop.app (xnu-sound-loop.c) plays and records in macOS, timed by
macOS's clock, and measures the round trip: latency, jitter, drift, jumps, glitches, wow and flutter. This script sets
the loop up, runs the app over ssh, adds what the sink counted (underruns, drops, resets, its rate correction) and
puts everything back: the links, and the host's volume, which it holds at --max-volume or below while it runs (the
playback stream still plays on the host's speakers).

Once, in macOS: tools/hosted/xnu-sound/test/build-darwin.sh, copy dist/XnuSoundLoop.app to ~/Applications, and allow
it the microphone when macOS asks on the first run (a program started over ssh is never allowed: it records silence).

  loopback.py                          # both schemes, 60 s each, the devices' own IO size
  loopback.py -s shm -t 300 -b 512 -b 4096
"""
import argparse
import datetime
import hashlib
import json
import os
import re
import shlex
import subprocess
import sys
import threading
import time

SCHEMES = {
    "shm": dict(unit="xnu-sound-sink", play="xnulinux", cap="xnulinux-mic",
                out="xnulinux Speakers", inp="xnulinux Microphone"),
    "udp": dict(unit="xnu-audio-sink", play="xnulinux-udp", cap="xnulinux-udp-mic",
                out="xnulinux Speakers (UDP)", inp="xnulinux Microphone (UDP)"),
}
CHANNELS = ("FL", "FR")


def run(cmd, check=True, **kw):
    return subprocess.run(cmd, check=check, text=True, capture_output=True, **kw)


def links_into(port):
    """the output ports linked into an input port"""
    out, cur = [], None
    for line in run(["pw-link", "-l"]).stdout.splitlines():
        if not line.startswith(" "):
            cur = line.strip()
        elif cur == port and "|<-" in line:
            out.append(line.split("|<-", 1)[1].strip())
    return out


def ports(kind):
    return set(run(["pw-link", "-o" if kind == "out" else "-i"]).stdout.split())


def volume():
    m = re.search(r"Volume: ([\d.]+)", run(["wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"]).stdout)
    return float(m.group(1))


class Loop:
    """the playback stream linked into the capture stream, the capture stream's other links taken away and kept"""

    def __init__(self, s):
        self.s, self.saved, self.strays = s, {}, 0
        self.stop = threading.Event()

    def __enter__(self):
        for c in CHANNELS:
            src, dst = f"{self.s['play']}:output_{c}", f"{self.s['cap']}:input_{c}"
            self.saved[dst] = [p for p in links_into(dst) if p != src]
            for p in self.saved[dst]:
                run(["pw-link", "-d", p, dst], check=False)
            if src not in links_into(dst):
                run(["pw-link", src, dst])
        self.guard = threading.Thread(target=self.keep, daemon=True)
        self.guard.start()
        return self

    def keep(self):	# the session manager may link the capture stream to the default source again when it starts
        while not self.stop.wait(0.2):
            for c in CHANNELS:
                src, dst = f"{self.s['play']}:output_{c}", f"{self.s['cap']}:input_{c}"
                for p in links_into(dst):
                    if p != src:
                        run(["pw-link", "-d", p, dst], check=False)
                        self.strays += 1

    def __exit__(self, *a):
        self.stop.set()
        self.guard.join()
        for c in CHANNELS:
            src, dst = f"{self.s['play']}:output_{c}", f"{self.s['cap']}:input_{c}"
            run(["pw-link", "-d", src, dst], check=False)
            for p in self.saved.get(dst, []):
                run(["pw-link", p, dst], check=False)


def journal(unit, since_us=None):
    """(time in us, message) of the unit's current process"""
    pid = run(["systemctl", "--user", "show", "-p", "MainPID", "--value", unit]).stdout.strip()
    cmd = ["journalctl", "--user", "-u", unit, "-o", "json", f"_PID={pid}", "--no-pager"]
    out = []
    for line in run(cmd).stdout.splitlines():
        try:
            e = json.loads(line)
        except ValueError:
            continue
        msg = e.get("MESSAGE")
        if isinstance(msg, list):
            msg = bytes(msg).decode(errors="replace")
        out.append((int(e["__REALTIME_TIMESTAMP"]), msg or ""))
    return out


TOTALS = re.compile(r"\((?:totals?:|total)\s*([^)]*)\)")


def totals(msg):
    m = TOTALS.search(msg)
    if not m:
        return None
    return {k.strip(): float(v) for v, k in ((m2.group(2), m2.group(1)) for m2 in
                                             re.finditer(r"([a-z][a-z ]*?) ([\d.]+)", m.group(1)))}


def sink_stats(unit, t0, t1, stop_us):
    """what the sink logged for the run: [t0, t1] in us; events after stop_us are the stream's end"""
    lines = journal(unit)
    before, after = {}, {}
    for t, msg in lines:
        if "playback" not in msg and "capture" not in msg:
            continue
        d = totals(msg)
        if d is None:
            continue
        key = "playback" if "playback" in msg else "capture"
        if t < t0:
            before[key] = d
        elif t <= t1:
            after[key] = d
    delta = {}
    for key in after:
        for k, v in after[key].items():
            if k in ("setpoint", "corr"):
                continue
            delta[f"{key} {k}"] = v - before.get(key, {}).get(k, 0)
    for t, msg in lines:	# the guest stopped writing IDLE_MS (3 s) before the sink called playback idle
        if t0 <= t <= t1 and "playback idle" in msg:
            stop_us = min(stop_us, t - 3_200_000)
    ev = {"run": {}, "end": {}}
    corr, mcorr, lat = [], [], []
    for t, msg in lines:
        if not t0 <= t <= t1:
            continue
        if ": event:" in msg:
            part = "end" if t >= stop_us else "run"
            for k, v in re.findall(r"([a-z]+) \+(\d+)", msg):
                ev[part][k] = ev[part].get(k, 0) + int(v)
        elif ": queued" in msg:
            cs = re.findall(r"corr ([\d.]+)", msg)
            if cs:
                corr.append(float(cs[0]))
            if len(cs) > 1 and "mic" in msg:
                mcorr.append(float(cs[1]))
            m = re.search(r"(?:latency|lat) out/in ([\d.]+)/([\d.]+)", msg)
            if m:
                lat.append((float(m.group(1)), float(m.group(2))))
    return delta, ev, corr, mcorr, lat


def ppm(v):
    return f"{(min(v) - 1) * 1e6:+.0f}..{(max(v) - 1) * 1e6:+.0f} ppm" if v else "-"


def one(args, name, io):
    s = SCHEMES[name]
    have_out, have_in = ports("out"), ports("in")
    for c in CHANNELS:
        if f"{s['play']}:output_{c}" not in have_out or f"{s['cap']}:input_{c}" not in have_in:
            print(f"{name}: no {s['play']} / {s['cap']} streams: is {s['unit']} running?")
            return None
    appargs = ["-o", s["out"], "-i", s["inp"], "-t", str(args.time), "-a", str(args.amplitude)]
    if io:
        appargs += ["-b", str(io)]
    remote = (f"rm -f /tmp/xnu-sound-loop.out /tmp/xnu-sound-loop.err /tmp/xnu-sound-loop.dat; "
              f"open -W --stdout /tmp/xnu-sound-loop.out --stderr /tmp/xnu-sound-loop.err {args.app} --args "
              f"{' '.join(shlex.quote(a) for a in appargs)}; cat /tmp/xnu-sound-loop.err; "
              f"[ -s /tmp/xnu-sound-loop.dat ] && {args.analyzer} -s {args.settle} /tmp/xnu-sound-loop.dat")
    label = f"{name}, io {io or 'default'}"
    print(f"== {label}: {args.time} s", flush=True)
    with Loop(s) as loop:
        t0 = time.time_ns() // 1000
        r = subprocess.run(["ssh", "-o", "BatchMode=yes", args.guest, remote], text=True, capture_output=True,
                           timeout=args.time + 900)
        t_done = time.time_ns() // 1000
        time.sleep(4)		# the sink's idle lines, with its totals
    t1 = time.time_ns() // 1000
    out = r.stdout
    for line in out.splitlines():
        if not line.startswith("RESULT"):
            print("  " + line)
    m = re.search(r"^RESULT (.*)$", out, re.M)
    res = dict(kv.split("=", 1) for kv in m.group(1).split()) if m else {}
    stop_us = t_done - 700000	# the app stops its output 0.6 s before it ends; sink_stats finds it closer
    delta, ev, corr, mcorr, lat = sink_stats(s["unit"], t0, t1, stop_us)
    print(f"  host ({s['unit']}): " + (", ".join(f"{k} +{v:.0f}" for k, v in delta.items()) or "no totals"))
    print(f"    events while playing: {ev['run'] or 'none'}; at the stream's end: {ev['end'] or 'none'}")
    print(f"    rate correction: playback {ppm(corr)}" + (f", capture {ppm(mcorr)}" if mcorr else ""))
    if lat:
        print(f"    reported latency out/in: {lat[-1][0]:.1f}/{lat[-1][1]:.1f} ms")
    if loop.strays:
        print(f"    took away {loop.strays} links the session manager made to the capture stream during the run")
    res.update({"scheme": name, "io": io or 0,
                "host_underruns": ev["run"].get("underruns", 0), "host_drops": ev["run"].get("drops", 0),
                "host_gaps": ev["run"].get("gaps", 0),
                "host_resets": delta.get("playback resets", 0) + delta.get("playback jumps", 0),
                "host_overflows": delta.get("playback overflows", 0) + delta.get("capture ovf", 0)})
    bad = [k for k in ("jumps", "glitches", "lost", "host_underruns", "host_drops", "host_gaps", "host_resets",
                       "host_overflows") if float(res.get(k, 0) or 0) > 0]
    res["verdict"] = "FAIL (no result)" if "latency_ms" not in res else ("clean" if not bad else "issues: " + ", ".join(bad))
    print(f"  => {res['verdict']}")
    return res


def analyzer(args):
    """xnu-sound-loop.c built in macOS, where loopback.py finds it: built again when the source changes"""
    here = os.path.dirname(os.path.abspath(__file__))
    files = ["xnu-sound-loop.c", "xnu-sound-loop.h"]
    h = hashlib.sha256(b"".join(open(os.path.join(here, f), "rb").read() for f in files)).hexdigest()[:12]
    d = f".cache/xnu-sound-loop/{h}"
    if subprocess.run(["ssh", "-o", "BatchMode=yes", args.guest, f"test -x {d}/xnu-sound-loop"],
                      capture_output=True).returncode:
        run(["ssh", "-o", "BatchMode=yes", args.guest, f"mkdir -p {d}"])
        run(["scp", "-q"] + [os.path.join(here, f) for f in files] + [f"{args.guest}:{d}/"])
        run(["ssh", "-o", "BatchMode=yes", args.guest,
             f"cd {d} && xcrun clang -O2 -Wall -Wextra -Werror -o xnu-sound-loop xnu-sound-loop.c"])
    return f"{d}/xnu-sound-loop"


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("-s", "--scheme", choices=["shm", "udp", "both"], default="both")
    p.add_argument("-t", "--time", type=int, default=60, help="seconds a run (default 60)")
    p.add_argument("-b", "--io", type=int, action="append", help="IO cycle size in frames; repeat for several")
    p.add_argument("--settle", type=float, default=15, help="seconds left out at the start (default 15)")
    p.add_argument("-a", "--amplitude", type=float, default=0.1, help="test signal level (default 0.1, -20 dBFS)")
    p.add_argument("--guest", default="kk@192.168.77.77")
    p.add_argument("--app", default="~/Applications/XnuSoundLoop.app")
    p.add_argument("--max-volume", type=float, default=0.30, help="the host's volume during the runs, at most")
    p.add_argument("--json", help="write the results here")
    args = p.parse_args()
    schemes = ["shm", "udp"] if args.scheme == "both" else [args.scheme]
    ios = args.io or [0]
    args.analyzer = analyzer(args)
    v0 = volume()
    results = []
    try:
        if v0 > args.max_volume:
            run(["wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", f"{args.max_volume:.2f}"])
            print(f"host volume {v0:.2f} -> {args.max_volume:.2f} for the runs")
            time.sleep(1)
        for io in ios:
            for name in schemes:
                r = one(args, name, io)
                if r:
                    results.append(r)
    finally:
        if v0 > args.max_volume:
            run(["wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", f"{v0:.2f}"], check=False)
            print(f"host volume back to {v0:.2f}")
    if results:
        cols = [("scheme", "scheme", "{}"), ("io", "io", "{}"), ("latency_ms", "latency ms", "{:.2f}"),
                ("latency_p99_ms", "p99", "{:.2f}"), ("jitter_ms", "jitter ms", "{:.3f}"),
                ("drift_ms_per_min", "drift ms/min", "{:+.3f}"), ("jumps", "jumps", "{}"), ("glitches", "glitches", "{}"),
                ("flutter_ppm", "flutter ppm", "{:.0f}"), ("wow_ppm", "wow ppm", "{:.0f}"),
                ("host_underruns", "underruns", "{}"), ("host_drops", "drops", "{}"), ("host_resets", "resets", "{}")]
        print()
        rows = [[h for _, h, _ in cols]]
        for r in results:
            row = []
            for k, _, f in cols:
                v = r.get(k, "-")
                try:
                    v = f.format(float(v) if f != "{}" else v)
                except (ValueError, TypeError):
                    v = str(v)
                row.append(v)
            rows.append(row)
        w = [max(len(r[i]) for r in rows) for i in range(len(cols))]
        for r in rows:
            print("  ".join(c.rjust(w[i]) for i, c in enumerate(r)))
    if args.json:
        with open(args.json, "w") as f:
            json.dump({"time": datetime.datetime.now().isoformat(), "seconds": args.time, "results": results}, f,
                      indent=1)
    sys.exit(0 if results and all(r["verdict"] == "clean" for r in results) else 1)


if __name__ == "__main__":
    main()
