# How it works

Design notes for the Stick Clicker firmware. Read the README first for controls and
flash steps. All code is in `src/main.cpp`.

## Hardware facts that shaped the design

- **No power management chip.** The StickC Plus2 stays on only while the HOLD pin (G4)
  is high. `M5.begin()` drives it high. Setting it low on battery cuts power.
- **USB keeps it powered.** With the cable in, power cannot be cut. "Power off" then
  means deep sleep.
- **Classic ESP32, not an S3.** Bluetooth needs a CPU clock of at least 80 MHz. Deep
  sleep has two usable wake inputs: ext0 (one pin) and ext1 (here: one pin, all-low
  mode).
- **200 mAh battery.** Screen time and CPU speed matter.

## Libraries

| Library | Version | Why |
|---|---|---|
| espressif32 platform | 6.7.0 | From the M5Stack docs page. Arduino core 2.0.16 |
| M5Unified, M5GFX | 0.3.1 | Board setup, buttons, display, battery |
| ESP32 BLE Keyboard | 0.3.2 | BLE HID keyboard |
| NimBLE-Arduino | 1.4.3 | Smaller Bluetooth stack |

The BLE keyboard library is built with `-DUSE_NIMBLE`. In its default mode the firmware
is 1.36 MB and does not fit the 1.31 MB default app partition. In NimBLE mode it is
about 0.87 MB.

## Main loop

The loop runs every 5 ms and does these things in order:

1. Read the buttons (`M5.update()`).
2. Track the Bluetooth link state (see below).
3. Handle Button A and B: send the key now, or queue it if the link is not ready.
4. Send a queued key once the link is ready, or drop it after 15 s.
5. Handle Button C: a tap steps through the timer and help views, a 2 s hold powers
   off.
6. Read the battery every 5 s.
7. Redraw the screen if something changed, and turn it off when its time is up.
8. Enter deep sleep after 10 min without a press.

Timing uses `millis()`. The only blocking waits are in the power-off sequence.

## Screen

Every frame is drawn into an off-screen buffer (`M5Canvas`, 135 x 240 pixels, 16-bit,
65 KB, kept in the external RAM) and pushed to the display in one go. That removes
flicker and keeps the internal heap free for Bluetooth.

`composeFrame()` picks what to draw from the current state, in this order:

1. A help page, if one is open.
2. The waiting ring, if a press is queued.
3. "Pair me" or "Looking for your Mac", if no computer is connected. Which one depends
   on whether a pairing is stored (`NimBLEDevice::getNumBonds()`).
4. The Next / Back view, or the talk timer view.

Each view keeps the screen on for its own time (`ACTION_VIEW_MS`, `GLANCE_VIEW_MS`,
`HELP_VIEW_MS`). The screen is redrawn when something changes, once a second for the
timer, and five times a second while the waiting ring is showing. Nothing is drawn
while the screen is off.

Colours are written as 24-bit values of type `uint32_t`. M5GFX treats `uint32_t` as
RGB888 and converts to the panel's format.

## Talk timer

The timer starts on the first slide press and shows minutes and seconds, then hours
after one hour. Its start time, the press counts and the reason for the last sleep are
`RTC_DATA_ATTR` variables. They live in the chip's RTC memory, so they survive deep
sleep and reset on a power-on.

Elapsed time comes from the system clock (`gettimeofday`), which keeps counting during
deep sleep on the chip's low-power clock. That clock is less accurate than the main
crystal, so expect a few seconds of drift over a long sleep.

`sleepReason` records why the chip went to sleep. It separates two cases that look the
same to the chip, because both wake through ext0:

- Idle sleep, woken by Button A or B: keep the timer, queue the key.
- Power-off on USB, woken by Button C: start fresh, send nothing.

## Bluetooth link states

A BLE connection is not usable for keys the moment it connects. The firmware tracks
three stages and shows them in the status bar.

| Stage | Meaning | Status bar |
|---|---|---|
| Not connected | Advertising, waiting for the Mac | no Mac |
| Connected | Link is up, not yet usable | linking |
| Ready for keys | Encrypted, Mac subscribed, settle time passed | Mac |

`hostListening()` checks the first two conditions directly: the connection is
encrypted, and the Mac has subscribed to an input report characteristic of the HID
service. `linkReady()` adds the settle time.

### Why the settle time exists

macOS ignores key reports for a while after a BLE keyboard reconnects, even after it
has subscribed. This was measured on macOS 15.8 on 2026-12-06 by rebooting the Stick,
sending Left Shift from the moment of connection, and polling the Mac's modifier
state.

| Moment | Time after connecting |
|---|---|
| Link encrypted and Mac subscribed | 0.5 to 1.0 s |
| First key accepted by macOS | 1.7 to 2.7 s |
| Keys delivered steadily | from 3.0 s |

`HOST_SETTLE_MS` is 3500. A first version waited 1.2 s and the wake press was lost.

## Queued key

A press made while the link is not ready is stored in a single slot (`pendingKey`)
and sent when the link becomes ready. This covers the press that wakes the Stick from
deep sleep. A second press replaces the first, so an impatient double press moves one
slide, not two. A queued press is dropped after 15 s and the screen shows "Not sent".

## Extra key-up

Each key is a key-down report followed by a key-up report. If the key-up were lost,
the Mac would auto-repeat the arrow key and run through the slides. The firmware sends
the key-up a second time 150 ms later. A repeated key-up is harmless.

## Deep sleep and wake

After 10 minutes without a press, `enterDeepSleep()`:

1. Turns the screen off.
2. Arms ext0 on G37 (Button A, low) and ext1 on G39 (Button B, low).
3. Latches HOLD (G4) with `gpio_hold_en()` and `gpio_deep_sleep_hold_en()`.
4. Calls `esp_deep_sleep_start()`.

The latch matters. M5Unified does not hold G4 through deep sleep. Without the latch the
pin floats and the Stick cuts its own power on battery, after which only Button C can
turn it on.

Waking restarts the firmware from `setup()`. It reads the wake cause, queues Right
Arrow (ext0) or Left Arrow (ext1), and releases the latch after `M5.begin()` has driven
G4 high again. The wake button is still down at that point, so A and B are ignored
until both have been released once.

Time from wake press to slide change is about 5 to 6 s: roughly 2 s to boot and
reconnect, then the 3.5 s settle time.

## Power off

Holding Button C for 2 s calls `M5.Power.powerOff()` after the button is released. On
battery this pulses G4 low and power is cut. On USB it falls through to deep sleep with
Button C as the wake source.

Button C is also the hardware power-on button, so it is still down when the firmware
starts after a power-on. `powerButtonArmed` makes the firmware ignore it until it has
been released once. Otherwise the Stick would switch itself off again.

## Power saving

- CPU clock lowered to 80 MHz, the minimum for Bluetooth.
- Motion sensor put to sleep. Microphone and buzzer are not initialised.
- Screen and backlight off a few seconds after the last press.
- Deep sleep after 10 minutes idle.

Battery runtime has not been measured.

## Serial log

115200 baud, one tag per subsystem: `[SYS]`, `[PWR]`, `[BLE]`, `[BTN]`, `[BAT]`,
`[SCR]`. While linking, `[BLE] linking: ...` prints once a second with the encryption
and subscription state.
