# Clock accuracy tests

Measured with `tools/time_check.py` (see README, "Checking accuracy"). Offset = clock minus
the PC, so a negative number means the clock is behind. The PC is NTP-synced with chrony and
stays within 0.1 ms of NTP time, so the PC's own error doesn't matter here.

- **SNTP**: an NTP query to the clock's server on UDP 123 (±2–3 ms). It only runs once the clock has joined the normal WiFi since boot.
- **HTTP**: `GET /time` (±8–12 ms).
- **RTC**: the moment the DS3231's second changes, timed by polling `GET /rtc` (±15–20 ms per run).

Hardware: DS3231 module, CR2032 backup cell with the module's charging diode removed. Firmware v1.2.0.

## Baseline: 2026-12-08 (WiFi on, NTP-synced, USB power)

These runs used the clock's LAN IP, with 5 runs of 10 samples each. Times are UTC. DS3231 at 25.25 °C, battery "ok".

| Run | Time (UTC) | SNTP median | HTTP median | RTC median (samples) |
|---|---|---|---|---|
| 1 | 19:33:11 | −26.5 ms | −28.6 ms | −3.3 ms (3) |
| 2 | 19:33:39 | −26.8 ms | −28.2 ms | −23.1 ms (4) |
| 3 | 19:34:04 | −27.5 ms | −29.2 ms | −23.1 ms (5) |
| 4 | 19:34:29 | −27.7 ms | −29.7 ms | −17.4 ms (6) |
| 5 | 19:34:56 | −28.2 ms | −30.2 ms | −2.4 ms (5) |
| **Average** | | **−27.3 ms** | **−29.2 ms** | **−13.9 ms** |

**RTC baseline: about −14 ms ± 16 ms.**
- The NTP-based offset slowly grew from −26.5 to −28.2 ms over 2 minutes. That is the ESP8266's own crystal drifting between the hourly NTP syncs, not the RTC.
- The RTC is rewritten at every NTP sync, so its starting offset is set by that write, which is accurate to within about ±20 ms.

Earlier runs on the same evening:

| Run | Path | SNTP | HTTP | RTC |
|---|---|---|---|---|
| A | setup hotspot (192.168.4.1) | −18.8 ms | −19.7 ms | −15.0 ms |
| B | LAN IP | −19.9 ms | −22.1 ms | −9.6 ms (spread −64 to +52 ms) |
| C | `esp8266clock.local` (orchestrator) | −11.0 ms | −12.2 ms | −17.9 ms |

## Test 1: RTC on the backup cell only (no power at all), 5 days

**Started:** 2026-12-08. The RTC was freshly written from NTP at 19:40:12 UTC, using `POST /syncntp` (2 s before 19:40:14 UTC). Then WiFi was turned off from the setup page at about 19:43 UTC, and USB was unplugged.

![Setup page at the start of test 1: WiFi off, time from the RTC, last NTP sync 2 min ago](rtc-test1-start-wifi-off-2026-12-08.png)

**Expected result.**
- The DS3231 is specified at ±2 ppm from 0 to 40 °C. Over 5 days (432,000 s) that is at most ±0.86 s.
- At a steady room temperature it usually drifts far less, around ±0.1–0.3 s.

**Steps.**
1. Start with WiFi connected, and wait for an NTP sync so the RTC has just been written. Check that `GET /time` shows `last_ntp_sync_s` under 60.
2. Open setup (hold FLASH for 3 s) and press **Turn WiFi off**. Note the time.
3. Unplug USB. The DS3231 now runs on the CR2032 alone.
4. After 5 days, plug USB back in. The clock boots from the RTC, with WiFi still off.
5. **Before turning WiFi on**, measure the RTC. Turning WiFi on syncs NTP, which overwrites the RTC and destroys the result.
   - Hold FLASH for 3 s, then join `esp8266clock-setup` from the PC. The password is on the display.
   - Run `python3 tools/time_check.py 192.168.4.1 -n 20` 5 times.
   - SNTP will say "no reply" because WiFi hasn't been on since boot. Use the HTTP and RTC rows. Right after boot both show the RTC's time, because the system clock was loaded from the RTC.
6. Record the results below. Then turn WiFi on again from the setup page.

| Run | Date / time (UTC) | HTTP median | RTC median | Notes |
|---|---|---|---|---|
| 1 | 2026-12-13 17:42:44 | −474.5 ms | −470.7 ms | DS3231 25.75 °C |
| 2 | 2026-12-13 17:43:10 | −474.1 ms | −471.4 ms | 25.5 °C |
| 3 | 2026-12-13 17:43:36 | −474.6 ms | −472.2 ms | 25.5 °C |
| 4 | 2026-12-13 17:44:03 | −475.0 ms | −473.6 ms | 25.5 °C |
| 5 | 2026-12-13 17:44:29 | −475.2 ms | −469.8 ms | 25.5 °C |
| **Average** | | **−474.7 ms** | **−471.5 ms** | |

Measured over the setup hotspot (192.168.4.1), 20 samples per run, about 2 min after boot. `GET /status` showed source `rtc`, no NTP sync since boot, and the RTC valid. The oscillator-stopped flag was clear, so the backup cell kept the DS3231 running for the whole test. Battery "ok". As expected, SNTP gave no reply.

Drift = average RTC offset − baseline (−14 ms) = **−458 ms over 4.92 days** (425,004 s, from 2026-12-08 19:40:12 to 2026-12-13 17:43:36 UTC), which is **−1.08 ppm**. The RTC runs slow.
- This is within the DS3231's ±2 ppm specification, but more than the ±0.1–0.3 s that is typical at a steady room temperature.
- The temperature while unpowered wasn't logged, so its effect is unknown.
- The uncertainty is about ±20 ms. That comes from the RTC write and the baseline, and is under 0.05 ppm.

To get ppm, divide the drift in seconds by the elapsed seconds and multiply by 10⁶.

## Test 2: RTC on USB power (VCC), WiFi off, 5 days

This is the same as test 1, except that USB stays plugged in.
- **During the test**, the clock runs from the RTC and re-reads it every hour, and the DS3231 runs from VCC.
- **When starting**, begin with a fresh NTP sync (step 1 above), then turn WiFi off.
- **After 5 days**, measure over the hotspot before turning WiFi on. Without a reboot the NTP server may still be running, but its time now comes from the RTC (stratum 3, reference "RTC"), so the SNTP row is also usable.

**Started:** 2026-12-14.
- WiFi was turned on from the setup page right after test 1. The RTC was rewritten from NTP at about 15:38:57 UTC.
- The starting offset, measured with `esp8266clock.local` (20 samples), was SNTP −107.9 ms, HTTP −109.4 ms and **RTC −108.4 ms**. The DS3231 was at 24.25 °C.
  - This is larger than test 1's −14 ms, probably because the first NTP sync after WiFi reconnects can be off by about 0.1 s.
  - **Use −108 ms as this test's baseline.**
- WiFi was turned off at about 15:43 UTC. The clock is on a USB charger, not connected to the PC. Check on 2026-12-19.

| Run | Date / time (UTC) | SNTP median | HTTP median | RTC median | Notes |
|---|---|---|---|---|---|
| 1 | | | | | |
| 2 | | | | | |
| 3 | | | | | |
| 4 | | | | | |
| 5 | | | | | |
| **Average** | | | | | |

Drift = average RTC offset − baseline (−108 ms) = ____ ms over ____ days, which is ____ ppm. Compare this with test 1 (−1.08 ppm): temperature and supply voltage both affect the DS3231's compensation.
