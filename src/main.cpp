// Stick Clicker: BLE presentation clicker for the M5StickC Plus2.
//
// Button A sends Right Arrow (next slide), Button B sends Left Arrow (previous slide).
// Button C (power): tap steps through the talk timer and two help pages, hold 2 s powers off.
// The screen turns off a few seconds after the last press. After 10 min without a press
// the chip goes into deep sleep and Button A or B wakes it. The press that wakes it is
// sent to the computer once Bluetooth has reconnected and the computer accepts keys.
//
// Board: M5StickC Plus2 (ESP32-PICO-V3-02). No external wiring.
// Pins used (from hardware-inventory.md):
//   Button A (front) G37      -> next slide, wakes from deep sleep (ext0)
//   Button B (side)  G39      -> previous slide, wakes from deep sleep (ext1)
//   Button C (power) G35      -> tap: timer and help. Hold 2 s: power off / on
//   Battery voltage  G38      (ADC1, 1/2 divider)
//   Power HOLD       G4       (high keeps the Stick powered on battery; latched during deep sleep)
//   LCD              G15/G13/G14/G12/G5, backlight G27
//
// BLE: the Stick advertises as a keyboard named "Stick Clicker". Pair it once in
// macOS Bluetooth settings. The pairing keys are stored in flash on both sides.

#include <Arduino.h>
#include <M5Unified.h>
#include <BleKeyboard.h>
#include <NimBLEDevice.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <sys/time.h>

namespace {

const char* DEVICE_NAME = "Stick Clicker";

// ---------- settings ----------

const uint32_t BATTERY_INTERVAL_MS = 5000;
const uint8_t SCREEN_BRIGHTNESS = 60;                    // 0 to 255
const int LOW_BATTERY_PCT = 15;                          // below this the battery turns red

// How long each view keeps the screen on.
const uint32_t ACTION_VIEW_MS = 5000;                    // after a slide press
const uint32_t GLANCE_VIEW_MS = 8000;                    // talk timer
const uint32_t HELP_VIEW_MS = 12000;                     // each help page
const uint32_t PAIR_VIEW_MS = 60000;                     // pairing steps after power-on, if never paired

#ifndef SLEEP_AFTER_SECONDS
#define SLEEP_AFTER_SECONDS 600                          // override with -DSLEEP_AFTER_SECONDS=45 to test
#endif
const uint32_t SLEEP_AFTER_MS = SLEEP_AFTER_SECONDS * 1000UL;  // deep sleep after this long without a press
const uint32_t POWER_OFF_HOLD_MS = 2000;                 // hold Button C this long to power off
const uint32_t POWER_OFF_MESSAGE_MS = 1500;              // how long "Power off" stays on screen
const uint32_t PENDING_KEY_TIMEOUT_MS = 15000;           // drop a queued press if no link by then
// macOS ignores key reports for a while after a BLE keyboard reconnects, even once the
// link is encrypted and it has subscribed. Measured on macOS 15.8 (2026-12-06): the first
// key was accepted 1.7 to 2.7 s after connecting, and delivery was steady from 3.0 s.
const uint32_t HOST_SETTLE_MS = 3500;                    // wait this long after connecting before sending keys
const uint32_t EXTRA_RELEASE_MS = 150;                   // repeat the key-up report after this long
const uint32_t CPU_MHZ = 80;                             // lowest clock that still runs Bluetooth

const gpio_num_t PIN_HOLD = GPIO_NUM_4;
const gpio_num_t PIN_BTN_A = GPIO_NUM_37;
const gpio_num_t PIN_BTN_B = GPIO_NUM_39;

// ---------- screen layout and colours ----------

// The screen is 135 wide and 240 tall in portrait (rotation 0, Button A at the bottom).
const int SCREEN_W = 135;
const int SCREEN_H = 240;
const int CX = SCREEN_W / 2;

// Colours are 24-bit RGB. The uint32_t type matters: M5GFX reads uint32_t as RGB888.
const uint32_t C_BG = 0x000000u;
const uint32_t C_TEXT = 0xEFEFEFu;
const uint32_t C_GREY = 0x9A9890u;
const uint32_t C_DIM = 0x6E6D68u;
const uint32_t C_RULE = 0x2C2C2Au;
const uint32_t C_SILVER = 0xB4B2A9u;
const uint32_t C_TEAL = 0x1D9E75u;        // forward
const uint32_t C_TEAL_LIGHT = 0x5DCAA5u;
const uint32_t C_TEAL_DARK = 0x04342Cu;
const uint32_t C_AMBER = 0xEF9F27u;       // back, waiting
const uint32_t C_AMBER_DARK = 0x412402u;
const uint32_t C_RED = 0xE24B4Au;         // problems
const uint32_t C_RED_DARK = 0x501313u;

const lgfx::IFont* const FONT_TINY = &fonts::DejaVu9;
const lgfx::IFont* const FONT_SMALL = &fonts::DejaVu12;
const lgfx::IFont* const FONT_TITLE = &fonts::DejaVu18;
const lgfx::IFont* const FONT_MEDIUM = &fonts::DejaVu24;
const lgfx::IFont* const FONT_BIG = &fonts::DejaVu40;

// ---------- state ----------

BleKeyboard keyboard(DEVICE_NAME, "M5Stack", 100);
M5Canvas canvas(&M5.Display);  // off-screen buffer, so the screen updates without flicker

// These survive deep sleep (they live in the chip's RTC memory) and reset on power-on.
enum : uint8_t { SLEEP_NONE = 0, SLEEP_IDLE = 1, SLEEP_POWER_OFF = 2 };
RTC_DATA_ATTR uint8_t sleepReason = SLEEP_NONE;
RTC_DATA_ATTR bool talkStarted = false;
RTC_DATA_ATTR int64_t talkStartSec = 0;   // system clock second of the first slide press
RTC_DATA_ATTR uint32_t nextCount = 0;
RTC_DATA_ATTR uint32_t prevCount = 0;

enum class View : uint8_t { Action, Glance, Help1, Help2 };
enum class Action : uint8_t { None, Next, Back, Dropped };

View view = View::Glance;
Action lastAction = Action::None;
bool screenOn = true;
bool dirty = true;               // the screen needs redrawing
uint32_t screenOffAtMs = 0;
uint32_t lastRenderMs = 0;

uint32_t lastBatteryMs = 0;
uint32_t lastActivityMs = 0;
uint32_t connectedSinceMs = 0;
uint32_t lastLinkLogMs = 0;
int batteryPct = 0;
int batteryMv = 0;
int lastReportedPct = -1;
bool bleStarted = false;
bool wasConnected = false;
bool hostReady = false;  // connected, encrypted, and the computer is listening for key reports
bool keysReady = false;  // hostReady, and the computer has had HOST_SETTLE_MS to finish setting up
uint32_t extraReleaseAtMs = 0;  // when to repeat the key-up report, 0 if none is due
bool wokeFromSleep = false;
int bondOverride = -1;   // screenshots only: pretend to have this many pairings

// A press made while the computer is not ready yet (for example the press that woke
// the Stick). It is sent as soon as the link is ready. One slot only: a second press
// replaces the first, so an impatient double press moves one slide, not two.
uint8_t pendingKey = 0;
uint32_t pendingSinceMs = 0;

// After a wake from deep sleep the wake button is still down. Ignore A and B until
// both have been released once, so the wake press is not counted twice.
bool ignoreButtonsUntilRelease = false;

// Button C is still held down when the Stick boots after a power-on press. It only
// counts once it has been released at least once.
bool powerButtonArmed = false;

// ---------- small helpers ----------

int64_t nowSec() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);  // keeps counting through deep sleep
  return tv.tv_sec;
}

void startTalkIfNeeded() {
  if (talkStarted) return;
  talkStarted = true;
  talkStartSec = nowSec();
  Serial.println("[SYS] talk timer started");
}

void formatTalkTime(char* buf, size_t n) {
  if (!talkStarted) {
    snprintf(buf, n, "--:--");
    return;
  }
  int64_t s = nowSec() - talkStartSec;
  if (s < 0) s = 0;
  if (s < 3600) {
    snprintf(buf, n, "%d:%02d", (int)(s / 60), (int)(s % 60));
  } else {
    snprintf(buf, n, "%d:%02d:%02d", (int)(s / 3600), (int)((s / 60) % 60), (int)(s % 60));
  }
}

bool hasPairing() {
  if (bondOverride >= 0) return bondOverride > 0;
  if (!bleStarted) return true;  // not known yet, assume paired
  return NimBLEDevice::getNumBonds() > 0;
}

const char* keyName(uint8_t key) { return key == KEY_RIGHT_ARROW ? "Right Arrow" : "Left Arrow"; }

// ---------- drawing helpers ----------

void drawText(const char* s, int x, int y, const lgfx::IFont* font, uint32_t colour,
              textdatum_t datum = middle_center) {
  canvas.setFont(font);
  canvas.setTextDatum(datum);
  canvas.setTextColor(colour);
  canvas.drawString(s, x, y);
}

// Draws text wrapped to maxW pixels, left aligned. Returns the y of the next free line.
int drawWrapped(const char* s, int x, int y, int maxW, int lineH, const lgfx::IFont* font, uint32_t colour) {
  canvas.setFont(font);
  canvas.setTextDatum(top_left);
  canvas.setTextColor(colour);
  char line[64] = "";
  const char* p = s;
  while (*p) {
    char word[32];
    size_t n = 0;
    while (*p && *p != ' ' && n < sizeof(word) - 1) word[n++] = *p++;
    word[n] = '\0';
    while (*p == ' ') p++;

    char candidate[64];
    snprintf(candidate, sizeof(candidate), "%s%s%s", line, line[0] ? " " : "", word);
    if (line[0] && canvas.textWidth(candidate) > maxW) {
      canvas.drawString(line, x, y);
      y += lineH;
      snprintf(line, sizeof(line), "%s", word);
    } else {
      snprintf(line, sizeof(line), "%s", candidate);
    }
  }
  if (line[0]) {
    canvas.drawString(line, x, y);
    y += lineH;
  }
  return y;
}

// A line with round ends, r pixels thick on each side.
void thickLine(int x0, int y0, int x1, int y1, int r, uint32_t colour) {
  float dx = x1 - x0, dy = y1 - y0;
  float len = sqrtf(dx * dx + dy * dy);
  if (len >= 1.0f) {
    int nx = lroundf(-dy / len * r), ny = lroundf(dx / len * r);
    canvas.fillTriangle(x0 + nx, y0 + ny, x0 - nx, y0 - ny, x1 + nx, y1 + ny, colour);
    canvas.fillTriangle(x0 - nx, y0 - ny, x1 - nx, y1 - ny, x1 + nx, y1 + ny, colour);
  }
  canvas.fillCircle(x0, y0, r, colour);
  canvas.fillCircle(x1, y1, r, colour);
}

// Part of a ring, clockwise from 12 o'clock. fraction is 0 to 1.
void drawRing(int cx, int cy, int rOuter, int rInner, float fraction, uint32_t colour) {
  if (fraction <= 0.0f) return;
  if (fraction >= 1.0f) {
    canvas.fillArc(cx, cy, rInner, rOuter, 0.0f, 360.0f, colour);
    return;
  }
  // fillArc measures angles clockwise from 3 o'clock, so 12 o'clock is 270.
  float end = 270.0f + 360.0f * fraction;
  if (end <= 360.0f) {
    canvas.fillArc(cx, cy, rInner, rOuter, 270.0f, end, colour);
  } else {
    canvas.fillArc(cx, cy, rInner, rOuter, 270.0f, 360.0f, colour);
    canvas.fillArc(cx, cy, rInner, rOuter, 0.0f, end - 360.0f, colour);
  }
}

void drawBluetoothIcon(int cx, int cy, uint32_t colour) {
  canvas.drawLine(cx, cy - 5, cx, cy + 5, colour);
  canvas.drawLine(cx, cy - 5, cx + 3, cy - 2, colour);
  canvas.drawLine(cx + 3, cy - 2, cx - 3, cy + 3, colour);
  canvas.drawLine(cx - 3, cy - 3, cx + 3, cy + 2, colour);
  canvas.drawLine(cx + 3, cy + 2, cx, cy + 5, colour);
}

// Link state on the left, battery on the right.
void drawStatusBar() {
  uint32_t linkColour = keysReady ? C_TEAL_LIGHT : C_AMBER;
  const char* linkLabel = keysReady ? "Mac" : (wasConnected ? "linking" : "no Mac");
  drawBluetoothIcon(9, 11, linkColour);
  drawText(linkLabel, 17, 11, FONT_SMALL, linkColour, middle_left);

  uint32_t batColour = batteryPct < LOW_BATTERY_PCT ? C_RED : C_TEXT;
  const int bx = SCREEN_W - 9 - 20, by = 6;
  canvas.drawRoundRect(bx, by, 20, 11, 2, batColour);
  canvas.fillRect(bx + 20, by + 3, 2, 5, batColour);
  canvas.fillRect(bx + 2, by + 2, (16 * batteryPct + 50) / 100, 7, batColour);
  char buf[8];
  snprintf(buf, sizeof(buf), "%d%%", batteryPct);
  drawText(buf, bx - 4, 11, FONT_SMALL, batColour, middle_right);
}

void drawFooter(const char* hint) {
  if (batteryPct < LOW_BATTERY_PCT) {
    drawText("Battery low", CX, SCREEN_H - 11, FONT_SMALL, C_RED);
  } else {
    drawText(hint, CX, SCREEN_H - 10, FONT_TINY, C_DIM);
  }
}

// "12 forward . 2 back" on one line, centred as a whole.
void drawCounts(int y) {
  char left[24], right[24];
  snprintf(left, sizeof(left), "%lu forward", (unsigned long)nextCount);
  snprintf(right, sizeof(right), "%lu back", (unsigned long)prevCount);
  canvas.setFont(FONT_TINY);
  const int gap = 14;
  int leftW = canvas.textWidth(left);
  int x = (SCREEN_W - (leftW + gap + canvas.textWidth(right))) / 2;
  drawText(left, x, y, FONT_TINY, C_GREY, middle_left);
  canvas.fillCircle(x + leftW + gap / 2, y, 1, C_GREY);
  drawText(right, x + leftW + gap, y, FONT_TINY, C_GREY, middle_left);
}

// ---------- views ----------

// Shown after a slide press: a big arrow, the talk timer and the press counts.
void drawActionView() {
  drawStatusBar();

  const int cy = 66, r = 40;
  uint32_t fill = C_RULE, mark = C_GREY;
  const char* label = "Ready";
  if (lastAction == Action::Next) {
    fill = C_TEAL, mark = C_TEAL_DARK, label = "Next";
  } else if (lastAction == Action::Back) {
    fill = C_AMBER, mark = C_AMBER_DARK, label = "Back";
  } else if (lastAction == Action::Dropped) {
    fill = C_RED, mark = C_RED_DARK, label = "Not sent";
  }
  canvas.fillCircle(CX, cy, r, fill);
  if (lastAction == Action::Next) {
    thickLine(CX - 7, cy - 17, CX + 10, cy, 4, mark);
    thickLine(CX + 10, cy, CX - 7, cy + 17, 4, mark);
  } else if (lastAction == Action::Back) {
    thickLine(CX + 7, cy - 17, CX - 10, cy, 4, mark);
    thickLine(CX - 10, cy, CX + 7, cy + 17, 4, mark);
  } else if (lastAction == Action::Dropped) {
    thickLine(CX - 13, cy - 13, CX + 13, cy + 13, 4, mark);
    thickLine(CX + 13, cy - 13, CX - 13, cy + 13, 4, mark);
  } else {
    canvas.fillCircle(CX, cy, 6, mark);
  }
  drawText(label, CX, 124, FONT_TITLE, C_TEXT);

  canvas.drawFastHLine(10, 146, SCREEN_W - 20, C_RULE);
  drawText("talk", 10, 168, FONT_SMALL, C_GREY, middle_left);
  char timer[16];
  formatTalkTime(timer, sizeof(timer));
  drawText(timer, SCREEN_W - 10, 167, FONT_MEDIUM, C_TEXT, middle_right);
  drawCounts(196);

  drawFooter(lastAction == Action::Dropped ? "no link to the Mac" : "tap power: timer");
}

// The talk timer, large. Opened with a tap on the power button.
void drawGlanceView() {
  drawStatusBar();

  drawText("talk time", CX, 50, FONT_SMALL, C_GREY);
  char timer[16];
  formatTalkTime(timer, sizeof(timer));
  canvas.setFont(FONT_BIG);
  const lgfx::IFont* font = canvas.textWidth(timer) <= SCREEN_W - 10 ? FONT_BIG : FONT_MEDIUM;
  drawText(timer, CX, 88, font, C_TEXT);

  if (talkStarted) {
    char buf[24];
    snprintf(buf, sizeof(buf), "%lu forward", (unsigned long)nextCount);
    drawText(buf, CX, 140, FONT_SMALL, C_TEAL_LIGHT);
    snprintf(buf, sizeof(buf), "%lu back", (unsigned long)prevCount);
    drawText(buf, CX, 160, FONT_SMALL, C_AMBER);
  } else {
    drawText("starts on your", CX, 140, FONT_SMALL, C_GREY);
    drawText("first press", CX, 158, FONT_SMALL, C_GREY);
  }

  drawFooter("tap again: help");
}

// Shown while a press is queued: a ring that fills until the key can be sent.
void drawWaitingView() {
  drawStatusBar();

  const uint32_t total = HOST_SETTLE_MS + 1000;  // rough allowance for reconnecting
  uint32_t remaining = total;
  if (wasConnected) {
    uint32_t since = millis() - connectedSinceMs;
    remaining = since >= HOST_SETTLE_MS ? 0 : HOST_SETTLE_MS - since;
  }
  const int cy = 84;
  canvas.fillArc(CX, cy, 36, 44, 0.0f, 360.0f, C_RULE);
  drawRing(CX, cy, 44, 36, 1.0f - (float)remaining / total, C_AMBER);
  char buf[8];
  snprintf(buf, sizeof(buf), "%lu", (unsigned long)((remaining + 999) / 1000));
  drawText(buf, CX, cy, FONT_BIG, C_TEXT);

  drawText(wokeFromSleep ? "Waking up" : "Linking", CX, 156, FONT_TITLE, C_TEXT);
  drawText(pendingKey == KEY_RIGHT_ARROW ? "Next slide is queued" : "Back is queued", CX, 180, FONT_TINY, C_GREY);

  drawFooter("one press is enough");
}

// Shown when the Stick has never been paired.
void drawPairView() {
  drawStatusBar();

  drawText("Pair me", 10, 44, FONT_TITLE, C_TEXT, middle_left);
  const int numX = 10, textX = 28;
  drawText("1", numX, 78, FONT_SMALL, C_AMBER, middle_left);
  drawText("Open System", textX, 78, FONT_SMALL, C_SILVER, middle_left);
  drawText("Settings", textX, 94, FONT_SMALL, C_SILVER, middle_left);
  drawText("2", numX, 120, FONT_SMALL, C_AMBER, middle_left);
  drawText("Bluetooth", textX, 120, FONT_SMALL, C_SILVER, middle_left);
  drawText("3", numX, 146, FONT_SMALL, C_AMBER, middle_left);
  drawText("Connect to", textX, 146, FONT_SMALL, C_SILVER, middle_left);
  drawText("Stick Clicker", textX, 162, FONT_SMALL, C_TEXT, middle_left);

  drawFooter("searching...");
}

// Shown when the Stick is paired but the computer is not connected.
void drawReconnectView() {
  drawStatusBar();

  drawText("Looking for", CX, 62, FONT_TITLE, C_TEXT);
  drawText("your Mac", CX, 86, FONT_TITLE, C_TEXT);
  drawText("Bluetooth on?", CX, 128, FONT_SMALL, C_GREY);
  drawText("Mac awake?", CX, 146, FONT_SMALL, C_GREY);

  drawFooter("searching...");
}

// Help page 1: a sketch of the Stick with its three buttons.
void drawHelpButtonsView() {
  drawText("Help 1 of 2", 8, 11, FONT_TINY, C_GREY, middle_left);

  canvas.drawRoundRect(46, 24, 44, 104, 8, C_DIM);       // body
  canvas.fillRect(52, 33, 32, 46, C_RULE);               // screen
  canvas.fillRoundRect(56, 90, 24, 24, 5, C_TEAL);       // Button A, front
  drawText("A", 68, 102, FONT_SMALL, C_TEAL_DARK);
  canvas.fillRoundRect(90, 40, 5, 18, 2, C_AMBER);       // Button B, side
  drawText("B", 106, 49, FONT_SMALL, C_AMBER);
  canvas.fillRoundRect(41, 86, 5, 18, 2, C_SILVER);      // Button C, power
  drawText("C", 29, 95, FONT_SMALL, C_SILVER);

  const int keyX = 10, textX = 26;
  drawText("A", keyX, 146, FONT_SMALL, C_TEAL_LIGHT, middle_left);
  drawText("next slide", textX, 146, FONT_SMALL, C_TEXT, middle_left);
  drawText("B", keyX, 163, FONT_SMALL, C_AMBER, middle_left);
  drawText("previous slide", textX, 163, FONT_SMALL, C_TEXT, middle_left);
  drawText("C", keyX, 180, FONT_SMALL, C_SILVER, middle_left);
  drawText("tap: timer", textX, 180, FONT_SMALL, C_TEXT, middle_left);
  drawText("again: help", textX, 196, FONT_SMALL, C_TEXT, middle_left);
  drawText("hold 2 s: off", textX, 212, FONT_SMALL, C_TEXT, middle_left);

  drawText("tap power: next page", CX, SCREEN_H - 8, FONT_TINY, C_DIM);
}

// Help page 2: the things that are not obvious.
void drawHelpTipsView() {
  drawText("Help 2 of 2", 8, 11, FONT_TINY, C_GREY, middle_left);

  const int x = 10, w = SCREEN_W - 20, lineH = 15;
  int y = 28;
  drawText("Sleep", x, y + 6, FONT_SMALL, C_AMBER, middle_left);
  y = drawWrapped("After 10 min idle it sleeps. The next press takes 5 s.", x, y + 16, w, lineH, FONT_SMALL, C_SILVER);
  y += 8;
  drawText("Charging", x, y + 6, FONT_SMALL, C_AMBER, middle_left);
  y = drawWrapped("Switch off first, then plug in.", x, y + 16, w, lineH, FONT_SMALL, C_SILVER);
  y += 8;
  drawText("Timer", x, y + 6, FONT_SMALL, C_AMBER, middle_left);
  drawWrapped("Resets when you switch off.", x, y + 16, w, lineH, FONT_SMALL, C_SILVER);

  drawText("tap power: close", CX, SCREEN_H - 8, FONT_TINY, C_DIM);
}

void drawPowerOffView() {
  drawText("Power off", CX, 84, FONT_TITLE, C_TEXT);
  canvas.drawFastHLine(30, 104, SCREEN_W - 60, C_RULE);
  drawText("To charge,", CX, 128, FONT_SMALL, C_AMBER);
  drawText("plug in now", CX, 146, FONT_SMALL, C_AMBER);
  drawText("hold power to turn on", CX, SCREEN_H - 10, FONT_TINY, C_DIM);
}

// Picks the view for the current state and draws it into the off-screen buffer.
void composeFrame() {
  canvas.fillSprite(C_BG);
  if (view == View::Help1) {
    drawHelpButtonsView();
  } else if (view == View::Help2) {
    drawHelpTipsView();
  } else if (pendingKey != 0) {
    drawWaitingView();
  } else if (!wasConnected) {
    if (hasPairing()) drawReconnectView();
    else drawPairView();
  } else if (view == View::Action) {
    drawActionView();
  } else {
    drawGlanceView();
  }
}

void render() {
  composeFrame();
  canvas.pushSprite(0, 0);
  dirty = false;
  lastRenderMs = millis();
}

void turnScreenOff() {
  if (!screenOn) return;
  screenOn = false;
  M5.Display.setBrightness(0);
  M5.Display.sleep();
  Serial.println("[SCR] off");
}

// Switches to a view and keeps the screen on for durationMs.
void showView(View v, uint32_t durationMs) {
  view = v;
  screenOffAtMs = millis() + durationMs;
  if (!screenOn) {
    screenOn = true;
    M5.Display.wakeup();
    render();
    M5.Display.setBrightness(SCREEN_BRIGHTNESS);
    Serial.println("[SCR] on");
  } else {
    dirty = true;
  }
}

#ifdef SCREENSHOT_DUMP
// Development aid: draws every view with sample data and prints each one over serial,
// run-length encoded. tools/screenshots.py turns the output into PNG files.
void dumpCanvas(const char* name) {
  canvas.pushSprite(0, 0);
  Serial.printf("\n[SHOT] begin %s %d %d\n", name, SCREEN_W, SCREEN_H);
  uint16_t run = 0, last = 0;
  int tokens = 0;
  for (int y = 0; y < SCREEN_H; y++) {
    for (int x = 0; x < SCREEN_W; x++) {
      uint16_t px = canvas.readPixel(x, y);
      if (run > 0 && px == last && run < 0xFFFF) {
        run++;
        continue;
      }
      if (run > 0) {
        Serial.printf("%x:%04x%c", run, last, (++tokens % 12) ? ' ' : '\n');
      }
      last = px;
      run = 1;
    }
  }
  Serial.printf("%x:%04x\n[SHOT] end %s\n", run, last, name);
  Serial.flush();
  delay(300);
}

void dumpFrame(const char* name) {
  composeFrame();
  dumpCanvas(name);
}

void dumpAllScreens() {
  batteryPct = 72;
  wasConnected = true, hostReady = true, keysReady = true;
  talkStarted = true, talkStartSec = nowSec() - (18 * 60 + 42);
  nextCount = 12, prevCount = 2;

  view = View::Action, lastAction = Action::Next;
  dumpFrame("action-next");
  prevCount = 3, lastAction = Action::Back;
  dumpFrame("action-back");
  lastAction = Action::Dropped;
  dumpFrame("action-not-sent");
  prevCount = 2, lastAction = Action::Next;
  view = View::Glance;
  dumpFrame("timer");
  talkStarted = false;
  dumpFrame("timer-not-started");
  talkStarted = true;
  batteryPct = 9;
  dumpFrame("timer-low-battery");
  batteryPct = 72;

  keysReady = false, wokeFromSleep = true, pendingKey = KEY_RIGHT_ARROW;
  connectedSinceMs = millis() - 1200;
  dumpFrame("waking");
  pendingKey = 0, wokeFromSleep = false;

  wasConnected = false, hostReady = false;
  bondOverride = 0;
  dumpFrame("pair");
  bondOverride = 1;
  dumpFrame("looking-for-mac");
  bondOverride = -1;
  wasConnected = true, hostReady = true, keysReady = true;

  view = View::Help1;
  dumpFrame("help-buttons");
  view = View::Help2;
  dumpFrame("help-tips");

  canvas.fillSprite(C_BG);
  drawPowerOffView();
  dumpCanvas("power-off");
  Serial.println("[SHOT] done");
  Serial.flush();

  // Back to a clean state.
  talkStarted = false, talkStartSec = 0, nextCount = 0, prevCount = 0;
  wasConnected = false, hostReady = false, keysReady = false;
  view = View::Glance, lastAction = Action::None;
}
#endif  // SCREENSHOT_DUMP

// ---------- battery ----------

void updateBattery() {
  int pct = M5.Power.getBatteryLevel();      // 0 to 100, estimated from the voltage
  batteryMv = M5.Power.getBatteryVoltage();  // millivolts
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  if (pct != batteryPct) dirty = true;
  batteryPct = pct;
  Serial.printf("[BAT] %d%% %d mV\n", batteryPct, batteryMv);

  // Also report the level over BLE so macOS can show it next to the device.
  if (bleStarted && batteryPct != lastReportedPct) {
    keyboard.setBatteryLevel((uint8_t)batteryPct);
    lastReportedPct = batteryPct;
  }
}

// ---------- Bluetooth link and keys ----------

// A BLE connection is not usable for keys straight away. After connecting, the computer
// first re-encrypts the link with the stored pairing keys, and only then listens for
// key reports again ("subscribes"). A key sent before that is silently dropped.
// This checks both conditions directly instead of guessing a delay.
bool hostListening() {
  NimBLEServer* server = NimBLEDevice::getServer();
  if (server == nullptr || server->getConnectedCount() == 0) return false;
  if (!server->getPeerInfo(0).isEncrypted()) return false;

  NimBLEService* hidService = server->getServiceByUUID(NimBLEUUID((uint16_t)0x1812));  // HID service
  if (hidService == nullptr) return false;
  const NimBLEUUID reportUuid((uint16_t)0x2A4D);  // HID report characteristic
  for (NimBLECharacteristic* c : hidService->getCharacteristics()) {
    if (c->getUUID().equals(reportUuid) && (c->getProperties() & NIMBLE_PROPERTY::NOTIFY) &&
        c->getSubscribedCount() > 0) {
      return true;
    }
  }
  return false;
}

// Logs why the link is not usable yet. Called once a second while linking.
void logLinkState() {
  NimBLEServer* server = NimBLEDevice::getServer();
  if (server == nullptr || server->getConnectedCount() == 0) return;
  NimBLEConnInfo info = server->getPeerInfo(0);
  int reports = 0, listening = 0;
  NimBLEService* hidService = server->getServiceByUUID(NimBLEUUID((uint16_t)0x1812));
  if (hidService != nullptr) {
    const NimBLEUUID reportUuid((uint16_t)0x2A4D);
    for (NimBLECharacteristic* c : hidService->getCharacteristics()) {
      if (c->getUUID().equals(reportUuid) && (c->getProperties() & NIMBLE_PROPERTY::NOTIFY)) {
        reports++;
        if (c->getSubscribedCount() > 0) listening++;
      }
    }
  }
  Serial.printf("[BLE] linking: encrypted=%d bonded=%d hid_service=%d reports_listening=%d/%d\n",
                info.isEncrypted(), info.isBonded(), hidService != nullptr, listening, reports);
}

// True once the link is usable and the computer has had time to finish setting up.
bool linkReady() { return hostReady && (millis() - connectedSinceMs >= HOST_SETTLE_MS); }

void sendNow(uint8_t key) {
  keyboard.write(key);  // key down, then key up
  // If the key-up report were lost the computer would auto-repeat the key and run
  // through the slides. Sending key-up a second time shortly after guards against that.
  extraReleaseAtMs = millis() + EXTRA_RELEASE_MS;
  Serial.printf("[BLE] sent %s\n", keyName(key));
  if (key == KEY_RIGHT_ARROW) {
    nextCount++;
    lastAction = Action::Next;
  } else {
    prevCount++;
    lastAction = Action::Back;
  }
  showView(View::Action, ACTION_VIEW_MS);
}

// Sends the key now if the link is ready, otherwise queues it.
void pressKey(uint8_t key) {
  startTalkIfNeeded();
  if (linkReady()) {
    sendNow(key);
    return;
  }
  pendingKey = key;
  pendingSinceMs = millis();
  Serial.printf("[BLE] %s queued, link not ready\n", keyName(key));
  showView(View::Action, ACTION_VIEW_MS);  // the waiting ring shows while a key is queued
}

void servicePendingKey() {
  if (pendingKey == 0) return;
  if (linkReady()) {
    uint8_t key = pendingKey;
    pendingKey = 0;
    wokeFromSleep = false;
    sendNow(key);
  } else if (millis() - pendingSinceMs >= PENDING_KEY_TIMEOUT_MS) {
    Serial.printf("[BLE] %s dropped, no link after %lu ms\n", keyName(pendingKey),
                  (unsigned long)PENDING_KEY_TIMEOUT_MS);
    pendingKey = 0;
    wokeFromSleep = false;
    lastAction = Action::Dropped;
    showView(View::Action, ACTION_VIEW_MS);
  }
}

// ---------- power ----------

// Powers the Stick off. On battery this cuts power (HOLD G4 goes low) and Button C held
// for 2 s turns it back on. On USB the power cannot be cut, so the chip goes into deep
// sleep instead and a press of Button C wakes it.
void powerOff() {
  Serial.println("[PWR] Button C held, powering off");
  canvas.fillSprite(C_BG);
  drawPowerOffView();
  screenOn = true;
  M5.Display.wakeup();
  canvas.pushSprite(0, 0);
  M5.Display.setBrightness(SCREEN_BRIGHTNESS);

  // Keep the message up briefly, and wait for Button C to be released. On USB the
  // chip sleeps and wakes on a Button C press, so it must not still be down.
  uint32_t start = millis();
  while (millis() - start < POWER_OFF_MESSAGE_MS || M5.BtnPWR.isPressed()) {
    M5.update();
    delay(10);
  }
  sleepReason = SLEEP_POWER_OFF;  // read at the next start: begin fresh, do not send a key
  Serial.flush();
  M5.Power.powerOff();  // does not return
}

// Deep sleep: the chip powers down and restarts from setup() when Button A or B is
// pressed. The power HOLD pin is latched high first. Without the latch the pin would
// float during sleep and the Stick would cut its own power on battery.
void enterDeepSleep() {
  Serial.printf("[PWR] idle for %lu s, entering deep sleep. Button A or B wakes.\n",
                (unsigned long)(SLEEP_AFTER_MS / 1000));
  Serial.flush();
  turnScreenOff();
  sleepReason = SLEEP_IDLE;

  esp_sleep_enable_ext0_wakeup(PIN_BTN_A, 0);                                  // Button A low
  esp_sleep_enable_ext1_wakeup(1ULL << PIN_BTN_B, ESP_EXT1_WAKEUP_ALL_LOW);    // Button B low

  gpio_hold_en(PIN_HOLD);
  gpio_deep_sleep_hold_en();
  esp_deep_sleep_start();  // does not return
}

}  // namespace

void setup() {
  esp_sleep_wakeup_cause_t wakeCause = esp_sleep_get_wakeup_cause();
  uint8_t previousSleep = sleepReason;
  sleepReason = SLEEP_NONE;

  auto cfg = M5.config();
  cfg.serial_baudrate = 115200;
  cfg.internal_mic = false;
  cfg.internal_spk = false;
  M5.begin(cfg);  // drives HOLD (G4) high

  // Release the latch set before deep sleep, now that HOLD is driven high again.
  gpio_hold_dis(PIN_HOLD);
  gpio_deep_sleep_hold_dis();

  setCpuFrequencyMhz(CPU_MHZ);
  M5.Imu.sleep();  // the motion sensor is not used
  M5.BtnPWR.setHoldThresh(POWER_OFF_HOLD_MS);

  M5.Display.setRotation(0);
  M5.Display.setBrightness(0);
  canvas.setPsram(true);  // 65 KB buffer goes in the external RAM, leaving the heap for Bluetooth
  canvas.setColorDepth(16);
  if (canvas.createSprite(SCREEN_W, SCREEN_H) == nullptr) {
    Serial.println("[SCR] could not allocate the screen buffer");
  }

#ifdef SCREENSHOT_DUMP
  M5.Display.setBrightness(SCREEN_BRIGHTNESS);
  dumpAllScreens();
#endif

  bool wokeByButton = previousSleep == SLEEP_IDLE &&
                      (wakeCause == ESP_SLEEP_WAKEUP_EXT0 || wakeCause == ESP_SLEEP_WAKEUP_EXT1);
  if (wokeByButton) {
    // Woken by Button A (ext0) or B (ext1) after idling. Timer and counts carry on.
    pendingKey = (wakeCause == ESP_SLEEP_WAKEUP_EXT0) ? KEY_RIGHT_ARROW : KEY_LEFT_ARROW;
    pendingSinceMs = millis();
    ignoreButtonsUntilRelease = true;
    wokeFromSleep = true;
    startTalkIfNeeded();
    Serial.printf("[PWR] woke from deep sleep on Button %s, %s queued\n",
                  wakeCause == ESP_SLEEP_WAKEUP_EXT0 ? "A" : "B", keyName(pendingKey));
  } else {
    // Power-on, reset, or switched on again after a power-off: start fresh.
    talkStarted = false;
    talkStartSec = 0;
    nextCount = 0;
    prevCount = 0;
    Serial.println("[PWR] normal start");
  }

  // First frame before Bluetooth starts, so a wake press gets feedback straight away.
  updateBattery();
  lastBatteryMs = millis();
  view = wokeByButton ? View::Action : View::Glance;
  render();
  M5.Display.setBrightness(SCREEN_BRIGHTNESS);

  keyboard.begin();  // starts BLE and begins advertising
  bleStarted = true;
  Serial.printf("[BLE] advertising as \"%s\", pairings stored: %d\n", DEVICE_NAME, NimBLEDevice::getNumBonds());

  lastActivityMs = millis();
  showView(view, hasPairing() ? GLANCE_VIEW_MS : PAIR_VIEW_MS);

  Serial.printf("[SYS] Stick Clicker started, CPU %lu MHz, free heap %lu\n", (unsigned long)getCpuFrequencyMhz(),
                (unsigned long)ESP.getFreeHeap());
}

void loop() {
  M5.update();  // reads the buttons
  uint32_t now = millis();

  // --- Bluetooth link state ---
  bool connected = keyboard.isConnected();
  if (connected != wasConnected) {
    wasConnected = connected;
    connectedSinceMs = now;
    Serial.printf("[BLE] %s\n", connected ? "connected" : "disconnected, advertising again");
    if (!connected) {
      hostReady = false;
      keysReady = false;
    }
    dirty = true;
  }
  if (connected && !hostReady && hostListening()) {
    hostReady = true;
    Serial.printf("[BLE] link ready (encrypted, host listening) %lu ms after connect\n",
                  (unsigned long)(now - connectedSinceMs));
  }
  if (connected && !hostReady && now - lastLinkLogMs >= 1000) {
    lastLinkLogMs = now;
    logLinkState();
  }
  if (!keysReady && linkReady()) {
    keysReady = true;
    Serial.printf("[BLE] ready for keys %lu ms after connect\n", (unsigned long)(now - connectedSinceMs));
    dirty = true;
  }
  if (extraReleaseAtMs != 0 && (int32_t)(now - extraReleaseAtMs) >= 0) {
    extraReleaseAtMs = 0;
    keyboard.releaseAll();
  }

  // --- slide buttons ---
  if (ignoreButtonsUntilRelease) {
    if (M5.BtnA.isReleased() && M5.BtnB.isReleased()) ignoreButtonsUntilRelease = false;
  } else {
    if (M5.BtnA.wasPressed()) {
      Serial.println("[BTN] A pressed");
      lastActivityMs = now;
      pressKey(KEY_RIGHT_ARROW);
    }
    if (M5.BtnB.wasPressed()) {
      Serial.println("[BTN] B pressed");
      lastActivityMs = now;
      pressKey(KEY_LEFT_ARROW);
    }
  }

  servicePendingKey();

  // --- power button: tap steps through timer and help, hold powers off ---
  if (!powerButtonArmed) {
    if (M5.BtnPWR.isReleased()) powerButtonArmed = true;
  } else {
    if (M5.BtnPWR.wasHold()) powerOff();
    if (M5.BtnPWR.wasClicked()) {
      lastActivityMs = now;
      if (!screenOn || view == View::Action) {
        showView(View::Glance, GLANCE_VIEW_MS);
      } else if (view == View::Glance) {
        showView(View::Help1, HELP_VIEW_MS);
      } else if (view == View::Help1) {
        showView(View::Help2, HELP_VIEW_MS);
      } else {
        view = View::Glance;
        turnScreenOff();
      }
      Serial.printf("[BTN] C tapped, view %d, screen %s\n", (int)view, screenOn ? "on" : "off");
    }
  }

  // --- battery ---
  if (now - lastBatteryMs >= BATTERY_INTERVAL_MS) {
    lastBatteryMs = now;
    updateBattery();
  }

  // --- screen ---
  if (screenOn) {
    // The waiting ring moves several times a second, the timer once a second.
    uint32_t interval = pendingKey != 0 ? 200 : 1000;
    if (dirty || now - lastRenderMs >= interval) render();
    // The screen stays on while a press is still waiting to be sent.
    if (pendingKey == 0 && (int32_t)(millis() - screenOffAtMs) >= 0) turnScreenOff();
  }

  // --- idle sleep ---
  if (millis() - lastActivityMs >= SLEEP_AFTER_MS && pendingKey == 0) enterDeepSleep();

  delay(5);  // lets the idle task run so the CPU can rest between loops
}
