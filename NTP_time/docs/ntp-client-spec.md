# Spec: own NTP client with delay compensation (NTP_time)

Status: **planned**. Implementation starts after RTC drift test 2 ends (2026-12-19). Do not flash before then.
Branch: `feature/ntp-client`. Tag `v1.3.0` after the hardware test passes.

## Why

The clock uses the ESP8266 core's lwIP SNTP client (`configTime(tz, "pool.ntp.org", "time.google.com")`). It has three problems.

1. **It sends one request per sync.** It asks server 0 once an hour and only uses server 1 if that request times out.
2. **It doesn't compensate for network delay.** The core's lwIP is precompiled with `SNTP_COMP_ROUNDTRIP 0` and `SNTP_CHECK_RESPONSE 0`, so the clock is set straight to the server's transmit timestamp. It always ends up behind by the one-way delay plus processing time.
   - Measured: the clock was −27 ms at the baseline (2026-12-08) and −108 ms at the start of test 2 (2026-12-14). The error is always negative, which is what an uncorrected one-way delay produces.
   - The RTC is written from this time, so the same error ends up in the RTC.
3. **It mixes a smearing and a non-smearing server.** `time.google.com` smears leap seconds over 24 h, and `pool.ntp.org` doesn't. Around a leap second they disagree by up to 0.5 s.

## Goal

- After a sync, the clock is within **±5 ms** of UTC, as measured by `tools/time_check.py`. Today it's −27 to −108 ms.
- The RTC is written from the corrected time, within ±5 ms of the second edge.
- Use only non-smearing servers.
- Keep `loop()` non-blocking. Nothing may wait on the network or DNS.

## Servers (non-smearing only)

| Name | Notes |
|---|---|
| `time.nist.gov` | Stratum 1, round-robin DNS. NIST asks clients not to query more than once every 4 s. It answers abuse with a KoD "RATE" or by dropping packets. |
| `time.cloudflare.com` | Anycast, no smearing. |
| `pool.ntp.org` | GeoDNS picks a nearby volunteer server. Pool servers must not smear. |

- Keep them as `const char* NTP_SERVERS[]` in the configuration block. **Never add `time.google.com`, `time.facebook.com` or any other smearing server.**
- Resolve each name once at the start of a sync round. All samples in that round go to that one IP, because round-robin DNS can return a different server each time.

## Algorithm

One **sync round** runs per hour, plus once on WiFi connect and on `POST /syncntp`.

1. **Resolve.** Resolve each server with lwIP's async `dns_gethostbyname()`. The callback only stores the IP and sets a flag. A server whose name doesn't resolve within 5 s is skipped for this round. `WiFi.hostByName()` is not allowed, because it blocks.
2. **Sample.** Send **4 requests to each server**.
   - Send to one server at most every 4 s (the NIST rule). Go round-robin across servers, so a packet goes out about every 1.4 s and the round takes about 14 s.
   - Each request is a 48-byte NTPv4 client packet (`LI=0, VN=4, Mode=3`). Put t1, the local send time, in the transmit timestamp field.
   - Send from a **separate `WiFiUDP` socket on an ephemeral local port**, not the server socket on UDP 123.
3. **Receive.** Poll the client socket in `loop()`. Take t4 with `gettimeofday()` as soon as `parsePacket()` returns. Accept a reply only if all of these are true:
   - It comes from the IP and port 123 that the request went to.
   - The origin timestamp matches the t1 that was sent. This rejects stale, duplicate and spoofed replies.
   - Mode is 4, version is 3 or 4, stratum is 1–15, and LI is not 3. LI values 1 and 2 are leap warnings and are fine.
   - The transmit timestamp is not zero, and t3 ≥ t2.
   - Root distance (root delay / 2 + root dispersion) is under 1 s.
   - The computed delay is ≥ 0 and < 1 s.
   - **Kiss-o'-Death** (stratum 0): if the refid is "RATE", "DENY" or "RSTR", stop using that server for 24 h. Log it once. Never retry it sooner.
   - A request with no reply after 2 s is lost. Don't resend it within the same 4 s slot.
4. **Per sample** (all times are 64-bit µs; t2 and t3 come from the reply):
   - offset θ = ((t2 − t1) + (t3 − t4)) / 2
   - delay δ = (t4 − t1) − (t3 − t2)
5. **Per server:** keep the sample with the **lowest delay**, as NTP's clock filter does. Low-delay samples have the least path asymmetry and `loop()` polling latency. A server needs at least 2 valid samples to take part.
6. **Pick the result (falseticker check):**
   - 3 servers valid: take the median of their offsets. Drop any server more than **50 ms** from the median. Of the rest, use the one with the lowest delay.
   - 2 servers valid: if they agree within 50 ms, use the one with the lower delay. If not, **the round fails**: log it and keep the current time.
     - Exception: if the clock has no time at all (`SRC_NONE`), use the lower-delay server anyway. Some time is better than none, and the next round can correct it.
   - 1 server valid: use it, and record that it was unconfirmed (`"confirmed": false` in `/ntp`).
   - 0 servers valid: the round fails.
7. **Apply:** read `gettimeofday()`, add θ (64-bit µs, normalize `tv_usec`), then `settimeofday()`.
   - Always step the clock; don't slew. The steps are tens of ms, and the display only shows whole seconds.
   - Then run the bookkeeping that `settimeofday_cb(fromSntp=true)` does today: `timeSynced = true`, `timeSource = SRC_NTP`, `lastNtpSyncMs`, `rtcWritePending`. Move it into one function, such as `onNtpSynced()`, and call it directly from there.
8. **Schedule:**
   - After a successful round, run the next one in 60 min.
   - After a failed round, retry in 1, 2, 4 and then 8 min, and after that every 15 min until a round succeeds.
   - On WiFi connect, start a round 2 s after getting an IP. A round in progress is dropped if WiFi disconnects or is turned off.

## Changes to existing code

- **Remove the lwIP SNTP client:**
  - Drop every `configTime(..., NTP_SERVER_1, NTP_SERVER_2)` call. Keep the timezone through `setTZ(currentTz.c_str())`, which already exists.
  - Remove `sntp_update_delay_MS_rfc_not_less_than_15000()`.
  - Call `sntp_stop()` once in `setup()` in case the core started it.
  - Remove the `fromSntp` branch of `settimeofday_cb`, or the whole callback if nothing else uses it.
- **`POST /syncntp`:** start a round now and return 202 `{"ok":true,"requested":true}`. If a round is already running, return 202 with `"running":true` and don't start a second one. Keep 409 for "WiFi not connected". If the last round started less than 30 s ago, return **429** with an error, to protect NIST's rate limit.
- **SNTP server on UDP 123** (`serviceNtpServer`): base the reply on the selected upstream server.
  - stratum = upstream stratum + 1, capped at 15. Today it's hard-coded to 2.
  - refid = the upstream server's IPv4 address. Today it comes from `sntp_getserver(0)`.
  - root delay = upstream root delay + δ. Today it's 0.
  - root dispersion = upstream root dispersion + δ/2 + 15 ppm × age. Today it's 10 ms + 15 ppm × age.
  - Keep the RTC case (stratum 3, "RTC") and the no-time case (LI 3, stratum 0, "INIT") as they are.
- **RTC write precision** (`serviceRtc`): today the RTC is written when `tv_usec < 20000`, or after a 1500 ms fallback, so it can lag by up to 20 ms. A DS3231 seconds-register write restarts its 1 Hz divider, so the moment of the write is when the RTC's second starts.
  - New rule: when `tv_usec ≥ 997000`, busy-wait until the next second boundary. This is bounded at **≤ 3 ms**, the only allowed wait. Then write `tv_sec` of the new second right away.
  - Keep the fallback, so the write never waits forever.
  - Measure how long the I2C write takes, about 1 ms at 100 kHz. If it's consistently over 1 ms, start the wait earlier by that amount.
- **Leave the RTC→system resync, `NTP_STALE_MS`, `TimeSource` and the boot path unchanged.**

## Pure logic in a header, tested on the PC

Put the packet parsing, θ/δ math, sample validation, per-server minimum-delay choice and the falseticker selection in **`include/ntp_select.h`**. It must be pure C++ with no Arduino headers, like `posix_tz.h`. Test it with g++ on the PC using a small test file (`tools/test_ntp_select.cpp`). Cases to cover:

- θ/δ with known timestamps, including t1 just before a second boundary, `tv_usec` carry, and the era/wrap behaviour of NTP seconds.
- The origin-timestamp mismatch, KoD RATE/DENY/RSTR, LI=3, stratum 0 and 16, t3 < t2, and a negative delay are all rejected.
- 3 servers with one 200 ms off: that server is dropped, and the lowest-delay survivor is chosen.
- 2 servers that disagree: the round fails, except when there is no time (`SRC_NONE`).
- 1 server: it is used, and marked unconfirmed.

## Observability

- **New `GET /ntp`** (REST, read-only, works on both interfaces). Example:
  ```json
  {"ok":true,"running":false,"last_sync_s":312,"next_sync_s":3288,"confirmed":true,
   "selected":{"name":"time.nist.gov","ip":"x.x.x.x","stratum":1,"offset_ms":-23.4,"delay_ms":41.2},
   "servers":[{"name":"time.nist.gov","ip":"x.x.x.x","stratum":1,"samples":4,"valid":4,
               "offset_ms":-23.4,"delay_ms":41.2,"status":"ok"}, ...],
   "rounds":{"ok":12,"failed":0},"kod_until_s":null}
  ```
  - A server's `status` is one of `ok`, `no_dns`, `no_reply`, `falseticker`, `kod_rate`, `kod_deny` or `too_few`.
  - `offset_ms` is the correction applied in the last round, so a value that stays around −25 ms over several rounds shows the remaining bias.
- **`GET /status` and `GET /time`:** keep `last_ntp_sync_s`. Add `"ntp_server": "<name of the selected server>"` to `/status`.
- **Serial:** one line per server and one result line per round. For example: `NTP: time.nist.gov 4/4 ok, best delay 41.2 ms, offset -23.4 ms` and `NTP: selected time.nist.gov, stepped -23.4 ms (3 servers, confirmed)`. Never print the SSID.
- **Swagger:** add `/ntp`, update `/syncntp` (429, `running`) and `/status` in `swagger/openapi.yaml`.

## Constraints

- No blocking calls: no `delay()`, `hostByName()` or busy-waits, except the ≤ 3 ms RTC write wait.
- Heap: the client state must stay under about 1 KB. Free heap is about 31 KB today; keep it above 25 KB.
- No requests while WiFi is off, or while only the hotspot is up.
- Send at most 12 packets per round and at most one per server every 4 s.
- Nothing about the user's network goes into logs, docs or commits.

## Acceptance tests (on hardware, after 2026-12-19)

1. **Build passes.** `tools/test_ntp_select.cpp` passes on the PC.
2. **Accuracy:** after a sync, run `python3 tools/time_check.py <clock> -n 20` 5 times over the LAN.
   - The SNTP and HTTP medians are within **±5 ms**. Compare this with the −27 ms baseline in `tests/test.md`.
   - The RTC median is within ±10 ms. It's limited by the ±15–20 ms resolution of the RTC check.
3. **Stability:** the result still holds after at least 3 hourly rounds. `GET /ntp` shows `confirmed: true` with three servers.
4. **Falseticker:** a debug build flag `-DNTP_DEBUG_SKEW_MS=200` adds 200 ms to one server's samples. That server is reported as `falseticker`, and the time stays correct. Remove the flag afterwards.
5. **WiFi off and on:** with WiFi off, no NTP packets are sent and the clock stays on the RTC. With WiFi on, a round starts within about 3 s and finishes within about 20 s.
6. **`/syncntp`:** returns 202 and starts a round. A second call during the round returns `running:true`. A call within 30 s of the last round's start returns 429.
7. **SNTP server:** `ntpdate -q` / `time_check` against the clock show stratum = upstream + 1 and the upstream IP as the refid.
8. **The hotspot still works.** With the hotspot open (AP_STA), rounds still run over the station interface.

## Docs to update afterwards

`README.md` (accuracy, servers), `code_explanation.md` (the NTP client section; also fix the stale `handleNotFound` excerpt), `swagger/openapi.yaml`, the `NTP_time` line in `CLAUDE.md`, and `tests/test.md` (a new baseline section measured with the new client).
