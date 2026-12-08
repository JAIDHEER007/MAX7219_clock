# NTP_time

ESP8266 clock on a MAX7219 4x 8x8 LED matrix. It connects to WiFi, gets UTC
from NTP (`pool.ntp.org`, `time.google.com`), and shows local time as HHMM.
It also has a seconds mode that shows HH MM SS, switched with `POST /setformat`.
The timezone (an IANA zone name such as `Asia/Kolkata`, or a POSIX string), the display format and the brightness are set over a REST API and saved to flash.
A DS3231 real-time clock (RTC) keeps UTC across power cuts, so the clock shows the
time about a second after power-on, before WiFi is up. See [Real-time clock](#real-time-clock-ds3231).
The device also answers NTP requests on UDP port 123, so other devices on your
network can use it as a time source (see [NTP server](#ntp-server)).
WiFi can be set without re-flashing: hold the FLASH button for 3 seconds to open a
setup hotspot with a small setup page (see [Setup hotspot](#setup-hotspot)).
The API has `GET /ping`, a liveness check that returns uptime, sync state, time source,
timezone, display format, brightness and local time, plus `GET /time`, `GET /rtc`
and `GET /status`, `GET /tzlist` (the zone list), and `POST /testfont`, a 20 second font test. On your home network the
device has no web page: the REST API is the interface. The setup page exists only on the
setup hotspot. See [REST API](#rest-api) below.

## Setup

There are two ways to give the device its WiFi network.

- **Setup hotspot (no re-flash):** hold the FLASH button for 3 seconds and join the
  hotspot. See [Setup hotspot](#setup-hotspot).
- **`include/secrets.h` (defaults):** copy `include/secrets.example.h` to
  `include/secrets.h` (git-ignored) and fill in `WIFI_SSID` and `WIFI_PASSWORD`.
  These are the defaults for a fresh flash. The network saved from the setup page
  lives in `/wifi.json` on the device, and it overrides `secrets.h`. The `secrets.h`
  values are used only when `/wifi.json` is missing.

## Build, upload, monitor

```sh
~/.platformio/penv/bin/pio run -d NTP_time            # build
~/.platformio/penv/bin/pio run -d NTP_time -t upload  # upload
~/.platformio/penv/bin/pio device monitor -d NTP_time  # serial monitor, 115200 baud
```

Run these from the repo root. The monitor reads its baud rate from
`platformio.ini` and needs an interactive terminal; press Ctrl+C to quit.

## Updating the timezone list

The zone list on the setup page is built from the PC's tzdata. When the timezone rules
change (for example after a tzdata update on the PC), regenerate the list and re-flash.
Run these from the repo root:

```sh
python3 tools/gen_tz_list.py                          # rewrites NTP_time/include/tz_list.h
~/.platformio/penv/bin/pio run -d NTP_time -t upload  # firmware upload; saved settings stay
```

The generator needs `/usr/share/zoneinfo` (Linux tzdata) and `g++`. It checks every POSIX
string with the firmware's own validator and stops if one is rejected. The current list is
tzdata 2026f, with 419 zones (5822 bytes gzipped). Do not use `-t uploadfs` for this: it
erases the saved settings. See [code_explanation.md](code_explanation.md#319-the-timezone-list-includetz_listh)
for how the list is built.

## Display status

The matrix shows a static status word, a FLASH countdown, a scrolling WiFi or setup
message, or the clock. A scrolling message takes the whole display until it finishes.
Then the clock or a status word comes back.

### Static status words

| Display        | When it shows                                                                                   | Meaning                                                                 |
|----------------|-------------------------------------------------------------------------------------------------|-------------------------------------------------------------------------|
| `WIFI?`        | Fallback only. Normally the no-WiFi message scrolls instead.                                    | No WiFi network saved and no default in `include/secrets.h`             |
| `WIFI`         | WiFi not connected and no valid time yet (no RTC time, no NTP sync). Stays until a failure message replaces it | Connecting to WiFi                                                      |
| `NTP`          | WiFi connected, but no valid time yet (no RTC time, no NTP sync)                                | Waiting for the first time sync                                         |
| `OFF`          | WiFi is turned off and there is no valid time yet                                               | The clock runs from the RTC once it has a time (see [WiFi off and on](#wifi-off-and-on)) |
| `1430`         | Time synced, HHMM format (default)                                                              | Local time in 24 hour HHMM format                                       |
| `14 30 05`     | Time synced, seconds mode (`POST /setformat` with `"seconds":true`)                             | Local time as HH MM SS, in a narrow font with no colon                  |

### FLASH countdown

Holding the FLASH button shows a countdown on the matrix after about 0.3 s. It reads
`AP 3`, `AP 2`, `AP 1` while the hotspot is closed, and `OFF 3`, `OFF 2`, `OFF 1` while
it is open. At 3 seconds the hotspot toggles. Releasing the button early restores the
display. See [FLASH button](#flash-button).

### Scrolling messages

| Message (exact text)                                                           | When it scrolls                                                                                  | How often                                                                 |
|--------------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------|---------------------------------------------------------------------------|
| `WiFi connected!  IP <ip>  or esp8266clock.local`                              | When the connection comes up, after boot or after a reconnect. `<ip>` is the device's IP address. | Once                                                                      |
| `WiFi failed: network <SSID> not found - check SSID (2.4 GHz only) - hold FLASH 3 s for setup` | Right away when the router is not seen. `<SSID>` is the saved network name.                  | With no valid time: repeats until the device connects. With a valid time: once, then every 60 s. |
| `WiFi failed: wrong password - hold FLASH 3 s for setup`                       | Right away when the router rejects the password.                                                 | With no valid time: repeats until the device connects. With a valid time: once, then every 60 s. |
| `WiFi failed - hold FLASH 3 s for setup`                                       | 30 s after the first connection attempt starts, or right away on `connect failed`.               | With no valid time: repeats until the device connects. With a valid time: once, then every 60 s. |
| `WiFi lost - reconnecting... - hold FLASH 3 s for setup`                       | When a connection that was up drops.                                                             | Once, then every 60 s while the clock keeps running. With no valid time, it repeats until the device reconnects. |
| `No WiFi set - hold FLASH 3 s for setup`                                       | No WiFi network is saved (no `/wifi.json` and an empty `secrets.h`).                             | With no valid time: repeats. With a valid time: once, then every 60 s.    |
| `WiFi off  -  No time: RTC not set - hold FLASH 3 s for setup`                 | WiFi is turned off and there is no valid time. The `RTC not found` wording applies when the module is not detected. | Repeats while there is no time. Not shown once the clock has a time.     |
| `Setup: join WiFi esp8266clock-setup  password <8 digits>  then open http://192.168.4.1` | While the setup hotspot is open. `<8 digits>` is the hotspot password for this opening.   | Repeats for as long as the hotspot is open, scrolling more slowly than the other messages. |

Notes:

- The failure messages appear only before the first successful connection.
  After that, a drop shows the lost message.
- When there is no valid time, the failure and no-WiFi messages end with the
  reason the clock has no time: `  -  No time: RTC not set` (the RTC is found but its
  time is not valid) or `  -  No time: RTC not found` (the module is not detected).
  Once the clock is running from the RTC, these messages no longer carry that suffix.
- The SSID appears in the `network <SSID> not found` message. The station password is
  never shown on the display or in the serial monitor. The setup hotspot password is
  shown on the display, as described in [Setup hotspot](#setup-hotspot).
- With a valid RTC time, the clock appears about a second after power-on, before
  WiFi connects. Scroll messages still play when WiFi comes up.
- Without a valid RTC time, the display goes `WIFI`, then the connected message
  with the IP, then `NTP`, then the time. The time usually appears a few seconds
  after power-on.
- A WiFi reconnect shows the lost message while the link is down, then the
  connected message, and triggers a fresh sync right away.

> **Tip:** The connected message shows the device's IP address. If
> `esp8266clock.local` does not resolve on your computer, read the IP from the
> scroll and use it in place of the name.

The display format is saved on the device, so it survives reboots. See [REST API](#rest-api) to change it.

## Setup hotspot

The setup hotspot is a WiFi network the device opens for configuration. From a phone
or computer you can set the home WiFi network, the timezone, the brightness and the
WiFi power, and you can sync NTP. The hotspot is only for setup. The normal REST API
keeps working on your home network while it is open.

### Open and close

- **Open:** hold the FLASH button (GPIO0, labelled D3 on the board) for 3 seconds while
  the clock is running. The display counts `AP 3`, `AP 2`, `AP 1`, and the hotspot
  opens at 3 seconds.
- **Close:** hold FLASH for 3 seconds again while the hotspot is open. The display
  counts `OFF 3`, `OFF 2`, `OFF 1`, and the hotspot closes.
- Releasing FLASH before 3 seconds restores the display and changes nothing.
- The hotspot also closes when no device has been connected to it for 10 minutes, and
  from the **Close setup** button on the page.
- **Opens by itself** once per boot, but only while WiFi is on and only in these two
  cases: no WiFi network is saved (it opens at once), or the first connection has not
  succeeded within 120 seconds. It never opens by itself while WiFi is off.
- **Never hold FLASH while pressing RESET.** That combination starts the ESP8266
  bootloader instead of the clock. Press RESET on its own, with FLASH released.

### What the display shows

While the hotspot is open, the matrix scrolls the setup message in a loop:

```
Setup: join WiFi esp8266clock-setup  password 12345678  then open http://192.168.4.1
```

The hotspot name is `esp8266clock-setup`. It uses WPA2 with a new random 8-digit
password each time it opens. The password is shown only on the matrix, and it is also
printed in the serial log when the hotspot opens. Each opening gets a new password, so
the old one stops working.

### Join from a phone or computer

1. Join the WiFi network `esp8266clock-setup`. Enter the 8-digit password from the display.
2. Most phones open the setup page by themselves once they join (captive portal).
   If not, open **http://192.168.4.1** in a browser.

The hotspot has no internet access, so the phone may warn that the network has no
internet. Stay on it. The clock answers every name with its own address, and the OS
connectivity-check URLs redirect to the setup page.

### The setup page

The page is one small page, about 8 KB, with no frameworks and no external resources.
It has no animations, works on a narrow phone screen, and follows the phone's dark mode.
It refreshes its status every 5 seconds.

| Section        | What it does |
|----------------|--------------|
| Status         | Current time and its source, last NTP sync, RTC state and battery check, WiFi state (`connected`, `connecting`, `not_found`, `wrong_password`, `failed`, `idle` or `off`), IP and signal when connected, hotspot clients and the time left before the hotspot closes. |
| WiFi network   | **Scan** lists the networks the clock can see, strongest first. Choosing one fills in the SSID box. The SSID and Password boxes start empty. An empty password means an open network. **Save & connect** sends the typed password to the device, which never shows it back. |
| WiFi power     | **Turn WiFi off** turns the radio off. The clock then runs from the RTC. To turn WiFi back on, hold FLASH to open the hotspot and use this section again. |
| Time           | A zone picker. A filter box matches the city, the zone name or the offset (for example `Kolkata`, `Asia/Kolkata` or `UTC+05:30`). The dropdown is grouped by region, with labels such as `Kolkata — UTC+05:30` (` DST` for zones with daylight saving time). **Custom POSIX string...** shows a box for a POSIX string instead, such as `CET-1CEST,M3.5.0,M10.5.0/3`. **Save timezone** saves the choice, **Reset to UTC** clears it, and **Show seconds** sets the format. **Sync NTP now** asks NTP for a new time and waits for the reply. Sync needs WiFi to be connected. The page selects the saved zone when it opens. |
| Display        | Brightness slider, 0 to 15. Above 4 may need a 5 V 2 A supply. |
| Close setup    | Closes the hotspot. |

The zone list is built into the firmware (`include/tz_list.h`), so the page works on the
hotspot without internet access. Saving a zone stores its name and its POSIX string together.
The clock runs on the POSIX string. The name is only a label. A custom POSIX string has no name.

### Saving a network

- **Save & connect** saves the network and tries it straight away. The hotspot stays
  up during the attempt, so the page keeps working.
- The Status section then shows the result: `connected` with the new IP, or `failed`,
  `not_found` or `wrong_password`.
- After a definitive failure, or after 30 seconds, the clock stops trying. This keeps
  the hotspot stable, because a failing WiFi client keeps switching channels and drops
  the phones connected to the hotspot.
- Saving a network also turns WiFi on, if it was off.
- The hotspot stays open after a successful connection. Close it with the button, with
  FLASH, or let it time out.

### WiFi off and on

- **Off:** the WiFi radio is switched off and the clock stops sending WiFi messages.
  The clock is set from the RTC at once, so it keeps the time if the RTC is valid. If
  there is no valid time, the matrix shows `OFF`, then the scrolling `WiFi off` message.
  The NTP server and mDNS stop being reachable until WiFi is on again.
- **On:** use the setup hotspot (hold FLASH 3 s), then **Turn WiFi on** on the page, or
  save a network. The clock then connects as usual.

### Security notes

- The hotspot password is random, 8 digits, and new each time the hotspot opens. It is
  shown on the matrix and printed in the serial log. Anyone who can see the matrix can
  join while the hotspot is open, so close it when you finish.
- The setup endpoints (`GET /`, `GET /setupstate`, `GET /scan`, `POST /setwifi`,
  `POST /wifipower`, `POST /closesetup`) work only on the hotspot. On the home network they
  return 404 for `/` and 403 for the others.
- The WiFi password is write-only. No endpoint returns the saved SSID or password, and
  the status and scan responses do not include them. The saved values live in
  `/wifi.json` on the device's flash.
- The API has no authentication. Keep the device on your local network and do not
  port-forward it.

## Real-time clock (DS3231)

A DS3231 RTC module on the I2C bus (SDA = D2, SCL = D1, see [WIRING.md](WIRING.md))
keeps the time while the board has no power. It stores UTC. The timezone is
applied only to the display.

### How the clock uses the RTC

- **Boot:** if the RTC is valid, the system clock is set from it during `setup()`,
  before WiFi starts. The matrix shows the time within about a second of power-on.
  The time source is `rtc`.
- **Valid RTC means** the oscillator never stopped (no lost power flag) and the year
  is 2025 to 2099. Anything else counts as "RTC not set".
- **Every NTP sync** (the first one after boot, then every hour) writes the RTC.
  The write happens just after a second boundary, so the RTC is off by well under
  a second. The time source becomes `ntp`.
- **While NTP is unavailable** (never synced, or the last sync is more than 2 hours
  old), the system clock is re-read from the RTC every hour. The time source becomes
  `rtc`. The first re-read happens one hour after boot.
- **RTC not found:** the module is not detected on the I2C bus. The clock works
  NTP-only, and the messages say `RTC not found`.
- **RTC not set:** the RTC is found, but its time is not valid. The clock waits
  for NTP.

| Situation | What the clock does | Matrix |
|-----------|---------------------|--------|
| Valid RTC, WiFi down | Runs from the RTC (source `rtc`) | WiFi failure message once, then every 60 s |
| Valid RTC, WiFi up | Runs from the RTC at boot, then NTP takes over and writes the RTC | Connected message, then the time |
| RTC not set, WiFi down | No time | Failure message repeats with `  -  No time: RTC not set` |
| RTC not set, WiFi up | No time until the first NTP sync, then NTP (source `ntp`) | `NTP` until the first sync, then the time |
| RTC not found | NTP only | Same as without an RTC; messages end with `  -  No time: RTC not found` when there is no time |
| WiFi off, valid RTC | Runs from the RTC (source `rtc`) | The time, no WiFi messages |

### Battery

The DS3231 runs from a CR2032 coin cell when the board is unpowered. The cell
is not rechargeable, and the module's charging diode was removed (see
[WIRING.md](WIRING.md)).

The DS3231 cannot measure its own battery voltage. `GET /rtc` reports `battery.status`:

- `ok`: the oscillator kept running since the last power-up.
- `check`: the oscillator stopped while the board had no power. The cause may be a
  dead, missing or new cell. The firmware does not load the RTC time at boot in this
  case, so the clock waits for NTP. The `check` status stays until reboot, even after
  NTP sets the time.

### Testing the "RTC not set" path

To test the no-time messages, build with the test flag. It writes 2000-01-01 to the
RTC at every boot:

```sh
PLATFORMIO_BUILD_FLAGS=-DRTC_TEST_CLEAR ~/.platformio/penv/bin/pio run -d NTP_time -t upload
```

Upload a normal build afterwards. Never put this flag in `platformio.ini`.

## WiFi troubleshooting

While the device is not connected, the serial monitor prints
`WiFi not connected: <reason> (status N)` every 5 seconds. The matrix shows a
matching scrolling message as well (see [Display status](#display-status)).
The failure messages cover the same reasons: `network <SSID> not found` for
`SSID not found`, `wrong password` for `wrong password`, and the generic
`WiFi failed` message for `connect failed` and for a connection that does not
come up in time. After a drop, the matrix shows `WiFi lost`.

The reason comes from the firmware's status mapping, so match the text below:

| Reason printed                              | Meaning                                  | What to do                                                                 |
|---------------------------------------------|------------------------------------------|----------------------------------------------------------------------------|
| `SSID not found (check name/case, must be 2.4 GHz)` | The router's name is not visible to the ESP8266 | Check the network name on the setup page (**Scan** lists what the clock sees). Make sure the network broadcasts on 2.4 GHz. |
| `wrong password`                            | The router rejected the password         | Enter the password again on the setup page (hold FLASH 3 s to open it). |
| `connect failed`                            | The association did not complete         | Move closer to the router, check that it is not blocking new devices, then wait for the retry. |
| `connection lost`                           | The link dropped after it was up         | Usually temporary. The device retries on its own. Check router signal and stability. |
| `disconnected / still trying`               | Not connected yet, and the device is retrying | Wait a little longer. If it persists, check the rows above.           |
| `idle`                                      | WiFi is starting up                      | Wait a few seconds.                                                        |

Things to check first:

- **SSIDs are case-sensitive.** `myhome` and `MyHome` are different networks.
  Copy the exact name. On Linux, list the networks you can see with:

  ```sh
  nmcli -f SSID,FREQ dev wifi list
  ```

- **The ESP8266 only supports 2.4 GHz.** Dual-band routers work if they broadcast
  the same name on 2.4 GHz. A 5 GHz-only network will not work.

- **If `esp8266clock.local` does not resolve but WiFi is connected,** the mDNS
  name service is missing on your computer. On Linux, install `avahi-daemon` and
  `libnss-mdns` (on Debian or Ubuntu: `sudo apt install avahi-daemon libnss-mdns`).
  Otherwise, use the IP address from the serial monitor (`WiFi connected, IP ...`)
  or from the connected message on the matrix.

- **Intermittent `Could not resolve host` for `esp8266clock.local`** (for example
  `curl: (6) Could not resolve host`) was caused by WiFi modem sleep. In that mode
  the ESP8266 misses multicast packets, and mDNS relies on those. The firmware now
  turns modem sleep off (`WiFi.setSleepMode(WIFI_NONE_SLEEP)`), which fixes it. The
  radio uses a little more current, which does not matter on USB power. If the
  error still happens, use the IP address printed at boot, or check the name
  resolution with `avahi-resolve -n esp8266clock.local`.

## REST API

The API reference is a local Swagger UI in the `swagger/` folder. It lists every
endpoint with its request body and responses, and you can send requests from it.
On the home network the device has no web page. The setup page exists only on the
setup hotspot (see [Setup hotspot](#setup-hotspot)).

### Open the Swagger UI

From the repo root:

```sh
cd NTP_time/swagger
./serve.sh          # serves on port 8099
```

Then open http://127.0.0.1:8099 in a browser. To use another port, pass it as an
argument, for example `./serve.sh 9000`. The default is 8099 because port 8080 is
used by another local service on the PC.

1. In the server selector, set the `host` field to `esp8266clock.local`. If the name
   does not resolve on your PC, use the device IP instead. The IP is on the serial
   monitor (`WiFi connected, IP ...`) and scrolls on the matrix.
2. Choose an endpoint, click **Try it out**, edit the body, then click **Execute**.

The device sends CORS headers (`Access-Control-Allow-Origin: *`, and an answer to the
browser's `OPTIONS` preflight), so the Swagger page can call it from
http://127.0.0.1:8099. Swagger UI loads its CSS and JavaScript from a CDN, so the PC
needs internet access the first time the page opens.

The API has no authentication. Keep the device on your local network and do not
port-forward it.

### Endpoints

Terminal users can call the same endpoints with `curl`. Replace `esp8266clock.local`
with the device IP if the name does not resolve. A successful POST returns 200 with
the current settings. An error returns 400, 403, 409 or 500 with `{"ok":false,"error":"..."}`.

| Method and path | Body | What it does | curl |
|-----------------|------|--------------|------|
| `GET /ping` | none | Uptime, sync state, time source (`rtc`, `ntp` or `none`), timezone and zone name, format, brightness and local time | `curl http://esp8266clock.local/ping` |
| `GET /time` | none | UTC and local time, timezone, zone name and source. 503 when there is no valid time | `curl http://esp8266clock.local/time` |
| `GET /rtc` | none | DS3231 state: valid flag, RTC time, drift, temperature and battery check. 503 when the RTC is not found | `curl http://esp8266clock.local/rtc` |
| `GET /status` | none | Health: uptime, heap, reset reason, WiFi signal and state, time source, RTC and NTP server counters. No SSID or IP | `curl http://esp8266clock.local/status` |
| `POST /settz` | `{"tz": "<POSIX TZ string>", "zone": "<IANA name>"}` (`zone` optional) | Set and save the timezone. `zone` is the IANA name shown on the setup page, 1 to 40 characters of letters, digits, `/`, `_`, `+` and `-`. Leave it out (or `null`) for a custom POSIX string, which has no name | `curl -X POST http://esp8266clock.local/settz -H 'Content-Type: application/json' -d '{"tz":"IST-5:30","zone":"Asia/Kolkata"}'` |
| `POST /resettz` | none | Back to UTC, saved timezone deleted | `curl -X POST http://esp8266clock.local/resettz` |
| `POST /setformat` | `{"seconds": true}` or `{"seconds": false}` | Save the format: HHMM or HH MM SS | `curl -X POST http://esp8266clock.local/setformat -H 'Content-Type: application/json' -d '{"seconds":true}'` |
| `POST /setbrightness` | `{"brightness": 0-15}` | Set and save the brightness | `curl -X POST http://esp8266clock.local/setbrightness -H 'Content-Type: application/json' -d '{"brightness":1}'` |
| `POST /testfont` | none | Start the 20 second font test | `curl -X POST http://esp8266clock.local/testfont` |
| `GET /tzlist` | none | Gzipped JSON zone list: `[zone, POSIX string, city, offset label]` per entry. GET only (HEAD and POST return 405). Sent with `Content-Encoding: gzip` and `Cache-Control: max-age=86400`, so use `--compressed` | `curl -s --compressed http://esp8266clock.local/tzlist` |
| `POST /syncntp` | none | Restart NTP now. 202 when started, 409 when WiFi is not connected | `curl -X POST http://esp8266clock.local/syncntp` |

### Setup hotspot endpoints

These endpoints exist only on the setup hotspot. Join `esp8266clock-setup`, then use
the address **http://192.168.4.1**. On the home network they return 403 with
`only available on the setup hotspot (hold FLASH 3 s)`. `GET /` returns 404 on the home
network. The setup page is `GET /`.

| Method and path | Body | What it does | curl (hotspot) |
|-----------------|------|--------------|----------------|
| `GET /` | none | The setup page | `curl http://192.168.4.1/` |
| `GET /setupstate` | none | Hotspot clients and time left before close, WiFi enabled, configured and state, IP and signal, time, RTC, timezone and zone name, format and brightness. Never the password | `curl http://192.168.4.1/setupstate` |
| `GET /scan` | none | Scan for networks. The first call starts the scan and returns 202, call again for the list (200). 409 when WiFi is off | `curl http://192.168.4.1/scan` |
| `POST /setwifi` | `{"ssid": "...", "password": "..."}` | Save the network, turn WiFi on and connect. `password` is optional: leave it out to keep the saved password for the same SSID. Use `""` for an open network. The password must be 8 to 63 characters when given | `curl -X POST http://192.168.4.1/setwifi -H 'Content-Type: application/json' -d '{"ssid":"your-network","password":"12345678"}'` |
| `POST /wifipower` | `{"enabled": true}` or `{"enabled": false}` | Turn WiFi on or off. Off: the clock runs from the RTC | `curl -X POST http://192.168.4.1/wifipower -H 'Content-Type: application/json' -d '{"enabled":false}'` |
| `POST /closesetup` | none | Close the hotspot after the response is sent | `curl -X POST http://192.168.4.1/closesetup` |

Example responses:

```json
{"ok":true,"connecting":true}
{"ok":true,"enabled":false}
{"ok":true,"scanning":true}
```

### Time and status endpoints

`GET /time`, `GET /rtc` and `GET /status` are read-only. They answer GET only, and any
other method gets a 405. Like the other endpoints, they send CORS headers.

`GET /time` gives the time for other devices. `unix_ms` is milliseconds since
1970, `local` uses the saved timezone, `zone` is its IANA name (`null` for a custom POSIX string), and `last_ntp_sync_s` is the number of
seconds since the last NTP sync (`null` if there was none this boot). Without a valid
time it returns 503 with `"source": "none"`.

```json
{"ok":true,"unix":1796750913,"unix_ms":1796750913923,"utc":"2026-12-08T17:28:33Z","local":"2026-12-08T22:58:33+05:30","tz":"IST-5:30","zone":"Asia/Kolkata","source":"ntp","last_ntp_sync_s":31}
```

`GET /rtc` shows the DS3231 state. `drift_s` is the RTC time minus the system
clock, in seconds, so a positive value means the RTC is ahead. It is `null` when
either clock has no valid time. `writes` counts the RTC writes since boot, and
`last_write_s` is the time since the last one. Without the module it returns 503.

```json
{"ok":true,"valid":true,"utc":"2026-12-08T17:28:33Z","unix":1796750913,"drift_s":0,"temperature_c":25,"battery":{"status":"ok","oscillator_stopped_at_boot":false,"oscillator_stopped_now":false,"note":"..."},"last_write_s":31,"writes":1}
```

`GET /status` is a health check. It does not include the SSID or the IP address.
`wifi.enabled` says whether WiFi is on, and `wifi.ap_active` says whether the setup
hotspot is open. `ntp_server.requests` and `ntp_server.replies` count the NTP requests
this device has received and answered (see [NTP server](#ntp-server)).

```json
{"ok":true,"uptime_s":32,"reset_reason":"External System","free_heap":38600,"heap_frag_pct":1,"wifi":{"connected":true,"rssi_dbm":-66,"enabled":true,"ap_active":false},"time":{"valid":true,"source":"ntp","ntp_synced":true,"last_ntp_sync_s":25},"rtc":{"present":true,"valid":true},"ntp_server":{"port":123,"requests":0,"replies":0}}
```

Example with the device IP (use your device's IP if the name does not resolve):

```sh
curl http://192.168.1.78/time
curl http://192.168.1.78/rtc
curl http://192.168.1.78/status
curl -X POST http://192.168.1.78/syncntp
```

### Brightness

`POST /setbrightness` takes an integer from 0 to 15, the MAX7219 range. The value is
applied at once, saved to flash and restored at boot. With nothing saved, the default
is 1. Strings, decimals, `true` or `false`, and values out of range get a 400 response.
The setup page has a brightness slider with the same range.

> **Power:** at full brightness the matrix can draw 1 A or more, too much for USB. Keep brightness at 0 to 2 when the board is powered from USB. Above 4 may need a 5 V 2 A supply.

### Font test

`POST /testfont` runs a 20 second test of both fonts. Each step lasts 1 second. The
digits 0 to 9 are shown as `dddd` in the default font, then as `dd:dd:dd` in the
narrow seconds font, whose colons are blank. Every digit appears in both fonts. The
test stops a running scroll, and the clock comes back when the test ends. WiFi scroll
messages are not shown during the test.

## NTP server

The device answers SNTP (NTP) client requests on UDP port 123, so other
devices on your LAN can use it as a time source. The server starts when WiFi
connects. It answers only client requests, and it does not sync anything itself.

Replies depend on the time source:

| Time source (`/time` `source`) | Stratum | Reference ID | Leap indicator |
|--------------------------------|---------|--------------|----------------|
| `ntp` (synced by NTP recently) | 2 | IP address of the upstream NTP server | 0 (normal) |
| `rtc` (running from the DS3231) | 3 | `RTC` | 0 (normal) |
| `none` (no valid time) | 0 | `INIT` | 3 (alarm, clock not synchronised) |

The root dispersion grows with the age of the last NTP sync or RTC load, so
clients see a larger error bound the longer the clock runs without an NTP sync.

Accuracy: measured on the LAN, the offset was about 25 ms against an
NTP-synced PC, with a round-trip delay of 3 to 13 ms. That is good for LAN devices.
It is not a precision reference. For newer measurements, see [Checking accuracy](#checking-accuracy).

Usage examples:

```sh
ntpdate -q esp8266clock.local                # query only, does not set the clock
```

chrony (`/etc/chrony/chrony.conf`):

```
server esp8266clock.local iburst
```

Another ESP8266 sketch, with the timezone string first:

```cpp
configTime(tz, "esp8266clock.local");
```

If the client cannot resolve `esp8266clock.local` (mDNS), use the device IP instead, for
example `192.168.1.78`. `GET /status` shows the request and reply counts.

## Checking accuracy

`tools/time_check.py` compares the clock with this computer's clock. It uses only the Python
standard library.

```sh
python3 tools/time_check.py                    # esp8266clock.local, normal WiFi
python3 tools/time_check.py 192.168.4.1        # over the setup hotspot
python3 tools/time_check.py 192.168.1.78 -n 20 # device IP, 20 samples per method
```

The script makes three measurements. A positive offset means the clock is ahead of this computer:

| Method | How it measures | Notes |
|--------|-----------------|-------|
| SNTP | An NTP query to the clock's server on UDP 123. The standard NTP formula removes the network delay. | Most precise. The clock must have joined the normal WiFi since boot, because the server starts then. |
| HTTP | `unix_ms` from `GET /time`, against the midpoint of the request's round trip. | Error up to half the round trip. |
| RTC | Polls `GET /rtc` and times the moment the RTC's second changes. | Error about half the poll gap. Edges caught over a gap longer than 150 ms are skipped. |

The result is only as good as this computer's clock, so keep the computer NTP-synced. On Linux
with chrony, the script also prints chrony's own offset. Default host is `esp8266clock.local`.
If that name does not resolve (for example while the setup hotspot is open), pass the IP.

Measured on the test setup: the clock was about 11 to 22 ms behind an NTP-synced PC, and the
RTC stayed within about ±10 to 20 ms.

## FLASH button

The FLASH button on the board is GPIO0 (D3). The firmware uses it only for the setup
hotspot: hold it for 3 seconds to open or close the hotspot. See
[Setup hotspot](#setup-hotspot). Do not connect anything else to D3 (see [WIRING.md](WIRING.md)).

## Documentation

- [swagger/README.md](swagger/README.md): how to run the local Swagger UI, the REST API reference (`swagger/openapi.yaml`)
- [code_explanation.md](code_explanation.md): how the firmware works
- [WIRING.md](WIRING.md): pin table, wiring diagram and power notes
