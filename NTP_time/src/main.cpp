// NTP_time: WiFi + NTP clock on a MAX7219 FC16 4x 8x8 matrix (ESP8266).
//
// - Connects to WiFi (credentials in include/secrets.h)
// - Advertises itself over mDNS as esp8266clock.local
// - Gets UTC from NTP and re-syncs every NTP_SYNC_INTERVAL_MS
// - Shows local time in military (24 h) format: HHMM, or HH MM SS with seconds on
// - REST API (no web page), see swagger/openapi.yaml (local Swagger UI):
//     POST /settz     {"tz": "<POSIX TZ string>"}  -> 200 / 400
//     POST /resettz                                -> 200 (back to UTC)
//     POST /setformat {"seconds": true|false}      -> 200 / 400
//     POST /setbrightness {"brightness": 0-15}     -> 200 / 400
//     POST /testfont                               -> 200 (20 s test: every digit in both fonts)
//     GET  /ping                                   -> 200 (alive: uptime, sync, tz, format, brightness, time)
//     GET  /time                                   -> 200 (UTC + local time, source) / 503 (no valid time)
//     GET  /rtc                                    -> 200 (DS3231 state, temperature, battery check) / 503 (not found)
//     GET  /status                                 -> 200 (health: heap, reset reason, WiFi, time, RTC, NTP server)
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

#include "secrets.h"
#include "posix_tz.h"
#include "font_digits4.h"   // narrow 4x7 digits so HH:MM:SS fits in 32 px

// ---- Configuration -------------------------------------------------------
const char*    HOSTNAME             = "esp8266clock";   // -> esp8266clock.local
const char*    NTP_SERVER_1         = "pool.ntp.org";
const char*    NTP_SERVER_2         = "time.google.com";
const uint32_t NTP_SYNC_INTERVAL_MS = 60UL * 60UL * 1000UL;  // re-sync every hour
const char*    DEFAULT_TZ           = "UTC0";
const char*    TZ_FILE              = "/tz.txt";
const char*    FORMAT_FILE          = "/format.txt";     // "1" = show seconds, "0" = HHMM
const size_t   TZ_MAX_LEN           = 64;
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
const uint16_t SCROLL_SPEED_MS         = 52;             // ms per scroll frame (35 -> 39 (-10%) -> 52 (-25%) after testing)

#define HARDWARE_TYPE MD_MAX72XX::FC16_HW   // verified on this hardware
#define MAX_DEVICES   4
#define CS_PIN        D8                    // GPIO15; CLK = D5, DIN = D7 (hardware SPI)
// --------------------------------------------------------------------------

MD_Parola        display(HARDWARE_TYPE, CS_PIN, MAX_DEVICES);
ESP8266WebServer server(80);

String currentTz   = DEFAULT_TZ;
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
  activeMsg = MSG_NONE;
  display.setTextAlignment(PA_CENTER);
  display.displayClear();
  forceRedraw  = true;                             // showText cache is stale after an animation
  lastShownKey = -1;                               // redraw the clock right away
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
  if (fontTestActive) {
    serviceFontTest();
    return;
  }
  if (serviceScroll()) return;                     // a message owns the display
  static uint32_t lastCheck = 0;
  if (millis() - lastCheck < 50) return;            // 50 ms: seconds tick on time
  lastCheck = millis();

  if (!timeValid()) {
    if (strlen(WIFI_SSID) == 0)            showText("WIFI?");  // normally replaced by the scroll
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
  doc["seconds"] = showSeconds;
  doc["brightness"] = brightness;
  sendJson(200, doc);
}

// POST /settz  {"tz": "<POSIX TZ string>"}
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
  if (!saveTz(tz)) {
    sendError(500, "could not save timezone to flash");
    return;
  }
  applyTz(tz);
  Serial.printf("TZ set to %s\n", tz.c_str());
  sendOk();
}

// POST /resettz  -> back to UTC
void handleResetTz() {
  if (!clearTz()) {
    sendError(500, "could not clear stored timezone");
    return;
  }
  applyTz(DEFAULT_TZ);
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

// OPTIONS preflight: browsers send it before a cross-origin POST with a JSON body.
// Allow-Origin is added to every response by server.enableCORS(true).
void handlePreflight() {
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
  server.sendHeader("Access-Control-Max-Age", "86400");
  server.send(204);
}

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
  showSeconds = loadShowSeconds();
  brightness = loadBrightness();
  display.setIntensity(brightness);
  Serial.printf("TZ: %s, format: %s, brightness: %u\n", currentTz.c_str(),
                showSeconds ? "HH MM SS" : "HHMM", brightness);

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
  WiFi.mode(WIFI_STA);
  // Keep the radio awake. In the default modem-sleep mode the ESP8266 misses
  // multicast packets, so mDNS lookups of esp8266clock.local fail now and then.
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  WiFi.hostname(HOSTNAME);
  WiFi.setAutoReconnect(true);
  if (strlen(WIFI_SSID) == 0) {
    Serial.println(F("No WiFi credentials: fill in include/secrets.h"));
  } else {
    Serial.printf("Connecting to WiFi \"%s\"...\n", WIFI_SSID);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    wifiBeginMs = millis();
  }

  setupApi();
}

void loop() {
  handleWifi();
  server.handleClient();
  serviceRtc();
  serviceNtpServer();
  updateDisplay();
}
