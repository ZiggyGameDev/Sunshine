#!/usr/bin/env python3
"""moonlight-fixed: find out why a stream lagged, froze, stopped taking input or disconnected,
from the host's Sunshine log and the client logs moonlight-fixed Moonlight sends here.

  python incident.py                      # incidents in the last 12 hours, newest last
  python incident.py --hours 48           # ...further back
  python incident.py last                 # timeline around the newest incident
  python incident.py at 21:42             # timeline around 21:42 today (30 s before, 15 s after)
  python incident.py at "2026-12-12 21:42:10" --before 120 --after 30
  python incident.py at 21:42 --all       # include every [stats] line, not just unusual ones

What counts as an incident:
  laptop  USER MARK (Ctrl+Alt+Shift+B in the stream), VIDEO GAP (no frames for 250 ms+),
          [stats] seconds with network frame loss, an RTT spike or a low frame rate,
          "Connection status update: 1" (poor connection), "Connection terminated: <code>",
          SLEEP/WAKE (the laptop slept mid-stream; the stream is dropped to reconnect),
          AUTO-RECONNECT (the stream dropped and the laptop is reconnecting in the window)
  host    CONTROL GAP (nothing from the laptop for 500 ms+: its input stalled),
          NvEnc encode timeouts and errors, slow NvEnc frames it waited out ("encode wait slow"),
          encoder device creation retries, Ping Timeout, CLIENT DISCONNECTED, RECONNECT (the
          laptop came back and replaced its old session), Sunshine restarts
  shown in the timeline but not incidents by themselves: VRAM: (GPU memory used/budget),
          BITRATE: (the laptop changed the bitrate mid-stream), laptop ABR: (why it did),
          WIFI: (laptop Wi-Fi streaming mode on/off), AUTO-RECONNECT: reconnected,
          DISPLAY: / failed display reverts, "Encoder reenumeration is required" (slow connect)

The laptop's clock is lined up with this PC's using the receiver's "#### host-clock" markers.
Standard library only.
"""
import argparse
import datetime as dt
import glob
import os
import re
import statistics
import sys

DEFAULT_CONFIG = r"C:\Program Files\Sunshine\config"

HOST_RE = re.compile(r"^\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3})\]: (\w+): (.*)$")
CLIENT_RE = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3}) - (.*)$")
CLIENT_OLD_RE = re.compile(r"^(\d\d):(\d\d):(\d\d) - (.*)$")  # elapsed-time format of older builds
MARKER_CLOCK_RE = re.compile(r"^#### host-clock (\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3})")
MARKER_CONN_RE = re.compile(r"^#### (\d{4}-\d\d-\d\d \d\d:\d\d:\d\d) (connected from .*|disconnected.*)$")
STATS_RE = re.compile(r"\[stats\] (.*)$")
FILE_START_RE = re.compile(r"(\d{8}-\d{6})-\d+\.log$")

TERMINATION = {
    0: "graceful (stream ended normally)",
    -100: "ML_ERROR_NO_VIDEO_TRAFFIC: no video reached the laptop (firewall/ports, or the host stopped sending)",
    -101: "ML_ERROR_NO_VIDEO_FRAME: video arrived too damaged to decode for too long (network can't keep up with the bitrate)",
    -102: "ML_ERROR_UNEXPECTED_EARLY_TERMINATION: the host ended the stream while starting",
    -103: "ML_ERROR_PROTECTED_CONTENT: host couldn't capture (DRM content, or the secure desktop/UAC)",
    -104: "ML_ERROR_FRAME_CONVERSION: fatal encoder error on the host",
    10060: "timed out: the laptop stopped hearing from the host (control stream timeout)",
    10054: "connection reset by the host",
    110: "timed out: the laptop stopped hearing from the host",
    138: "timed out: the laptop stopped hearing from the host",
    -1: "generic failure (see the lines just before it)",
}

FMT = "%Y-%m-%d %H:%M:%S.%f"


def parse_ts(s):
    return dt.datetime.strptime(s, FMT)


class Event:
    __slots__ = ("t", "side", "level", "text", "kind", "stats")

    def __init__(self, t, side, level, text, kind=None, stats=None):
        self.t, self.side, self.level, self.text, self.kind, self.stats = t, side, level, text, kind, stats


# ------------------------------------------------------------------ host ----

def read_host(config_dir):
    files = [os.path.join(config_dir, "sunshine.log")] + [
        os.path.join(config_dir, f"sunshine.log.{i}") for i in range(1, 10)]
    events = []
    for path in files:
        if not os.path.exists(path):
            continue
        last = None
        with open(path, encoding="utf-8", errors="replace") as f:
            for raw in f:
                line = raw.rstrip("\n")
                m = HOST_RE.match(line)
                if m:
                    last = Event(parse_ts(m.group(1)), "HOST", m.group(2), m.group(3))
                    classify_host(last)
                    events.append(last)
                elif last is not None and line.strip():
                    last.text += " | " + line.strip()
    events.sort(key=lambda e: e.t)
    return events


def classify_host(e):
    t = e.text
    if "CONTROL GAP" in t:
        e.kind = "control-gap"
    elif "encode wait slow" in t:
        e.kind = "encoder-slow"
    elif "Encoder device creation failed" in t:
        e.kind = "encoder-device"
    elif t.startswith("RECONNECT:"):
        e.kind = "reconnect"
    elif t.startswith("VRAM:"):
        e.kind = "vram"
    elif t.startswith("DISPLAY:") or "Failed to revert display device configuration" in t:
        e.kind = "display"
    elif "Encoder reenumeration is required" in t:
        e.kind = "encoder-probe"
    elif t.startswith("BITRATE:") or "Control: client asked for" in t:
        e.kind = "bitrate"
    elif "encode wait timeout" in t or "Could not encode video packet" in t or "NVENC returned empty packet" in t.upper():
        e.kind = "encoder"
    elif "Ping Timeout" in t:
        e.kind = "ping-timeout"
    elif "CLIENT DISCONNECTED" in t:
        e.kind = "host-disconnect"
    elif "CLIENT CONNECTED" in t or "New streaming session started" in t:
        e.kind = "host-connect"
    elif " version: " in t and "Sunshine" in t:
        e.kind = "host-start"
    elif e.level in ("Error", "Fatal") and "UPnP" not in t:
        e.kind = "host-error"


# ---------------------------------------------------------------- client ----

def read_client_file(path):
    """Events from one client log, plus the clock offset (host - client) worked out from markers."""
    events, samples = [], []
    last_client_t = None
    start = None
    m = FILE_START_RE.search(os.path.basename(path))
    if m:
        start = dt.datetime.strptime(m.group(1), "%Y%m%d-%H%M%S")
    last = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\n")
            if line.startswith("####"):
                mc = MARKER_CLOCK_RE.match(line)
                if mc:
                    if last_client_t is not None:
                        samples.append((parse_ts(mc.group(1)) - last_client_t).total_seconds())
                    continue
                mk = MARKER_CONN_RE.match(line)
                if mk:
                    events.append(Event(dt.datetime.strptime(mk.group(1), "%Y-%m-%d %H:%M:%S"),
                                        "LAPTOP", "Info", "[receiver] " + mk.group(2), "link", None))
                    events[-1].side = "LINK"
                continue
            m = CLIENT_RE.match(line)
            text = None
            if m:
                t = parse_ts(m.group(1))
                text = m.group(2)
            else:
                mo = CLIENT_OLD_RE.match(line)
                if mo and start:
                    t = start + dt.timedelta(hours=int(mo.group(1)), minutes=int(mo.group(2)), seconds=int(mo.group(3)))
                    text = mo.group(4)
            if text is None:
                if last is not None and line.strip():
                    last.text += " | " + line.strip()
                continue
            level = "Error" if (" Error" in text[:30] or "Critical" in text[:30]) else ("Warning" if "Warn" in text[:30] else "Info")
            last = Event(t, "LAPTOP", level, text)
            classify_client(last)
            events.append(last)
            last_client_t = t
    offset = 0.0
    if samples:
        # Lines reach the host 0-1 s after they're written; the smallest gaps are the truest
        samples.sort()
        offset = samples[max(0, len(samples) // 5 - 1)] if len(samples) >= 5 else samples[0]
    return events, offset, len(samples)


def classify_client(e):
    t = e.text
    if "=== USER MARK" in t:
        e.kind = "mark"
    elif "VIDEO GAP" in t:
        e.kind = "video-gap"
    elif "SLEEP/WAKE" in t:
        e.kind = "sleep"
    elif "UPDATE: new build ready" in t:
        e.kind = "update"
    elif "waiting out the network" in t:
        e.kind = "net-outage"
    elif "the game ended on the host" in t:
        e.kind = "game-ended"
    elif "AUTO-RECONNECT: reconnected" in t:
        e.kind = "client-reconnected"
    elif "AUTO-RECONNECT: in-window reconnect gave up" in t or "AUTO-RECONNECT: stream dropped" in t:
        e.kind = "client-reconnect"
    elif t.startswith("ABR:") or " ABR: " in t:
        e.kind = "abr"
    elif "WIFI:" in t:
        e.kind = "wifi"
    elif "Connection terminated" in t:
        e.kind = "terminated"
    elif "Connection status update: 1" in t:
        e.kind = "poor"
    elif "Connection status update: 0" in t:
        e.kind = "okay"
    else:
        m = STATS_RE.search(t)
        if m:
            stats = {}
            for kv in m.group(1).split():
                k, _, v = kv.partition("=")
                if k == "host_ms":
                    avg, _, mx = v.partition("/")
                    stats["host_ms"], stats["host_ms_max"] = float(avg), float(mx or 0)
                else:
                    try:
                        stats[k] = float(v)
                    except ValueError:
                        pass
            e.kind, e.stats = "stats", stats


def read_clients(config_dir, client_filter):
    root = os.path.join(config_dir, "client_logs")
    events, notes = [], []
    for path in sorted(glob.glob(os.path.join(root, "*", "*.log"))):
        client = os.path.basename(os.path.dirname(path))
        if client_filter and client_filter.lower() not in client.lower():
            continue
        evs, offset, n = read_client_file(path)
        if not evs:
            continue
        delta = dt.timedelta(seconds=offset)
        for e in evs:
            if e.side != "LINK":
                e.t += delta
        events.extend(evs)
        if n and abs(offset) > 0.3:
            notes.append(f"{client}: laptop clock is {-offset:+.1f} s from this PC (corrected)")
    events.sort(key=lambda e: e.t)
    return events, notes


# --------------------------------------------------------------- analysis ----

def flag_stats(events):
    """Mark [stats] seconds that stand out from their session's normal."""
    stats = [e for e in events if e.kind == "stats"]
    if not stats:
        return
    fps = statistics.median([e.stats.get("fps", 0) for e in stats]) or 1
    rtt = statistics.median([e.stats.get("rtt", 0) for e in stats])
    dec = statistics.median([e.stats.get("decode_ms", 0) for e in stats]) or 0.1
    for e in stats:
        s, why = e.stats, []
        if s.get("netdrop", 0) > 0:
            why.append(f"{int(s['netdrop'])} frames lost on the network")
        if s.get("pacerdrop", 0) > max(5, fps * 0.1):
            why.append(f"{int(s['pacerdrop'])} frames dropped by the laptop's pacer (display/decoder too slow)")
        if s.get("fps", fps) < fps * 0.7:
            why.append(f"fps {s['fps']:.0f} (normal {fps:.0f})")
        if s.get("rtt", 0) > max(rtt * 3, rtt + 30):
            why.append(f"rtt {s['rtt']:.0f} ms (normal {rtt:.0f})")
        if s.get("decode_ms", 0) > max(dec * 3, dec + 8):
            why.append(f"decode {s['decode_ms']:.1f} ms (normal {dec:.1f})")
        if s.get("host_ms_max", 0) > 50:
            why.append(f"host took up to {s['host_ms_max']:.0f} ms on a frame")
        if why:
            e.kind = "stats-bad"
            e.text = "; ".join(why) + "   <" + e.text.split("[stats] ", 1)[-1] + ">"


INCIDENT_KINDS = {"mark", "sleep", "video-gap", "terminated", "poor", "stats-bad", "control-gap", "encoder",
                  "encoder-slow", "encoder-device", "reconnect", "ping-timeout", "host-disconnect", "host-start",
                  "client-reconnect", "update", "net-outage"}
# Context lines: listed in a window's summary, never incidents by themselves
INFO_KINDS = {"vram", "bitrate", "abr", "wifi", "client-reconnected", "game-ended", "display", "encoder-probe"}


def describe(e):
    if e.kind == "terminated":
        m = re.search(r"Connection terminated: (-?\d+)", e.text)
        if m:
            code = int(m.group(1))
            return f"DISCONNECTED: code {code} = {TERMINATION.get(code, 'unknown code')}"
    if e.kind == "poor":
        return "Moonlight showed 'poor connection'"
    if e.kind == "host-start":
        return "Sunshine (re)started: " + e.text
    if e.kind == "encoder-slow":
        return "host encoder slow, waited again: " + e.text
    return e.text


def incidents(events):
    out = [e for e in events if e.kind in INCIDENT_KINDS]
    # graceful terminations aren't incidents
    return [e for e in out if not (e.kind == "terminated" and re.search(r"terminated: 0\b", e.text))]


def group(incs, gap=20):
    """Bunch incidents less than `gap` seconds apart."""
    groups = []
    for e in incs:
        if groups and (e.t - groups[-1][-1].t).total_seconds() <= gap:
            groups[-1].append(e)
        else:
            groups.append([e])
    return groups


def fmt_t(t):
    return t.strftime("%H:%M:%S.%f")[:-3]


def print_timeline(events, start, end, show_all):
    print(f"\n=== timeline {start:%Y-%m-%d %H:%M:%S} .. {end:%H:%M:%S} ===")
    shown = 0
    for e in events:
        if not (start <= e.t <= end):
            continue
        if e.kind == "stats" and not show_all:
            continue
        if not show_all and e.kind is None and (
                (e.side == "HOST" and "UPnP" in e.text) or (e.side == "LAPTOP" and e.text.startswith("FFmpeg:"))):
            continue
        tag = {"HOST": "HOST  ", "LAPTOP": "LAPTOP", "LINK": "LINK  "}[e.side]
        flag = "!!" if e.kind in INCIDENT_KINDS else "  "
        print(f"{fmt_t(e.t)} {tag} {flag} {describe(e)[:400]}")
        shown += 1
    if not shown:
        print("(nothing logged in this window)")


def summarize_window(events, start, end):
    inc = [e for e in incidents(events) if start <= e.t <= end]
    info = [e for e in events if e.kind in INFO_KINDS and start <= e.t <= end]
    if not inc and not info:
        print("\nNo incidents in this window.")
        return
    print("\n=== in this window ===")
    kinds = {}
    for e in inc + info:
        kinds.setdefault(e.kind, []).append(e)
    order = ["sleep", "terminated", "ping-timeout", "host-disconnect", "reconnect", "control-gap", "video-gap",
             "net-outage", "encoder", "encoder-device", "encoder-slow", "stats-bad", "poor", "mark", "host-start", "update", "client-reconnect", "client-reconnected", "game-ended", "vram", "bitrate", "abr", "wifi", "display", "encoder-probe"]
    names = {
        "sleep": "laptop slept mid-stream (dropped to reconnect)", "terminated": "laptop disconnected", "ping-timeout": "host gave up on the laptop (ping timeout)",
        "host-disconnect": "host saw the client disconnect", "control-gap": "laptop->host traffic stalled (input lag)",
        "video-gap": "video froze on the laptop", "encoder": "host encoder (NvEnc) timeouts/errors",
        "encoder-device": "host couldn't create the encoder device, retried (GPU memory?)",
        "encoder-slow": "host encoder slow, frame waited out (100-300 ms stall)",
        "reconnect": "laptop came back and replaced its stale session",
        "vram": "VRAM lines (GPU memory used / budget)", "bitrate": "bitrate changes asked by the laptop",
        "stats-bad": "unusual stream seconds", "poor": "'poor connection' warnings", "mark": "user marks",
        "host-start": "Sunshine restarts",
        "update": "Moonlight ended the stream to install an update",
        "client-reconnect": "laptop reconnecting in the stream window (or gave up to the reconnect page)",
        "client-reconnected": "laptop got the stream back in place",
        "net-outage": "network silent both ways; laptop waiting it out (network grace period)",
        "game-ended": "game exited on the host; laptop didn't reconnect",
        "abr": "laptop adaptive-bitrate changes (ABR:)", "wifi": "laptop Wi-Fi streaming mode (WIFI:)",
        "display": "host display-settings revert failed or saved settings dropped (DISPLAY:)",
        "encoder-probe": "host re-probed every encoder before the stream (~3.5 s of connect time)",
    }
    for k in order:
        if k in kinds:
            print(f"  {names[k]}: {len(kinds[k])}  (first {fmt_t(kinds[k][0].t)})")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", nargs="?", default="summary", choices=["summary", "last", "at"])
    ap.add_argument("when", nargs="?", help="for 'at': HH:MM[:SS] today, or 'YYYY-MM-DD HH:MM[:SS]'")
    ap.add_argument("--hours", type=float, default=12, help="summary: how far back (default 12)")
    ap.add_argument("--before", type=float, default=30, help="seconds before (default 30)")
    ap.add_argument("--after", type=float, default=15, help="seconds after (default 15)")
    ap.add_argument("--all", action="store_true", help="show every line, including normal [stats]")
    ap.add_argument("--client", help="only client logs whose name contains this")
    ap.add_argument("--config", default=DEFAULT_CONFIG, help="Sunshine config folder")
    a = ap.parse_args()

    host = read_host(a.config)
    clients, notes = read_clients(a.config, a.client)
    events = sorted(host + clients, key=lambda e: e.t)
    flag_stats(clients)
    for n in notes:
        print("note:", n)
    if not clients:
        print("note: no client logs yet (is moonlight-fixed installed on the laptop and streaming to this PC?)")

    if a.mode == "summary":
        since = dt.datetime.now() - dt.timedelta(hours=a.hours)
        groups = group([e for e in incidents(events) if e.t >= since])
        print(f"=== incidents since {since:%Y-%m-%d %H:%M} ({len(groups)}) ===")
        for g in groups:
            kinds = sorted({e.kind for e in g})
            first = g[0]
            worst = next((e for e in g if e.kind in ("sleep", "terminated", "mark", "ping-timeout")), first)
            print(f"{g[0].t:%Y-%m-%d %H:%M:%S}  [{', '.join(kinds)}] x{len(g)}  {describe(worst)[:160]}")
        if groups:
            print(f"\nDrill in with:  python incident.py at \"{groups[-1][0].t:%Y-%m-%d %H:%M:%S}\"")
        return

    if a.mode == "last":
        inc = incidents(events)
        if not inc:
            print("No incidents found.")
            return
        g = group(inc)[-1]
        center_start, center_end = g[0].t, g[-1].t
    else:
        if not a.when:
            ap.error("'at' needs a time")
        w = a.when.strip()
        for f in ("%Y-%m-%d %H:%M:%S", "%Y-%m-%d %H:%M", "%H:%M:%S", "%H:%M"):
            try:
                t = dt.datetime.strptime(w, f)
                break
            except ValueError:
                t = None
        if t is None:
            ap.error(f"can't read time {w!r}")
        if t.year == 1900:
            t = dt.datetime.combine(dt.date.today(), t.time())
        center_start = center_end = t

    start = center_start - dt.timedelta(seconds=a.before)
    end = center_end + dt.timedelta(seconds=a.after)
    print_timeline(events, start, end, a.all)
    summarize_window(events, start, end)


if __name__ == "__main__":
    try:
        main()
    except BrokenPipeError:
        pass
    except PermissionError as ex:
        sys.exit(f"Can't read {ex.filename}: run from an account that can read the Sunshine config folder")
