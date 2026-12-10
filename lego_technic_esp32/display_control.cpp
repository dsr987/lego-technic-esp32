#include <Arduino.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ESPAsyncWebServer.h>
#include <pgmspace.h>

#include "motor_control.h"
#include "battery_monitor.h"
#include "display_control.h"
#include "display_assets.h"
#include "i2c_motor_backend.h"

extern Adafruit_SSD1306 display;
extern AsyncWebSocket ws;
extern bool oledAvailable;
extern volatile bool oledDisplayEnabled;
extern Mode currentMode;

static bool startupAnimationActive = false;
static unsigned long startupAnimationStartedAt = 0;
static int lastStartupDotCount = 0;
static bool displaySnapshotValid = false;
static int lastDisplayedBatteryPercent = -1;
static bool lastDisplayedLowBattery = false;
static bool lastDisplayedWifiConnected = false;
static int lastDisplayedMode = -1;
static portMUX_TYPE displayPowerMux = portMUX_INITIALIZER_UNLOCKED;
static volatile int8_t requestedDisplayPower = -1;

static bool flushDisplay() {
  if (!oledDisplayEnabled || !i2cMotorBackendTryLockSharedI2c()) return false;
  display.display();
  i2cMotorBackendUnlockSharedI2c();
  return true;
}

bool setOledDisplayEnabled(bool enabled) {
  oledDisplayEnabled = enabled;
  if (!oledAvailable) return true;
  portENTER_CRITICAL(&displayPowerMux);
  requestedDisplayPower = enabled ? 1 : 0;
  portEXIT_CRITICAL(&displayPowerMux);
  return true;
}

void processDisplayControl() {
  if (!oledAvailable) return;
  portENTER_CRITICAL(&displayPowerMux);
  const int8_t initialRequest = requestedDisplayPower;
  portEXIT_CRITICAL(&displayPowerMux);
  if (initialRequest < 0 || !i2cMotorBackendTryLockSharedI2c()) return;
  portENTER_CRITICAL(&displayPowerMux);
  const int8_t request = requestedDisplayPower;
  requestedDisplayPower = -1;
  portEXIT_CRITICAL(&displayPowerMux);
  if (request >= 0) {
    display.ssd1306_command(request == 1 ? SSD1306_DISPLAYON : SSD1306_DISPLAYOFF);
    if (request == 1) display.display();
    displaySnapshotValid = false;
  }
  i2cMotorBackendUnlockSharedI2c();
}

// Масштабирование существующих растровых иконок без изменения исходных изображений.
static void drawScaledBitmap(int x, int y, const uint8_t *bitmap,
                             uint8_t sourceWidth, uint8_t sourceHeight,
                             uint8_t targetWidth, uint8_t targetHeight) {
  const uint8_t bytesPerRow = (sourceWidth + 7) / 8;
  for (uint8_t dy = 0; dy < targetHeight; ++dy) {
    const uint8_t sy = (static_cast<uint16_t>(dy) * sourceHeight) / targetHeight;
    for (uint8_t dx = 0; dx < targetWidth; ++dx) {
      const uint8_t sx = (static_cast<uint16_t>(dx) * sourceWidth) / targetWidth;
      const uint8_t bits = pgm_read_byte(bitmap + sy * bytesPerRow + sx / 8);
      if (bits & (0x80U >> (sx & 7))) display.drawPixel(x + dx, y + dy, SSD1306_WHITE);
    }
  }
}

static void drawWifiIcon(int x, int y, bool connected) {
  display.drawLine(x, y + 3, x + 2, y + 1, SSD1306_WHITE);
  display.drawLine(x + 2, y + 1, x + 9, y + 1, SSD1306_WHITE);
  display.drawLine(x + 9, y + 1, x + 12, y + 4, SSD1306_WHITE);
  display.drawLine(x + 3, y + 7, x + 5, y + 5, SSD1306_WHITE);
  display.drawLine(x + 5, y + 5, x + 8, y + 5, SSD1306_WHITE);
  display.drawLine(x + 8, y + 5, x + 10, y + 7, SSD1306_WHITE);
  display.drawPixel(x + 6, y + 9, SSD1306_WHITE);
  display.drawPixel(x + 6, y + 10, SSD1306_WHITE);
  if (!connected) {
    display.drawLine(x - 1, y, x + 13, y + 12, SSD1306_WHITE);
    display.drawLine(x + 13, y, x - 1, y + 12, SSD1306_WHITE);
  }
}

void showBootLogo() {
  if (!oledAvailable) return;
  displaySnapshotValid = false;
  display.clearDisplay();
  drawScaledBitmap(45, 1, OLED_BOOT_LOGO, OLED_BOOT_WIDTH, OLED_BOOT_HEIGHT, 38, 30);
  flushDisplay();
}

void showInitialisingScreen() {
  if (!oledAvailable) return;
  displaySnapshotValid = false;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setTextWrap(false);
  display.setCursor(25, 12);
  display.print("Initialising");
  flushDisplay();
}

void startDisplayStartupAnimation() {
  if (!oledAvailable) return;
  startupAnimationStartedAt = millis();
  lastStartupDotCount = 0;
  displaySnapshotValid = false;
  startupAnimationActive = true;
}

bool updateDisplayStartup() {
  if (!oledAvailable || !startupAnimationActive) return false;
  const unsigned long elapsed = millis() - startupAnimationStartedAt;
  if (elapsed >= 1000) {
    startupAnimationActive = false;
    return false;
  }
  const int dotCount = static_cast<int>((elapsed / 250) % 3) + 1;
  if (dotCount != lastStartupDotCount) {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(1);
    display.setTextWrap(false);
    display.setCursor(25, 12);
    display.print("Initialising");
    for (int i = 0; i < dotCount; ++i) display.print('.');
    if (flushDisplay()) lastStartupDotCount = dotCount;
  }
  return true;
}

static void drawModeIcon() {
  const uint8_t *icon = OLED_ICON_TEST;
  uint8_t sourceWidth = OLED_ICON_TEST_WIDTH;
  uint8_t sourceHeight = OLED_ICON_TEST_HEIGHT;
  if (currentMode == MODE_TANK) {
    icon = OLED_ICON_TANK;
    sourceWidth = OLED_ICON_TANK_WIDTH;
    sourceHeight = OLED_ICON_TANK_HEIGHT;
  } else if (currentMode == MODE_CAR) {
    icon = OLED_ICON_CAR;
    sourceWidth = OLED_ICON_CAR_WIDTH;
    sourceHeight = OLED_ICON_CAR_HEIGHT;
  }
  const float scale = min(24.0f / sourceWidth, 24.0f / sourceHeight);
  const uint8_t width = static_cast<uint8_t>(sourceWidth * scale + 0.5f);
  const uint8_t height = static_cast<uint8_t>(sourceHeight * scale + 0.5f);
  drawScaledBitmap(4 + (24 - width) / 2, (32 - height) / 2,
                   icon, sourceWidth, sourceHeight, width, height);
}

static void drawLowBatteryMark() {
  display.drawTriangle(91, 4, 85, 15, 97, 15, SSD1306_WHITE);
  display.drawLine(91, 7, 91, 11, SSD1306_BLACK);
  display.drawPixel(91, 13, SSD1306_BLACK);
}

// Компоновка 128x32: режим | заряд 0–100% | статус WebSocket-подключения.
void updateDisplay() {
  if (!oledAvailable || !oledDisplayEnabled) return;
  const int batteryPercent = constrain(battPct, 0, 100);
  const bool lowBattery = lowBattCount >= 3;
  const bool wifiConnected = ws.count() > 0;
  const int mode = static_cast<int>(currentMode);
  if (displaySnapshotValid &&
      lastDisplayedBatteryPercent == batteryPercent &&
      lastDisplayedLowBattery == lowBattery &&
      lastDisplayedWifiConnected == wifiConnected &&
      lastDisplayedMode == mode) return;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextWrap(false);
  drawModeIcon();
  display.drawLine(32, 4, 32, 27, SSD1306_WHITE);
  display.setTextSize(2);
  display.setCursor(43, 9);
  display.printf("%d%%", batteryPercent);
  if (lowBattery) drawLowBatteryMark();
  display.drawLine(99, 4, 99, 27, SSD1306_WHITE);
  drawWifiIcon(106, 10, wifiConnected);

  if (flushDisplay()) {
    lastDisplayedBatteryPercent = batteryPercent;
    lastDisplayedLowBattery = lowBattery;
    lastDisplayedWifiConnected = wifiConnected;
    lastDisplayedMode = mode;
    displaySnapshotValid = true;
  }
}
