# MAX7219 Clock: ESP8266 project

ESP8266 (generic NodeMCU clone, CP2102 USB on /dev/ttyUSB0) driving a MAX7219
FC16-style 4x 8x8 LED matrix over hardware SPI. The NTP_time sketch uses a DS3231 RTC on I2C.
Arduino framework, built with PlatformIO.

## Layout
Each sketch is its own PlatformIO project in a subfolder. Build it with `pio run -d <sketch>`.

- `display_test_sketch/`: tests the display by filling the matrix one pixel at a time
  - `platformio.ini`: env `esp8266`, board `nodemcuv2`, lib `majicdesigns/MD_MAX72XX`
  - `src/main.cpp`: the firmware
  - `WIRING.md`: pin tables, power notes, orientation troubleshooting
  - `docs/wiring.svg`: wiring diagram, linked from WIRING.md (hand-written SVG, display only; no RTC drawn yet)
  - `logs/BUILD_LOG.md`: build history, written by the build-logger agent
- `NTP_time/`: WiFi + NTP clock showing military time (HHMM, 24 h), with the timezone set over a REST API (curl only, no web page)
  - `platformio.ini`: libs MD_MAX72XX, MD_Parola, ArduinoJson, RTClib; `board_build.filesystem = littlefs`
  - `src/main.cpp`: WiFi, mDNS `esp8266clock.local`, API `POST /settz`, `POST /resettz`, `POST /setformat` (seconds on/off), `POST /setbrightness` (0–15, saved), `POST /testfont` (20 s digit test in both fonts), `GET /ping`, `GET /time`, `GET /rtc` and `GET /status`; DS3231 RTC on I2C (SDA=D2, SCL=D1, RTClib) keeps UTC, is loaded at boot and rewritten after each NTP sync; SNTP starts when WiFi connects, then re-syncs every hour; SNTP server on UDP 123 for LAN devices; WiFi modem sleep is off (needed for reliable mDNS)
  - `include/posix_tz.h`: POSIX TZ validator (pure C++, tested on the PC with g++)
  - `include/font_digits4.h`: narrow 4x7 digit font (5-wide glyphs including the gap, use charSpacing 0) so HH:MM:SS fits exactly in 32 px
  - `include/secrets.h`: WiFi SSID/password, **git-ignored**. `secrets.example.h` is the committed template.
  - `swagger/`: local Swagger UI (`openapi.yaml` is the API contract; run `./serve.sh`, open http://127.0.0.1:8099; port 8080 is taken by a Docker emulator). It needs the firmware CORS (OPTIONS 204 + Allow-Origin *).
  - `code_explanation.md` (source walkthrough), `README.md`, `WIRING.md`, `docs/wiring.svg`, `logs/BUILD_LOG.md`
  - LittleFS: `/tz.txt` (timezone; missing or invalid means `UTC0`), `/format.txt` (`1` = seconds; missing means HHMM) and `/brightness.txt` (0–15; missing means `INTENSITY` = 1)

## Hardware constraints
- Display pins: CS=D8 (GPIO15), DIN=D7 (MOSI), CLK=D5 (SCK). Hardware SPI.
- `MD_MAX72XX::FC16_HW` with the left-to-right flip (`col = COLS - 1 - x`) has been tested on this hardware and gives the correct order and orientation.
- D1/D2 are the DS3231 I2C bus in NTP_time (SDA=D2 GPIO4, SCL=D1 GPIO5). Keep them for that. The DS3231 runs on 3V3.
- Never put WiFi credentials anywhere except `<sketch>/include/secrets.h`, which is git-ignored.
- Powered from USB: the default intensity is 1. The API allows the full MAX7219 range 0–15 because the user asked for it, but Swagger warns that high levels with many lit pixels (e.g. the 88:88:88 font test) can exceed USB's ~500 mA.

## Tooling
- PlatformIO CLI: `~/.platformio/penv/bin/pio` (in a venv; pipx isn't installed, and system pip is PEP 668-locked)
- Build: `pio run -d <sketch>` · Upload: `pio run -d <sketch> -t upload` · Monitor: `pio device monitor` (115200, needs an interactive terminal)
- Render an SVG to check it: `~/.local/share/svg-render/venv/bin/python tools/render_svg.py <file.svg>`. This uses cairosvg in its own venv and writes the PNG under $XDG_RUNTIME_DIR/svg-render/.
- Serial access needs the `dialout` group: `sudo usermod -aG dialout $USER`, then **reboot** (logging out is not enough on this machine). Quick fix until then: `sudo chmod a+rw /dev/ttyUSB0`.

## Workflow: the main session (Opus) orchestrates, agents do the work
The main session plans, writes precise specs, reviews diffs, makes hardware decisions, and tests on the real device (serial capture, curl). Agents are defined in `.claude/agents/`:
- **firmware-coder** (Sonnet): writes and changes firmware in `<sketch>/src` and `<sketch>/include` from a spec, then builds to verify. It never uploads.
- **toolchain-installer** (Haiku): installs or repairs PlatformIO and the ESP8266 packages and libraries.
- **doc-writer** (Haiku): creates and updates Markdown docs (WIRING.md, setup steps).
- **build-logger** (Haiku): runs builds and uploads, then appends a summary to `<sketch>/logs/BUILD_LOG.md`.
- **svg-reviewer** (Haiku): renders SVG diagrams with `tools/render_svg.py`, views them and reports layout or pin mismatches. It doesn't edit.
- **swagger-writer** (Haiku): writes OpenAPI 3 specs plus a local Swagger UI runner (`<sketch>/swagger/`: `openapi.yaml`, `index.html`, `serve.sh`) from the firmware routes, and validates them. It only sends GET /ping or OPTIONS to the device.
- **git-committer** (Haiku): handles git (init, `.gitignore`, staging and commits). Commits only; it never pushes unless asked.

Typical feature loop: spec → firmware-coder → orchestrator reviews the diff → build-logger uploads → orchestrator tests on hardware → doc-writer updates docs → git-committer (when asked).
The orchestrator only makes small direct edits itself (one-line fixes or doc corrections) when delegating would cost more than it saves.
