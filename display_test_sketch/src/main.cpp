// Pixel fill test for a 4-module (32x8) MAX7219 FC16-style matrix on ESP8266.
// Lights each pixel in turn, left to right and top to bottom, and leaves
// it on so the display fills up. Then it clears and starts again.
//
// Wiring: see WIRING.md. Uses hardware SPI (CLK=D5, DIN=D7) plus CS=D8.
// I2C pins D1/D2 are left free for the planned RTC.

#include <Arduino.h>
#include <SPI.h>
#include <MD_MAX72xx.h>

// ---- Configuration -------------------------------------------------------
const uint16_t PIXEL_DELAY_MS = 20;   // time per pixel
const uint16_t FULL_HOLD_MS   = 1000; // pause with the display full, before clearing
const uint8_t  INTENSITY      = 1;    // 0..15; keep low when powered from USB

// If the modules or pixels come out in the wrong order on real hardware,
// see "Troubleshooting orientation" in WIRING.md.
#define HARDWARE_TYPE MD_MAX72XX::FC16_HW
#define MAX_DEVICES   4
#define CS_PIN        D8   // GPIO15

// Hardware SPI constructor (CLK = D5/GPIO14, DIN = D7/GPIO13)
MD_MAX72XX mx(HARDWARE_TYPE, CS_PIN, MAX_DEVICES);

const uint8_t ROWS = 8;
const uint8_t COLS = MAX_DEVICES * 8; // 32
// --------------------------------------------------------------------------

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println();
  Serial.println(F("MAX7219 pixel fill test"));

  mx.begin();
  mx.control(MD_MAX72XX::INTENSITY, INTENSITY);
  mx.clear();
}

void loop() {
  for (uint8_t row = 0; row < ROWS; row++) {
    for (uint8_t x = 0; x < COLS; x++) {
      // MD_MAX72XX numbers columns from the RIGHT (column 0 = rightmost
      // pixel), so flip it to get left-to-right order.
      uint8_t col = COLS - 1 - x;
      mx.setPoint(row, col, true);

      Serial.printf("row=%u col=%u (module %u)\n", row, x, x / 8);
      delay(PIXEL_DELAY_MS); // also yields to the ESP8266 WiFi/watchdog
    }
  }

  delay(FULL_HOLD_MS);
  mx.clear();
  Serial.println(F("--- cleared, restarting ---"));
}
