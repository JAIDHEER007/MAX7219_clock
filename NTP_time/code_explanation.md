# NTP_time: how the code works

This guide walks through the `NTP_time` sketch. It shows short excerpts from the
source and explains what each part does. Read it alongside the files in
`src/` and `include/`.

## 1. Overview

NTP_time is a clock for the MAX7219 FC16 4x 8x8 LED matrix on an ESP8266.

- It joins your WiFi network and advertises itself over mDNS as `esp8266clock.local`.
- It gets UTC time from NTP servers and re-syncs every hour.
- A DS3231 RTC on I2C (SDA = D2, SCL = D1) keeps UTC across power cuts. It is loaded
  at boot, so the clock shows the time before WiFi is up. Each NTP sync writes it back.
  Section 3.10 explains the time sources and the RTC logic.
- It answers SNTP requests on UDP port 123, so LAN devices can use it as a time source
  (section 3.11).
- It shows local time on the matrix as four digits (HHMM, 24-hour format), or as six digits (HH MM SS) in seconds mode.
- It has a `POST /setformat` endpoint that switches between the two formats. The choice is stored in LittleFS too.
- It offers a small REST API (section 3.5) to set or reset the timezone, set the display
  format and brightness, and start a font test. The timezone, format and brightness are
  stored in LittleFS, so they survive reboots.
- Until there is a valid time (from the RTC or from NTP), the display shows a status word: `WIFI?`, `WIFI`, or `NTP`. WiFi events also scroll a message across the matrix (see section 3.8).

The boot flow looks like this:

```mermaid
flowchart TD
    A[Boot: setup] --> B[Start display, LittleFS, load timezone]
    B --> RT{RTC found and valid?}
    RT -- yes --> RS[Set system clock from RTC]
    RT -- no --> C[Start WiFi connect and REST server]
    RS --> C
    C --> D{WiFi connected?}
    D -- yes, first time --> E[configTime: start NTP]
    E --> F[Start mDNS: esp8266clock.local]
    D -- no --> D
    F --> G[loop]
    G --> H[handleWifi: MDNS.update]
    H --> I[server.handleClient: REST requests]
    I --> RW[serviceRtc: RTC write after NTP, hourly RTC re-sync]
    RW --> NS[serviceNtpServer: answer NTP requests on UDP 123]
    NS --> J[updateDisplay: show status or time]
    J --> G
```

## 2. Files

| File | Purpose |
|------|---------|
| `src/main.cpp` | The firmware. Configuration, display, timezone storage, REST API, WiFi/NTP/mDNS, the DS3231 RTC, the NTP server, `setup()` and `loop()`. |
| `include/posix_tz.h` | A small header with no Arduino dependencies. It checks whether a string is a valid POSIX timezone (TZ) string. |
| `include/font_digits4.h` | The narrow 4x7 digit font used by seconds mode. It is a `PROGMEM` table in the MD_MAX72XX font format. See section 5. |
| `include/secrets.example.h` | A template for WiFi credentials. It is committed to the repository and contains empty values. |
| `include/secrets.h` | Your real WiFi credentials. You create it by copying `secrets.example.h` and filling in `WIFI_SSID` and `WIFI_PASSWORD`. It is git-ignored, so the password is never committed. |
| `platformio.ini` | The build configuration: board, framework, libraries, filesystem and serial settings. |

The `platformio.ini` settings that matter most for this sketch:

```ini
board_build.filesystem = littlefs
```

This tells PlatformIO to build a LittleFS filesystem image. The `LittleFS.begin()` call in `setup()` mounts that partition. The timezone file `/tz.txt` lives there.

```ini
lib_deps =
    majicdesigns/MD_MAX72XX@^3.5.1
    majicdesigns/MD_Parola@^3.7.3
    bblanchon/ArduinoJson@^7.0.0
    adafruit/RTClib@^2.1.4
```

These are the four external libraries:

- `MD_MAX72XX` drives the MAX7219 chips.
- `MD_Parola` provides the text display on top of MD_MAX72XX.
- `ArduinoJson` parses and builds the JSON in the REST API.
- `RTClib` drives the DS3231 RTC (`RTC_DS3231`). It pulls in Adafruit BusIO.

The ESP8266 core, mDNS, WebServer, LittleFS and SNTP support come with the
framework and do not need to be listed in `lib_deps`.

## 3. main.cpp walkthrough

### 3.1 Includes and configuration constants

```cpp
#include "secrets.h"
#include "posix_tz.h"
#include "font_digits4.h"   // narrow 4x7 digits so HH:MM:SS fits in 32 px
```

`secrets.h` provides `WIFI_SSID` and `WIFI_PASSWORD`. `posix_tz.h` provides
the timezone checker. `font_digits4.h` provides `digits4x7`, the narrow font
used in seconds mode (see section 5).

```cpp
#include <coredecls.h>   // settimeofday_cb
#include <time.h>
```

`coredecls.h` is an ESP8266 core header. It provides `settimeofday_cb`, which
lets the sketch run a callback when NTP sets the clock. `time.h` provides
`time()`, `localtime_r()` and `strftime()`.

The configuration block holds the settings you are most likely to change:

```cpp
const char*    HOSTNAME             = "esp8266clock";   // -> esp8266clock.local
const char*    NTP_SERVER_1         = "pool.ntp.org";
const char*    NTP_SERVER_2         = "time.google.com";
const uint32_t NTP_SYNC_INTERVAL_MS = 60UL * 60UL * 1000UL;  // re-sync every hour
const char*    DEFAULT_TZ           = "UTC0";
const char*    TZ_FILE              = "/tz.txt";
const char*    FORMAT_FILE          = "/format.txt";     // "1" = show seconds, "0" = HHMM
const size_t   TZ_MAX_LEN           = 64;
const uint8_t  INTENSITY            = 1;                 // default when nothing is stored; keep low on USB power
const char*    BRIGHTNESS_FILE      = "/brightness.txt"; // "0".."15"
const uint8_t  BRIGHTNESS_MIN       = 0;                 // MAX7219 hardware range
const uint8_t  BRIGHTNESS_MAX       = 15;
const uint32_t FONT_TEST_STEP_MS    = 1000;              // each /testfont step is shown this long
const uint32_t RTC_RESYNC_INTERVAL_MS = 60UL * 60UL * 1000UL;   // RTC -> system clock while NTP is down
const uint32_t NTP_STALE_MS         = 2UL * 60UL * 60UL * 1000UL; // NTP counts as lost after this
const uint16_t RTC_MIN_YEAR         = 2025;              // earlier or later means the RTC was never set
const uint16_t RTC_MAX_YEAR         = 2099;
```

- `HOSTNAME` is both the WiFi hostname and the mDNS name.
- `NTP_SERVER_1` and `NTP_SERVER_2` are the two NTP servers the core tries.
- `NTP_SYNC_INTERVAL_MS` is the re-sync interval, in milliseconds. Here it is one hour.
- `DEFAULT_TZ` is the timezone used when nothing valid is stored. `UTC0` means UTC with no offset.
- `TZ_FILE` is the LittleFS path where the timezone is saved.
- `FORMAT_FILE` is the LittleFS path where the display format is saved.
- `TZ_MAX_LEN` is the longest timezone string the sketch accepts.
- `INTENSITY` is the default brightness, used only when no brightness is saved. It is 1,
  kept low because the board is powered from USB.
- `BRIGHTNESS_FILE` is the LittleFS path where the brightness is saved. `BRIGHTNESS_MIN`
  and `BRIGHTNESS_MAX` are the MAX7219 range, 0 to 15, that the API accepts.
- `FONT_TEST_STEP_MS` is how long each step of the font test (section 3.9) is shown.
- `RTC_RESYNC_INTERVAL_MS` is how often the system clock is re-read from the RTC while
  NTP is not providing time. `NTP_STALE_MS` is the age of the last NTP sync after which NTP
  counts as lost. `RTC_MIN_YEAR` and `RTC_MAX_YEAR` are the years the RTC must show to
  count as set (section 3.10).

The hardware settings come next:

```cpp
#define HARDWARE_TYPE MD_MAX72XX::FC16_HW   // verified on this hardware
#define MAX_DEVICES   4
#define CS_PIN        D8                    // GPIO15; CLK = D5, DIN = D7 (hardware SPI)
```

`HARDWARE_TYPE` tells the library which module layout is in use. `FC16_HW` is
the common FC16 board. `MAX_DEVICES` is the number of 8x8 modules in the chain.
`CS_PIN` is the chip-select line. The data and clock lines are fixed on the
hardware SPI pins, so they do not appear in the code.

Then the objects are created:

```cpp
MD_Parola        display(HARDWARE_TYPE, CS_PIN, MAX_DEVICES);
ESP8266WebServer server(80);
```

`display` is the LED matrix. `server` is the HTTP server on port 80.

Some global state follows:

```cpp
String currentTz   = DEFAULT_TZ;
bool   fsOk        = false;
bool   mdnsStarted = false;
bool   wasConnected = false;
volatile bool timeSynced = false;
bool   showSeconds = false;    // false: HHMM (default font), true: HH:MM:SS (narrow font)
long   lastShownKey = -1;      // minute or second of day last drawn; -1 forces a redraw
```

- `currentTz` is the timezone that is in use now.
- `fsOk` records whether LittleFS mounted.
- `mdnsStarted` and `wasConnected` are flags for the WiFi and mDNS logic.
- `timeSynced` becomes true after the first successful NTP sync. It is `volatile`
  because the NTP callback can set it.
- `showSeconds` is the display format. `false` is `HHMM`, `true` is seconds mode.
- `lastShownKey` remembers what is on the display: the minute of the day, or the second of the day in seconds mode. The matrix is redrawn only when that value changes.

### 3.2 Changing the sync interval: the `sntp_update_delay_MS_rfc_not_less_than_15000` override

```cpp
// Tells the core's SNTP client how often to re-sync (core default: 1 h).
extern "C" uint32_t sntp_update_delay_MS_rfc_not_less_than_15000() {
  return NTP_SYNC_INTERVAL_MS;
}
```

The ESP8266 core runs its SNTP client on lwIP, which is a C library. The core
defines a default version of this function as a *weak* symbol. A weak symbol
is a fallback that any strong definition with the same name replaces at link
time. The core's default returns one hour, so this function is how the sketch
changes the value.

- `extern "C"` turns off C++ name mangling. The linker can then find the
  function under the exact name that lwIP expects.
- The name is long for a reason. It is the name the core uses, and the
  `15000` says the value must be at least 15 seconds.
- The function returns `NTP_SYNC_INTERVAL_MS`, so the hourly re-sync is set
  here. Change the constant to change the interval.

### 3.3 Display

#### `showText()`: draw text, redraw only on change

```cpp
void showText(const char* text, bool narrow = false) {
  static char shown[12] = "";
  static bool shownNarrow = false;
  if (!forceRedraw && narrow == shownNarrow && strcmp(shown, text) == 0) return;
  forceRedraw = false;
  strlcpy(shown, text, sizeof(shown));
  shownNarrow = narrow;
  display.setFont(narrow ? digits4x7 : nullptr);   // nullptr = default font
  display.setCharSpacing(narrow ? 0 : 1);           // narrow glyphs include their own gap
  display.displayClear();
  display.print(text);
}
```

The second argument picks the font:

- `narrow = false` (the default) uses the library's default font (`setFont(nullptr)`) with 1 column of spacing between characters. The status words and `HHMM` use this.
- `narrow = true` uses the 4x7 digit font, `digits4x7`, from `include/font_digits4.h`. Its glyphs already have a blank column, so the spacing is 0. Seconds mode uses this.

`showText()` is called many times a second. It keeps a copy of the last text
and font it drew in `static` variables. If both match and `forceRedraw` is false,
it returns without touching the hardware. `forceRedraw` is set after a scroll or a
font test step, because the matrix no longer matches the cache. `showText()` clears
it when it draws. A `static` local keeps its value between calls. Because
the font is part of the check, switching formats redraws even when the text is
the same.

#### `updateDisplay()`: pick what to show

```cpp
void updateDisplay() {
  if (fontTestActive) {
    serviceFontTest();
    return;
  }
  if (serviceScroll()) return;                     // a message owns the display
  static uint32_t lastCheck = 0;
  if (millis() - lastCheck < 50) return;            // 50 ms: seconds tick on time
  lastCheck = millis();
```

The font test and the scroll are handled first, on every pass (sections 3.8 and 3.9).
The status words and the clock run at most every 50 ms, so a change of second reaches the matrix
within 50 ms of the tick. `millis()` returns the time since boot.
Subtracting avoids problems when the counter wraps.

Until there is a valid time (from the RTC or from NTP), it shows a status word.
`timeValid()` is true for either source (section 3.10):

```cpp
  if (!timeValid()) {
    if (strlen(WIFI_SSID) == 0)            showText("WIFI?");  // no credentials set
    else if (WiFi.status() != WL_CONNECTED) showText("WIFI");
    else                                    showText("NTP");
    return;
  }
```

- `WIFI?` means no SSID is set in `secrets.h`.
- `WIFI` means the SSID is set, the device is not connected, and there is no valid time.
- `NTP` means WiFi is up, but there is no valid time yet (no RTC time and no NTP sync).

With a valid RTC, the clock shows from boot, so these words are seen only while
there is no time at all.

A scrolling WiFi message takes priority over these words. `serviceFontTest()` and
`serviceScroll()` run first in `updateDisplay()`, so the status words and the clock
wait until the font test and the scroll are done (see sections 3.8 and 3.9).

Once there is a valid time, it formats the time. It redraws only when the key changes, and
the key depends on the format:

```cpp
  time_t now = time(nullptr);
  struct tm local;
  localtime_r(&now, &local);
  long minuteOfDay = local.tm_hour * 60L + local.tm_min;
  long key = showSeconds ? minuteOfDay * 60 + local.tm_sec : minuteOfDay;
  if (key == lastShownKey) return;
  lastShownKey = key;
  static long lastLoggedMinute = -1;               // serial log once a minute, not every second
  bool newMinute = minuteOfDay != lastLoggedMinute;
  lastLoggedMinute = minuteOfDay;

  char text[9];
  if (showSeconds) {
    snprintf(text, sizeof(text), "%02d:%02d:%02d", local.tm_hour, local.tm_min, local.tm_sec);
  } else {
    snprintf(text, sizeof(text), "%02d%02d", local.tm_hour, local.tm_min);
  }
  showText(text, showSeconds);
  if (newMinute) Serial.printf("%02d%02d  (TZ %s)\n", local.tm_hour, local.tm_min, currentTz.c_str());
}
```

`time(nullptr)` gets the current UTC time in seconds. `localtime_r()` converts
it to local time using the timezone that is set. It is the reentrant form of
`localtime()`, which is safer to use.

The key decides when the display changes:

- **HHMM (default):** `key` is the minute of the day, 0 to 1439. It changes once
  a minute, and the text is four digits, for example `0930` or `1405`.
- **Seconds mode:** `key` is `minuteOfDay * 60 + local.tm_sec`, which is the
  second of the day, 0 to 86399. It changes every second, and the text is
  `HH:MM:SS`. The colons are in the string, but the narrow font draws each one as
  a blank column, so no colon is visible (see section 5).
- If the key has not changed, the function returns and the matrix is not touched.
  `handleSetFormat()` and `applyTz()` set `lastShownKey = -1` to force a redraw.

The serial line is tied to the minute, not the key. `newMinute` is true only when
`minuteOfDay` differs from `lastLoggedMinute`, so the line `1430  (TZ IST-5:30)`
prints once a minute in both formats. Seconds mode does not print every second.

### 3.4 Timezone and format storage

#### `applyTz()`: make a timezone active

```cpp
void applyTz(const String& tz) {
  currentTz = tz;
  setTZ(tz.c_str());        // setenv("TZ") + tzset()
  lastShownKey = -1;
}
```

`setTZ()` is the ESP8266 helper that sets the `TZ` environment variable and
calls `tzset()`. After this call, `localtime_r()` uses the new rules. Setting
`lastShownKey` to `-1` forces an immediate redraw.

#### `loadTz()`: read the saved timezone, fall back to UTC

```cpp
String loadTz() {
  if (!fsOk) return DEFAULT_TZ;
  File f = LittleFS.open(TZ_FILE, "r");
  if (!f) return DEFAULT_TZ;                 // nothing stored yet
  String tz = f.readString();
  f.close();
  tz.trim();
  if (!posix_tz::isValid(tz.c_str(), TZ_MAX_LEN)) {
    Serial.println(F("Stored TZ is invalid, using UTC"));
    return DEFAULT_TZ;
  }
  return tz;
}
```

`loadTz()` falls back to `DEFAULT_TZ` (UTC) in three cases:

1. LittleFS did not mount.
2. The file `/tz.txt` does not exist yet.
3. The file contents are not a valid POSIX timezone string.

The text is trimmed to remove any trailing newline before it is checked.

#### `saveTz()` and `clearTz()`

```cpp
bool saveTz(const String& tz) {
  if (!fsOk) return false;
  File f = LittleFS.open(TZ_FILE, "w");
  if (!f) return false;
  size_t written = f.print(tz);
  f.close();
  return written == tz.length();
}

bool clearTz() {
  if (!fsOk) return false;
  return !LittleFS.exists(TZ_FILE) || LittleFS.remove(TZ_FILE);
}
```

- `saveTz()` writes the string to `/tz.txt` and returns true only if every byte
  was written.
- `clearTz()` deletes `/tz.txt`. If the file is already gone, it still returns
  true, because the goal (no stored timezone) is met.

#### `loadShowSeconds()` and `saveShowSeconds()`: the display format

The display format is stored as `/format.txt`, the same way the timezone is
stored in `/tz.txt`. The file holds `1` for seconds mode and `0` for `HHMM`.

```cpp
bool loadShowSeconds() {
  if (!fsOk) return false;
  File f = LittleFS.open(FORMAT_FILE, "r");
  if (!f) return false;                      // nothing stored yet: HHMM
  String v = f.readString();
  f.close();
  v.trim();
  return v == "1";
}

bool saveShowSeconds(bool on) {
  if (!fsOk) return false;
  File f = LittleFS.open(FORMAT_FILE, "w");
  if (!f) return false;
  size_t written = f.print(on ? "1" : "0");
  f.close();
  return written == 1;
}
```

- `loadShowSeconds()` returns `true` only when the file says `1`. A missing file,
  an unmounted filesystem, or any other content gives `HHMM`. This is the default.
- `saveShowSeconds()` writes one byte and returns `true` only if that byte was
  written.

#### `loadBrightness()` and `saveBrightness()`: brightness storage

The brightness is stored as `/brightness.txt`, as plain digits from `"0"` to `"15"`.
It follows the same pattern as the timezone and format files.

```cpp
uint8_t loadBrightness() {
  if (!fsOk) return INTENSITY;
  File f = LittleFS.open(BRIGHTNESS_FILE, "r");
  if (!f) return INTENSITY;                  // nothing stored yet
  String v = f.readString();
  f.close();
  v.trim();
  if (v.length() == 0 || v.length() > 2) return INTENSITY;
  for (size_t i = 0; i < v.length(); i++) {
    if (!isdigit((unsigned char)v[i])) return INTENSITY;
  }
  long n = v.toInt();
  if (n < BRIGHTNESS_MIN || n > BRIGHTNESS_MAX) return INTENSITY;
  return (uint8_t)n;
}

bool saveBrightness(uint8_t value) {
  if (!fsOk) return false;
  File f = LittleFS.open(BRIGHTNESS_FILE, "w");
  if (!f) return false;
  size_t written = f.print(value);
  f.close();
  return written == (value >= 10 ? 2U : 1U);
}
```

- `loadBrightness()` returns `INTENSITY` (the default, 1) when LittleFS did not mount,
  the file is missing, or the contents are not a number from 0 to 15. The length
  check (1 or 2 characters) and the digit check run before `toInt()`, so text such as
  `-1` or `abc` is rejected.
- `saveBrightness()` returns true only if every character was written. Values 10 to
  15 take two characters, and the other values take one.
- `setup()` applies the loaded value, and `handleSetBrightness()` applies a new one
  (see below).

### 3.5 REST API

The API has nine endpoints. Each one returns JSON. The last four are GET endpoints that
report state (`/ping`, `/time`, `/rtc`, `/status`).

| Method and path | Purpose | Success |
|-----------------|---------|---------|
| `POST /settz` with `{"tz": "..."}` | Set and save the timezone | 200 |
| `POST /resettz` | Go back to UTC and delete the saved timezone | 200 |
| `POST /setformat` with `{"seconds": true}` or `{"seconds": false}` | Set and save the display format (`HHMM` or seconds mode) | 200 |
| `POST /setbrightness` with `{"brightness": 0-15}` | Set and save the brightness | 200 |
| `POST /testfont` | Start the 20 s font test (any body is ignored) | 200 |
| `GET /ping` | Check the device is alive, with uptime, sync state, time source, time, format and brightness | 200 |
| `GET /time` | UTC and local time with the time source; 503 when there is no valid time | 200 / 503 |
| `GET /rtc` | DS3231 state: valid flag, RTC time, drift, temperature, battery check; 503 when the RTC is not found | 200 / 503 |
| `GET /status` | Health: uptime, heap, reset reason, WiFi, time source, RTC and NTP server counters | 200 |

#### Building responses

```cpp
void sendJson(int code, const JsonDocument& doc) {
  String body;
  serializeJson(doc, body);
  body += '\n';
  server.send(code, "application/json", body);
}
```

`sendJson()` is the single place that sends JSON. It turns an `ArduinoJson`
document into a string and sends it with the `application/json` content type.

```cpp
void sendError(int code, const char* message) {
  JsonDocument doc;
  doc["ok"]    = false;
  doc["error"] = message;
  sendJson(code, doc);
}
```

`sendError()` builds `{"ok":false,"error":"..."}` with the given status code.
`sendOk()` works the same way. It returns `{"ok":true,"tz":"...","seconds":...,"brightness":...}`
with the current timezone, display format and brightness. Every endpoint that changes a
setting calls it:

```cpp
void sendOk() {
  JsonDocument doc;
  doc["ok"]      = true;
  doc["tz"]      = currentTz;
  doc["seconds"] = showSeconds;
  doc["brightness"] = brightness;
  sendJson(200, doc);
}
```

#### `handleSetTz()`: validation order

`handleSetTz()` checks the request in a fixed order. The first failure sends
an error and stops:

```cpp
void handleSetTz() {
  if (!server.hasArg("plain")) {
    sendError(400, "missing JSON body (send Content-Type: application/json)");
    return;
  }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    sendError(400, "invalid JSON");
    return;
  }
  if (!doc["tz"].is<const char*>()) {
    sendError(400, "\"tz\" must be a string");
    return;
  }
```

The steps are:

1. **Body present.** `server.hasArg("plain")` checks that a request body exists.
2. **JSON valid.** `deserializeJson()` parses the body.
3. **`tz` is a string.** The value must be a JSON string.

Then the timezone itself is checked and applied:

```cpp
  String tz = doc["tz"].as<const char*>();
  if (!posix_tz::isValid(tz.c_str(), TZ_MAX_LEN)) {
    sendError(400, "invalid POSIX TZ string");
    return;
  }
  if (!saveTz(tz)) {
    sendError(500, "could not save timezone to flash");
    return;
  }
  applyTz(tz);
  Serial.printf("TZ set to %s\n", tz.c_str());
  sendOk();
}
```

4. **POSIX valid.** `posix_tz::isValid()` checks the string (see section 4).
5. **Save.** The string is written to LittleFS. A failure returns 500.
6. **Apply.** Only after the save succeeds, `applyTz()` makes the timezone active.

Saving before applying means a failed write does not leave the clock on a
timezone that will be lost at the next reboot.

#### `handleResetTz()`

```cpp
void handleResetTz() {
  if (!clearTz()) {
    sendError(500, "could not clear stored timezone");
    return;
  }
  applyTz(DEFAULT_TZ);
  Serial.println(F("TZ reset to UTC"));
  sendOk();
}
```

It deletes the saved file, then switches back to `DEFAULT_TZ`.

#### `handleSetFormat()`

```cpp
void handleSetFormat() {
  if (!server.hasArg("plain") || server.arg("plain").length() == 0) {
    sendError(400, "missing JSON body");
    return;
  }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    sendError(400, "invalid JSON");
    return;
  }
  if (!doc["seconds"].is<bool>()) {
    sendError(400, "\"seconds\" must be true or false");
    return;
  }
  bool on = doc["seconds"].as<bool>();
  if (!saveShowSeconds(on)) {
    sendError(500, "could not save format to flash");
    return;
  }
  showSeconds  = on;
  lastShownKey = -1;        // redraw immediately in the new format
  Serial.printf("Format: %s\n", on ? "HH MM SS" : "HHMM");
  sendOk();
}
```

The checks run in the same order as `handleSetTz()`, and the first failure sends
its error and stops:

1. **Body present.** A missing or empty body gives `missing JSON body`.
2. **JSON valid.** `deserializeJson()` parses the body.
3. **`seconds` is a boolean.** `is<bool>()` rejects `"yes"`, the number `1`, a
   string `"true"`, and a missing key. Only the JSON literals `true` and `false`
   pass.

Then the setting is saved before it is applied. If the save fails, `showSeconds`
does not change and the reply is 500. On success, `lastShownKey = -1` redraws
the display at once, and `sendOk()` echoes the new `seconds` value.

#### `handleSetBrightness()`

```cpp
void handleSetBrightness() {
  if (!server.hasArg("plain") || server.arg("plain").length() == 0) {
    sendError(400, "missing JSON body");
    return;
  }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    sendError(400, "invalid JSON");
    return;
  }
  // is<int>() is false for bool, float and string, true only for integers that fit an int.
  if (!doc["brightness"].is<int>()) {
    sendError(400, "\"brightness\" must be an integer 0-15");
    return;
  }
  int value = doc["brightness"].as<int>();
  if (value < BRIGHTNESS_MIN || value > BRIGHTNESS_MAX) {
    sendError(400, "\"brightness\" must be an integer 0-15");
    return;
  }
  if (!saveBrightness((uint8_t)value)) {
    sendError(500, "could not save brightness to flash");
    return;
  }
  brightness = (uint8_t)value;
  display.setIntensity(brightness);
  Serial.printf("Brightness: %u\n", brightness);
  sendOk();
}
```

It follows the same order as the other handlers. The first failure sends an error and stops:

1. **Body present.** A missing or empty body gives `missing JSON body`.
2. **JSON valid.** `deserializeJson()` parses the body.
3. **`brightness` is an integer.** `is<int>()` rejects booleans, decimals and strings,
   so `true`, `7.5` and `"7"` all get the same message as an out-of-range value.
4. **In range.** The value must be between `BRIGHTNESS_MIN` and `BRIGHTNESS_MAX`, 0 to 15.

Only then is the value saved. If the save fails, the reply is 500 and `brightness`
does not change. On success, `display.setIntensity()` applies the value at once, and
`sendOk()` echoes it.

#### `handleTestFont()`

```cpp
void handleTestFont() {
  startFontTest();
  JsonDocument doc;
  doc["ok"]         = true;
  doc["test"]       = "font";
  doc["steps"]      = FONT_TEST_STEPS;
  doc["step_ms"]    = FONT_TEST_STEP_MS;
  doc["duration_s"] = FONT_TEST_STEPS * FONT_TEST_STEP_MS / 1000;
  sendJson(200, doc);
}
```

The handler starts the test and returns at once. The body is ignored. The test itself
runs in `loop()` over the next 20 seconds (section 3.9).

#### `handlePing()`

```cpp
void handlePing() {
  JsonDocument doc;
  doc["ok"]       = true;
  doc["uptime_s"] = millis() / 1000;
  doc["synced"]   = (bool)timeSynced;
  doc["source"]   = timeSourceName();   // "rtc", "ntp" or "none"
  doc["tz"]       = currentTz;
  doc["seconds"]  = showSeconds;
  doc["brightness"] = brightness;
```

`/ping` reports uptime, whether NTP has synced, the time source (`source`), the timezone, the display format (`seconds`) and the brightness. If the clock
has a valid time (from the RTC or NTP), it adds the local time as an ISO-style string. If not, `time` is `null`:

```cpp
  if (timeValid()) {
    time_t now = time(nullptr);
    struct tm local;
    localtime_r(&now, &local);
    char iso[20];
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S", &local);
    doc["time"] = iso;          // local time, e.g. "2026-12-06T14:30:05"
  } else {
    doc["time"] = nullptr;      // no valid time yet (no RTC time, no NTP sync)
  }
  sendJson(200, doc);
}
```

#### `handleTime()`: UTC, local time and source

```cpp
void handleTime() {
  JsonDocument doc;
  if (!timeValid()) {
    doc["ok"]     = false;
    doc["error"]  = "time not available (no NTP sync and RTC not valid)";
    doc["source"] = "none";
    sendJson(503, doc);
    return;
  }
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  char utc[24], local[32];
  formatUtc(tv.tv_sec, utc, sizeof(utc));
  formatLocal(tv.tv_sec, local, sizeof(local));
  doc["ok"]      = true;
  doc["unix"]    = (int64_t)tv.tv_sec;
  doc["unix_ms"] = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
  doc["utc"]     = utc;
  doc["local"]   = local;
  doc["tz"]      = currentTz;
  doc["source"]  = timeSourceName();
  ...
}
```

- `formatUtc()` writes `2026-12-08T17:28:33Z`. `formatLocal()` writes the same
  time with the offset of the saved timezone, for example `2026-12-08T22:58:33+05:30`.
  The offset comes from the difference between `localtime_r()` and `gmtime_r()`,
  because newlib's `%z` is not reliable here.
- `unix_ms` includes the microseconds, so a client can compare it with its own clock.
- `last_ntp_sync_s` is the number of seconds since the last NTP sync, or `null`
  if NTP has not synced this boot. A clock running from the RTC shows `source`
  `rtc` and `last_ntp_sync_s` `null`.
- Without a valid time the reply is 503 with `"source": "none"`.

#### `handleRtc()`: DS3231 state

```cpp
void handleRtc() {
  if (!rtcPresent) {
    sendError(503, "RTC not found on I2C (check SDA=D2, SCL=D1)");
    return;
  }
  JsonDocument doc;
  bool lost = rtc.lostPower();
  DateTime t = rtc.now();
  bool valid = !lost && rtcYearOk(t);
  doc["ok"]    = true;
  doc["valid"] = valid;
  ...
  doc["temperature_c"] = rtc.getTemperature();
  JsonObject bat = doc["battery"].to<JsonObject>();
  bat["status"] = (rtcOsfAtBoot || lost) ? "check" : "ok";
  bat["oscillator_stopped_at_boot"] = rtcOsfAtBoot;
  bat["oscillator_stopped_now"]     = lost;
  ...
  doc["writes"] = rtcWriteCount;
  sendJson(200, doc);
}
```

- `valid` is true only when the oscillator never stopped and the year is 2025 to 2099.
  Otherwise `utc`, `unix` and `drift_s` are `null`.
- `drift_s` is the RTC time minus `time(nullptr)`. A positive value means the RTC is ahead.
  It is `null` if the system clock has no valid time.
- `battery.status` is `check` when the oscillator stopped at boot or stops now. The
  DS3231 cannot read its cell voltage, so this is the only battery signal the firmware
  has. `rtcOsfAtBoot` is saved at boot because the first NTP write clears the flag.
- `last_write_s` and `writes` describe the RTC writes since boot. The writes come from
  `serviceRtc()` (section 3.10).

#### `handleStatus()`: health check

```cpp
void handleStatus() {
  JsonDocument doc;
  doc["ok"]             = true;
  doc["uptime_s"]       = millis() / 1000;
  doc["reset_reason"]   = ESP.getResetReason();
  doc["free_heap"]      = ESP.getFreeHeap();
  doc["heap_frag_pct"]  = ESP.getHeapFragmentation();
  ...
  JsonObject t = doc["time"].to<JsonObject>();
  t["valid"]      = timeValid();
  t["source"]     = timeSourceName();
  t["ntp_synced"] = (bool)timeSynced;
  ...
  JsonObject r = doc["rtc"].to<JsonObject>();
  r["present"] = rtcPresent;
  r["valid"]   = rtcPresent && rtcValidNow();
  JsonObject n = doc["ntp_server"].to<JsonObject>();
  n["port"]     = NTP_SERVER_PORT;
  n["requests"] = ntpRequests;
  n["replies"]  = ntpReplies;
  sendJson(200, doc);
}
```

`/status` is for health checks. It does not include the SSID or the IP address. Its
`rtc.valid` runs `rtcValidNow()`, which reads the RTC over I2C. The `ntp_server`
counters are described in section 3.11.

#### `handleNotFound()`: 404 or 405

```cpp
void handleNotFound() {
  String uri = server.uri();
  if (uri == "/settz" || uri == "/settz/" || uri == "/resettz" || uri == "/resettz/" ||
      uri == "/setformat" || uri == "/setformat/" ||
      uri == "/setbrightness" || uri == "/setbrightness/" || uri == "/testfont" || uri == "/testfont/") {
    sendError(405, "method not allowed, use POST");
  } else if (uri == "/ping" || uri == "/ping/" || uri == "/time" || uri == "/time/" ||
             uri == "/rtc" || uri == "/rtc/" || uri == "/status" || uri == "/status/") {
    sendError(405, "method not allowed, use GET");
  } else {
    sendError(404, "not found");
  }
}
```

This handler runs when no route matches. If the path is a known endpoint but
the wrong method was used (for example, `GET /settz`), it returns 405 and says
which method to use. Any other path returns 404.

#### `setupApi()`: register the routes

```cpp
void setupApi() {
  server.enableCORS(true);   // Access-Control-Allow-Origin: * on every response (Swagger UI)
  server.on("/ping",     HTTP_GET,  handlePing);
  server.on("/ping/",    HTTP_GET,  handlePing);
  server.on("/time",     HTTP_GET,  handleTime);
  server.on("/time/",    HTTP_GET,  handleTime);
  server.on("/rtc",      HTTP_GET,  handleRtc);
  server.on("/rtc/",     HTTP_GET,  handleRtc);
  server.on("/status",   HTTP_GET,  handleStatus);
  server.on("/status/",  HTTP_GET,  handleStatus);
  server.on("/settz",    HTTP_POST, handleSetTz);
  server.on("/settz/",   HTTP_POST, handleSetTz);
  server.on("/resettz",  HTTP_POST, handleResetTz);
  server.on("/resettz/", HTTP_POST, handleResetTz);
  server.on("/setformat",  HTTP_POST, handleSetFormat);
  server.on("/setformat/", HTTP_POST, handleSetFormat);
  server.on("/setbrightness",  HTTP_POST, handleSetBrightness);
  server.on("/setbrightness/", HTTP_POST, handleSetBrightness);
  server.on("/testfont",  HTTP_POST, handleTestFont);
  server.on("/testfont/", HTTP_POST, handleTestFont);
  // Preflight for all API paths (OPTIONS on unknown paths still gets 404 from handleNotFound).
  const char* const apiPaths[] = {"/ping", "/ping/", "/time", "/time/", "/rtc", "/rtc/",
                                  "/status", "/status/", "/settz", "/settz/",
                                  "/resettz", "/resettz/", "/setformat", "/setformat/",
                                  "/setbrightness", "/setbrightness/", "/testfont", "/testfont/"};
  for (const char* path : apiPaths) server.on(path, HTTP_OPTIONS, handlePreflight);
  server.onNotFound(handleNotFound);
  server.begin();
}
```

Each route is listed with and without a trailing slash, so both forms work.
`server.begin()` starts listening. The CORS lines are explained in the next section.

#### CORS: the preflight and the apiPaths loop

The Swagger UI runs at `http://127.0.0.1:8099`, which is a different origin from the
device. Browsers send an `OPTIONS` preflight before a cross-origin `POST` with a JSON
body. The browser only sends the real request if the device answers the preflight
with CORS headers.

`server.enableCORS(true)` adds `Access-Control-Allow-Origin: *` to every response,
which is the header the browser checks on the real reply. The preflight itself is
answered by `handlePreflight()`:

```cpp
void handlePreflight() {
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  server.sendHeader("Access-Control-Max-Age", "86400");
  server.send(204);
}
```

- `204` means "no content". The preflight has no body to return.
- `Access-Control-Allow-Methods` lists the methods the API uses.
- `Access-Control-Allow-Headers: Content-Type` allows the `Content-Type: application/json`
  header that the POST requests send.
- `Access-Control-Max-Age: 86400` lets the browser cache the answer for one day.

The loop registers that handler for every API path, with and without a trailing slash,
the same as the real routes:

```cpp
  const char* const apiPaths[] = {"/ping", "/ping/", "/time", "/time/", "/rtc", "/rtc/",
                                  "/status", "/status/", "/settz", "/settz/",
                                  "/resettz", "/resettz/", "/setformat", "/setformat/",
                                  "/setbrightness", "/setbrightness/", "/testfont", "/testfont/"};
  for (const char* path : apiPaths) server.on(path, HTTP_OPTIONS, handlePreflight);
```

A new endpoint needs its path added to `apiPaths` as well, or the browser will fail its
preflight. An `OPTIONS` request to any other path still gets the 404 from
`handleNotFound()`. To check the preflight from a terminal, use the `curl -i -X OPTIONS`
command in `swagger/README.md`.

### 3.6 WiFi and mDNS

#### `handleWifi()`: detect the connection

```cpp
void handleWifi() {
  wl_status_t status = WiFi.status();
  bool connected = status == WL_CONNECTED;

  // While not connected, report why every 5 s (serial only).
  static uint32_t lastReport = 0;
  if (!connected && strlen(WIFI_SSID) > 0 && millis() - lastReport >= 5000) {
    lastReport = millis();
    Serial.printf("WiFi not connected: %s (status %d)\n", wifiStatusText(status), (int)status);
  }
  if (connected && !wasConnected) {
    Serial.printf("WiFi connected, IP %s\n", WiFi.localIP().toString().c_str());
    everConnected = true;
    failureMode   = false;
    failureKind   = MSG_NONE;
    failArmed     = false;
    if (!ntpUdpStarted) {
      ntpUdp.begin(NTP_SERVER_PORT);               // survives reconnects, so only once
      ntpUdpStarted = true;
    }
    char text[sizeof(msgBuf)];                     // not msgBuf: it may be scrolling right now
    snprintf(text, sizeof(text), "WiFi connected!  IP %s  or %s.local",
             WiFi.localIP().toString().c_str(), HOSTNAME);
    startScroll(MSG_CONNECTED, text, false);
    // Start (or restart) SNTP now that the network is up. The first request
    // goes out immediately instead of failing offline and backing off (15 s+).
    configTime(currentTz.c_str(), NTP_SERVER_1, NTP_SERVER_2);
    Serial.println(F("NTP sync requested"));
```

`handleWifi()` runs on every pass of `loop()`. It compares the current WiFi
state with `wasConnected` to find the moment the connection comes up. That
transition is the only time the sketch starts NTP. Each pass also reports the reason
while disconnected (every 5 s, see below) and calls `wifiMessages()` to choose the
scroll (section 3.8).

The same branch opens UDP port 123 for the NTP server (section 3.11). It runs once,
because the UDP socket survives WiFi reconnects. `failArmed` is reset so the failure
message plays again if the connection is lost and later fails.

`configTime()` starts SNTP with the servers and the current timezone. It is
called at the moment WiFi comes up, not in `setup()`. The comment explains why:
if SNTP started before the network was ready, its first request would fail,
and SNTP would back off for 15 seconds or more before trying again. Starting
it on connect means the first request goes out straight away. Calling it again
after a reconnect restarts SNTP cleanly.

mDNS starts only once, and only after the first connection:

```cpp
    if (!mdnsStarted && MDNS.begin(HOSTNAME)) {
      MDNS.addService("http", "tcp", 80);
      mdnsStarted = true;
      Serial.printf("mDNS: http://%s.local/\n", HOSTNAME);
    }
  } else if (!connected && wasConnected) {
    Serial.println(F("WiFi lost, reconnecting..."));
    lostArmed = false;                             // play the lost scroll right away
  }
  wasConnected = connected;
  wifiMessages(status, connected);
  if (mdnsStarted) MDNS.update();
}
```

- `MDNS.begin(HOSTNAME)` makes the device answer to `esp8266clock.local`.
- `MDNS.addService("http", "tcp", 80)` tells other devices that a web service is on port 80.
- `MDNS.update()` must be called regularly so the responder keeps working. It runs on every loop pass once mDNS has started.

#### Diagnostics while disconnected

While not connected, `handleWifi()` prints the reason every 5 seconds, using
`wifiStatusText()` to turn `WiFi.status()` into text (see
[README: WiFi troubleshooting](README.md#wifi-troubleshooting)):

```cpp
const char* wifiStatusText(wl_status_t s) {
  switch (s) {
    case WL_NO_SSID_AVAIL:   return "SSID not found (check name/case, must be 2.4 GHz)";
    case WL_WRONG_PASSWORD:  return "wrong password";
    // ... connect failed, connection lost, disconnected / still trying, idle
  }
}
```

### 3.7 `setup()` and `loop()`

`setup()` runs once at boot. Here it is in steps, with the key lines:

1. **Serial and display.**

    ```cpp
    Serial.begin(115200);
    display.begin();
    display.setIntensity(INTENSITY);   // until the stored value is loaded below
    display.setTextAlignment(PA_CENTER);
    display.displayClear();
    ```

2. **Filesystem, timezone, format and brightness.** The sketch mounts LittleFS, then loads the saved timezone, display format and brightness. If nothing is stored, it uses UTC, `HHMM` and the `INTENSITY` brightness. The brightness is applied as soon as it is loaded.

    ```cpp
    fsOk = LittleFS.begin();   // formats the partition automatically if it can't mount
    if (!fsOk) Serial.println(F("LittleFS mount failed: timezone won't be saved"));
    currentTz = loadTz();
    showSeconds = loadShowSeconds();
    brightness = loadBrightness();
    display.setIntensity(brightness);
    Serial.printf("TZ: %s, format: %s, brightness: %u\n", currentTz.c_str(),
                  showSeconds ? "HH MM SS" : "HHMM", brightness);
    ```

    The boot line shows all three settings, for example `TZ: IST-5:30, format: HHMM, brightness: 1`.

3. **RTC.** `setupRtc()` runs before WiFi, so a valid RTC shows the time within
   about a second of boot. It blocks for at most about 1.1 s while it waits for
   a second edge. Section 3.10 explains it.

    ```cpp
    setupRtc();                 // before WiFi: a valid RTC makes the clock show right away
    ```

4. **Time callback and local timezone.** The callback sets `timeSynced` and the time
   source when NTP delivers a time, and asks `loop()` to write the RTC. `setTZ()`
   applies the timezone so local time is right from the start. SNTP is not started here.

    ```cpp
    settimeofday_cb([](bool fromSntp) {
      if (!fromSntp) return;                     // our own settimeofday (RTC load)
      if (!timeSynced) Serial.println(F("NTP: first sync done"));
      timeSynced        = true;
      timeSource        = SRC_NTP;
      lastNtpSyncMs     = millis();
      rtcWritePendingMs = millis();
      rtcWritePending   = true;                  // I2C happens in loop(), not in the SNTP/lwIP context
    });
    setTZ(currentTz.c_str());   // SNTP itself is started in handleWifi() once WiFi is up
    ```

5. **WiFi.** Credentials come from `secrets.h`. If `WIFI_SSID` is empty, the
   sketch prints a hint instead of connecting.

   Modem sleep is turned off with `WiFi.setSleepMode(WIFI_NONE_SLEEP)`. Modem
   sleep was the default, and it made `esp8266clock.local` lookups fail now and
   then (`curl: (6) Could not resolve host`), because the radio missed the
   multicast packets that mDNS uses. Keeping the radio awake costs a little
   current, which does not matter on USB power.

    ```cpp
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    // Keep the radio awake. In the default modem-sleep mode the ESP8266 misses
    // multicast packets, so mDNS lookups of esp8266clock.local fail now and then.
    WiFi.setSleepMode(WIFI_NONE_SLEEP);
    WiFi.hostname(HOSTNAME);
    WiFi.setAutoReconnect(true);
    ```

6. **API.** `setupApi()` registers the routes and starts the server.

`loop()` runs over and over. Each pass does three things:

```cpp
void loop() {
  handleWifi();
  server.handleClient();
  serviceRtc();
  serviceNtpServer();
  updateDisplay();
}
```

- `handleWifi()` watches the connection, starts NTP and mDNS, and services mDNS.
- `server.handleClient()` handles any waiting HTTP request.
- `serviceRtc()` does the RTC write that follows an NTP sync, and the hourly
  RTC-to-system re-sync while NTP is down. It never blocks (section 3.10).
- `serviceNtpServer()` answers up to four NTP requests per pass (section 3.11).
- `updateDisplay()` refreshes the matrix, at most every 50 ms.

Nothing in `loop()` blocks for long, so the web server and display stay responsive.

### 3.8 Scrolling status messages

WiFi events show as scrolling text on the matrix. The code uses a few globals
and three functions: `startScroll()`, `serviceScroll()` and `wifiMessages()`.
`updateDisplay()` checks the font test, then calls `serviceScroll()` first, and returns early while the test or a
message is running.

#### Message kinds and priorities

```cpp
enum MsgKind : uint8_t {
  MSG_NONE, MSG_CONNECTED, MSG_FAIL_NOSSID, MSG_FAIL_PASSWORD, MSG_FAIL_GENERIC, MSG_LOST, MSG_NOCREDS
};
uint8_t msgPriority(MsgKind k) {
  switch (k) {
    case MSG_CONNECTED:                                          return 1;
    case MSG_FAIL_NOSSID: case MSG_FAIL_PASSWORD: case MSG_FAIL_GENERIC: return 3;
    case MSG_LOST:                                               return 4;
    case MSG_NOCREDS:                                            return 5;
    default:                                                     return 255;
  }
}
char    msgBuf[160];             // must outlive the scroll: Parola keeps the pointer
MsgKind activeMsg  = MSG_NONE;   // MSG_NONE = no scroll running, clock/status words are drawn
bool    msgLoop    = false;      // restart the scroll when it ends
```

- `MSG_NONE` means no scroll is running.
- `msgPriority()` gives each kind a number. A **lower number wins**:

| Kind | Priority | Message |
|------|----------|---------|
| `MSG_CONNECTED` | 1 | `WiFi connected!  IP <ip>  or esp8266clock.local` |
| `MSG_FAIL_NOSSID`, `MSG_FAIL_PASSWORD`, `MSG_FAIL_GENERIC` | 3 | The three `WiFi failed` messages |
| `MSG_LOST` | 4 | `WiFi lost - reconnecting... (reboot if it persists)` |
| `MSG_NOCREDS` | 5 | `No WiFi set - edit include/secrets.h and re-upload` |

So a connected message beats a failure message, a failure beats a lost
message, and a lost message beats the no-credentials message.

- `activeMsg` holds the kind that is running now.
- `msgLoop` says whether the scroll starts again when it ends.

#### Why msgBuf is a global

```cpp
char    msgBuf[160];             // must outlive the scroll: Parola keeps the pointer
```

`displayText()` is given the address of `msgBuf`. It does not copy the text.
MD_Parola keeps that pointer and reads the characters on each `displayAnimate()`
call, for the whole scroll. If the buffer were a local array in `startScroll()`,
the pointer would point to stack memory that is gone after the function returns.

Callers pass a string literal or their own local buffer. `startScroll()` copies
the text into `msgBuf` only when it accepts the message. The connected message
is built in a local buffer in `handleWifi()`, because `msgBuf` may be scrolling
at that moment.

#### `startScroll()`: when a message replaces the running one

```cpp
void startScroll(MsgKind kind, const char* text, bool loop) {
  if (fontTestActive) return;                      // the font test owns the display
  if (activeMsg != MSG_NONE) {
    if (kind == activeMsg) return;
    if (msgPriority(kind) > msgPriority(activeMsg)) return;
  }
  strlcpy(msgBuf, text, sizeof(msgBuf));
  activeMsg = kind;
  msgLoop   = loop;
  display.setFont(nullptr);
  display.setCharSpacing(1);
  display.displayClear();
  display.displayText(msgBuf, PA_LEFT, SCROLL_SPEED_MS, 0, PA_SCROLL_LEFT, PA_SCROLL_LEFT);
  Serial.printf("Display: scroll \"%s\"\n", msgBuf);
}
```

While the font test runs (`fontTestActive`), `startScroll()` returns at once, so a
message offered during the test is dropped. The lost message is picked up again after
the test, because `lostArmed` stays false until it starts. The rules below apply when
the test is not running.

The rules, in order:

1. The same kind as the running message: return. A message that is already
   scrolling is never restarted.
2. A lower priority (higher number) than the running message: return. The new
   message is dropped.
3. Otherwise, a higher priority, or a different kind with the same priority,
   replaces the running message. Two failure messages therefore replace each
   other, so the latest definitive reason is the one shown.

The default font and spacing 1 are set here because the clock may have been
using the narrow seconds font before the scroll.

#### `serviceScroll()`: one step per loop pass

```cpp
bool serviceScroll() {
  if (activeMsg == MSG_NONE) return false;
  if (!display.displayAnimate()) return true;      // still scrolling
  Serial.println(F("Display: scroll done"));
  if (msgLoop) {
    display.displayReset();                        // same text again
    Serial.printf("Display: scroll \"%s\"\n", msgBuf);
    return true;
  }
  activeMsg = MSG_NONE;
  display.setTextAlignment(PA_CENTER);
  display.displayClear();
  forceRedraw  = true;                             // showText cache is stale after an animation
  lastShownKey = -1;                               // redraw the clock right away
  return false;
}
```

- `displayAnimate()` moves the text one step per call. It returns false while
  the pass is still running, so `serviceScroll()` returns true and the rest of
  `updateDisplay()` is skipped.
- When a pass ends, the code prints `Display: scroll done`.
- **Looping message** (`msgLoop` is true): `displayReset()` starts the same text
  again, the serial line prints again, and `activeMsg` stays set.
- **One-shot message** (`msgLoop` is false): `activeMsg` goes back to `MSG_NONE`,
  and the alignment is set back to `PA_CENTER` for the clock and status words.
  The matrix is cleared. `showText()` keeps a cache of what it last drew, and
  the animation has changed the matrix since then, so `forceRedraw` is set. The
  cache check in `showText()` reads:

```cpp
  if (!forceRedraw && narrow == shownNarrow && strcmp(shown, text) == 0) return;
  forceRedraw = false;
```

  `lastShownKey = -1` makes `updateDisplay()` redraw the clock on its next run,
  within 50 ms.

#### `wifiMessages()`: choosing the message

`handleWifi()` calls `wifiMessages()` on every loop pass, after the connect
branch. It decides which message, if any, should show.

```cpp
void wifiMessages(wl_status_t status, bool connected) {
  if (connected) return;
  if (strlen(WIFI_SSID) == 0) {
    playFailure(MSG_NOCREDS);
    return;
  }
  if (everConnected) {
    // Lost: once and then every WIFI_LOST_REPEAT_MS while the clock runs; loop if there is no time.
    if (activeMsg != MSG_NONE || fontTestActive) return;   // re-evaluated after the font test
    if (!timeValid() || !lostArmed || millis() - lastLostMs >= WIFI_LOST_REPEAT_MS) {
      lostArmed = true;
      lastLostMs = millis();
      startScroll(MSG_LOST, "WiFi lost - reconnecting... (reboot if it persists)", !timeValid());
    }
    return;
  }
  // Never connected yet: static "WIFI" until the timeout, unless the status is definitive.
  bool definitive = status == WL_NO_SSID_AVAIL || status == WL_WRONG_PASSWORD ||
                    status == WL_CONNECT_FAILED;
  if (!failureMode && !definitive && millis() - wifiBeginMs < WIFI_CONNECT_TIMEOUT_MS) return;
  if (!failureMode || definitive) {                // keep the last definitive reason, don't flap
    failureMode = true;
    failureKind = status == WL_NO_SSID_AVAIL ? MSG_FAIL_NOSSID :
                  status == WL_WRONG_PASSWORD ? MSG_FAIL_PASSWORD : MSG_FAIL_GENERIC;
  }
  playFailure(failureKind);
}
```

The decision flow:

1. **Connected:** return. The connected message is started in `handleWifi()`,
   not here.
2. **No SSID:** `playFailure(MSG_NOCREDS)`. With no valid time it loops. Otherwise it
   plays once, then every 60 s (see the failure text subsection below).
3. **Already connected once (`everConnected`):** this is the lost branch.
   - If any message is running, or the font test is, return.
   - Start the lost message when there is no valid time (it loops), when
     `lostArmed` is false, or when `WIFI_LOST_REPEAT_MS` has passed since the last
     start. `handleWifi()` sets `lostArmed` to false when the link drops, so the
     message plays at once:

```cpp
    Serial.println(F("WiFi lost, reconnecting..."));
    lostArmed = false;                             // play the lost scroll right away
```

4. **Never connected:** the status is *definitive* when it is `WL_NO_SSID_AVAIL`,
   `WL_WRONG_PASSWORD` or `WL_CONNECT_FAILED`. Until a definitive status shows
   up, or `WIFI_CONNECT_TIMEOUT_MS` has passed since `wifiBeginMs`, nothing
   scrolls and `updateDisplay()` shows the static `WIFI` word.
   After that, `failureMode` is set and the message is picked by status:
   `WL_NO_SSID_AVAIL` gives the `network <SSID> not found` message,
   `WL_WRONG_PASSWORD` gives the wrong-password message, and anything else gives
   the generic message. The generic message therefore appears after the timeout,
   or at once on `WL_CONNECT_FAILED`.
5. **`failureMode` keeps the last definitive reason:** once set, only a later
   definitive status changes the message. A non-definitive status such as
   `WL_DISCONNECTED` or `WL_IDLE_STATUS` does not switch the text back to the
   generic message.

When the connection comes up, `handleWifi()` clears `failureMode` and starts the
connected message:

```cpp
    everConnected = true;
    failureMode   = false;
    failureKind   = MSG_NONE;
    failArmed     = false;
    if (!ntpUdpStarted) {
      ntpUdp.begin(NTP_SERVER_PORT);               // survives reconnects, so only once
      ntpUdpStarted = true;
    }
    char text[sizeof(msgBuf)];                     // not msgBuf: it may be scrolling right now
    snprintf(text, sizeof(text), "WiFi connected!  IP %s  or %s.local",
             WiFi.localIP().toString().c_str(), HOSTNAME);
    startScroll(MSG_CONNECTED, text, false);
```

Because `MSG_CONNECTED` has the highest priority, it replaces a looping failure
or lost message.

#### `failureText()` and `playFailure()`: the no-time suffix and repeats

Failure messages now depend on whether the clock has a time. `failureText()` builds the
text, and `playFailure()` decides how often it plays:

```cpp
void failureText(MsgKind kind, char* out, size_t n) {
  switch (kind) {
    case MSG_NOCREDS:
      strlcpy(out, "No WiFi set - edit include/secrets.h and re-upload", n);
      break;
    case MSG_FAIL_NOSSID:
      snprintf(out, n, "WiFi failed: network %s not found - check SSID (2.4 GHz only) and reboot", WIFI_SSID);
      break;
    case MSG_FAIL_PASSWORD:
      strlcpy(out, "WiFi failed: wrong password - check password and reboot", n);
      break;
    default:
      strlcpy(out, "WiFi failed - check SSID / password and reboot", n);
      break;
  }
  if (!timeValid()) strlcat(out, rtcPresent ? "  -  No time: RTC not set" : "  -  No time: RTC not found", n);
}

void playFailure(MsgKind kind) {
  if (activeMsg == kind) return;
  char text[sizeof(msgBuf)];
  if (!timeValid()) {
    failureText(kind, text, sizeof(text));
    startScroll(kind, text, true);                 // no time: loop
    return;
  }
  if (activeMsg != MSG_NONE || fontTestActive) return;   // re-evaluated after the font test
  if (!failArmed || millis() - lastFailMs >= WIFI_LOST_REPEAT_MS) {
    failArmed  = true;
    lastFailMs = millis();
    failureText(kind, text, sizeof(text));
    startScroll(kind, text, false);                // clock running: once, then every 60 s
  }
}
```

- The suffix is added only when `timeValid()` is false. `rtcPresent` picks the wording:
  `RTC not set` means the module was found but its time is not valid, and
  `RTC not found` means the module did not answer on I2C.
- With no time, the message loops, so it is the only thing on the matrix. With a
  valid time (from the RTC, or NTP after an outage), the message plays once. It
  repeats every `WIFI_LOST_REPEAT_MS` (60 s), so the clock is not hidden for long.
- `failArmed` is cleared when WiFi connects (section 3.6), so the next failure plays
  again straight away.
- `wifiMessages()` calls `playFailure()` for the no-credentials message, the first-connect
  failure messages and the status-based choice. It no longer calls `startScroll()`
  with fixed text for these.

#### Serial lines

- `Display: scroll "<text>"` prints when a scroll starts, and again each time a
  looping message restarts.
- `Display: scroll done` prints at the end of each pass, for both looping and
  one-shot messages.

```
Display: scroll "WiFi connected!  IP <ip>  or esp8266clock.local"
Display: scroll done
```

#### Constants

The three constants that set the timing are listed in section 6. They are
`WIFI_CONNECT_TIMEOUT_MS`, `WIFI_LOST_REPEAT_MS` and `SCROLL_SPEED_MS`.

### 3.9 Font test (`POST /testfont`)

`POST /testfont` checks both fonts on the real matrix. The test has 20 steps of
`FONT_TEST_STEP_MS` (1 s) each, so it runs for 20 s:

- Steps 0 to 9 show `dddd` in the default font, one digit per step.
- Steps 10 to 19 show `dd:dd:dd` in the narrow font, one digit per step. The colons
  are blank columns (section 5).

It works like the scrolls. A flag (`fontTestActive`) says the test owns the display,
`startFontTest()` sets it up, and `serviceFontTest()` runs one step at a time from
`updateDisplay()`. Nothing blocks, so the web server keeps answering during the test.

#### `startFontTest()`: start the test

```cpp
void startFontTest() {
  if (activeMsg != MSG_NONE) {                     // abort a running scroll, leave no stale state
    activeMsg = MSG_NONE;
    msgLoop   = false;
  }
  display.setTextAlignment(PA_CENTER);             // a scroll leaves PA_LEFT behind
  display.displayClear();
  fontTestActive = true;
  fontTestStep   = -1;                             // first service call advances to step 0
  fontTestStepMs = millis() - FONT_TEST_STEP_MS;
  Serial.println(F("Font test: start"));
}
```

- A running scroll is stopped first: `activeMsg` and `msgLoop` are cleared. The scroll
  would otherwise keep the display until it finished.
- A scroll leaves the alignment at `PA_LEFT`, so the test sets `PA_CENTER` again.
- `fontTestStep` starts at -1, so the first call to `serviceFontTest()` moves to step 0.
- `fontTestStepMs` is set one step in the past. The step timer has already expired, so
  step 0 is drawn at once, not after one more second.

#### `serviceFontTest()`: one step per second

```cpp
void serviceFontTest() {
  if (millis() - fontTestStepMs < FONT_TEST_STEP_MS) return;
  fontTestStepMs = millis();
  fontTestStep++;
  if (fontTestStep >= (int8_t)FONT_TEST_STEPS) {
    fontTestActive = false;
    display.setTextAlignment(PA_CENTER);
    display.displayClear();
    forceRedraw  = true;                           // showText re-applies font and spacing
    lastShownKey = -1;                             // clock/status word redraws right away
    Serial.println(F("Font test: done"));
    return;
  }
  bool narrow = fontTestStep >= 10;
  char d = '0' + (fontTestStep % 10);
  char text[9];
  if (narrow) snprintf(text, sizeof(text), "%c%c:%c%c:%c%c", d, d, d, d, d, d);
  else        snprintf(text, sizeof(text), "%c%c%c%c", d, d, d, d);
  forceRedraw = true;                              // text may equal the cache
  showText(text, narrow);
  Serial.printf("Font test: %s %s\n", narrow ? "narrow" : "default", text);
}
```

- The first check returns until `FONT_TEST_STEP_MS` has passed since the last step.
  Then the step counter goes up by one.
- When the counter reaches `FONT_TEST_STEPS` (20), the test ends. The display is
  cleared, `forceRedraw` and `lastShownKey = -1` make the clock or status word redraw
  right away, and `fontTestActive` is cleared. The restore is in this branch, so the
  clock comes back without a reboot.
- `d` is the digit for the step (`step % 10`). Steps 0 to 9 use the default font and
  steps 10 to 19 use the narrow font. The narrow text is eight characters, which fits
  the `text[9]` buffer with its terminator.
- `forceRedraw` is set before every step, so `showText()` draws the step even when the
  cache holds the same text. For example, the clock may have shown `0000` when the
  test began, and step 0 is also `0000`.

While the test runs, `updateDisplay()` calls only `serviceFontTest()` and returns, so
the clock and the scrolls are paused. `startScroll()` drops new messages, and
`wifiMessages()` holds the lost message back (section 3.8).

### 3.10 Time sources and the RTC

#### The time-source model

The clock can get its time from the DS3231 or from NTP. The global `timeSource`
records which one is in use now:

```cpp
enum TimeSource : uint8_t { SRC_NONE, SRC_RTC, SRC_NTP };
volatile TimeSource timeSource = SRC_NONE;
bool timeValid() { return timeSource != SRC_NONE; }
```

- `SRC_NONE`: no valid time. The display shows a status word or a failure message,
  and `/time` returns 503.
- `SRC_RTC`: the system clock was set from the DS3231, and NTP is not providing time.
- `SRC_NTP`: the system clock was set by the last NTP sync, and that sync is recent.

`timeValid()` is true for either of the last two. The source name in the JSON
(`timeSourceName()`) is `none`, `rtc` or `ntp`.

These globals work with the source:

- `timeSynced` is true once NTP has synced at least once this boot. It never goes back to false.
- `lastNtpSyncMs` is the `millis()` value at the last NTP sync. `NTP_STALE_MS` is
  measured from it.
- `lastRtcLoadMs` is the `millis()` value at the last RTC-to-system load. The NTP
  server uses it as its reference time when the source is `rtc`.

The `volatile` qualifier is needed because the NTP callback changes `timeSource`
from the lwIP context, not from `loop()`.

| Event | `timeSource` afterwards |
|-------|-------------------------|
| Boot, RTC found and valid | `SRC_RTC` (`setupRtc()`) |
| Boot, RTC not found or not valid | `SRC_NONE` |
| NTP sync (the callback), any time | `SRC_NTP` |
| Hourly re-sync from the RTC, while the source is `SRC_RTC` | stays `SRC_RTC` |
| Hourly re-sync from the RTC, while NTP is stale (no sync for more than 2 h) | `SRC_RTC` |
| Hourly check while NTP is fresh | no re-sync, stays `SRC_NTP` |

#### `setupRtc()`: load the RTC at boot

`setupRtc()` runs in `setup()` before WiFi starts. It is the only blocking part
of the RTC code, and it blocks for at most about 1.1 s.

```cpp
void setupRtc() {
  Wire.begin(D2, D1);                            // SDA = D2, SCL = D1
  rtcPresent = rtc.begin(&Wire);
  if (!rtcPresent) {
    Serial.println(F("RTC: not found (check SDA=D2, SCL=D1)"));
    return;
  }
  rtc.disable32K();                              // 32K and SQW pins are unused: saves backup-cell current
  rtc.writeSqwPinMode(DS3231_OFF);
  ...
  rtcOsfAtBoot = rtc.lostPower();                // remembered: the first NTP write clears the flag
  DateTime t = rtc.now();
  lastRtcReadMs = millis();
  if (rtcOsfAtBoot) {
    Serial.println(F("RTC: lost power (oscillator stopped) - time invalid, waiting for NTP"));
    return;
  }
  if (!rtcYearOk(t)) {
    Serial.printf("RTC: time not set (year %d) - waiting for NTP\n", (int)t.year());
    return;
  }
  rtcValidAtBoot = true;
  uint8_t sec = t.second();
  uint32_t start = millis();
  while (millis() - start < 1100) {              // second edge for accuracy
    yield();
    DateTime n = rtc.now();
    if (n.second() != sec) { t = n; break; }
  }
  setSystemTime(t.unixtime());
  timeSource    = SRC_RTC;
  lastRtcLoadMs = millis();
  ...
}
```

- `Wire.begin(D2, D1)` puts the I2C bus on D2 (SDA) and D1 (SCL). `rtc.begin()` returns
  false when nothing answers at the DS3231 address, and the clock then runs NTP-only.
- The 32K output and the SQW pin are turned off. Neither is wired, and both draw
  current from the backup cell.
- The RTC is read only when the oscillator-stop flag is clear and the year is in
  the valid range (`RTC_MIN_YEAR` to `RTC_MAX_YEAR`). Otherwise it stays unused and
  the clock waits for NTP.
- The loop waits for the RTC seconds to change, so the system clock starts on a second
  edge. That is why the clock appears within about a second of boot.
- `RTC_TEST_CLEAR` is a build flag, not a constant in the file. When it is defined,
  `setupRtc()` writes 2000-01-01 to the RTC before the checks. Use it only for tests
  (see the README). Build with `PLATFORMIO_BUILD_FLAGS=-DRTC_TEST_CLEAR`.

Serial lines from `setupRtc()`:

```
RTC: time loaded, 2026-12-08T17:28:33Z
RTC: lost power (oscillator stopped) - time invalid, waiting for NTP
RTC: time not set (year 2000) - waiting for NTP
RTC: not found (check SDA=D2, SCL=D1)
```

#### The NTP callback: request the RTC write

The `settimeofday_cb()` callback (section 3.7) only sets flags. The I2C write
happens in `loop()`, so it never runs in the lwIP context:

```cpp
settimeofday_cb([](bool fromSntp) {
  if (!fromSntp) return;                       // our own settimeofday (RTC load)
  if (!timeSynced) Serial.println(F("NTP: first sync done"));
  timeSynced        = true;
  timeSource        = SRC_NTP;
  lastNtpSyncMs     = millis();
  rtcWritePendingMs = millis();
  rtcWritePending   = true;                    // I2C happens in loop(), not in the SNTP/lwIP context
});
```

`setSystemTime()` calls `settimeofday()` with `fromSntp` false, so the callback
returns at once. That is how the RTC load does not set `timeSynced`, and does not
trigger a write back to the RTC.

#### `serviceRtc()`: write after NTP, re-sync from the RTC

`serviceRtc()` runs on every `loop()` pass. It does two things, and neither blocks.

**1. Write after an NTP sync.** The RTC is written only just after a second
boundary, so the value written is off by well under a second:

```cpp
void serviceRtc() {
  if (!rtcPresent) return;
  uint32_t nowMs = millis();

  if (rtcWritePending) {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    // Write just after a second boundary so the RTC is off by well under a second.
    if (tv.tv_usec < 20000 || nowMs - rtcWritePendingMs > 1500) {
      rtc.adjust(DateTime((uint32_t)tv.tv_sec));
      rtcWritePending = false;
      lastRtcWriteMs  = nowMs;
      rtcWriteCount++;
      Serial.println(F("RTC: updated from NTP"));
    }
    return;
  }
  ...
}
```

- The write waits until the microseconds part is under 20 ms (just after a second
  edge). If that does not happen within 1.5 s, it writes anyway.
- `rtc.adjust()` also clears the oscillator-stop flag, which is why the boot value is
  saved in `rtcOsfAtBoot` first.

**2. Hourly re-sync from the RTC.** While NTP is down, the system clock is read from
the RTC once an hour, and it is set on a second edge:

```cpp
  static bool     resyncActive = false;
  static uint8_t  resyncSec    = 0;
  static uint32_t resyncStartMs = 0, lastPollMs = 0, lastResyncMs = 0;

  if (!resyncActive) {
    bool ntpStale = timeSynced && nowMs - lastNtpSyncMs > NTP_STALE_MS;
    if (nowMs - lastResyncMs < RTC_RESYNC_INTERVAL_MS) return;
    if (!(timeSource == SRC_RTC || ntpStale)) return;
    lastResyncMs = nowMs;                        // next try in an hour, whatever happens
    if (!rtcValidNow()) return;
    resyncSec     = rtc.now().second();
    resyncStartMs = lastPollMs = nowMs;
    resyncActive  = true;
    return;
  }

  if (nowMs - lastPollMs < 5) return;            // poll the RTC every 5 ms for the next second edge
  ...
  resyncActive = false;
  if (!rtcYearOk(n) || rtc.lostPower()) return;
  long drift = (long)n.unixtime() - (long)time(nullptr);
  setSystemTime(n.unixtime());
  lastRtcLoadMs = nowMs;
  if (timeSource == SRC_NTP) timeSource = SRC_RTC;   // NTP is stale, the RTC is the better source now
  Serial.printf("RTC: system clock re-synced from RTC (drift %ld s)\n", drift);
```

- The check runs once per `RTC_RESYNC_INTERVAL_MS` (one hour). `lastResyncMs` starts at 0,
  so the first check is one hour after boot.
- It runs only when the source is `rtc`, or when NTP is stale (no sync for more than
  `NTP_STALE_MS`, 2 hours). With a fresh NTP sync, the RTC is not read.
- The first poll sets `resyncSec`. The code then polls every 5 ms for the next second
  change, for up to 1.5 s. If no edge comes, it gives up until the next hour.
- After the edge, the system clock is set from the RTC. `drift` is the RTC minus the
  system clock before the set, and it is logged. A stale NTP source switches to `rtc`.
- An RTC that is invalid at this point is not used. The check is retried in an hour.

Serial lines from `serviceRtc()`:

```
RTC: updated from NTP
RTC: system clock re-synced from RTC (drift 0 s)
```

### 3.11 NTP server

`serviceNtpServer()` makes the device an SNTP server on UDP port 123. The socket
starts when WiFi first connects (section 3.6). Each `loop()` pass handles up to four
packets, so a burst of requests cannot hold up the display.

```cpp
void serviceNtpServer() {
  if (!ntpUdpStarted) return;
  for (uint8_t i = 0; i < 4; i++) {
    int len = ntpUdp.parsePacket();
    if (len <= 0) return;
    struct timeval rx;
    gettimeofday(&rx, nullptr);                  // receive timestamp, as early as possible
    uint8_t req[48];
    if (len < 48 || ntpUdp.read(req, 48) != 48 || (req[0] & 7) != 3) {
      ntpUdp.flush();                            // too short or not a client request
      continue;
    }
    ...
    ntpRequests++;
    ...
    ntpUdp.beginPacket(ntpUdp.remoteIP(), ntpUdp.remotePort());
    ntpUdp.write(p, sizeof(p));
    ntpUdp.endPacket();
    ntpReplies++;
  }
}
```

- The receive timestamp is taken before the packet is parsed, so the reply's
  receive time is as early as possible.
- Only mode 3 (client) packets of at least 48 bytes are counted and answered. Others are discarded.
- The reply uses version 3 when the request is version 3, and version 4 for any other version.

#### Packet layout

The reply is 48 bytes, as in RFC 5905. The fields are:

| Bytes | Field | Value in this firmware |
|-------|-------|------------------------|
| 0 | LI, VN, Mode | LI 0 (or 3 when no time), VN echoed (3 or 4), Mode 4 (server) |
| 1 | Stratum | 2 when the source is `ntp`, 3 when it is `rtc`, 0 when there is no time |
| 2 | Poll | copied from the request |
| 3 | Precision | -10 (2^-10 s, about 1 ms) |
| 4 to 7 | Root delay | 0 |
| 8 to 11 | Root dispersion | 0.01 s plus 15 ppm times the age of the reference, capped at 16 s, in 16.16 fixed point |
| 12 to 15 | Reference ID | upstream server IP when stratum 2, the ASCII `RTC` when stratum 3, `INIT` when there is no time |
| 16 to 23 | Reference timestamp | last NTP sync (`lastNtpSyncMs`) or last RTC load (`lastRtcLoadMs`) |
| 24 to 31 | Origin timestamp | the client's transmit timestamp, copied from the request |
| 32 to 39 | Receive timestamp | when the request arrived |
| 40 to 47 | Transmit timestamp | when the reply is sent |

The code that fills the time-dependent fields:

```cpp
    if (!timeValid()) {
      p[0] = (3 << 6) | (vn << 3) | 4;           // LI=3 alarm, stratum 0, refid "INIT"
      memcpy(p + 12, "INIT", 4);
    } else {
      p[0] = (0 << 6) | (vn << 3) | 4;
      uint32_t refMs  = timeSource == SRC_NTP ? lastNtpSyncMs : lastRtcLoadMs;
      uint32_t ageS   = (millis() - refMs) / 1000;
      float    disp   = 0.01f + 15e-6f * ageS;
      ...
      if (timeSource == SRC_NTP) {
        p[1] = 2;
        const ip_addr_t* up = sntp_getserver(0);               // upstream server as reference ID
        uint32_t ip4 = up ? ip_addr_get_ip4_u32(up) : 0;
        memcpy(p + 12, &ip4, 4);                               // already in network byte order
      } else {
        p[1] = 3;
        memcpy(p + 12, "RTC", 4);                              // "RTC\0"
      }
      putTimestamp(p + 16, (uint32_t)(rx.tv_sec - ageS), 0);   // reference = last sync / RTC load
      putTimestamp(p + 32, (uint32_t)rx.tv_sec, (uint32_t)rx.tv_usec);   // receive
      struct timeval tx;
      gettimeofday(&tx, nullptr);
      putTimestamp(p + 40, (uint32_t)tx.tv_sec, (uint32_t)tx.tv_usec);   // transmit
    }
```

- Times are NTP timestamps: seconds since 1900, with `NTP_UNIX_OFFSET` (2208988800) added to
  the Unix time. The fraction is the microseconds scaled to 2^32.
- With no time, the LI bits are 3 (alarm), so the client rejects the reply. Clients
  that check LI will not set the clock from it.
- `sntp_getserver(0)` gives the upstream address the core's SNTP client uses. When that is
  not known, the reference ID is 0.

#### Counters

`ntpRequests` counts valid client requests. `ntpReplies` counts replies sent. Both
are reported by `GET /status` under `ntp_server`. Every 100 requests, the serial
monitor prints `NTP server: N requests, M replies`.

## 4. posix_tz.h walkthrough

This header checks whether a string is a valid POSIX timezone (TZ) string.
POSIX is the standard that defines the `TZ` environment variable. The header
has no Arduino code, so it can be tested on a PC.

### 4.1 The grammar comment

```cpp
//   tz     := std offset [ dst [offset] [ ',' rule ',' rule ] ]
//   std/dst:= 3+ letters | '<' 3+ of [A-Za-z0-9+-] '>'
//   offset := [+-] hh [ ':' mm [ ':' ss ] ]           hh 0-24
//   rule   := date [ '/' time ]
//   date   := 'J' n (1-365) | n (0-365) | 'M' m '.' w '.' d   (m 1-12, w 1-5, d 0-6)
//   time   := [+-] hh [ ':' mm [ ':' ss ] ]           hh 0-167
```

Read it as a recipe:

- A timezone is a **standard name** and an **offset**, for example `UTC0`.
- It may optionally add a **daylight-saving name**, an optional offset, and two **rules**
  (when DST starts, and when it ends).
- A name is at least three letters, or it is wrapped in `<...>` so it can contain
  `+`, `-` and digits.
- An offset is `hh`, `hh:mm` or `hh:mm:ss`, with an optional sign.
- A rule is one of three date forms, optionally followed by `/time`.

### 4.2 The Parser struct

```cpp
struct Parser {
  const char* p;

  bool name() { ... }
  bool number(int lo, int hi, int maxDigits) { ... }
  bool expect(char c) { ... }
  bool hms(int maxHours) { ... }
  bool date() { ... }
  bool rule() { ... }
};
```

`Parser` holds one pointer, `p`, that walks along the string. Each method
reads one piece of the grammar. If a piece matches, the method moves `p`
forward and returns true. If it does not match, it returns false.

- `name()` reads a standard or DST name. A `<...>` name is checked for at least
  three allowed characters and a closing `>`. A plain name needs three or more letters.
- `number(lo, hi, maxDigits)` reads digits, rejects too many digits, and checks the range.
  This is how `M13` (month 13) or `hh` above 24 is caught.
- `expect(c)` requires one specific character, such as `,` or `.`.
- `hms(maxHours)` reads an optional sign, then `hh`, then optional `:mm` and `:ss`.
- `date()` reads `Jn`, `n`, or `Mm.w.d`.
- `rule()` reads a `date()` and an optional `/time`.

### 4.3 `isValid()` flow

```cpp
inline bool isValid(const char* tz, size_t maxLen = 64) {
  if (tz == nullptr || *tz == '\0') return false;
  for (size_t len = 0; tz[len] != '\0'; ++len) {
    if (len + 1 > maxLen) return false;
  }

  detail::Parser ps{tz};
  if (!ps.name() || !ps.hms(24)) return false;   // std + offset (required)
  if (*ps.p == '\0') return true;                // e.g. "UTC0"
```

The steps are:

1. Reject a null pointer or an empty string.
2. Reject a string longer than `maxLen`. The loop stops counting once the limit is passed.
3. Read the standard name and the offset. Both are required.
4. If the string ends here, it is valid.
5. Read the DST name, and an optional DST offset. A DST offset is only
   read when the next character is not `,` or the end of the string.
6. If the string ends here, it is valid (no rules).
7. Otherwise, require `,rule,rule` and then the end of the string.

### 4.4 Example strings

**`UTC0`**

- `name()` reads `UTC`.
- `hms(24)` reads `0`.
- The string ends, so it is valid. This is the default used by the sketch.

**`IST-5:30`**

- `name()` reads `IST`.
- `hms(24)` reads `-5:30`. The minus sign and the `5:30` are one offset.
- The string ends. It is valid, with no DST.

Note the sign. In POSIX, a positive offset means *west* of UTC, so `-5:30`
means **5 hours 30 minutes east** of UTC (India Standard Time, UTC+05:30).
The sign is inverted compared with everyday usage.

**`EST5EDT,M3.2.0,M11.1.0`**

This is US Eastern time with daylight saving.

- Standard name `EST`, offset `5`. That means UTC-5, because positive is west.
- DST name `EDT`. No DST offset is given, so DST is one hour ahead of standard.
- Start rule `M3.2.0`: month 3 (March), week 2, day 0 (Sunday). Clocks move forward on the
  second Sunday in March.
- End rule `M11.1.0`: month 11 (November), week 1, day 0 (Sunday). Clocks move back on the
  first Sunday in November.
- Both rules use the default time of 02:00, since no `/time` is given.

In the `M` form, `m` is the month (1 to 12), `w` is the week (1 to 5, where 5 means the
last one), and `d` is the weekday (0 is Sunday, 6 is Saturday).

## 5. font_digits4.h walkthrough

`include/font_digits4.h` holds the narrow font for seconds mode. The matrix is
32 px wide, and `HH:MM:SS` has to fit in that width. The font is a `PROGMEM`
table in the MD_MAX72XX font format, version 1. It defines only `'0'` to `'9'`
and `':'`. For any other text, switch back to the default font with
`setFont(nullptr)`.

The table, exactly as in the file:

```cpp
MD_MAX72XX::fontType_t digits4x7[] PROGMEM = {
  'F', 1, '0', ':', 8,
  5, 0x3e, 0x41, 0x41, 0x3e, 0x00,  // '0'
  5, 0x00, 0x42, 0x7f, 0x40, 0x00,  // '1'
  5, 0x62, 0x51, 0x49, 0x46, 0x00,  // '2'
  5, 0x22, 0x49, 0x49, 0x36, 0x00,  // '3'
  5, 0x1c, 0x12, 0x7f, 0x10, 0x00,  // '4'
  5, 0x27, 0x45, 0x45, 0x39, 0x00,  // '5'
  5, 0x3e, 0x49, 0x49, 0x30, 0x00,  // '6'
  5, 0x01, 0x71, 0x0d, 0x03, 0x00,  // '7'
  5, 0x36, 0x49, 0x49, 0x36, 0x00,  // '8'
  5, 0x06, 0x49, 0x49, 0x3e, 0x00,  // '9'
  1, 0x00,                          // ':'  (1 px blank group separator)
};
```

### 5.1 The header bytes

The first five values are the header, in the order the file lists them:

| Value | Meaning                                                                              |
|-------|--------------------------------------------------------------------------------------|
| `'F'` | Marks a font in the MD_MAX72XX format.                                               |
| `1`   | Format version 1.                                                                    |
| `'0'` | First ASCII code in the table (0x30).                                                |
| `':'` | Last ASCII code in the table (0x3A). The glyphs run from `'0'` to `':'` in ASCII order. |
| `8`   | Font height, as written in the header. The glyphs use 7 rows (bits 0 to 6).          |

After the header, each glyph is a width byte followed by one byte per column.
Every digit has width `5`. The `':'` glyph has width `1`.

### 5.2 The column bytes

Each column byte is one vertical strip of 8 pixels. Bit 0 is the top row and
bit 6 is the bottom row. Bit 7 is not used. So `0x01` lights only the top row,
and `0x40` lights only the bottom row.

Take the glyph for `'2'`:

```cpp
  5, 0x62, 0x51, 0x49, 0x46, 0x00,  // '2'
```

The column bytes light these rows (row 0 is the top):

| Column | Byte   | Lit rows   |
|--------|--------|------------|
| 0      | `0x62` | 1, 5, 6    |
| 1      | `0x51` | 0, 4, 6    |
| 2      | `0x49` | 0, 3, 6    |
| 3      | `0x46` | 1, 2, 6    |
| 4      | `0x00` | none (blank gap column) |

Drawn with `#` for a lit pixel, the glyph looks like this:

```
row   0 1 2 3 4
  0   . # # . .
  1   # . . # .
  2   . . . # .
  3   . . # . .
  4   . # . . .
  5   # . . . .
  6   # # # # .
```

The top arc, the diagonal and the flat base make a `2`. Column 4 is always
blank, so each digit has 4 columns of ink and 1 column of gap.

### 5.3 Spacing and width

- Each digit is 5 columns wide: 4 columns of ink and a blank column on the
  right. The gap is part of the glyph, so `showText()` sets `setCharSpacing(0)`.
  The default spacing of 1 would add a column after every character, and
  `HH:MM:SS` would need 40 px. It would not fit.
- `':'` is a single blank column. The gap between `HH` and `MM` is the blank
  column of the second `H` plus the blank column of the colon. That is 2 px.
  The gap between `MM` and `SS` is the same.
- The total is `6 x 5 + 2 x 1 = 32 px`, exactly the matrix width. With
  `PA_CENTER` alignment there is no spare space to centre.

The colon is in the text string, but it is drawn as a blank column. The result
is six digits in three groups with no visible colon.

## 6. Where to change things

| What | Where | Notes |
|------|-------|-------|
| Sync interval | `NTP_SYNC_INTERVAL_MS` in `src/main.cpp` | Milliseconds. The default is one hour. The core's minimum is 15 seconds. |
| NTP servers | `NTP_SERVER_1`, `NTP_SERVER_2` in `src/main.cpp` | Any NTP host names work. |
| Default brightness | `INTENSITY` in `src/main.cpp` | Used when no brightness is saved (first boot, or an unreadable file). Default 1. Keep it low when powered from USB. Change the saved value with `POST /setbrightness`. |
| Brightness range | `BRIGHTNESS_MIN`, `BRIGHTNESS_MAX` in `src/main.cpp` | MAX7219 hardware range, 0 to 15. The API rejects values outside it. |
| Brightness file | `BRIGHTNESS_FILE` in `src/main.cpp` | Path of the saved brightness. Default `/brightness.txt`. |
| Font test step length | `FONT_TEST_STEP_MS` in `src/main.cpp` | Milliseconds each step of `POST /testfont` is shown. Default 1000, so the test takes 20 s. |
| Hostname | `HOSTNAME` in `src/main.cpp` | Also changes the mDNS name, for example `HOSTNAME.local`. |
| Max timezone length | `TZ_MAX_LEN` in `src/main.cpp` | Longest timezone string accepted. Keep it at least as long as the longest name you need. |
| Default timezone | `DEFAULT_TZ` in `src/main.cpp` | Used when nothing valid is stored. Defaults to `UTC0`. |
| Display format file | `FORMAT_FILE` in `src/main.cpp` | Path of the saved display format. A missing file means `HHMM`. |
| Narrow digit font | `include/font_digits4.h` | Used only in seconds mode. Each glyph must stay 5 columns wide for `HH:MM:SS` to fit in 32 px. |
| Hardware type, module count, CS pin | `HARDWARE_TYPE`, `MAX_DEVICES`, `CS_PIN` in `src/main.cpp` | Must match the wiring. The default is FC16, 4 modules, CS on D8. |
| WiFi credentials | `include/secrets.h` | Copy from `include/secrets.example.h`. This file is git-ignored. |
| WiFi connect timeout | `WIFI_CONNECT_TIMEOUT_MS` in `src/main.cpp` | Milliseconds. Default 30000. After this long without a connection (and no definitive failure status), the generic `WiFi failed` message replaces the `WIFI` word. |
| Lost message repeat | `WIFI_LOST_REPEAT_MS` in `src/main.cpp` | Milliseconds. Default 60000. How often the `WiFi lost` message repeats while the clock keeps running. |
| Scroll speed | `SCROLL_SPEED_MS` in `src/main.cpp` | Milliseconds per scroll frame. Default 52. A larger value makes the scrolling messages slower. |
| RTC re-sync interval | `RTC_RESYNC_INTERVAL_MS` in `src/main.cpp` | Milliseconds between checks that set the system clock from the RTC while NTP is down. Default one hour. |
| NTP stale limit | `NTP_STALE_MS` in `src/main.cpp` | Age of the last NTP sync after which the RTC is used for the re-sync. Default 2 hours. |
| RTC valid years | `RTC_MIN_YEAR`, `RTC_MAX_YEAR` in `src/main.cpp` | The RTC counts as set only when its year is in this range. Default 2025 to 2099. |
| RTC pins | `Wire.begin(D2, D1)` in `setupRtc()`, `src/main.cpp` | SDA = D2, SCL = D1. Change only if the wiring changes. |
| RTC test flag | `-DRTC_TEST_CLEAR` build flag (not in `platformio.ini`) | Writes 2000-01-01 to the RTC at every boot, to test the "RTC not set" messages. Never leave it in a normal build. |
| Board or USB port settings | `platformio.ini` | For example, `board = d1_mini` for a Wemos D1 mini. |
