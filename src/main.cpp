// Stick Clicker: BLE presentation clicker for the M5StickC Plus2.
//
// Button A sends Right Arrow (next slide), Button B sends Left Arrow (previous slide).
// Button C (power) held for 2 s powers the Stick off; a short press wakes the screen.
// The screen turns off 5 s after the last press. After 10 min without a press the
// chip goes into deep sleep and Button A or B wakes it. The press that wakes it is
// sent to the computer once Bluetooth has reconnected.
//
// Board: M5StickC Plus2 (ESP32-PICO-V3-02). No external wiring.
// Pins used (from hardware-inventory.md):
//   Button A (front) G37      -> next slide, wakes from deep sleep (ext0)
//   Button B (side)  G39      -> previous slide, wakes from deep sleep (ext1)
//   Button C (power) G35      -> hold 2 s: power off / on. Short press: screen on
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

namespace {

const char* DEVICE_NAME = "Stick Clicker";

const uint32_t BATTERY_INTERVAL_MS = 5000;
const uint8_t SCREEN_BRIGHTNESS = 60;                    // 0 to 255
const uint32_t SCREEN_OFF_AFTER_MS = 5UL * 1000UL;       // screen off after this long without a press
#ifndef SLEEP_AFTER_SECONDS
#define SLEEP_AFTER_SECONDS 600                          // override with -DSLEEP_AFTER_SECONDS=45 to test
#endif
const uint32_t SLEEP_AFTER_MS = SLEEP_AFTER_SECONDS * 1000UL;  // deep sleep after this long without a press
const uint32_t POWER_OFF_HOLD_MS = 2000;                 // hold Button C this long to power off
const uint32_t POWER_OFF_MESSAGE_MS = 1000;              // how long "Power off" stays on screen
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

// Screen is 135 wide, 240 tall in portrait (rotation 0, Button A at the bottom).
const int16_t SCREEN_W = 135;
const int16_t STATUS_Y = 46;
const int16_t ACTION_Y = 70;
const int16_t ACTION_H = 80;
const int16_t HINT_Y = 168;
const int16_t BATTERY_Y = 190;

BleKeyboard keyboard(DEVICE_NAME, "M5Stack", 100);

uint32_t lastBatteryMs = 0;
uint32_t lastActivityMs = 0;
uint32_t connectedSinceMs = 0;
uint32_t readySinceMs = 0;
uint32_t lastLinkLogMs = 0;
bool hostReady = false;  // connected, encrypted, and the computer is listening for key reports
bool keysReady = false;  // hostReady, and the computer has had HOST_SETTLE_MS to finish setting up
uint32_t extraReleaseAtMs = 0;  // when to repeat the key-up report, 0 if none is due
uint32_t nextCount = 0;
uint32_t prevCount = 0;
int batteryPct = 0;
int batteryMv = 0;
int lastReportedPct = -1;
bool wasConnected = false;
bool screenOn = true;

// What the middle of the screen currently shows, kept so it can be redrawn.
const char* actionLabel = "ready";
uint16_t actionColour = TFT_DARKGREY;

// A press made while the computer is not connected yet (for example the press that
// woke the Stick). It is sent as soon as the link is ready. One slot only: a second
// press replaces the first, so an impatient double press moves one slide, not two.
uint8_t pendingKey = 0;
uint32_t pendingSinceMs = 0;

// After a wake from deep sleep the wake button is still down. Ignore A and B until
// both have been released once, so the wake press is not counted twice.
bool ignoreButtonsUntilRelease = false;

// Button C is still held down when the Stick boots after a power-on press. It only
// counts as a power-off request once it has been released at least once.
bool powerButtonArmed = false;

// ---------- screen ----------

void drawHeader() {
  auto& d = M5.Display;
  d.fillScreen(TFT_BLACK);
  d.setTextDatum(middle_center);
  d.setFont(&fonts::Font4);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  d.drawString("Clicker", SCREEN_W / 2, 20);
  d.setFont(&fonts::Font0);
  d.setTextColor(TFT_DARKGREY, TFT_BLACK);
  d.drawString("hold power button: off", SCREEN_W / 2, HINT_Y);
}

void drawStatus() {
  if (!screenOn) return;
  auto& d = M5.Display;
  d.fillRect(0, STATUS_Y - 10, SCREEN_W, 20, TFT_BLACK);
  d.setTextDatum(middle_center);
  d.setFont(&fonts::Font2);
  d.setTextColor(keysReady ? TFT_GREEN : TFT_ORANGE, TFT_BLACK);
  d.drawString(keysReady ? "connected" : (wasConnected ? "linking..." : "waiting for Mac"), SCREEN_W / 2,
               STATUS_Y);
}

void drawAction() {
  if (!screenOn) return;
  auto& d = M5.Display;
  d.fillRect(0, ACTION_Y, SCREEN_W, ACTION_H, TFT_BLACK);
  d.setTextDatum(middle_center);
  d.setFont(&fonts::Font4);
  d.setTextColor(actionColour, TFT_BLACK);
  d.drawString(actionLabel, SCREEN_W / 2, ACTION_Y + 26);
  d.setFont(&fonts::Font2);
  d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  char line[32];
  snprintf(line, sizeof(line), "next %lu  prev %lu", (unsigned long)nextCount, (unsigned long)prevCount);
  d.drawString(line, SCREEN_W / 2, ACTION_Y + 62);
}

void setAction(const char* label, uint16_t colour) {
  actionLabel = label;
  actionColour = colour;
  drawAction();
}

void drawBattery() {
  if (!screenOn) return;
  auto& d = M5.Display;
  const int16_t barX = 12, barW = SCREEN_W - 24, barH = 14;
  uint16_t colour = batteryPct > 50 ? TFT_GREEN : (batteryPct > 20 ? TFT_YELLOW : TFT_RED);

  d.fillRect(0, BATTERY_Y, SCREEN_W, 240 - BATTERY_Y, TFT_BLACK);
  d.drawRect(barX, BATTERY_Y, barW, barH, TFT_LIGHTGREY);
  d.fillRect(barX + 2, BATTERY_Y + 2, (barW - 4) * batteryPct / 100, barH - 4, colour);

  d.setTextDatum(middle_center);
  d.setFont(&fonts::Font2);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  char line[32];
  snprintf(line, sizeof(line), "%d%%   %d.%02d V", batteryPct, batteryMv / 1000, (batteryMv % 1000) / 10);
  d.drawString(line, SCREEN_W / 2, BATTERY_Y + 30);
}

void redrawAll() {
  drawHeader();
  drawStatus();
  drawAction();
  drawBattery();
}

void turnScreenOn() {
  if (screenOn) return;
  screenOn = true;
  M5.Display.wakeup();
  redrawAll();
  M5.Display.setBrightness(SCREEN_BRIGHTNESS);
  Serial.println("[SCR] on");
}

void turnScreenOff() {
  if (!screenOn) return;
  screenOn = false;
  M5.Display.setBrightness(0);
  M5.Display.sleep();
  Serial.println("[SCR] off");
}

// Any button press counts as activity: it turns the screen on and restarts the idle timers.
void noteActivity() {
  lastActivityMs = millis();
  turnScreenOn();
}

// ---------- battery ----------

void updateBattery() {
  batteryPct = M5.Power.getBatteryLevel();   // 0 to 100, estimated from the voltage
  batteryMv = M5.Power.getBatteryVoltage();  // millivolts
  if (batteryPct < 0) batteryPct = 0;
  if (batteryPct > 100) batteryPct = 100;
  Serial.printf("[BAT] %d%% %d mV\n", batteryPct, batteryMv);
  drawBattery();

  // Also report the level over BLE so macOS can show it next to the device.
  if (batteryPct != lastReportedPct) {
    keyboard.setBatteryLevel((uint8_t)batteryPct);
    lastReportedPct = batteryPct;
  }
}

// ---------- keys ----------

const char* keyName(uint8_t key) { return key == KEY_RIGHT_ARROW ? "Right Arrow" : "Left Arrow"; }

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
    setAction("NEXT >", TFT_GREEN);
  } else {
    prevCount++;
    setAction("< PREV", TFT_ORANGE);
  }
}

// Sends the key now if the link is ready, otherwise queues it.
void pressKey(uint8_t key) {
  if (linkReady()) {
    sendNow(key);
    return;
  }
  pendingKey = key;
  pendingSinceMs = millis();
  Serial.printf("[BLE] %s queued, link not ready\n", keyName(key));
  setAction("wait...", TFT_YELLOW);
}

void servicePendingKey() {
  if (pendingKey == 0) return;
  if (linkReady()) {
    uint8_t key = pendingKey;
    pendingKey = 0;
    sendNow(key);
    lastActivityMs = millis();  // keep the result on screen for a few seconds
  } else if (millis() - pendingSinceMs >= PENDING_KEY_TIMEOUT_MS) {
    Serial.printf("[BLE] %s dropped, no link after %lu ms\n", keyName(pendingKey),
                  (unsigned long)PENDING_KEY_TIMEOUT_MS);
    pendingKey = 0;
    setAction("no link", TFT_RED);
    lastActivityMs = millis();
  }
}

// ---------- power ----------

// Powers the Stick off. On battery this cuts power (HOLD G4 goes low) and Button C held
// for 2 s turns it back on. On USB the power cannot be cut, so the chip goes into deep
// sleep instead and a press of Button C wakes it.
void powerOff() {
  Serial.println("[PWR] Button C held, powering off");
  screenOn = true;
  M5.Display.wakeup();
  M5.Display.setBrightness(SCREEN_BRIGHTNESS);
  auto& d = M5.Display;
  d.fillScreen(TFT_BLACK);
  d.setTextDatum(middle_center);
  d.setFont(&fonts::Font4);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  d.drawString("Power off", SCREEN_W / 2, 110);
  d.setFont(&fonts::Font2);
  d.setTextColor(TFT_DARKGREY, TFT_BLACK);
  d.drawString("hold C to turn on", SCREEN_W / 2, 140);

  // Keep the message up briefly, and wait for Button C to be released. On USB the
  // chip sleeps and wakes on a Button C press, so it must not still be down.
  uint32_t start = millis();
  while (millis() - start < POWER_OFF_MESSAGE_MS || M5.BtnPWR.isPressed()) {
    M5.update();
    delay(10);
  }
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

  esp_sleep_enable_ext0_wakeup(PIN_BTN_A, 0);                                  // Button A low
  esp_sleep_enable_ext1_wakeup(1ULL << PIN_BTN_B, ESP_EXT1_WAKEUP_ALL_LOW);    // Button B low

  gpio_hold_en(PIN_HOLD);
  gpio_deep_sleep_hold_en();
  esp_deep_sleep_start();  // does not return
}

}  // namespace

void setup() {
  esp_sleep_wakeup_cause_t wakeCause = esp_sleep_get_wakeup_cause();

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
  M5.Display.setBrightness(SCREEN_BRIGHTNESS);

  if (wakeCause == ESP_SLEEP_WAKEUP_EXT0 || wakeCause == ESP_SLEEP_WAKEUP_EXT1) {
    pendingKey = (wakeCause == ESP_SLEEP_WAKEUP_EXT0) ? KEY_RIGHT_ARROW : KEY_LEFT_ARROW;
    pendingSinceMs = millis();
    ignoreButtonsUntilRelease = true;
    actionLabel = "wait...";
    actionColour = TFT_YELLOW;
    Serial.printf("[PWR] woke from deep sleep on Button %s, %s queued\n",
                  wakeCause == ESP_SLEEP_WAKEUP_EXT0 ? "A" : "B", keyName(pendingKey));
  } else {
    Serial.println("[PWR] normal start");
  }

  redrawAll();

  keyboard.begin();  // starts BLE and begins advertising
  Serial.printf("[BLE] advertising as \"%s\"\n", DEVICE_NAME);

  updateBattery();
  lastBatteryMs = millis();
  lastActivityMs = millis();

  Serial.printf("[SYS] Stick Clicker started, CPU %lu MHz\n", (unsigned long)getCpuFrequencyMhz());
}

void loop() {
  M5.update();  // reads the buttons
  uint32_t now = millis();

  bool connected = keyboard.isConnected();
  if (connected != wasConnected) {
    wasConnected = connected;
    connectedSinceMs = now;
    Serial.printf("[BLE] %s\n", connected ? "connected" : "disconnected, advertising again");
    if (!connected) {
      hostReady = false;
      keysReady = false;
    }
    drawStatus();
  }
  if (connected && !hostReady && hostListening()) {
    hostReady = true;
    readySinceMs = now;
    Serial.printf("[BLE] link ready (encrypted, host listening) %lu ms after connect\n",
                  (unsigned long)(now - connectedSinceMs));
    drawStatus();
  }
  if (connected && !hostReady && now - lastLinkLogMs >= 1000) {
    lastLinkLogMs = now;
    logLinkState();
  }
  if (!keysReady && linkReady()) {
    keysReady = true;
    Serial.printf("[BLE] ready for keys %lu ms after connect\n", (unsigned long)(now - connectedSinceMs));
    drawStatus();
  }
  if (extraReleaseAtMs != 0 && (int32_t)(now - extraReleaseAtMs) >= 0) {
    extraReleaseAtMs = 0;
    keyboard.releaseAll();
  }

  if (ignoreButtonsUntilRelease) {
    if (M5.BtnA.isReleased() && M5.BtnB.isReleased()) ignoreButtonsUntilRelease = false;
  } else {
    if (M5.BtnA.wasPressed()) {
      Serial.println("[BTN] A pressed");
      noteActivity();
      pressKey(KEY_RIGHT_ARROW);
    }
    if (M5.BtnB.wasPressed()) {
      Serial.println("[BTN] B pressed");
      noteActivity();
      pressKey(KEY_LEFT_ARROW);
    }
  }

  servicePendingKey();

  if (!powerButtonArmed) {
    if (M5.BtnPWR.isReleased()) powerButtonArmed = true;
  } else {
    if (M5.BtnPWR.wasPressed()) noteActivity();  // a short press just shows the screen
    if (M5.BtnPWR.wasHold()) powerOff();
  }

  if (now - lastBatteryMs >= BATTERY_INTERVAL_MS) {
    lastBatteryMs = now;
    updateBattery();
  }

  uint32_t idleMs = millis() - lastActivityMs;
  // The screen stays on while a press is still waiting to be sent.
  if (screenOn && idleMs >= SCREEN_OFF_AFTER_MS && pendingKey == 0) turnScreenOff();
  if (idleMs >= SLEEP_AFTER_MS && pendingKey == 0) enterDeepSleep();

  delay(5);  // lets the idle task run so the CPU can rest between loops
}
