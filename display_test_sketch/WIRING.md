# Wiring

ESP8266 dev board (NodeMCU-style, CP2102 USB) driving a MAX7219 8x8x4 LED
matrix (4 cascaded 8x8 modules, FC16-style blue board).

## Display: MAX7219 (wired to the DIN / input end of the chain)

| Display pin | ESP8266 pin        |
|-------------|--------------------|
| VCC         | Vin (5V from USB)  |
| GND         | GND                |
| DIN         | D7 (GPIO13, MOSI)  |
| CS          | D8 (GPIO15)        |
| CLK         | D5 (GPIO14, SCK)   |

## Diagram

![Wiring diagram: MAX7219 display wired to ESP8266 NodeMCU](docs/wiring.svg)

Wires are colour-coded. The diagram source is [`docs/wiring.svg`](docs/wiring.svg), and you can edit it in any text editor or in Inkscape.

Data enters at the DIN header and is passed along the chain to the DOUT
header on the other end. Leave DOUT unconnected.

## Notes

- **Logic levels:** The display uses hardware SPI, and the ESP drives it with
  3.3V logic. The MAX7219 usually accepts this, but it is outside the spec. If
  pixels glitch, add a level shifter (e.g. 74HCT125) on DIN, CS and CLK.
- **Power:** All 256 LEDs at full brightness can draw 1A or more, which is too
  much for Vin over USB. Keep intensity low (0–2), or use a separate 5V 2A+
  supply with a common GND.
- **Boot strap pin:** D8 (GPIO15) must be LOW at boot. The board has a
  pull-down on it, and the MAX7219 CS input does not pull it high, so this is
  fine. Just don't add a pull-up to CS.

## Troubleshooting orientation

The firmware should fill the display left to right, top to bottom. If it
doesn't, change these settings in `src/main.cpp`:

| What you see                                                  | Change                                                                                       |
|---------------------------------------------------------------|----------------------------------------------------------------------------------------------|
| Pixels within each 8x8 jump around, mirrored or rotated       | `HARDWARE_TYPE`: try `MD_MAX72XX::GENERIC_HW`, then `PAROLA_HW`, then `ICSTATION_HW`          |
| Each 8x8 is correct, but modules fill right to left           | Module order: the chain is wired from the other end. Wire to the DIN header, or remove the `COLS - 1 -` flip |
| Whole display fills bottom to top                             | The board is upside down. Rotate it 180°, or use `row = ROWS - 1 - row`                     |
| Nothing lights                                                | Check VCC/GND, check you're on the **DIN** (not DOUT) header, and check CS = D8             |
