
## 2026-12-06 02:22:05 - NTP_time build

- Command: `~/.platformio/penv/bin/pio run -d NTP_time`
- Note: first build of NTP_time, WiFi credentials still blank (no upload performed)
- Status: SUCCESS, took 17.23 s (wall clock ~17 s)
- Libraries installed: MD_MAX72XX 3.5.1, MD_Parola 3.7.5, ArduinoJson 7.4.3
- RAM:   [====      ]  37.0% (used 30336 bytes from 81920 bytes)
- Flash: [====      ]  37.1% (used 387631 bytes from 1044464 bytes)
- Warnings: 23 total, all from `.pio/libdeps/esp8266/MD_MAX72XX/src/MD_MAX72xx.h:14` (INFO "ARDUINO SPI interface selected", a library #warning). None from NTP_time/src or NTP_time/include.

## 2026-12-06 02:24:44 - Rebuild

- Command: `~/.platformio/penv/bin/pio run -d NTP_time`
- Result: SUCCESS (4.08 s build, 5 s wall clock)
- Note: SNTP now starts when WiFi connects (faster first sync); WiFi credentials filled in
- RAM:   [====      ]  37.0% (used 30336 bytes from 81920 bytes)
- Flash: [====      ]  37.1% (used 387739 bytes from 1044464 bytes)
- Warnings: 1, from library `.pio/libdeps/esp8266/MD_MAX72XX/src/MD_MAX72xx.h:14` (`#warning "INFO: ARDUINO SPI interface selected."`, informational). None from `NTP_time/src` or `NTP_time/include`.
- Upload: not run (build only)

## UPLOAD: 2026-12-06 02:32:16
- Command: `~/.platformio/penv/bin/pio run -d NTP_time -t upload`
- Status: SUCCESS (12.46 s upload, 13 s total). Chip ESP8266EX, MAC xx:xx:xx:xx:xx:xx. Hash verified, hard reset via RTS.
- RAM: 31100 / 81920 bytes (38.0%)
- Flash: 392839 / 1044464 bytes (37.6%)
- Boot check: not captured. Monitor attached about 45 s after the upload reset (02:33:01), so boot lines had already passed. WiFi connect, mDNS and NTP sync were NOT observed in this session.
- Seconds from "Connecting to WiFi" to "NTP: first sync done": unknown (not captured).
- Next step: press RST while `pio device monitor` runs to capture boot output.

## UPLOAD: 2026-12-06 02:35:16

- Command: `~/.platformio/penv/bin/pio run -d NTP_time -t upload`
- Result: SUCCESS (12.38 s upload, 13 s total)
- Change note: WiFi SSID capitalisation fixed (secrets.h); added WiFi status diagnostics printed every 5 s while connecting
- Warnings: none from NTP_time/src. Library warning only: `MD_MAX72xx.h:14` `#warning "INFO: ARDUINO SPI interface selected."` (informational). Framework `elf2bin.py` SyntaxWarnings (invalid escape `\s`, upstream). udev hint: install `99-platformio-udev.rules`.
- RAM: `[====      ] 38.2% (used 31308 bytes from 81920 bytes)`
- Flash: `[====      ] 37.6% (used 393159 bytes from 1044464 bytes)`
- Hard reset via RTS after upload. Serial monitor not started (run `~/.platformio/penv/bin/pio device monitor` to see boot output).

## UPLOAD: 2026-12-06 02:43:02

- Command: `~/.platformio/penv/bin/pio run -d NTP_time -t upload`
- Result: SUCCESS (about 18 s upload, 19 s total)
- Change note: added POST /setformat (seconds on/off, HH MM SS with narrow 4x7 font), WiFi modem sleep disabled for reliable mDNS
- Warnings: none from NTP_time/src or NTP_time/include. Library warning only: `MD_MAX72xx.h:14` `#warning "INFO: ARDUINO SPI interface selected."` (informational). Framework `elf2bin.py` SyntaxWarnings (invalid escape `\s`, upstream). udev hint: install `99-platformio-udev.rules`.
- RAM: `[====      ] 38.5% (used 31500 bytes from 81920 bytes)`
- Flash: `[====      ] 37.8% (used 394671 bytes from 1044464 bytes)`
- Hard reset via RTS after upload. Serial monitor not started (run `~/.platformio/penv/bin/pio device monitor` to see boot output).

## UPLOAD 2026-12-06 02:58:32
- Command: `~/.platformio/penv/bin/pio run -d NTP_time -t upload` (run from the repo root)
- Entry: scrolling WiFi status messages (connected + IP/mDNS, failure reasons, lost), written by the Sonnet firmware-coder
- Result: SUCCESS, 9.5 s (upload stage), hard reset via RTS
- RAM: `[====      ] 39.0% (used 31944 bytes from 81920 bytes)`
- Flash: `[====      ] 37.9% (used 395963 bytes from 1044464 bytes)`
- Warnings: none from NTP_time/src. Only udev hint: install `99-platformio-udev.rules`.
- Serial monitor not started; run `~/.platformio/penv/bin/pio device monitor` to see boot output.

## UPLOAD: 2026-12-06 03:04:51

- Command: `~/.platformio/penv/bin/pio run -d NTP_time -t upload` (run from the repo root)
- Change note: CORS for local Swagger UI (enableCORS + OPTIONS 204 preflight on API paths); scroll 10% slower (SCROLL_SPEED_MS 35 -> 39)
- Result: SUCCESS, 9.49 s (upload stage), hard reset via RTS
- RAM: `[====      ] 39.2% (used 32088 bytes from 81920 bytes)`
- Flash: `[====      ] 38.0% (used 396391 bytes from 1044464 bytes)`
- Warnings: none from NTP_time/src. Only udev hint: install `99-platformio-udev.rules`.
- Serial monitor not started; run `~/.platformio/penv/bin/pio device monitor` to see boot output.

## UPLOAD: 2026-12-06 03:06:00

- Command: `~/.platformio/penv/bin/pio run -d NTP_time -t upload` (run from the repo root)
- Change note: scroll a further 25% slower at the user's request (SCROLL_SPEED_MS 39 -> 52)
- Result: SUCCESS, 12.69 s total, hard reset via RTS
- RAM: `[====      ] 39.2% (used 32088 bytes from 81920 bytes)`
- Flash: `[====      ] 38.0% (used 396391 bytes from 1044464 bytes)`
- Warnings: one from NTP_time/src/main.cpp:22 via library header, `MD_MAX72xx.h:14` "INFO: ARDUINO SPI interface selected." (informational #warning, not a defect). Also toolchain SyntaxWarnings in elf2bin.py and the udev hint to install `99-platformio-udev.rules`.
- Serial monitor not started; run `~/.platformio/penv/bin/pio device monitor` to see boot output.

## 2026-12-06 03:25:14 — UPLOAD

- Command: `~/.platformio/penv/bin/pio run -d NTP_time -t upload`
- Result: SUCCESS (9.54 s)
- RAM: 32376 / 81920 bytes (39.5%)
- Flash: 399203 / 1044464 bytes (38.2%)
- Change: added POST /setbrightness (0-15, saved in /brightness.txt) and POST /testfont (20 s digit test, both fonts); API.md/sample.md removed in favour of swagger/

## 2026-12-08 11:26:31 — UPLOAD

- Command: `~/.platformio/penv/bin/pio run -d NTP_time -t upload` (run from the repo root)
- Change: DS3231 RTC support (I2C D2/D1, RTClib), SNTP server on UDP 123, new GET /time, /rtc, /status
- Result: SUCCESS (upload stage 9.81 s, about 10 s wall clock), hard reset via RTS
- RAM: `[====      ] 41.3% (used 33868 bytes from 81920 bytes)`
- Flash: `[====      ] 39.7% (used 415163 bytes from 1044464 bytes)`
- Serial monitor not started; run `~/.platformio/penv/bin/pio device monitor` to see boot output.

## 2026-12-08 12:39:28 — UPLOAD

- Command: `~/.platformio/penv/bin/pio run -d NTP_time -t upload` (run from the repo root)
- Change: WiFi setup hotspot with captive setup page (include/setup_page.h), FLASH button (GPIO0) 3 s hold to open/close the setup page, WiFi settings in LittleFS /wifi.json, WiFi on/off, new endpoints /setupstate, /scan, /setwifi, /wifipower, /syncntp, /closesetup
- Result: SUCCESS (about 10.2 s, upload stage 10.24 s), hard reset via RTS
- RAM: `[====      ]  43.9% (used 35936 bytes from 81920 bytes)`
- Flash: `[====      ]  42.3% (used 441499 bytes from 1044464 bytes)`
- Warnings: only the udev hint to install `99-platformio-udev.rules`
- Serial monitor not started; run `~/.platformio/penv/bin/pio device monitor` to see boot output.
