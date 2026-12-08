// NTP_time: WiFi + NTP clock on a MAX7219 FC16 4x 8x8 matrix (ESP8266).
//
// - Connects to WiFi (credentials in LittleFS /wifi.json; include/secrets.h is the default on a fresh flash)
// - Setup hotspot "esp8266clock-setup" (captive portal + one setup page, hotspot interface only):
//   hold FLASH (GPIO0) 3 s to open/close it; opens by itself once per boot if WiFi was never set
//   or the first connect fails for WIFI_AP_FALLBACK_MS
// - Advertises itself over mDNS as esp8266clock.local
// - Gets UTC from NTP and re-syncs every NTP_SYNC_INTERVAL_MS
// - Shows local time in military (24 h) format: HHMM, or HH MM SS with seconds on
// - REST API (no web page), see swagger/openapi.yaml (local Swagger UI):
//     POST /settz     {"tz": "<POSIX TZ string>", "zone": "Asia/Kolkata" (optional name)} -> 200 / 400
//     POST /resettz                                -> 200 (back to UTC)
//     POST /setformat {"seconds": true|false}      -> 200 / 400
//     POST /setbrightness {"brightness": 0-15}     -> 200 / 400
//     POST /testfont                               -> 200 (20 s test: every digit in both fonts)
//     GET  /ping                                   -> 200 (alive: uptime, sync, tz, format, brightness, time)
//     GET  /time                                   -> 200 (UTC + local time, source) / 503 (no valid time)
//     GET  /rtc                                    -> 200 (DS3231 state, temperature, battery check) / 503 (not found)
//     GET  /status                                 -> 200 (health: heap, reset reason, WiFi, time, RTC, NTP server)
//     POST /syncntp                                -> 202 (restart SNTP now) / 409 (WiFi not connected)
//     GET  /tzlist                                 -> 200 (gzipped JSON list of IANA zones and POSIX strings)
//   Hotspot only (403 on the normal WiFi):
//     GET  /                                       -> setup page (404 on the normal WiFi)
//     GET  /setupstate                             -> 200 (hotspot, WiFi, time, RTC state; never the password)
//     GET  /scan                                   -> 202 (scanning) / 200 (networks)
//     POST /setwifi   {"ssid": "...", "password": "..."} -> 200 / 400 (saved, then connects)
//     POST /wifipower {"enabled": true|false}      -> 200 / 400 (WiFi on/off, clock runs on the RTC when off)
//     POST /closesetup                             -> 200 (closes the hotspot)
// - DS3231 RTC (I2C: SDA = D2, SCL = D1) keeps UTC across power cycles: loaded at boot so the
//   clock shows before WiFi/NTP, rewritten on every NTP sync, re-read hourly while NTP is down
// - Small SNTP server on UDP 123 so other devices can use this clock as a time source
// - Timezone, format and brightness are saved in LittleFS. If missing or unreadable:
//   UTC, HHMM, default intensity.
//
// Wiring: see WIRING.md (display on hardware SPI, CS = D8).

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>
#include <ESP8266WebServer.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <MD_Parola.h>
#include <MD_MAX72xx.h>
#include <SPI.h>
#include <coredecls.h>   // settimeofday_cb
#include <time.h>
#include <sys/time.h>
#include <Wire.h>
#include <RTClib.h>
#include <WiFiUdp.h>
#include <lwip/apps/sntp.h>   // sntp_getserver (reference ID of our NTP replies)
#include <DNSServer.h>        // captive portal on the hotspot

#include "secrets.h"
#include "posix_tz.h"
#include "font_digits4.h"   // narrow 4x7 digits so HH:MM:SS fits in 32 px
#include "setup_page.h"     // the one setup page (hotspot only)
#include "tz_list.h"        // generated: gzipped IANA zone list for the setup page

// ---- Configuration -------------------------------------------------------
const char*    HOSTNAME             = "esp8266clock";   // -> esp8266clock.local
const char*    NTP_SERVER_1         = "pool.ntp.org";
const char*    NTP_SERVER_2         = "time.google.com";
const uint32_t NTP_SYNC_INTERVAL_MS = 60UL * 60UL * 1000UL;  // re-sync every hour
const char*    DEFAULT_TZ           = "UTC0";
const char*    TZ_FILE              = "/tz.txt";
const char*    FORMAT_FILE          = "/format.txt";     // "1" = show seconds, "0" = HHMM
const size_t   TZ_MAX_LEN           = 64;
const char*    TZNAME_FILE          = "/tzname.txt";     // IANA name of the stored TZ (optional)
const size_t   ZONE_MAX_LEN         = 40;
const char*    BRIGHTNESS_FILE      = "/brightness.txt"; // "0".."15"
const uint8_t  INTENSITY            = 1;                 // default when nothing is stored; keep low on USB power
const uint8_t  BRIGHTNESS_MIN       = 0;                 // MAX7219 hardware range
const uint8_t  BRIGHTNESS_MAX       = 15;
const uint32_t FONT_TEST_STEP_MS    = 1000;              // each /testfont step is shown this long
const uint8_t  FONT_TEST_STEPS      = 20;                // 10 digits in the default font + 10 in the narrow font
const uint32_t WIFI_CONNECT_TIMEOUT_MS = 30000;          // first connect: give up showing "WIFI" after this
const uint32_t WIFI_LOST_REPEAT_MS     = 60000;          // repeat the "lost" scroll this often
const uint32_t RTC_RESYNC_INTERVAL_MS  = 60UL * 60UL * 1000UL;  // RTC -> system clock while NTP is down
const uint32_t NTP_STALE_MS            = 2UL * 60UL * 60UL * 1000UL; // NTP counts as lost after this
const uint16_t NTP_SERVER_PORT         = 123;
const uint16_t RTC_MIN_YEAR            = 2025;           // earlier or later means the RTC was never set
const uint16_t RTC_MAX_YEAR            = 2099;
const char*    WIFI_CONFIG_FILE        = "/wifi.json";   // {"ssid","password","enabled"}
const size_t   WIFI_SSID_MAX           = 32;
const size_t   WIFI_PASS_MAX           = 63;             // WPA2 passphrase limit (stored value may be up to 64)
const char*    AP_SSID                 = "esp8266clock-setup";
const uint32_t WIFI_AP_FALLBACK_MS     = 120000;         // first connect not done after this: open the hotspot once
const uint32_t AP_IDLE_TIMEOUT_MS      = 10UL * 60UL * 1000UL;  // hotspot closes after this with no stations
const uint32_t PENDING_DELAY_MS        = 300;            // let the HTTP response flush before changing WiFi mode
const uint32_t SCAN_CACHE_MS           = 30000;          // /scan results stay fresh this long
const uint8_t  SCAN_MAX_NETWORKS       = 20;
const uint8_t  FLASH_PIN               = 0;              // GPIO0 / D3, the FLASH button (pulled up)
const uint32_t BUTTON_DEBOUNCE_MS      = 30;
const uint32_t BUTTON_SHOW_MS          = 300;            // held this long: show the countdown
const uint32_t BUTTON_HOLD_MS          = 3000;           // held this long: toggle the hotspot
const uint16_t SETUP_SCROLL_SPEED_MS   = 80;             // slower than SCROLL_SPEED_MS, easier to read
const uint16_t SCROLL_SPEED_MS         = 52;             // ms per scroll frame (35 -> 39 (-10%) -> 52 (-25%) after testing)

#define HARDWARE_TYPE MD_MAX72XX::FC16_HW   // verified on this hardware
#define MAX_DEVICES   4
#define CS_PIN        D8                    // GPIO15; CLK = D5, DIN = D7 (hardware SPI)
// --------------------------------------------------------------------------

MD_Parola        display(HARDWARE_TYPE, CS_PIN, MAX_DEVICES);
ESP8266WebServer server(80);
DNSServer        dns;

String currentTz   = DEFAULT_TZ;
String currentZone;                // IANA name like "Asia/Kolkata"; empty = none (custom POSIX string)
bool   fsOk        = false;
bool   mdnsStarted = false;
bool   wasConnected = false;
volatile bool timeSynced = false;   // NTP synced at least once this boot
uint8_t brightness = INTENSITY;  // current display intensity
bool   fontTestActive = false;  // /testfont owns the display
int8_t fontTestStep    = 0;     // step being shown (valid while fontTestActive)
uint32_t fontTestStepMs = 0;    // millis() when the current step was shown
bool   showSeconds = false;    // false: HHMM (default font), true: HH:MM:SS (narrow font)
long   lastShownKey = -1;      // minute or second of day last drawn; -1 forces a redraw
bool   forceRedraw  = false;   // set after a scroll: showText() must redraw even if text is unchanged
bool   lostArmed     = false;   // lost scroll already played for this outage
uint32_t lastLostMs  = 0;
bool   failureMode   = false;   // first connect failed: failure message is up
bool   everConnected = false;  // true after the first successful connect
uint32_t wifiBeginMs = 0;      // millis() at WiFi.begin()
bool   failArmed     = false;  // failure scroll already played once (clock running from the RTC)
uint32_t lastFailMs  = 0;

// ---- WiFi settings and hotspot state ----
String wifiSsid;                       // stored network (never printed to serial)
String wifiPassword;                   // never printed, never returned by the API
bool   wifiEnabled   = true;           // false: radio off, clock runs from the RTC
bool   staStopped    = false;          // we stopped STA connect attempts (hotspot open)
uint8_t staResult    = 0;              // 0 none, 1 not found, 2 wrong password, 3 failed / timeout
bool   mdnsNeedsRestart = false;       // WiFi was switched off: re-announce on the next connect
bool   rtcResyncNow  = false;          // serviceRtc: re-sync the system clock from the RTC right away
bool   apActive      = false;
bool   apAutoOpened  = false;          // the automatic hotspot opens once per boot
char   apPassword[9] = "";
uint32_t apLastClientMs = 0;           // last time a station was connected (or the AP opened)
bool   buttonOwnsDisplay = false;      // FLASH countdown is on the display
uint8_t  pendingFlags = 0;             // changes applied from loop() after the HTTP response went out
uint32_t pendingDueMs = 0;
const uint8_t PEND_WIFI  = 1;          // apply wifiEnabled + stored credentials
const uint8_t PEND_CLOSE = 2;          // close the hotspot (page's Close button)
bool wifiConfigured() { return wifiSsid.length() > 0; }

// ---- Time source and RTC state ----
enum TimeSource : uint8_t { SRC_NONE, SRC_RTC, SRC_NTP };
volatile TimeSource timeSource = SRC_NONE;
bool timeValid() { return timeSource != SRC_NONE; }
const char* timeSourceName() {
  switch (timeSource) {
    case SRC_RTC: return "rtc";
    case SRC_NTP: return "ntp";
    default:      return "none";
  }
}
volatile uint32_t lastNtpSyncMs = 0;       // millis() of the last SNTP sync (valid when timeSynced)
volatile bool     rtcWritePending = false; // set by the SNTP callback, serviced in loop (no I2C there)
volatile uint32_t rtcWritePendingMs = 0;
uint32_t lastRtcLoadMs = 0;                // millis() when the system clock was last set from the RTC

RTC_DS3231 rtc;
bool     rtcPresent     = false;           // rtc.begin() succeeded
bool     rtcValidAtBoot = false;
bool     rtcOsfAtBoot   = false;           // lostPower() at boot; remembered because an NTP write clears it
uint32_t lastRtcWriteMs = 0;
uint32_t rtcWriteCount  = 0;
uint32_t lastRtcReadMs  = 0;

WiFiUDP  ntpUdp;
bool     ntpUdpStarted  = false;
uint32_t ntpRequests    = 0;
uint32_t ntpReplies     = 0;

// Scrolling messages. Lower number = higher priority.
enum MsgKind : uint8_t {
  MSG_NONE, MSG_SETUP, MSG_CONNECTED, MSG_FAIL_NOSSID, MSG_FAIL_PASSWORD, MSG_FAIL_GENERIC, MSG_LOST,
  MSG_NOCREDS, MSG_WIFIOFF
};
uint8_t msgPriority(MsgKind k) {
  switch (k) {
    case MSG_SETUP:                                              return 0;
    case MSG_CONNECTED:                                          return 1;
    case MSG_FAIL_NOSSID: case MSG_FAIL_PASSWORD: case MSG_FAIL_GENERIC: return 3;
    case MSG_LOST:                                               return 4;
    case MSG_NOCREDS: case MSG_WIFIOFF:                          return 5;
    default:                                                     return 255;
  }
}
char    msgBuf[160];             // must outlive the scroll: Parola keeps the pointer
MsgKind activeMsg  = MSG_NONE;   // MSG_NONE = no scroll running, clock/status words are drawn
bool    msgLoop    = false;      // restart the scroll when it ends
MsgKind failureKind = MSG_NONE;  // last definitive first-connect failure (kept so it doesn't flap)

// Tells the core's SNTP client how often to re-sync (core default: 1 h).
extern "C" uint32_t sntp_update_delay_MS_rfc_not_less_than_15000() {
  return NTP_SYNC_INTERVAL_MS;
}

bool rtcValidNow();   // defined in the RTC section

// ---- Time helpers ------------------------------------------------------------
void setSystemTime(uint32_t unixSec) {
  struct timeval tv = {(time_t)unixSec, 0};
  settimeofday(&tv, nullptr);   // callback sees fromSntp=false: timeSynced stays untouched
}

bool rtcYearOk(const DateTime& t) { return t.year() >= RTC_MIN_YEAR && t.year() <= RTC_MAX_YEAR; }

void formatUtc(time_t t, char* out, size_t n) {
  struct tm g;
  gmtime_r(&t, &g);
  strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", &g);
}

// Local UTC offset in seconds, from the difference between localtime and gmtime
// (newlib's %z is not reliable here).
long utcOffsetSeconds(time_t t) {
  struct tm l, g;
  localtime_r(&t, &l);
  gmtime_r(&t, &g);
  int dayDiff = (l.tm_year != g.tm_year) ? (l.tm_year > g.tm_year ? 1 : -1) : (l.tm_yday - g.tm_yday);
  return dayDiff * 86400L + (l.tm_hour - g.tm_hour) * 3600L + (l.tm_min - g.tm_min) * 60L +
         (l.tm_sec - g.tm_sec);
}

void formatLocal(time_t t, char* out, size_t n) {
  struct tm l;
  localtime_r(&t, &l);
  size_t len = strftime(out, n, "%Y-%m-%dT%H:%M:%S", &l);
  long off = utcOffsetSeconds(t);
  char sign = off < 0 ? '-' : '+';
  if (off < 0) off = -off;
  snprintf(out + len, n - len, "%c%02ld:%02ld", sign, off / 3600, (off % 3600) / 60);
}

// Seconds since the last NTP sync, or -1 if there was none this boot.
long lastNtpSyncAgoS() { return timeSynced ? (long)((millis() - lastNtpSyncMs) / 1000) : -1; }

// ---- Display ---------------------------------------------------------------
// Draws text, redrawing only on change. narrow = use the 4x7 digit font
// (digits and ':' only); otherwise the library's default font.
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

// Starts scrolling text (default font, spacing 1). A message already scrolling is
// replaced only by a higher-priority one, or by a different one of equal priority.
// The same message is never restarted while it is active.
void startScroll(MsgKind kind, const char* text, bool loop, uint16_t speed = SCROLL_SPEED_MS) {
  if (fontTestActive || buttonOwnsDisplay) return;   // the font test / FLASH countdown owns the display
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
  display.displayText(msgBuf, PA_LEFT, speed, 0, PA_SCROLL_LEFT, PA_SCROLL_LEFT);
  Serial.printf("Display: scroll \"%s\"\n", msgBuf);
}

// Stops the current scroll (if any) and hands the display back to the clock.
void endScroll() {
  activeMsg = MSG_NONE;
  msgLoop   = false;
  display.setTextAlignment(PA_CENTER);
  display.displayClear();
  forceRedraw  = true;                             // showText cache is stale after an animation
  lastShownKey = -1;                               // redraw the clock right away
}

// Runs the scroll animation. Returns true while a message owns the display.
bool serviceScroll() {
  if (activeMsg == MSG_NONE) return false;
  if (!display.displayAnimate()) return true;      // still scrolling
  Serial.println(F("Display: scroll done"));
  if (msgLoop) {
    display.displayReset();                        // same text again
    Serial.printf("Display: scroll \"%s\"\n", msgBuf);
    return true;
  }
  endScroll();
  return false;
}

// ---- Font test (POST /testfont) ----------------------------------------------
// Steps 0..9: "dddd" in the default font; steps 10..19: "dd:dd:dd" in the narrow font.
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

void updateDisplay() {
  if (buttonOwnsDisplay) return;                   // FLASH countdown is showing
  if (fontTestActive) {
    serviceFontTest();
    return;
  }
  if (serviceScroll()) return;                     // a message owns the display
  static uint32_t lastCheck = 0;
  if (millis() - lastCheck < 50) return;            // 50 ms: seconds tick on time
  lastCheck = millis();

  if (!timeValid()) {
    if (!wifiEnabled)                      showText("OFF");
    else if (!wifiConfigured())            showText("WIFI?");  // normally replaced by the scroll
    else if (WiFi.status() != WL_CONNECTED) showText("WIFI");
    else                                    showText("NTP");
    return;
  }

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

// ---- Timezone storage ------------------------------------------------------
void applyTz(const String& tz) {
  currentTz = tz;
  setTZ(tz.c_str());        // setenv("TZ") + tzset()
  lastShownKey = -1;
}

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

// ---- Zone name storage (/tzname.txt) -----------------------------------------
// Only a label for the setup page; the POSIX string in /tz.txt is what the clock uses.
bool validZone(const char* z) {
  size_t n = strlen(z);
  if (n < 1 || n > ZONE_MAX_LEN) return false;
  for (size_t i = 0; i < n; i++) {
    char c = z[i];
    if (!(isalnum((unsigned char)c) || c == '/' || c == '_' || c == '+' || c == '-')) return false;
  }
  return true;
}

String loadZone() {
  if (!fsOk) return String();
  File f = LittleFS.open(TZNAME_FILE, "r");
  if (!f) return String();
  String z = f.readString();
  f.close();
  z.trim();
  return validZone(z.c_str()) ? z : String();
}

bool saveZone(const String& z) {
  if (!fsOk) return false;
  File f = LittleFS.open(TZNAME_FILE, "w");
  if (!f) return false;
  size_t written = f.print(z);
  f.close();
  return written == z.length();
}

bool clearZone() {
  if (!fsOk) return false;
  return !LittleFS.exists(TZNAME_FILE) || LittleFS.remove(TZNAME_FILE);
}

// Adds "zone": name or null to a JSON response.
void putZone(JsonDocument& doc) {
  if (currentZone.length()) doc["zone"] = currentZone;
  else                      doc["zone"] = nullptr;
}

// ---- Display format storage (seconds on/off) -------------------------------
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

// ---- Brightness storage ----------------------------------------------------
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

// ---- WiFi settings storage -------------------------------------------------
// /wifi.json: {"ssid": "...", "password": "...", "enabled": true}. Missing or invalid
// file: the secrets.h values (may be empty) and WiFi on.
void loadWifiConfig() {
  wifiSsid     = WIFI_SSID;
  wifiPassword = WIFI_PASSWORD;
  wifiEnabled  = true;
  if (!fsOk) return;
  File f = LittleFS.open(WIFI_CONFIG_FILE, "r");
  if (!f) return;                            // nothing stored yet: secrets.h defaults
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err || !doc["ssid"].is<const char*>() || !doc["password"].is<const char*>()) {
    Serial.println(F("Stored WiFi settings are invalid, using defaults"));
    return;
  }
  String ssid = doc["ssid"].as<const char*>();
  String pw   = doc["password"].as<const char*>();
  if (ssid.length() > WIFI_SSID_MAX || pw.length() > WIFI_PASS_MAX + 1) {
    Serial.println(F("Stored WiFi settings are invalid, using defaults"));
    return;
  }
  wifiSsid     = ssid;
  wifiPassword = pw;
  wifiEnabled  = doc["enabled"] | true;
}

bool saveWifiConfig(const String& ssid, const String& password, bool enabled) {
  if (!fsOk) return false;
  File f = LittleFS.open(WIFI_CONFIG_FILE, "w");
  if (!f) return false;
  JsonDocument doc;
  doc["ssid"]     = ssid;
  doc["password"] = password;
  doc["enabled"]  = enabled;
  size_t written = serializeJson(doc, f);
  f.close();
  return written > 0 && written == measureJson(doc);
}

// ---- Station (normal WiFi) control ---------------------------------------------
// Stops connect attempts. While the hotspot is open a failing STA keeps scanning
// across channels, which drops phones from the hotspot.
void stopSta(bool timedOut) {
  wl_status_t st = WiFi.status();
  staResult = st == WL_NO_SSID_AVAIL ? 1 : st == WL_WRONG_PASSWORD ? 2 :
              st == WL_CONNECT_FAILED ? 3 : (timedOut ? 3 : 0);
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false);
  staStopped = true;
}

// (Re)starts the station with the stored credentials and resets the first-connect state.
void startSta() {
  WiFi.mode(apActive ? WIFI_AP_STA : WIFI_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  WiFi.hostname(HOSTNAME);
  WiFi.setAutoReconnect(!apActive);
  everConnected = false;
  failureMode   = false;
  failureKind   = MSG_NONE;
  failArmed     = false;
  lostArmed     = false;
  wifiBeginMs   = millis();
  staStopped    = false;
  staResult     = 0;
  if (wifiConfigured()) WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
  else                  staStopped = true;
}

// WiFi turned off by the user: radio off (hotspot stays if open), clock runs from the RTC.
void wifiOff() {
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false);
  WiFi.mode(apActive ? WIFI_AP : WIFI_OFF);
  staStopped    = true;
  staResult     = 0;
  wasConnected  = false;
  mdnsNeedsRestart = true;
  everConnected = false;
  failureMode   = false;
  failureKind   = MSG_NONE;
  failArmed     = false;
  lostArmed     = false;
  rtcResyncNow  = true;                            // take the RTC time right away
  if (activeMsg != MSG_NONE && activeMsg != MSG_SETUP) endScroll();   // drop WiFi messages
}

// ---- Setup hotspot -----------------------------------------------------------
// True when the current HTTP request came in on the hotspot interface.
bool onAp() { return apActive && server.client().localIP() == WiFi.softAPIP(); }

void openAp() {
  if (apActive) return;
  if (fontTestActive) {                            // the hotspot message takes the display
    fontTestActive = false;
    display.setTextAlignment(PA_CENTER);
    display.displayClear();
    forceRedraw  = true;
    lastShownKey = -1;
  }
  snprintf(apPassword, sizeof(apPassword), "%08lu", (unsigned long)(ESP.random() % 100000000UL));
  WiFi.mode(wifiEnabled ? WIFI_AP_STA : WIFI_AP);
  if (wifiEnabled) WiFi.setSleepMode(WIFI_NONE_SLEEP);
  if (!WiFi.softAP(AP_SSID, apPassword)) {
    Serial.println(F("Setup: could not start the hotspot"));
    WiFi.mode(wifiEnabled ? WIFI_STA : WIFI_OFF);
    apPassword[0] = '\0';
    return;
  }
  apActive       = true;
  apLastClientMs = millis();
  dns.setErrorReplyCode(DNSReplyCode::NoError);
  dns.start(53, "*", WiFi.softAPIP());             // every name -> us: phones show the portal
  if (wifiEnabled && !staStopped && WiFi.status() != WL_CONNECTED) stopSta(false);
  Serial.printf("Setup: hotspot open (%s, password %s, http://192.168.4.1)\n", AP_SSID, apPassword);
}

void closeAp(const char* reason) {
  if (!apActive) return;
  dns.stop();
  apActive = false;
  WiFi.softAPdisconnect(true);
  memset(apPassword, 0, sizeof(apPassword));
  if (activeMsg == MSG_SETUP) endScroll();
  if (wifiEnabled) {
    WiFi.mode(WIFI_STA);
    WiFi.setSleepMode(WIFI_NONE_SLEEP);
    WiFi.setAutoReconnect(true);
    if (WiFi.status() != WL_CONNECTED) startSta();
  } else {
    WiFi.mode(WIFI_OFF);
  }
  Serial.printf("Setup: hotspot closed (%s)\n", reason);
}

// Automatic open, idle timeout, captive-portal DNS and the setup scroll. Called from loop().
void serviceAp() {
  if (!apActive) {
    bool fallback = !wifiConfigured() || (!everConnected && millis() - wifiBeginMs >= WIFI_AP_FALLBACK_MS);
    if (!apAutoOpened && wifiEnabled && fallback) {   // once per boot, never while WiFi is off
      apAutoOpened = true;
      openAp();
    }
    return;
  }
  dns.processNextRequest();
  uint32_t now = millis();
  if (WiFi.softAPgetStationNum() > 0) {
    apLastClientMs = now;
  } else if (now - apLastClientMs >= AP_IDLE_TIMEOUT_MS) {
    closeAp("timeout");
    return;
  }
  if (activeMsg != MSG_SETUP && !buttonOwnsDisplay && !fontTestActive) {
    char text[sizeof(msgBuf)];
    snprintf(text, sizeof(text), "Setup: join WiFi %s  password %s  then open http://192.168.4.1",
             AP_SSID, apPassword);
    startScroll(MSG_SETUP, text, true, SETUP_SCROLL_SPEED_MS);
  }
}

// ---- FLASH button (GPIO0) -------------------------------------------------------
// Hold: after BUTTON_SHOW_MS a countdown "AP 3".."AP 1" (or "OFF 3".. when the hotspot is
// open) takes the display; at BUTTON_HOLD_MS the hotspot toggles (once per press).
void serviceButton() {
  static bool     lastRaw = HIGH, pressed = false, triggered = false;
  static uint32_t rawChangeMs = 0, pressMs = 0;
  uint32_t now = millis();
  bool raw = digitalRead(FLASH_PIN);
  if (raw != lastRaw) {
    lastRaw = raw;
    rawChangeMs = now;
  }
  if (now - rawChangeMs >= BUTTON_DEBOUNCE_MS && (raw == LOW) != pressed) {
    pressed = raw == LOW;
    if (pressed) {
      pressMs   = now;
      triggered = false;
    } else if (buttonOwnsDisplay) {                // released early: give the display back
      buttonOwnsDisplay = false;
      display.displayClear();
      forceRedraw  = true;
      lastShownKey = -1;
    }
  }
  if (!pressed || triggered) return;
  uint32_t held = now - pressMs;
  if (held >= BUTTON_HOLD_MS) {
    triggered         = true;                      // one toggle per press
    buttonOwnsDisplay = false;
    display.displayClear();
    forceRedraw  = true;
    lastShownKey = -1;
    if (apActive) closeAp("button");
    else          openAp();
  } else if (held >= BUTTON_SHOW_MS) {
    if (!buttonOwnsDisplay) {                      // abort any scroll / font test, like startFontTest
      buttonOwnsDisplay = true;
      activeMsg      = MSG_NONE;
      msgLoop        = false;
      fontTestActive = false;
      display.setTextAlignment(PA_CENTER);
      display.displayClear();
      forceRedraw = true;
    }
    char text[8];
    snprintf(text, sizeof(text), "%s %u", apActive ? "OFF" : "AP", (unsigned)(3 - held / 1000));
    showText(text);
  }
}

// Applies changes the REST handlers queued, once their HTTP response has been sent.
void queuePending(uint8_t flags) {
  pendingFlags |= flags;
  pendingDueMs  = millis() + PENDING_DELAY_MS;
}

void servicePending() {
  if (!pendingFlags || (int32_t)(millis() - pendingDueMs) < 0) return;
  uint8_t flags = pendingFlags;
  pendingFlags = 0;
  if (flags & PEND_WIFI) {
    if (wifiEnabled) startSta();
    else             wifiOff();
  }
  if (flags & PEND_CLOSE) closeAp("page");
}

// ---- REST API --------------------------------------------------------------
void sendJson(int code, const JsonDocument& doc) {
  String body;
  serializeJson(doc, body);
  body += '\n';
  server.send(code, "application/json", body);
}

void sendError(int code, const char* message) {
  JsonDocument doc;
  doc["ok"]    = false;
  doc["error"] = message;
  sendJson(code, doc);
}

// 200 response for every state-changing endpoint: echoes the current settings.
void sendOk() {
  JsonDocument doc;
  doc["ok"]      = true;
  doc["tz"]      = currentTz;
  putZone(doc);
  doc["seconds"] = showSeconds;
  doc["brightness"] = brightness;
  sendJson(200, doc);
}

// POST /settz  {"tz": "<POSIX TZ string>", "zone": "<IANA name>" (optional)}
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
  String tz = doc["tz"].as<const char*>();
  if (!posix_tz::isValid(tz.c_str(), TZ_MAX_LEN)) {
    sendError(400, "invalid POSIX TZ string");
    return;
  }
  // "zone" is only a label; absent means a custom POSIX string, which has no name.
  String zone;
  if (!doc["zone"].isNull()) {
    if (!doc["zone"].is<const char*>() || !validZone(doc["zone"].as<const char*>())) {
      sendError(400, "\"zone\" must be an IANA name like Asia/Kolkata");
      return;
    }
    zone = doc["zone"].as<const char*>();
  }
  if (!saveTz(tz) || !(zone.length() ? saveZone(zone) : clearZone())) {
    sendError(500, "could not save timezone to flash");
    return;
  }
  applyTz(tz);
  currentZone = zone;
  Serial.printf("TZ set to %s%s%s\n", tz.c_str(), zone.length() ? " zone " : "", zone.c_str());
  sendOk();
}

// POST /resettz  -> back to UTC
void handleResetTz() {
  if (!clearTz() || !clearZone()) {
    sendError(500, "could not clear stored timezone");
    return;
  }
  applyTz(DEFAULT_TZ);
  currentZone = "";
  Serial.println(F("TZ reset to UTC"));
  sendOk();
}

// POST /setformat  {"seconds": true|false}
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

// POST /setbrightness  {"brightness": 0-15}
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

// POST /testfont  -> starts the non-blocking font test (any body is ignored)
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

// GET /ping  -> liveness check: uptime, sync state, TZ, format and local time
void handlePing() {
  JsonDocument doc;
  doc["ok"]       = true;
  doc["uptime_s"] = millis() / 1000;
  doc["synced"]   = (bool)timeSynced;
  doc["source"]   = timeSourceName();
  doc["tz"]       = currentTz;
  putZone(doc);
  doc["seconds"]  = showSeconds;
  doc["brightness"] = brightness;
  if (timeValid()) {
    time_t now = time(nullptr);
    struct tm local;
    localtime_r(&now, &local);
    char iso[20];
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S", &local);
    doc["time"] = iso;          // local time, e.g. "2026-12-06T14:30:05"
  } else {
    doc["time"] = nullptr;      // no valid time yet (no NTP sync, RTC invalid)
  }
  sendJson(200, doc);
}

// GET /time  -> time for other devices: UTC, local, source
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
  putZone(doc);
  doc["source"]  = timeSourceName();
  long ago = lastNtpSyncAgoS();
  if (ago >= 0) doc["last_ntp_sync_s"] = ago;
  else          doc["last_ntp_sync_s"] = nullptr;
  sendJson(200, doc);
}

// GET /rtc  -> DS3231 state
void handleRtc() {
  if (!rtcPresent) {
    sendError(503, "RTC not found on I2C (check SDA=D2, SCL=D1)");
    return;
  }
  JsonDocument doc;
  bool lost = rtc.lostPower();
  DateTime t = rtc.now();
  lastRtcReadMs = millis();
  bool valid = !lost && rtcYearOk(t);
  doc["ok"]    = true;
  doc["valid"] = valid;
  if (valid) {
    char iso[24];
    formatUtc(t.unixtime(), iso, sizeof(iso));
    doc["utc"]  = iso;
    doc["unix"] = t.unixtime();
    if (timeValid()) doc["drift_s"] = (long)t.unixtime() - (long)time(nullptr);
    else             doc["drift_s"] = nullptr;
  } else {
    doc["utc"]     = nullptr;
    doc["unix"]    = nullptr;
    doc["drift_s"] = nullptr;
  }
  doc["temperature_c"] = rtc.getTemperature();
  JsonObject bat = doc["battery"].to<JsonObject>();
  bat["status"] = (rtcOsfAtBoot || lost) ? "check" : "ok";
  bat["oscillator_stopped_at_boot"] = rtcOsfAtBoot;
  bat["oscillator_stopped_now"]     = lost;
  bat["note"] = "DS3231 cannot measure battery voltage; 'check' means the clock stopped while unpowered (dead, missing or new battery)";
  if (rtcWriteCount > 0) doc["last_write_s"] = (millis() - lastRtcWriteMs) / 1000;
  else                   doc["last_write_s"] = nullptr;
  doc["writes"] = rtcWriteCount;
  sendJson(200, doc);
}

// GET /status  -> health check (no SSID, no IP)
void handleStatus() {
  JsonDocument doc;
  doc["ok"]             = true;
  doc["uptime_s"]       = millis() / 1000;
  doc["reset_reason"]   = ESP.getResetReason();
  doc["free_heap"]      = ESP.getFreeHeap();
  doc["heap_frag_pct"]  = ESP.getHeapFragmentation();
  JsonObject w = doc["wifi"].to<JsonObject>();
  bool connected = WiFi.status() == WL_CONNECTED;
  w["connected"] = connected;
  if (connected) w["rssi_dbm"] = WiFi.RSSI();
  else           w["rssi_dbm"] = nullptr;
  w["enabled"]   = wifiEnabled;
  w["ap_active"] = apActive;
  JsonObject t = doc["time"].to<JsonObject>();
  t["valid"]      = timeValid();
  t["source"]     = timeSourceName();
  t["ntp_synced"] = (bool)timeSynced;
  long ago = lastNtpSyncAgoS();
  if (ago >= 0) t["last_ntp_sync_s"] = ago;
  else          t["last_ntp_sync_s"] = nullptr;
  JsonObject r = doc["rtc"].to<JsonObject>();
  r["present"] = rtcPresent;
  r["valid"]   = rtcPresent && rtcValidNow();
  JsonObject n = doc["ntp_server"].to<JsonObject>();
  n["port"]     = NTP_SERVER_PORT;
  n["requests"] = ntpRequests;
  n["replies"]  = ntpReplies;
  sendJson(200, doc);
}

// ---- Setup hotspot endpoints ---------------------------------------------------
// 403 unless the request came in on the hotspot interface.
bool requireAp() {
  if (onAp()) return true;
  sendError(403, "only available on the setup hotspot (hold FLASH 3 s)");
  return false;
}

void redirectToSetup() {
  server.sendHeader("Location", "http://192.168.4.1/", true);
  server.send(302, "text/plain", "");
}

// Captive portal: on the hotspot a request for any other host is an OS connectivity
// probe or a stray browser request; send it to the setup page.
bool captiveRedirect() {
  if (onAp() && server.hostHeader() != "192.168.4.1") {
    redirectToSetup();
    return true;
  }
  return false;
}

// GET /  -> setup page, hotspot only (the normal WiFi stays REST-only)
void handleRoot() {
  if (!onAp()) {
    sendError(404, "not found");
    return;
  }
  if (captiveRedirect()) return;
  server.send_P(200, "text/html", SETUP_PAGE);
}

// Known OS captive-portal probe paths
void handleProbe() {
  if (onAp()) redirectToSetup();
  else        sendError(404, "not found");
}

const char* wifiStateName() {
  if (!wifiEnabled) return "off";
  wl_status_t st = WiFi.status();
  if (st == WL_CONNECTED) return "connected";
  if (st == WL_NO_SSID_AVAIL || staResult == 1)  return "not_found";
  if (st == WL_WRONG_PASSWORD || staResult == 2) return "wrong_password";
  if (st == WL_CONNECT_FAILED || staResult == 3) return "failed";
  if (staStopped || !wifiConfigured()) return "idle";
  return "connecting";
}

// GET /setupstate  (hotspot only; never the password)
void handleSetupState() {
  if (!requireAp()) return;
  JsonDocument doc;
  doc["ok"] = true;
  JsonObject ap = doc["ap"].to<JsonObject>();
  int clients = WiFi.softAPgetStationNum();
  ap["ssid"]    = AP_SSID;
  ap["clients"] = clients;
  if (clients > 0) {
    ap["closes_in_s"] = nullptr;
  } else {
    uint32_t idle = millis() - apLastClientMs;
    ap["closes_in_s"] = idle >= AP_IDLE_TIMEOUT_MS ? 0 : (AP_IDLE_TIMEOUT_MS - idle) / 1000;
  }
  JsonObject w = doc["wifi"].to<JsonObject>();
  bool connected = WiFi.status() == WL_CONNECTED;
  w["enabled"]      = wifiEnabled;
  w["configured"]   = wifiConfigured();
  w["state"]        = wifiStateName();
  if (connected) {
    w["ip"]       = WiFi.localIP().toString();
    w["rssi_dbm"] = WiFi.RSSI();
  } else {
    w["ip"]       = nullptr;
    w["rssi_dbm"] = nullptr;
  }
  JsonObject t = doc["time"].to<JsonObject>();
  t["valid"]  = timeValid();
  t["source"] = timeSourceName();
  if (timeValid()) {
    time_t now = time(nullptr);
    struct tm local;
    localtime_r(&now, &local);
    char iso[20];
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S", &local);
    t["local"] = iso;
  } else {
    t["local"] = nullptr;
  }
  long ago = lastNtpSyncAgoS();
  if (ago >= 0) t["last_ntp_sync_s"] = ago;
  else          t["last_ntp_sync_s"] = nullptr;
  JsonObject r = doc["rtc"].to<JsonObject>();
  r["present"] = rtcPresent;
  if (rtcPresent) {
    bool lost = rtc.lostPower();
    r["valid"]   = !lost && rtcYearOk(rtc.now());
    r["battery"] = (rtcOsfAtBoot || lost) ? "check" : "ok";
  } else {
    r["valid"]   = false;
    r["battery"] = nullptr;
  }
  doc["tz"]         = currentTz;
  putZone(doc);
  doc["seconds"]    = showSeconds;
  doc["brightness"] = brightness;
  sendJson(200, doc);
}

// ---- WiFi scan (GET /scan) ----
struct ScanEntry { char ssid[WIFI_SSID_MAX + 1]; int16_t rssi; bool secure; };
ScanEntry scanCache[SCAN_MAX_NETWORKS];
uint8_t   scanCount = 0;
bool      scanCached = false;
uint32_t  scanDoneMs = 0;

// Copies the finished scan into the small cache: dedup by SSID (strongest), hidden
// networks skipped, sorted by signal, at most SCAN_MAX_NETWORKS. Then frees the SDK list.
void collectScan(int found) {
  scanCount = 0;
  for (int i = 0; i < found; i++) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;
    int16_t rssi = WiFi.RSSI(i);
    int idx = -1;
    for (uint8_t k = 0; k < scanCount; k++) {
      if (ssid == scanCache[k].ssid) { idx = k; break; }
    }
    if (idx >= 0) {
      if (rssi <= scanCache[idx].rssi) continue;
    } else if (scanCount < SCAN_MAX_NETWORKS) {
      idx = scanCount++;
    } else {                                       // full: replace the weakest if this one is stronger
      idx = 0;
      for (uint8_t k = 1; k < scanCount; k++) if (scanCache[k].rssi < scanCache[idx].rssi) idx = k;
      if (rssi <= scanCache[idx].rssi) continue;
    }
    strlcpy(scanCache[idx].ssid, ssid.c_str(), sizeof(scanCache[idx].ssid));
    scanCache[idx].rssi   = rssi;
    scanCache[idx].secure = WiFi.encryptionType(i) != ENC_TYPE_NONE;
  }
  for (uint8_t a = 1; a < scanCount; a++) {        // insertion sort, strongest first
    ScanEntry e = scanCache[a];
    int b = a - 1;
    while (b >= 0 && scanCache[b].rssi < e.rssi) { scanCache[b + 1] = scanCache[b]; b--; }
    scanCache[b + 1] = e;
  }
  WiFi.scanDelete();
  scanCached = true;
  scanDoneMs = millis();
}

void sendScanning() {
  JsonDocument doc;
  doc["ok"]       = true;
  doc["scanning"] = true;
  sendJson(202, doc);
}

void sendScanResults() {
  JsonDocument doc;
  doc["ok"]       = true;
  doc["scanning"] = false;
  JsonArray list = doc["networks"].to<JsonArray>();
  for (uint8_t i = 0; i < scanCount; i++) {
    JsonObject n = list.add<JsonObject>();
    n["ssid"]     = (const char*)scanCache[i].ssid;
    n["rssi_dbm"] = scanCache[i].rssi;
    n["secure"]   = scanCache[i].secure;
  }
  sendJson(200, doc);
}

// GET /scan  (hotspot only, non-blocking: the first call starts a scan and answers 202)
void handleScan() {
  if (!requireAp()) return;
  if (!wifiEnabled) {                              // a scan needs the station radio
    sendError(409, "WiFi is off, turn it on to scan");
    return;
  }
  int st = WiFi.scanComplete();
  if (st == WIFI_SCAN_RUNNING) {
    sendScanning();
    return;
  }
  if (st >= 0) {
    collectScan(st);
    sendScanResults();
    return;
  }
  if (scanCached && millis() - scanDoneMs < SCAN_CACHE_MS) {
    sendScanResults();
    return;
  }
  if (WiFi.scanNetworks(true) == WIFI_SCAN_FAILED) {
    sendError(500, "could not start WiFi scan");
    return;
  }
  Serial.println(F("WiFi: scan started"));
  sendScanning();
}

// POST /setwifi  {"ssid": "...", "password": "..."}  (hotspot only; password optional)
void handleSetWifi() {
  if (!requireAp()) return;
  if (!server.hasArg("plain") || server.arg("plain").length() == 0) {
    sendError(400, "missing JSON body");
    return;
  }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    sendError(400, "invalid JSON");
    return;
  }
  if (!doc["ssid"].is<const char*>()) {
    sendError(400, "\"ssid\" must be 1-32 characters");
    return;
  }
  String ssid = doc["ssid"].as<const char*>();
  if (ssid.length() < 1 || ssid.length() > WIFI_SSID_MAX) {
    sendError(400, "\"ssid\" must be 1-32 characters");
    return;
  }
  String pw;
  if (doc["password"].isNull()) {                  // omitted: keep the stored one for the same network
    pw = (ssid == wifiSsid) ? wifiPassword : String();
  } else if (!doc["password"].is<const char*>()) {
    sendError(400, "\"password\" must be empty or 8-63 characters");
    return;
  } else {
    pw = doc["password"].as<const char*>();
    if (pw.length() != 0 && (pw.length() < 8 || pw.length() > WIFI_PASS_MAX)) {
      sendError(400, "\"password\" must be empty or 8-63 characters");
      return;
    }
  }
  if (!saveWifiConfig(ssid, pw, true)) {
    sendError(500, "could not save WiFi settings to flash");
    return;
  }
  wifiSsid     = ssid;
  wifiPassword = pw;
  wifiEnabled  = true;
  Serial.println(F("WiFi: settings saved, connecting"));
  queuePending(PEND_WIFI);
  JsonDocument res;
  res["ok"]         = true;
  res["connecting"] = true;
  sendJson(200, res);
}

// POST /wifipower  {"enabled": true|false}  (hotspot only)
void handleWifiPower() {
  if (!requireAp()) return;
  if (!server.hasArg("plain") || server.arg("plain").length() == 0) {
    sendError(400, "missing JSON body");
    return;
  }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    sendError(400, "invalid JSON");
    return;
  }
  if (!doc["enabled"].is<bool>()) {
    sendError(400, "\"enabled\" must be true or false");
    return;
  }
  bool on = doc["enabled"].as<bool>();
  if (!saveWifiConfig(wifiSsid, wifiPassword, on)) {
    sendError(500, "could not save WiFi settings to flash");
    return;
  }
  bool changed = on != wifiEnabled;
  wifiEnabled  = on;
  Serial.printf("WiFi: turned %s\n", on ? "on" : "off");
  if (changed) queuePending(PEND_WIFI);
  JsonDocument res;
  res["ok"]      = true;
  res["enabled"] = on;
  sendJson(200, res);
}

// POST /syncntp  -> restart SNTP now (both interfaces)
void handleSyncNtp() {
  if (WiFi.status() != WL_CONNECTED) {
    sendError(409, "WiFi not connected");
    return;
  }
  configTime(currentTz.c_str(), NTP_SERVER_1, NTP_SERVER_2);   // same call as on connect
  Serial.println(F("NTP: sync requested (manual)"));
  JsonDocument doc;
  doc["ok"]        = true;
  doc["requested"] = true;
  sendJson(202, doc);
}

// POST /closesetup  (hotspot only): the hotspot closes after the response is out
void handleCloseSetup() {
  if (!requireAp()) return;
  queuePending(PEND_CLOSE);
  JsonDocument doc;
  doc["ok"] = true;
  sendJson(200, doc);
}

// GET /tzlist  -> gzipped JSON zone list (both interfaces, read-only). The browser inflates it.
void handleTzList() {
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "max-age=86400");
  server.send_P(200, "application/json", (PGM_P)TZ_LIST_GZ, TZ_LIST_GZ_LEN);
}

// OPTIONS preflight: browsers send it before a cross-origin POST with a JSON body.
// Allow-Origin is added to every response by server.enableCORS(true).
void handlePreflight() {
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  server.sendHeader("Access-Control-Max-Age", "86400");
  server.send(204);
}

void handleNotFound() {
  if (captiveRedirect()) return;
  String uri = server.uri();
  auto is = [&uri](const char* path) { return uri == path || uri == String(path) + "/"; };
  if (is("/settz") || is("/resettz") || is("/setformat") || is("/setbrightness") || is("/testfont") ||
      is("/setwifi") || is("/wifipower") || is("/syncntp") || is("/closesetup")) {
    sendError(405, "method not allowed, use POST");
  } else if (is("/ping") || is("/time") || is("/rtc") || is("/status") || is("/setupstate") ||
             is("/scan") || is("/tzlist") || uri == "/") {
    sendError(405, "method not allowed, use GET");
  } else {
    sendError(404, "not found");
  }
}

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
  server.on("/tzlist",   HTTP_GET,  handleTzList);
  server.on("/tzlist/",  HTTP_GET,  handleTzList);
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
  server.on("/",          HTTP_GET,  handleRoot);
  server.on("/setupstate",  HTTP_GET,  handleSetupState);
  server.on("/setupstate/", HTTP_GET,  handleSetupState);
  server.on("/scan",        HTTP_GET,  handleScan);
  server.on("/scan/",       HTTP_GET,  handleScan);
  server.on("/setwifi",     HTTP_POST, handleSetWifi);
  server.on("/setwifi/",    HTTP_POST, handleSetWifi);
  server.on("/wifipower",   HTTP_POST, handleWifiPower);
  server.on("/wifipower/",  HTTP_POST, handleWifiPower);
  server.on("/syncntp",     HTTP_POST, handleSyncNtp);
  server.on("/syncntp/",    HTTP_POST, handleSyncNtp);
  server.on("/closesetup",  HTTP_POST, handleCloseSetup);
  server.on("/closesetup/", HTTP_POST, handleCloseSetup);
  // OS captive-portal probes: redirect to the setup page on the hotspot, 404 elsewhere.
  const char* const probePaths[] = {"/generate_204", "/gen_204", "/hotspot-detect.html", "/library/test/success.html",
                                    "/connecttest.txt", "/ncsi.txt", "/fwlink", "/redirect", "/success.txt",
                                    "/canonical.html"};
  for (const char* path : probePaths) server.on(path, HTTP_GET, handleProbe);
  // Preflight for all API paths (OPTIONS on unknown paths still gets 404 from handleNotFound).
  const char* const apiPaths[] = {"/ping", "/ping/", "/time", "/time/", "/rtc", "/rtc/",
                                  "/status", "/status/", "/settz", "/settz/",
                                  "/resettz", "/resettz/", "/setformat", "/setformat/",
                                  "/setbrightness", "/setbrightness/", "/testfont", "/testfont/",
                                  "/setupstate", "/setupstate/", "/scan", "/scan/", "/setwifi", "/setwifi/",
                                  "/wifipower", "/wifipower/", "/syncntp", "/syncntp/",
                                  "/closesetup", "/closesetup/", "/tzlist", "/tzlist/"};
  for (const char* path : apiPaths) server.on(path, HTTP_OPTIONS, handlePreflight);
  server.onNotFound(handleNotFound);
  server.begin();
}

// ---- RTC (DS3231, UTC) -------------------------------------------------------
// True when the oscillator never stopped and the year is plausible.
bool rtcValidNow() {
  if (rtc.lostPower()) return false;
  lastRtcReadMs = millis();
  return rtcYearOk(rtc.now());
}

// Boot only (blocking is fine here): waits for the RTC seconds to change so the
// system clock starts on a second edge, then sets it.
void setupRtc() {
  Wire.begin(D2, D1);                            // SDA = D2, SCL = D1
  rtcPresent = rtc.begin(&Wire);
  if (!rtcPresent) {
    Serial.println(F("RTC: not found (check SDA=D2, SCL=D1)"));
    return;
  }
  rtc.disable32K();                              // 32K and SQW pins are unused: saves backup-cell current
  rtc.writeSqwPinMode(DS3231_OFF);
#ifdef RTC_TEST_CLEAR
  rtc.adjust(DateTime(2000, 1, 1, 0, 0, 0));
  Serial.println(F("RTC: TEST_CLEAR, wrote 2000-01-01"));
#endif
  rtcOsfAtBoot = rtc.lostPower();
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
  char iso[24];
  formatUtc(t.unixtime(), iso, sizeof(iso));
  Serial.printf("RTC: time loaded, %s\n", iso);
}

// Called from loop(), never blocks: NTP -> RTC write and the hourly RTC -> system re-sync.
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

  static bool     resyncActive = false;
  static uint8_t  resyncSec    = 0;
  static uint32_t resyncStartMs = 0, lastPollMs = 0, lastResyncMs = 0;

  if (!resyncActive) {
    // With WiFi off NTP can't update any more, so it counts as stale at once.
    bool ntpStale = timeSynced && (!wifiEnabled || nowMs - lastNtpSyncMs > NTP_STALE_MS);
    if (!rtcResyncNow && nowMs - lastResyncMs < RTC_RESYNC_INTERVAL_MS) return;
    if (!(timeSource == SRC_RTC || ntpStale)) return;
    rtcResyncNow = false;
    lastResyncMs = nowMs;                        // next try in an hour, whatever happens
    if (!rtcValidNow()) return;
    resyncSec     = rtc.now().second();
    resyncStartMs = lastPollMs = nowMs;
    resyncActive  = true;
    return;
  }

  if (nowMs - lastPollMs < 5) return;            // poll the RTC every 5 ms for the next second edge
  lastPollMs = nowMs;
  DateTime n = rtc.now();
  lastRtcReadMs = nowMs;
  if (n.second() == resyncSec) {
    if (nowMs - resyncStartMs > 1500) resyncActive = false;   // give up until the next hour
    return;
  }
  resyncActive = false;
  if (!rtcYearOk(n) || rtc.lostPower()) return;
  long drift = (long)n.unixtime() - (long)time(nullptr);
  setSystemTime(n.unixtime());
  lastRtcLoadMs = nowMs;
  if (timeSource == SRC_NTP) timeSource = SRC_RTC;   // NTP is stale, the RTC is the better source now
  Serial.printf("RTC: system clock re-synced from RTC (drift %ld s)\n", drift);
}

// ---- NTP server (SNTP, UDP 123) ----------------------------------------------
const uint32_t NTP_UNIX_OFFSET = 2208988800UL;   // seconds between 1900 and 1970

void putU32(uint8_t* p, uint32_t v) {
  p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

void putTimestamp(uint8_t* p, uint32_t sec, uint32_t usec) {
  putU32(p, sec + NTP_UNIX_OFFSET);                         // uint32 wraps fine
  putU32(p + 4, (uint32_t)(((uint64_t)usec << 32) / 1000000ULL));
}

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
    ntpUdp.flush();
    ntpRequests++;

    uint8_t vn = (req[0] >> 3) & 7;
    if (vn != 3) vn = 4;
    uint8_t p[48] = {0};
    p[2] = req[2];                               // poll
    p[3] = (uint8_t)-10;                         // precision 2^-10 s (~1 ms)
    memcpy(p + 24, req + 40, 8);                 // origin = client's transmit timestamp, verbatim
    if (!timeValid()) {
      p[0] = (3 << 6) | (vn << 3) | 4;           // LI=3 alarm, stratum 0, refid "INIT"
      memcpy(p + 12, "INIT", 4);
    } else {
      p[0] = (0 << 6) | (vn << 3) | 4;
      uint32_t refMs  = timeSource == SRC_NTP ? lastNtpSyncMs : lastRtcLoadMs;
      uint32_t ageS   = (millis() - refMs) / 1000;
      float    disp   = 0.01f + 15e-6f * ageS;
      if (disp > 16.0f) disp = 16.0f;
      putU32(p + 8, (uint32_t)(disp * 65536.0f));              // root dispersion, 16.16 s
      if (timeSource == SRC_NTP) {
        p[1] = 2;
        const ip_addr_t* up = sntp_getserver(0);               // upstream server as reference ID
        uint32_t ip4 = up ? ip_addr_get_ip4_u32(up) : 0;
        memcpy(p + 12, &ip4, 4);                               // already in network byte order
      } else {
        p[1] = 3;
        memcpy(p + 12, "RTC", 4);                              // "RTC\\0"
      }
      putTimestamp(p + 16, (uint32_t)(rx.tv_sec - ageS), 0);   // reference = last sync / RTC load
      putTimestamp(p + 32, (uint32_t)rx.tv_sec, (uint32_t)rx.tv_usec);   // receive
      struct timeval tx;
      gettimeofday(&tx, nullptr);
      putTimestamp(p + 40, (uint32_t)tx.tv_sec, (uint32_t)tx.tv_usec);   // transmit
    }
    ntpUdp.beginPacket(ntpUdp.remoteIP(), ntpUdp.remotePort());
    ntpUdp.write(p, sizeof(p));
    ntpUdp.endPacket();
    ntpReplies++;
    if (ntpRequests % 100 == 0) Serial.printf("NTP server: %lu requests, %lu replies\n",
                                              (unsigned long)ntpRequests, (unsigned long)ntpReplies);
  }
}

// ---- WiFi / mDNS -------------------------------------------------------------
// Human-readable reason for WiFi.status(), used while not connected.
const char* wifiStatusText(wl_status_t s) {
  switch (s) {
    case WL_NO_SSID_AVAIL:   return "SSID not found (check name/case, must be 2.4 GHz)";
    case WL_WRONG_PASSWORD:  return "wrong password";
    case WL_CONNECT_FAILED:  return "connect failed";
    case WL_CONNECTION_LOST: return "connection lost";
    case WL_DISCONNECTED:    return "disconnected / still trying";
    case WL_IDLE_STATUS:     return "idle";
    default:                 return "unknown";
  }
}

// Text for a first-connect failure / missing-credentials message. Without a time
// source the reason why the clock can't show anything is appended.
void failureText(MsgKind kind, char* out, size_t n) {
  switch (kind) {
    case MSG_NOCREDS:
      strlcpy(out, "No WiFi set - hold FLASH 3 s for setup", n);
      break;
    case MSG_FAIL_NOSSID:
      snprintf(out, n, "WiFi failed: network %s not found - check SSID (2.4 GHz only) - hold FLASH 3 s for setup",
               wifiSsid.c_str());
      break;
    case MSG_FAIL_PASSWORD:
      strlcpy(out, "WiFi failed: wrong password - hold FLASH 3 s for setup", n);
      break;
    default:
      strlcpy(out, "WiFi failed - hold FLASH 3 s for setup", n);
      break;
  }
  if (!timeValid()) strlcat(out, rtcPresent ? "  -  No time: RTC not set" : "  -  No time: RTC not found", n);
}

// Plays a failure message: looped while there is no time to show, otherwise once
// and then every WIFI_LOST_REPEAT_MS so a working RTC clock is not hidden forever.
void playFailure(MsgKind kind) {
  if (activeMsg == kind) return;
  char text[sizeof(msgBuf)];
  if (!timeValid()) {
    failureText(kind, text, sizeof(text));
    startScroll(kind, text, true);
    return;
  }
  if (activeMsg != MSG_NONE || fontTestActive) return;   // re-evaluated after the font test
  if (!failArmed || millis() - lastFailMs >= WIFI_LOST_REPEAT_MS) {
    failArmed  = true;
    lastFailMs = millis();
    failureText(kind, text, sizeof(text));
    startScroll(kind, text, false);
  }
}

// Chooses which WiFi scroll message (if any) should be showing.
void wifiMessages(wl_status_t status, bool connected) {
  if (apActive) return;                            // the setup scroll owns the display
  if (!wifiEnabled) {                              // user turned WiFi off: no failure messages
    if (timeValid()) {
      if (activeMsg == MSG_WIFIOFF) endScroll();
    } else if (activeMsg != MSG_WIFIOFF) {
      char text[sizeof(msgBuf)];
      snprintf(text, sizeof(text), "WiFi off  -  No time: %s - hold FLASH 3 s for setup",
               rtcPresent ? "RTC not set" : "RTC not found");
      startScroll(MSG_WIFIOFF, text, true);
    }
    return;
  }
  if (activeMsg == MSG_WIFIOFF) endScroll();       // WiFi was turned back on
  if (connected) return;
  if (!wifiConfigured()) {
    playFailure(MSG_NOCREDS);
    return;
  }
  if (everConnected) {
    // Lost: once and then every WIFI_LOST_REPEAT_MS while the clock runs; loop if there is no time.
    if (activeMsg != MSG_NONE || fontTestActive) return;   // re-evaluated after the font test
    if (!timeValid() || !lostArmed || millis() - lastLostMs >= WIFI_LOST_REPEAT_MS) {
      lostArmed = true;
      lastLostMs = millis();
      startScroll(MSG_LOST, "WiFi lost - reconnecting... - hold FLASH 3 s for setup", !timeValid());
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

void handleWifi() {
  if (!wifiEnabled) {                              // radio is off: nothing to track
    wasConnected = false;
    wifiMessages(WL_DISCONNECTED, false);
    return;
  }
  wl_status_t status = WiFi.status();
  bool connected = status == WL_CONNECTED;

  // Hotspot open: a failing or lost station would keep hopping channels and drop the
  // phones, so give up on a definitive failure or after the connect timeout.
  if (apActive && !connected && !staStopped && wifiConfigured()) {
    bool definitive = status == WL_NO_SSID_AVAIL || status == WL_WRONG_PASSWORD || status == WL_CONNECT_FAILED;
    bool timedOut   = millis() - wifiBeginMs >= WIFI_CONNECT_TIMEOUT_MS;
    if (definitive || timedOut) {
      stopSta(timedOut);
      Serial.println(F("WiFi: station stopped while the hotspot is open"));
    }
  }

  // While not connected, report why every 5 s (serial only).
  static uint32_t lastReport = 0;
  if (!connected && wifiConfigured() && !staStopped && millis() - lastReport >= 5000) {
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
    if (mdnsStarted && mdnsNeedsRestart) {          // WiFi was off in between: re-announce
      MDNS.notifyAPChange();
      mdnsNeedsRestart = false;
    }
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

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println();
  Serial.println(F("NTP_time clock"));

  display.begin();
  display.setIntensity(INTENSITY);   // until the stored value is loaded below
  display.setTextAlignment(PA_CENTER);
  display.displayClear();

  fsOk = LittleFS.begin();   // formats the partition automatically if it can't mount
  if (!fsOk) Serial.println(F("LittleFS mount failed: timezone won't be saved"));
  currentTz = loadTz();
  currentZone = loadZone();
  showSeconds = loadShowSeconds();
  brightness = loadBrightness();
  display.setIntensity(brightness);
  Serial.printf("TZ: %s%s%s, format: %s, brightness: %u\n", currentTz.c_str(),
                currentZone.length() ? " zone " : "", currentZone.c_str(),
                showSeconds ? "HH MM SS" : "HHMM", brightness);

  loadWifiConfig();           // /wifi.json, or the secrets.h defaults
  pinMode(FLASH_PIN, INPUT_PULLUP);   // GPIO0: only a plain input after boot

  setupRtc();                 // before WiFi: a valid RTC makes the clock show right away

  settimeofday_cb([](bool fromSntp) {
    if (!fromSntp) return;                       // our own settimeofday (RTC load)
    if (!timeSynced) Serial.println(F("NTP: first sync done"));
    timeSynced        = true;
    timeSource        = SRC_NTP;
    lastNtpSyncMs     = millis();
    rtcWritePendingMs = millis();
    rtcWritePending   = true;                    // I2C happens in loop(), not in the SNTP/lwIP context
  });
  setTZ(currentTz.c_str());   // SNTP itself is started in handleWifi() once WiFi is up

  WiFi.persistent(false);
  WiFi.mode(wifiEnabled ? WIFI_STA : WIFI_OFF);
  // Keep the radio awake. In the default modem-sleep mode the ESP8266 misses
  // multicast packets, so mDNS lookups of esp8266clock.local fail now and then.
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  WiFi.hostname(HOSTNAME);
  WiFi.setAutoReconnect(true);
  if (!wifiEnabled) {
    staStopped = true;
    Serial.println(F("WiFi: off (clock runs from the RTC)"));
  } else if (!wifiConfigured()) {
    staStopped = true;
    Serial.println(F("No WiFi credentials: the setup hotspot opens (or hold FLASH 3 s)"));
  } else {
    Serial.printf("Connecting to WiFi \"%s\"...\n", wifiSsid.c_str());
    WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
    wifiBeginMs = millis();
  }

  setupApi();
}

void loop() {
  serviceButton();
  handleWifi();
  serviceAp();
  server.handleClient();
  servicePending();
  serviceRtc();
  serviceNtpServer();
  updateDisplay();
}
