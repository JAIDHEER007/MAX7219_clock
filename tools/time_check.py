#!/usr/bin/env python3
"""Compare the clock's time with this computer's clock (python3 stdlib only).

Usage:
  python3 tools/time_check.py                      # esp8266clock.local, normal WiFi
  python3 tools/time_check.py 192.168.4.1          # over the setup hotspot
  python3 tools/time_check.py esp8266clock.local -n 20

Three measurements (positive offset = the clock is AHEAD of this computer):
  1. SNTP  - an NTP query to the clock's server on UDP 123. Most precise: the standard
             NTP formula removes the network delay. Needs the clock to have been on the
             normal WiFi at least once since boot (that's when the server starts).
  2. HTTP  - GET /time "unix_ms" against the midpoint of the request's round trip.
             Error up to +/- half the round trip.
  3. RTC   - GET /rtc only reports whole seconds, so the script polls it until the
             second changes and times that edge. Error about +/- half the poll gap.
The result is only as good as this computer's clock: keep it NTP-synced (chrony,
systemd-timesyncd). On Linux with chrony the script prints its offset too.
"""
import argparse
import http.client
import json
import socket
import statistics
import struct
import subprocess
import time

NTP_EPOCH = 2208988800  # seconds between 1900 and 1970


def ms(x):
    return f"{x * 1000:+8.1f} ms"


def summary(name, offsets, errors):
    if not offsets:
        print(f"{name:5}  no samples")
        return
    print(f"{name:5}  median {ms(statistics.median(offsets))}   "
          f"min {ms(min(offsets))}   max {ms(max(offsets))}   "
          f"(+/- {statistics.median(errors) * 1000:.1f} ms, {len(offsets)} samples)")


def http_get(ip, path):
    """Returns (t_send, t_recv, json) using this computer's clock."""
    conn = http.client.HTTPConnection(ip, 80, timeout=3)
    t1 = time.time()
    conn.request("GET", path)
    body = conn.getresponse().read()
    t4 = time.time()
    conn.close()
    return t1, t4, json.loads(body)


def sntp(ip, n):
    offsets, errors, info = [], [], ""
    for _ in range(n):
        pkt = bytearray(48)
        pkt[0] = (4 << 3) | 3  # version 4, client
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.settimeout(2)
        t1 = time.time()
        pkt[40:48] = struct.pack("!II", int(t1) + NTP_EPOCH, int((t1 % 1) * 2**32))
        try:
            sock.sendto(pkt, (ip, 123))
            r, _ = sock.recvfrom(512)
        except OSError:
            return offsets, errors, "no reply on UDP 123 (server starts once the clock joins the normal WiFi)"
        finally:
            sock.close()
        t4 = time.time()
        ts = lambda b: struct.unpack("!I", b[:4])[0] - NTP_EPOCH + struct.unpack("!I", b[4:8])[0] / 2**32
        t2, t3 = ts(r[32:40]), ts(r[40:48])
        li, stratum = r[0] >> 6, r[1]
        if li == 3:
            return offsets, errors, "clock answered 'not synchronised' (no valid time)"
        refid = r[12:16]
        ref = refid.decode("ascii", "replace").strip("\0") if stratum >= 3 and refid[:3] == b"RTC" \
            else ".".join(map(str, refid))
        info = f"stratum {stratum}, reference {ref}"
        offsets.append(((t2 - t1) + (t3 - t4)) / 2)
        errors.append(((t4 - t1) - (t3 - t2)) / 2)
        time.sleep(0.2)
    return offsets, errors, info


def http_time(ip, n):
    offsets, errors, source = [], [], ""
    for _ in range(n):
        t1, t4, d = http_get(ip, "/time")
        if not d.get("ok"):
            return offsets, errors, d.get("error", "no valid time")
        source = d.get("source", "")
        offsets.append(d["unix_ms"] / 1000 - (t1 + t4) / 2)
        errors.append((t4 - t1) / 2)
        time.sleep(0.2)
    return offsets, errors, f"time source: {source}"


def rtc_edges(ip, n):
    """Polls /rtc and times each change of the RTC's second."""
    offsets, errors = [], []
    t1, t4, d = http_get(ip, "/rtc")
    if not d.get("ok") or not d.get("valid"):
        return offsets, errors, d.get("error", "RTC time not valid")
    prev_mid, prev_unix = (t1 + t4) / 2, d["unix"]
    deadline = time.time() + n * 1.5 + 3
    while len(offsets) < n and time.time() < deadline:
        t1, t4, d = http_get(ip, "/rtc")
        mid = (t1 + t4) / 2
        if d.get("unix") is None:
            break
        # The RTC ticked between the two reads. Skip edges caught over a slow request
        # (gap > 150 ms): the timing would be too vague to mean anything.
        if d["unix"] == prev_unix + 1 and mid - prev_mid <= 0.15:
            edge = (prev_mid + mid) / 2          # best estimate of the tick on our clock
            offsets.append(d["unix"] - edge)     # RTC says unix:00.000 at that moment
            errors.append((mid - prev_mid) / 2)
        prev_mid, prev_unix = mid, d["unix"]
    return offsets, errors, f"DS3231 at {d.get('temperature_c', '?')} °C, battery {d.get('battery', {}).get('status', '?')}"


def pc_clock():
    try:
        out = subprocess.run(["chronyc", "tracking"], capture_output=True, text=True, timeout=3).stdout
        for line in out.splitlines():
            if line.startswith("System time"):
                return "this computer (chrony): " + line.split(":", 1)[1].strip()
    except (OSError, subprocess.SubprocessError):
        pass
    return "this computer: sync state unknown (chrony not found) - make sure it is NTP-synced"


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("host", nargs="?", default="esp8266clock.local")
    ap.add_argument("-n", type=int, default=10, help="samples per method (default 10)")
    args = ap.parse_args()
    ip = socket.gethostbyname(args.host)   # resolve once: mDNS lookups per request add delay
    print(f"clock: {args.host} ({ip})")
    print(pc_clock())
    print("offset = clock minus this computer (positive = clock ahead)\n")
    for name, fn in (("SNTP", sntp), ("HTTP", http_time), ("RTC", rtc_edges)):
        try:
            offsets, errors, info = fn(ip, args.n)
        except (OSError, http.client.HTTPException, ValueError, KeyError) as e:
            offsets, errors, info = [], [], f"failed: {e}"
        summary(name, offsets, errors)
        if info:
            print(f"       {info}")


if __name__ == "__main__":
    main()
