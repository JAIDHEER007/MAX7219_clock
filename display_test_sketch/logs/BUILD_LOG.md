# Build Log

## 2026-12-06 01:36:01 · `~/.platformio/penv/bin/pio run`

- **Status:** SUCCESS (incremental build, 0.62 s per PlatformIO; toolchain already installed)
- **RAM:** 34.5% (used 28272 bytes from 81920 bytes)
- **Flash:** 26.0% (used 271523 bytes from 1044464 bytes)
- **Note:** The first build, which included the toolchain download, succeeded earlier today in 409.95 s with the same RAM (34.5%, 28272/81920 B) and Flash (26.0%, 271523/1044464 B) figures. SyntaxWarnings from elf2bin.py are harmless (Python 3.14 escape-sequence warning in the framework).
- **Upload:** not run


## 2026-12-06 01:36:28 · UPLOAD · FAILED
- Command: `~/.platformio/penv/bin/pio run -t upload` (run directly; `sg dialout -c` requested but `sg` is not installed on this system)
- Result: FAILED after ~5 s, before any chip connection
- Error: `PermissionError: [Errno 13] Permission denied: '/dev/ttyUSB0'` (upload target, `[upload] Error 1`)
- Cause: current session is not in the `dialout` group (the account is in it per /etc/group; a fresh login is needed)
- Fix for user: log out and back in (or reboot) so the dialout group applies, then re-run the upload. `sudo usermod -aG dialout $USER` is only needed if the group membership is missing.
- RAM: used 28272 bytes of 81920 (34.5%)
- Flash: used 271523 bytes of 1044464 (26.0%)

## 2026-12-06 01:41:04 - UPLOAD
- Command: `~/.platformio/penv/bin/pio run -t upload`
- Result: SUCCESS (7.01 s, esptool stage ~7 s)
- Chip: ESP8266EX, crystal 26 MHz, 4MB flash (per PlatformIO hardware line)
- MAC: xx:xx:xx:xx:xx:xx
- RAM: 34.5% (used 28272 bytes from 81920 bytes)
- Flash: 26.0% (used 271523 bytes from 1044464 bytes)
- Serial check: `pio device monitor` refused piped stdin; re-ran under `script` pty with 6 s timeout. Output shows `row=0 col=0 (module 0)` onward, firmware running.

## 2026-12-06 01:50:31 - BUILD
- Note: build after moving the project into display_test_sketch/
- Command: `~/.platformio/penv/bin/pio run -d display_test_sketch` (run from repo root)
- Result: SUCCESS (about 6 s wall clock; PlatformIO reported 5.37 s)
- RAM: 34.5% (used 28272 bytes from 81920 bytes)
- Flash: 26.0% (used 271523 bytes from 1044464 bytes)
- Upload: not run
