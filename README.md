# Stick Clicker

BLE presentation clicker for the M5StickC Plus2 (K016-P2). It pairs with a Mac as a
Bluetooth keyboard and sends arrow keys, so it works with Keynote, PowerPoint and
anything else that moves on Left and Right Arrow.

Built 2026-12-06. Status: working.

More detail: [how it works](docs/how-it-works.md) and
[troubleshooting](docs/troubleshooting.md).

<table>
<tr>
<td align="center"><img src="docs/screens/action-next.png" width="135" alt="Next screen"><br>Next</td>
<td align="center"><img src="docs/screens/action-back.png" width="135" alt="Back screen"><br>Back</td>
<td align="center"><img src="docs/screens/timer.png" width="135" alt="Talk time screen"><br>Talk time</td>
<td align="center"><img src="docs/screens/waking.png" width="135" alt="Waking up screen"><br>Waking up</td>
</tr>
<tr>
<td align="center"><img src="docs/screens/timer-not-started.png" width="135" alt="Timer not started screen"><br>Timer not started</td>
<td align="center"><img src="docs/screens/timer-low-battery.png" width="135" alt="Low battery screen"><br>Low battery</td>
<td align="center"><img src="docs/screens/action-not-sent.png" width="135" alt="Not sent screen"><br>Not sent</td>
<td align="center"><img src="docs/screens/power-off.png" width="135" alt="Power off screen"><br>Power off</td>
</tr>
<tr>
<td align="center"><img src="docs/screens/pair.png" width="135" alt="Pair me screen"><br>Pair me</td>
<td align="center"><img src="docs/screens/looking-for-mac.png" width="135" alt="Looking for your Mac screen"><br>Looking for your Mac</td>
<td align="center"><img src="docs/screens/help-buttons.png" width="135" alt="Help 1 screen"><br>Help 1</td>
<td align="center"><img src="docs/screens/help-tips.png" width="135" alt="Help 2 screen"><br>Help 2</td>
</tr>
</table>

These are captures from the device, not mockups. See "Screenshots" below.

## Controls

| Button | Action |
|---|---|
| A (front, "M5") | Next slide (Right Arrow) |
| B (side) | Previous slide (Left Arrow) |
| C (power), tap | Talk timer. Tap again for help page 1, again for page 2, again to close |
| C (power), hold 2 s | Power off. Hold 2 s again to power on |

## Behaviour

- The screen turns off 5 s after a slide press. The Stick stays awake and connected,
  so presses are instant.
- After 10 min without a press the chip goes into deep sleep. Button A or B wakes it.
- The press that wakes it is queued and sent once the Mac is ready, about 5 to 6 s
  later. A countdown ring shows until then.
- A talk timer starts on the first slide press. It keeps counting through deep sleep
  and resets when the Stick is switched off.
- Help appears where it is needed: pairing steps if the Stick has never been paired,
  "Looking for your Mac" if the link is down, and a charging tip on the power-off
  screen.

## Screens

| Screen | When |
|---|---|
| Next / Back | 5 s after each slide press. Teal arrow right, amber arrow left |
| Not sent | A queued press was dropped because the Mac did not connect |
| Talk time | First tap on the power button, 8 s |
| Help 1 and 2 | Second and third tap, 12 s each |
| Waking up | While a press is queued |
| Pair me | No Mac connected and no pairing stored |
| Looking for your Mac | Paired, but not connected |
| Power off | After holding the power button |

The status bar shows the link state (Mac, linking, no Mac) and the battery. The
battery turns red below 15%.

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
| `ACTION_VIEW_MS` | 5 s | Screen on after a slide press |
| `GLANCE_VIEW_MS` | 8 s | Screen on for the talk timer |
| `HELP_VIEW_MS` | 12 s | Screen on for each help page |
| `LOW_BATTERY_PCT` | 15 | Battery turns red below this |
| `SLEEP_AFTER_SECONDS` | 600 | Deep sleep after the last press |
| `HOST_SETTLE_MS` | 3500 | Wait after connecting before sending keys |
| `POWER_OFF_HOLD_MS` | 2000 | Hold time on Button C to power off |
| `SCREEN_BRIGHTNESS` | 60 | Backlight, 0 to 255 |
| `DEVICE_NAME` | Stick Clicker | Bluetooth name |

To test sleep without waiting 10 minutes, build with a shorter timer:

    PLATFORMIO_BUILD_FLAGS="-DSLEEP_AFTER_SECONDS=45" pio run -t upload

There are no Wi-Fi credentials or other secrets in this build.

## Screenshots

The images in `docs/screens` come from the device. A build with the `SCREENSHOT_DUMP`
flag draws every view with sample data at start-up and prints it over serial.
`tools/screenshots.py` turns that into PNG files.

    PLATFORMIO_BUILD_FLAGS="-DSCREENSHOT_DUMP" pio run -t upload
    python3 tools/screenshots.py /dev/cu.usbserial-XXXX docs/screens
    pio run -t upload

The script needs pyserial. The last line puts the normal build back.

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
- **The talk timer can drift by a few seconds across a deep sleep.** While asleep the
  chip keeps time with its low-power clock, which is less accurate.
- **Battery runtime is not measured.** The battery is 200 mAh. An early build with
  the screen always on and the chip at full speed drained a partly charged battery
  in about 25 minutes. This build runs the chip at 80 MHz with the screen off.
- **The battery percentage is estimated from voltage.** It reads high while charging.
- **Deep sleep on battery depends on latching the HOLD pin (G4).** M5Unified does not
  do this, so the firmware does it itself in `enterDeepSleep()`.
- Tested with one Mac only. Other hosts may need a different `HOST_SETTLE_MS`.

## License

MIT. See [LICENSE](LICENSE). The libraries this project depends on are downloaded by
PlatformIO at build time and keep their own licenses.
