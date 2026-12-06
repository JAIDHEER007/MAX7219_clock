# NTP_time

ESP8266 clock on a MAX7219 4x 8x8 LED matrix. It connects to WiFi, gets UTC
from NTP (`pool.ntp.org`, `time.google.com`), and shows local time as HHMM.
It also has a seconds mode that shows HH MM SS, switched with `POST /setformat`.
The timezone, display format and brightness are set over a REST API and saved to flash.
The API also has `GET /ping`, a liveness check that returns uptime, sync state,
timezone, display format, brightness and local time, and `POST /testfont`, a 20 second
font test. The device has no web page. See [REST API](#rest-api) below.

## Setup

1. Copy `include/secrets.example.h` to `include/secrets.h`. The copy is git-ignored.
2. Fill in `WIFI_SSID` and `WIFI_PASSWORD` in `include/secrets.h`.

## Build, upload, monitor

```sh
~/.platformio/penv/bin/pio run -d NTP_time            # build
~/.platformio/penv/bin/pio run -d NTP_time -t upload  # upload
~/.platformio/penv/bin/pio device monitor -d NTP_time  # serial monitor, 115200 baud
```

Run these from the repo root. The monitor reads its baud rate from
`platformio.ini` and needs an interactive terminal; press Ctrl+C to quit.

## Display status

The matrix shows a static status word, a scrolling WiFi message, or the clock.
A scrolling message takes the whole display until it finishes. Then the clock
or a status word comes back.

### Static status words

| Display        | When it shows                                                                                   | Meaning                                                                 |
|----------------|-------------------------------------------------------------------------------------------------|-------------------------------------------------------------------------|
| `WIFI?`        | Fallback only. Normally the no-credentials message scrolls instead.                             | No WiFi credentials set in `include/secrets.h`                          |
| `WIFI`         | While the first connection is being made, until a failure message replaces it                   | Connecting to WiFi                                                      |
| `NTP`          | WiFi connected, before the first time sync                                                      | Waiting for the first time sync                                         |
| `1430`         | Time synced, HHMM format (default)                                                              | Local time in 24 hour HHMM format                                       |
| `14 30 05`     | Time synced, seconds mode (`POST /setformat` with `"seconds":true`)                             | Local time as HH MM SS, in a narrow font with no colon                  |

### Scrolling messages

| Message (exact text)                                                           | When it scrolls                                                                                  | How often                                                                 |
|--------------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------|---------------------------------------------------------------------------|
| `WiFi connected!  IP <ip>  or esp8266clock.local`                              | When the connection comes up, after boot or after a reconnect. `<ip>` is the device's IP address. | Once                                                                      |
| `WiFi failed: network <SSID> not found - check SSID (2.4 GHz only) and reboot` | Right away when the router is not seen. `<SSID>` is `WIFI_SSID` from `secrets.h`.                | Repeats until the device connects                                         |
| `WiFi failed: wrong password - check password and reboot`                      | Right away when the router rejects the password.                                                 | Repeats until the device connects                                         |
| `WiFi failed - check SSID / password and reboot`                               | 30 s after the first connection attempt starts, or right away on `connect failed`.               | Repeats until the device connects                                         |
| `WiFi lost - reconnecting... (reboot if it persists)`                          | When a connection that was up drops.                                                             | Once, then every 60 s while the clock keeps running. If the time was never synced, it repeats until the device reconnects. |
| `No WiFi set - edit include/secrets.h and re-upload`                           | `WIFI_SSID` in `secrets.h` is empty.                                                             | Repeats                                                                   |

Notes:

- The failure messages appear only before the first successful connection.
  After that, a drop shows the lost message.
- The SSID appears in the `network <SSID> not found` message. The password is
  never shown on the display or in the serial monitor.
- At boot the display goes `WIFI`, then the connected message with the IP,
  then `NTP`, then the time. The time usually appears a few seconds after
  power-on.
- A WiFi reconnect shows the lost message while the link is down, then the
  connected message, and triggers a fresh sync right away.

> **Tip:** The connected message shows the device's IP address. If
> `esp8266clock.local` does not resolve on your computer, read the IP from the
> scroll and use it in place of the name.

The display format is saved on the device, so it survives reboots. See [REST API](#rest-api) to change it.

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
| `SSID not found (check name/case, must be 2.4 GHz)` | The router's name is not visible to the ESP8266 | Check `WIFI_SSID` for exact spelling and case. Make sure the network broadcasts on 2.4 GHz. |
| `wrong password`                            | The router rejected the password         | Re-enter `WIFI_PASSWORD` in `include/secrets.h`.                           |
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
The device has no web page of its own.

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
the current settings. An error returns 400 or 500 with `{"ok":false,"error":"..."}`.

| Method and path | Body | What it does | curl |
|-----------------|------|--------------|------|
| `GET /ping` | none | Uptime, sync state, timezone, format, brightness and local time | `curl http://esp8266clock.local/ping` |
| `POST /settz` | `{"tz": "<POSIX TZ string>"}` | Set and save the timezone | `curl -X POST http://esp8266clock.local/settz -H 'Content-Type: application/json' -d '{"tz":"IST-5:30"}'` |
| `POST /resettz` | none | Back to UTC, saved timezone deleted | `curl -X POST http://esp8266clock.local/resettz` |
| `POST /setformat` | `{"seconds": true}` or `{"seconds": false}` | Save the format: HHMM or HH MM SS | `curl -X POST http://esp8266clock.local/setformat -H 'Content-Type: application/json' -d '{"seconds":true}'` |
| `POST /setbrightness` | `{"brightness": 0-15}` | Set and save the brightness | `curl -X POST http://esp8266clock.local/setbrightness -H 'Content-Type: application/json' -d '{"brightness":1}'` |
| `POST /testfont` | none | Start the 20 second font test | `curl -X POST http://esp8266clock.local/testfont` |

### Brightness

`POST /setbrightness` takes an integer from 0 to 15, the MAX7219 range. The value is
applied at once, saved to flash and restored at boot. With nothing saved, the default
is 1. Strings, decimals, `true` or `false`, and values out of range get a 400 response.

> **Power:** at full brightness the matrix can draw 1 A or more, too much for USB. Keep brightness at 0 to 2 when the board is powered from USB.

### Font test

`POST /testfont` runs a 20 second test of both fonts. Each step lasts 1 second. The
digits 0 to 9 are shown as `dddd` in the default font, then as `dd:dd:dd` in the
narrow seconds font, whose colons are blank. Every digit appears in both fonts. The
test stops a running scroll, and the clock comes back when the test ends. WiFi scroll
messages are not shown during the test.

## Documentation

- [swagger/README.md](swagger/README.md): how to run the local Swagger UI, the REST API reference (`swagger/openapi.yaml`)
- [code_explanation.md](code_explanation.md): how the firmware works
- [WIRING.md](WIRING.md): pin table, wiring diagram and power notes
