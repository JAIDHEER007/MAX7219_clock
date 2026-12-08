# Wiring

ESP8266 dev board (NodeMCU-style, CP2102 USB) driving a MAX7219 8x8x4 LED
matrix (4 cascaded 8x8 modules, FC16-style blue board), plus a DS3231 real-time
clock (RTC) module on the I2C bus.

## Display: MAX7219 (wired to the DIN / input end of the chain)

| Display pin | ESP8266 pin        |
|-------------|--------------------|
| VCC         | Vin (5V from USB)  |
| GND         | GND                |
| DIN         | D7 (GPIO13, MOSI)  |
| CS          | D8 (GPIO15)        |
| CLK         | D5 (GPIO14, SCK)   |

## RTC: DS3231 (I2C)

| RTC pin | ESP8266 pin        | Notes                                                        |
|---------|--------------------|--------------------------------------------------------------|
| VCC     | 3V3                | 3.3 V only. Do not connect to Vin (5 V).                     |
| GND     | GND                |                                                              |
| SDA     | D2 (GPIO4)         | I2C data                                                     |
| SCL     | D1 (GPIO5)         | I2C clock                                                    |
| 32K     | not connected      | Not used. The firmware disables the 32 kHz output.           |
| SQW     | not connected      | Not used. The firmware disables the square-wave output.      |

D1 and D2 are the I2C bus for the RTC, so keep them free of other wires.
The DS3231 keeps UTC. The firmware applies the timezone for the display only.

## Setup button: FLASH (GPIO0 / D3)

The on-board FLASH button is wired to GPIO0, labelled D3 on the board. The firmware uses it
to open and close the WiFi setup hotspot: hold it for 3 seconds (see the README,
[Setup hotspot](README.md#setup-hotspot)). Nothing is wired to it externally.

| Button | ESP8266 pin | Notes |
|--------|-------------|-------|
| FLASH  | D3 (GPIO0)  | On board, pulled up. Keep D3 free of external wiring. |

Do not hold FLASH while pressing RESET. That starts the bootloader instead of the clock.
Press RESET on its own. An external pull-down on D3 would also hold GPIO0 low at boot.

## Diagram

![Wiring diagram: MAX7219 display and DS3231 RTC wired to ESP8266 NodeMCU](docs/wiring.svg)

Wires are colour-coded. The diagram source is [`docs/wiring.svg`](docs/wiring.svg), and you can edit it in any text editor or in Inkscape.

Data enters at the DIN header and is passed along the chain to the DOUT
header on the other end. Leave DOUT unconnected.

## Notes

- **Logic levels:** The display uses hardware SPI, and the ESP drives it with
  3.3V logic. The MAX7219 usually accepts this, but it is outside the spec. If
  pixels glitch, add a level shifter (e.g. 74HCT125) on DIN, CS and CLK.
- **Power:** All 256 LEDs at full brightness can draw 1A or more, which is too
  much for Vin over USB. Keep intensity low (0–2), or use a separate 5V 2A+
  supply with a common GND. The firmware sets `INTENSITY = 1`.
- **Boot strap pin:** D8 (GPIO15) must be LOW at boot. The board has a
  pull-down on it, and the MAX7219 CS input does not pull it high, so this is
  fine. Just don't add a pull-up to CS.
- **Setup button pin:** D3 (GPIO0) is the FLASH button, used for the setup hotspot. Keep
  it free of external wiring (see [Setup button](#setup-button-flash-gpio0--d3)).
- **RTC power:** The DS3231 runs from 3V3 only. Connect its VCC to the 3V3 pin,
  not to Vin (5 V).
- **RTC backup battery:** A CR2032 keeps the DS3231 running while the board has
  no power. A CR2032 is not rechargeable, but many DS3231 modules (ZS-042-style)
  include a charging circuit that tries to charge it. On this board the module's
  charging diode was removed, so keep it removed when you use a CR2032.

## Troubleshooting

The firmware uses `MD_Parola` with `FC16_HW`, which is verified on this
hardware. If the display doesn't match, change these settings in
`src/main.cpp`:

| What you see                                   | Change                                                                                  |
|------------------------------------------------|-----------------------------------------------------------------------------------------|
| Text is mirrored or garbled                    | `HARDWARE_TYPE`: try `MD_MAX72XX::GENERIC_HW`, then `PAROLA_HW`, then `ICSTATION_HW`    |
| Nothing lights                                 | Check VCC/GND, check you're on the **DIN** (not DOUT) header, and check CS = D8         |
| Matrix ends with `No time: RTC not found` (or `GET /rtc` returns 503) | Check the RTC VCC is on 3V3, GND is on GND, SDA is on D2 and SCL is on D1 |
| Matrix says `No time: RTC not set`             | The RTC time is not valid (never set, or the battery was dead or missing). The clock sets from NTP once WiFi connects. |
| `GET /rtc` shows `battery.status` = `check`    | The clock stopped while unpowered (dead, missing or new cell). Fit a good CR2032. The flag stays until reboot, even after NTP sets the time. |
