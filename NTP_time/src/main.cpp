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
volatile bool timeSynced = false;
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
char    msgBuf[128];             // must outlive the scroll: Parola keeps the pointer
MsgKind activeMsg  = MSG_NONE;   // MSG_NONE = no scroll running, clock/status words are drawn
bool    msgLoop    = false;      // restart the scroll when it ends

// Tells the core's SNTP client how often to re-sync (core default: 1 h).
extern "C" uint32_t sntp_update_delay_MS_rfc_not_less_than_15000() {
  return NTP_SYNC_INTERVAL_MS;
}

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

  if (!timeSynced) {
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
  doc["tz"]       = currentTz;
  doc["seconds"]  = showSeconds;
  doc["brightness"] = brightness;
  if (timeSynced) {
    time_t now = time(nullptr);
    struct tm local;
    localtime_r(&now, &local);
    char iso[20];
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%S", &local);
    doc["time"] = iso;          // local time, e.g. "2026-12-06T14:30:05"
  } else {
    doc["time"] = nullptr;      // not synced with NTP yet
  }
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
  } else if (uri == "/ping" || uri == "/ping/") {
    sendError(405, "method not allowed, use GET");
  } else {
    sendError(404, "not found");
  }
}

void setupApi() {
  server.enableCORS(true);   // Access-Control-Allow-Origin: * on every response (Swagger UI)
  server.on("/ping",     HTTP_GET,  handlePing);
  server.on("/ping/",    HTTP_GET,  handlePing);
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
  const char* const apiPaths[] = {"/ping", "/ping/", "/settz", "/settz/",
                                  "/resettz", "/resettz/", "/setformat", "/setformat/",
                                  "/setbrightness", "/setbrightness/", "/testfont", "/testfont/"};
  for (const char* path : apiPaths) server.on(path, HTTP_OPTIONS, handlePreflight);
  server.onNotFound(handleNotFound);
  server.begin();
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

// Chooses which WiFi scroll message (if any) should be showing.
void wifiMessages(wl_status_t status, bool connected) {
  if (connected) return;
  if (strlen(WIFI_SSID) == 0) {
    startScroll(MSG_NOCREDS, "No WiFi set - edit include/secrets.h and re-upload", true);
    return;
  }
  char text[sizeof(msgBuf)];
  if (everConnected) {
    // Lost: once and then every WIFI_LOST_REPEAT_MS while the clock runs; loop if never synced.
    if (activeMsg != MSG_NONE || fontTestActive) return;   // re-evaluated after the font test
    if (!timeSynced || !lostArmed || millis() - lastLostMs >= WIFI_LOST_REPEAT_MS) {
      lostArmed = true;
      lastLostMs = millis();
      startScroll(MSG_LOST, "WiFi lost - reconnecting... (reboot if it persists)", !timeSynced);
    }
    return;
  }
  // Never connected yet: static "WIFI" until the timeout, unless the status is definitive.
  bool definitive = status == WL_NO_SSID_AVAIL || status == WL_WRONG_PASSWORD ||
                    status == WL_CONNECT_FAILED;
  if (!failureMode && !definitive && millis() - wifiBeginMs < WIFI_CONNECT_TIMEOUT_MS) return;
  if (!failureMode || definitive) {                // keep the last definitive reason, don't flap
    failureMode = true;
    if (status == WL_NO_SSID_AVAIL) {
      snprintf(text, sizeof(text), "WiFi failed: network %s not found - check SSID (2.4 GHz only) and reboot", WIFI_SSID);
      startScroll(MSG_FAIL_NOSSID, text, true);
    } else if (status == WL_WRONG_PASSWORD) {
      startScroll(MSG_FAIL_PASSWORD, "WiFi failed: wrong password - check password and reboot", true);
    } else {
      startScroll(MSG_FAIL_GENERIC, "WiFi failed - check SSID / password and reboot", true);
    }
  }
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

  settimeofday_cb([](bool fromSntp) {
    if (fromSntp && !timeSynced) Serial.println(F("NTP: first sync done"));
    if (fromSntp) timeSynced = true;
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
  updateDisplay();
}
