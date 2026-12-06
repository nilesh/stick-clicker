# Troubleshooting

## The Mac does not see the Stick on USB

Symptom: no `/dev/cu.usbserial-*` port, and the Stick does not charge.

Cause: with a USB-C to USB-C cable, a Stick that is already switched on may not be
recognised or charged. M5Stack documents this for the StickC Plus2.

Fix: unplug, hold Button C for 2 s to power off, then plug the cable in. Plugging in
starts the Stick.

If that does not help, try a cable that is known to carry data.

## Upload fails

- Lower the speed: set `upload_speed = 115200` in `platformio.ini`.
- "Failed to write to target RAM": M5Stack suggests reinstalling the CH9102 driver from
  its StickC Plus2 docs page. macOS 15.8 worked with the built-in driver.
- Close any open serial monitor. Only one program can hold the port.

## The battery drains while plugged in

Same cause as the first item. No USB power is reaching the Stick, so it is running on
battery. Power off, then plug in.

## The battery percentage jumps

The percentage is estimated from battery voltage. Voltage reads higher while charging,
so the number is optimistic on USB and drops when unplugged.

## "Looking for your Mac" or "Pair me" never changes

- Check Bluetooth is on and the Mac is within a few metres.
- If the Stick was paired with another computer, remove it there first.
- To pair again from scratch: on the Mac, open Bluetooth settings and choose Forget
  This Device for "Stick Clicker", then connect again.

## The status bar says "Mac" but slides do not move

- The slideshow window must be the active window. The Stick sends plain arrow keys.
- Check the serial log for `[BLE] sent Right Arrow`. If the line is there, the key left
  the Stick.

## The first press after a long pause is slow

Expected. After 10 minutes idle the Stick is in deep sleep. The wake press takes 5 to
6 s to reach the slide. Wait for it. A second press replaces the first, it does not
add to it.

To make this rarer, raise `SLEEP_AFTER_SECONDS` in `src/main.cpp`. That costs battery.

## "Not sent" in red

A queued press was dropped because the Mac did not become ready within 15 s. Check
that the Mac is awake and Bluetooth is on, then press again.

## The Stick stays dark after deep sleep on battery

Button A or B should wake it. If neither does, the power latch did not hold and the
Stick switched itself off. Hold Button C for 2 s to turn it on. Then capture the serial
log around the `[PWR] idle ... entering deep sleep` line and check `enterDeepSleep()`.

## The Stick will not turn on

- Hold Button C for a full 2 s.
- The battery may be flat. Plug it in, which starts it.

## Forced power off

On battery, holding Button C for 6 s is the hardware's own power-off. It works even if
the firmware hangs.

## Restore the factory firmware

Use M5Burner and follow M5Stack's "StickC Plus2 restore factory firmware" guide.

## The talk timer shows the wrong time

- It starts on the first slide press after switching on, not at power-on.
- It resets when the Stick is switched off.
- A few seconds of drift after a long sleep is expected.
