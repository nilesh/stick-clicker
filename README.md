# Stick Clicker

BLE presentation clicker for the M5StickC Plus2 (K016-P2). It pairs with a Mac as a
Bluetooth keyboard and sends arrow keys, so it works with Keynote, PowerPoint and
anything else that moves on Left and Right Arrow.

Built 2026-12-06. Status: working.

More detail: [how it works](docs/how-it-works.md) and
[troubleshooting](docs/troubleshooting.md).

## Controls

| Button | Action |
|---|---|
| A (front, "M5") | Next slide (Right Arrow) |
| B (side) | Previous slide (Left Arrow) |
| C (power), hold 2 s | Power off. Hold 2 s again to power on |
| C (power), short press | Turn the screen on without moving a slide |

## Behaviour

- The screen turns off 5 s after the last press. The Stick stays awake and connected,
  so presses are instant.
- After 10 min without a press the chip goes into deep sleep. Button A or B wakes it.
- The press that wakes it is queued and sent once the Mac is ready, about 5 to 6 s
  later. The screen shows "wait..." and "linking..." until then.
- The screen shows the connection state, the last action and the battery level.

## Wiring

None. Everything is on the board.

| Function | Pin |
|---|---|
| Button A | G37 (deep sleep wake, ext0) |
| Button B | G39 (deep sleep wake, ext1) |
| Button C | G35 |
| Battery voltage | G38 (ADC1) |
| Power HOLD | G4, latched high during deep sleep |

## Config

All settings are constants at the top of `src/main.cpp`.

| Constant | Default | Meaning |
|---|---|---|
| `SCREEN_OFF_AFTER_MS` | 5 s | Screen off after the last press |
| `SLEEP_AFTER_SECONDS` | 600 | Deep sleep after the last press |
| `HOST_SETTLE_MS` | 3500 | Wait after connecting before sending keys |
| `POWER_OFF_HOLD_MS` | 2000 | Hold time on Button C to power off |
| `SCREEN_BRIGHTNESS` | 60 | Backlight, 0 to 255 |
| `DEVICE_NAME` | Stick Clicker | Bluetooth name |

To test sleep without waiting 10 minutes, build with a shorter timer:

    PLATFORMIO_BUILD_FLAGS="-DSLEEP_AFTER_SECONDS=45" pio run -t upload

There are no Wi-Fi credentials or other secrets in this build.

## Build and flash

Toolchain: PlatformIO Core (`~/.local/bin/pio`), Arduino framework, versions pinned
in `platformio.ini`.

1. Power the Stick off (hold Button C for 2 s), then plug in the USB-C cable.
2. From this folder run `pio run -t upload`.
3. For the serial log run `pio device monitor` (115200 baud).

If the Mac does not list a `/dev/cu.usbserial-*` port, see the first known limit below.

## Pairing

System Settings, Bluetooth, then Connect next to "Stick Clicker". Close the Keyboard
Setup Assistant if it opens. Pairing is needed once. To pair with a different
computer, remove the device in Bluetooth settings on the old one first.

## Known limits

- **USB-C to USB-C cable:** if the Stick is already on when it is plugged in, the Mac
  may not recognise or charge it. Power it off first, then plug in. M5Stack documents
  this for the StickC Plus2.
- **First press after deep sleep takes 5 to 6 s.** macOS ignores keys for a few
  seconds after a BLE keyboard reconnects. Measured on macOS 15.8: first key accepted
  1.7 to 2.7 s after connecting, steady from 3.0 s. `HOST_SETTLE_MS` covers this.
- **Button C does not wake from deep sleep.** Use A or B. The classic ESP32 has two
  usable wake inputs here and both are taken.
- **Battery runtime is not measured.** The battery is 200 mAh. An early build with
  the screen always on and the chip at full speed drained a partly charged battery
  in about 25 minutes. This build runs the chip at 80 MHz with the screen off.
- **The battery percentage is estimated from voltage.** It reads high while charging.
- **Deep sleep on battery depends on latching the HOLD pin (G4).** M5Unified does not
  do this, so the firmware does it itself in `enterDeepSleep()`.
- Tested with one Mac only. Other hosts may need a different `HOST_SETTLE_MS`.
