#pragma once
// Narrow 4x7 digit font for showing HH:MM:SS on a 32-pixel-wide matrix.
//
// MD_MAX72XX font format, version 1:
//   'F', 1, first ASCII, last ASCII, height,
//   then for each char: width, one byte per column (bit 0 = top row).
//
// Each digit is 4 px of ink plus 1 blank column (5 wide), so use it with
// setCharSpacing(0). ':' is a single blank column, giving a 2 px gap between
// the HH, MM and SS groups.
//   "HH:MM:SS" = 6 x 5 + 2 x 1 = 32 px, exactly the display width.
// Only '0'-'9' and ':' are defined; switch back to the default font
// (setFont(nullptr)) for any other text.

#include <MD_MAX72xx.h>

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
