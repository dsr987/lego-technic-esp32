/*
 * LEGO Technic ESP32
 * Main Arduino sketch: filename and containing directory must match.
 * Shared module implementations remain in their dedicated .cpp/.h files.
 * Версия разработки: 0.15.0
 *
 * Текущий выпуск: калибровка измерения напряжения батареи и управление PF-сервоприводом.
 * В проекте также доступны обновлённый Web GUI и OLED Update 2.0.
 *
 * Совместимость:
 * - ESP32 Arduino Core 2.0.9
 * - ESPAsyncWebServer
 * - AsyncTCP
 * - Adafruit_SSD1306
 * - Adafruit_GFX
 * - ESP32Servo
 * - Preferences
 * - ElegantOTA
 * - Adafruit Motor Shield V2 Library 1.1.4
 *
 * История предыдущего выпуска:
 * 0.9.0 — OLED Update 2.0 ([PR #10](https://github.com/dsr987/lego-technic-esp32/pull/10))
 * - Добавлены растровые пиктограммы режимов и заставка проекта на OLED.
 * - Добавлена короткая неблокирующая анимация запуска «Initialising…».
 * - Рабочая панель OLED показывает режим, процент заряда и напряжение батареи, количество подключённых клиентов Wi-Fi и предупреждение о низком заряде.
 * - Если инициализация OLED не удалась, прошивка продолжает запуск без попыток выводить данные на недоступный дисплей.
 *
 * CHANGELOG_VERSION: 0.15.0
 * CHANGELOG_START
 * - Рабочий экран OLED адаптирован для SSD1306 128x32: режим, заряд 0–100% и статус подключения.
 * - GPIO26 (DAC2) зарезервирован для будущего внешнего аудиомодуля; аудиовывод пока не активирован.
 * - Масштаб измерения батареи переведён на делитель 100 кОм / 47 кОм. ([PR #161](https://github.com/dsr987/lego-technic-esp32/pull/161))
 * - Зафиксирована необходимость фильтрующего конденсатора 100 нФ на входе ADC.
 * - Старая полевая поправка `BATT_CALIBRATION_FACTOR = 1.0733` оставлена как стартовое значение и требует повторной калибровки после физической замены резистора.
 * CHANGELOG_END
 *
 * тестовый запуск сборки
 */

#include <Arduino.h>
#include <esp_system.h>
#include <stdarg.h>
#include <stdio.h>
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <Wire.h>
#include <Adafruit_SSD1306.h>
#include <ESP32Servo.h>
#include <Preferences.h>
#include <ElegantOTA.h>

// ---------- Модули проекта ----------

#include "hardware_config.h"
#include "motor_control.h"
#include "web_page.h"
#include "web_control.h"
#include "battery_monitor.h"
#include "display_control.h"
#include "steering_control.h"
#include "positional_servo.h"
#include "preferences_manager.h"
#include "i2c_motor_backend.h"
#include "serial_log.h"

// ============================================================
// НАСТРОЙКИ ДОСТУПА — МЕНЯТЬ ЗДЕСЬ
// ============================================================

// Имя и пароль Wi-Fi-точки доступа ESP32.
// Пароль Wi-Fi должен содержать не менее 8 символов.
constexpr char AP_SSID[]     = "LegoTechnic";
constexpr char AP_PASSWORD[] = "12345678";

// Логин и пароль для входа в ElegantOTA (/update).
constexpr char OTA_USERNAME[] = "admin";
constexpr char OTA_PASSWORD[] = "admin";

// ============================================================

// ---------- Периферия ----------

// SERVO_PIN, I2C_SDA и I2C_SCL определены в hardware_config.h.
#define OLED_SDA  I2C_SDA
#define OLED_SCL  I2C_SCL

// ---------- Режим и состояние системы ----------

Mode currentMode = MODE_TANK;

// Объект постоянных настроек
Preferences prefs;

// OLED-дисплей
Adafruit_SSD1306 display(128, 32, &Wire, -1);
bool oledAvailable = false;
volatile bool oledDisplayEnabled = true; // Всегда включён после запуска; состояние не сохраняется.

// Рулевой сервопривод
Servo steerServo;

// Веб-сервер и WebSocket
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");

// ---------- Тайм-аут управления ----------

// Если команды управления не поступают в течение
// указанного времени, моторы должны быть остановлены.
// Метка обновляется только после обработки корректной команды в основном loop().
volatile unsigned long lastCmdMillis = 0; // Время последнего корректного управляющего heartbeat/команды
bool motionArmed = false; // После STOP движение разрешается только нейтральным heartbeat
const unsigned long CMD_TIMEOUT_MS = 500;
unsigned long lastDisplayStatusMillis = 0;
unsigned long lastWebStatusMillis = 0;

// ---------- Текущие значения каналов ----------

int motorAVal = 0;
int motorBVal = 0;
int motorCVal = 0;
int motorDVal = 0;
int motorEVal = 0;
int motorFVal = 0;
int servoVal  = 0;

// ---------- Настройки реверса ----------

bool reverseA = false;
bool reverseB = false;
bool reverseC = false;
bool reverseD = false;
bool reverseE = false;
bool reverseF = false;

// Режимы управления каналами: 0 — слайдер, 1 — кнопки, 2 — позиционный (только C).
uint8_t motorModeA = 0;
uint8_t motorModeB = 0;
uint8_t motorModeC = 2;
uint8_t motorModeD = 0;
uint8_t motorModeE = 0;
uint8_t motorModeF = 0;

// ---------- Состояние света ----------

// Состояния сохранены для совместимости с интерфейсом.
// GPIO для фар пока не назначены; GPIO32 и GPIO33 свободны в Hardware pre2.0.
bool ledFrontOn = false;
bool ledRearOn  = false;

// Режим имитации двигателя
bool engineSimOn = false;

// ---------- Калибровка рулевого сервопривода ----------

int steerCenterUs    = 1500;
int steerMaxAngleDeg = 45;
int pfServoSpeedPercent = 50;

// ---------- Свет ----------

void applyLeds() {
  /*
   * Временно пустая функция.
   *
   * GPIO32 и GPIO33 пока не назначены.
   *
   * После выбора отдельных GPIO для фар здесь
   * будет реализовано управление светом.
   */
}

// ---------- Формирование статуса для веб-интерфейса ----------

// Статус GUI: батарея, Wi-Fi, режим, количество клиентов, конфигурация и ресурсы ESP32.
void buildStatus(char *buf, size_t n) {
  PositionalServoStatus positionalStatus;
  positionalServoGetStatus(positionalStatus);

  const int trimOffsetUs = steerCenterUs - 1500;
  const int steerTrimDegrees = trimOffsetUs >= 0
      ? (trimOffsetUs * 180 + 500) / 1000
      : (trimOffsetUs * 180 - 500) / 1000;

  snprintf(
    buf,
    n,
    "{\"st\":1,\"v\":%.2f,\"p\":%d,\"r\":%d,"
    "\"m\":%d,\"c\":%d,\"sta\":%d,"
    "\"up\":%lu,\"heap\":%lu,\"minh\":%lu,\"lb\":%d,\"oled\":%d,"
    "\"ra\":%d,\"rb\":%d,\"rc\":%d,\"rd\":%d,\"re\":%d,\"rf\":%d,"
    "\"lf\":%d,\"lr\":%d,\"es\":%d,"
    "\"cfgA\":%d,\"cfgB\":%d,\"cfgC\":%d,\"cfgD\":%d,\"cfgE\":%d,\"cfgF\":%d,"
    "\"tr\":%d,\"md\":%d,"
    "\"pfstate\":%d,\"pfmv\":%d,\"pftarget\":%d,"
    "\"pfhas\":%d,\"pfvalid\":%d,\"pfdone\":%d,\"pfs\":%d,\"pfzone\":%d}",
    battV,
    battPct,
    wifiRssi,
    (int)currentMode,
    (int)ws.count(),
    (int)WiFi.softAPgetStationNum(),
    (unsigned long)(millis() / 1000UL),
    (unsigned long)ESP.getFreeHeap(),
    (unsigned long)ESP.getMinFreeHeap(),
    lowBattCount,
    oledDisplayEnabled ? 1 : 0,
    reverseA ? 1 : 0,
    reverseB ? 1 : 0,
    reverseC ? 1 : 0,
    reverseD ? 1 : 0,
    reverseE ? 1 : 0,
    reverseF ? 1 : 0,
    ledFrontOn ? 1 : 0,
    ledRearOn ? 1 : 0,
    engineSimOn ? 1 : 0,
    (int)motorModeA,
    (int)motorModeB,
    2,
    (int)motorModeD,
    (int)motorModeE,
    (int)motorModeF,
    steerTrimDegrees,
    steerMaxAngleDeg,
    (int)positionalStatus.state,
    positionalStatus.feedbackMv,
    (int)positionalStatus.target,
    positionalStatus.targetValid ? 1 : 0,
    positionalStatus.feedbackValid ? 1 : 0,
    positionalStatus.targetReached ? 1 : 0,
    positionalServoGetSpeedPercent(),
    (int)positionalStatus.feedbackZone
  );
}

// ---------- Диагностический журнал для Web GUI ----------
namespace {
constexpr uint8_t SERIAL_LOG_CAPACITY = 64;
constexpr size_t SERIAL_LOG_LINE_LENGTH = 128;
struct SerialLogEntry { uint32_t id; char text[SERIAL_LOG_LINE_LENGTH]; };
SerialLogEntry serialLogEntries[SERIAL_LOG_CAPACITY];
uint8_t serialLogWriteIndex = 0, serialLogCount = 0;
uint32_t serialLogNextId = 1;
portMUX_TYPE serialLogMux = portMUX_INITIALIZER_UNLOCKED;
void appendSerialLog(const char *message) {
  if (!message) return;
  portENTER_CRITICAL(&serialLogMux);
  SerialLogEntry &entry = serialLogEntries[serialLogWriteIndex];
  entry.id = serialLogNextId++;
  snprintf(entry.text, sizeof(entry.text), "%s", message);
  serialLogWriteIndex = static_cast<uint8_t>((serialLogWriteIndex + 1) % SERIAL_LOG_CAPACITY);
  if (serialLogCount < SERIAL_LOG_CAPACITY) ++serialLogCount;
  portEXIT_CRITICAL(&serialLogMux);
}
void appendJsonString(String &json, const char *value) {
  json += '"';
  if (!value) {
    json += '"';
    return;
  }

  static const char HEX[] = "0123456789ABCDEF";
  for (const unsigned char *p = reinterpret_cast<const unsigned char *>(value); *p; ++p) {
    switch (*p) {
      case '"': json += "\\\""; break;
      case '\\': json += "\\\\"; break;
      case '\b': json += "\\b"; break;
      case '\f': json += "\\f"; break;
      case '\n': json += "\\n"; break;
      case '\r': json += "\\r"; break;
      case '\t': json += "\\t"; break;
      default:
        if (*p < 0x20) {
          json += "\\u00";
          json += HEX[*p >> 4];
          json += HEX[*p & 0x0F];
        } else {
          // UTF-8 bytes >= 0x20 сохраняются без изменений.
          json += static_cast<char>(*p);
        }
        break;
    }
  }
  json += '"';
}
}
void serialLogBegin(unsigned long baudRate) { Serial.begin(baudRate); }
void serialLogPrintln(const char *message) {
  Serial.println(message ? message : "");
  appendSerialLog(message ? message : "");
}
void serialLogPrintf(const char *format, ...) {
  if (!format) return;
  char line[SERIAL_LOG_LINE_LENGTH];
  va_list args; va_start(args, format); vsnprintf(line, sizeof(line), format, args); va_end(args);
  Serial.print(line);
  appendSerialLog(line);
}
String serialLogReadJson(uint32_t afterId) {
  uint8_t count;
  uint32_t latestId;
  portENTER_CRITICAL(&serialLogMux);
  count = serialLogCount;
  latestId = serialLogNextId - 1;
  portEXIT_CRITICAL(&serialLogMux);

  String json;
  json.reserve(256 + static_cast<size_t>(count) * 220);
  json = "{\"latest\":";
  json += String(latestId);
  json += ",\"lines\":[";

  // Копируем по одной записи: большой снимок кольцевого буфера не занимает стек
  // задачи AsyncWebServer. Если запись успела перезаписаться во время чтения,
  // пропускаем её по проверке id.
  const uint32_t firstId = latestId >= count ? latestId - count + 1 : 1;
  bool first = true;
  for (uint32_t id = firstId; id <= latestId; ++id) {
    if (id <= afterId) continue;

    SerialLogEntry entry;
    const uint8_t index = static_cast<uint8_t>((id - 1) % SERIAL_LOG_CAPACITY);
    portENTER_CRITICAL(&serialLogMux);
    entry = serialLogEntries[index];
    portEXIT_CRITICAL(&serialLogMux);
    if (entry.id != id) continue;

    if (!first) json += ',';
    first = false;
    json += "{\"id\":";
    json += String(entry.id);
    json += ",\"text\":";
    appendJsonString(json, entry.text);
    json += '}';
  }

  json += "]}";
  return json;
}

// ---------- Восстановление I2C перед запуском Wire ----------

// Освобождает зависшую I2C-шину по процедуре bus clear (до 9 тактов SCL).
// Вызывать только до Wire.begin(), когда периферия ещё не использует GPIO.
static bool recoverI2cBusBeforeBegin() {
  pinMode(OLED_SDA, INPUT_PULLUP);
  pinMode(OLED_SCL, INPUT_PULLUP);
  delayMicroseconds(5);

  if (digitalRead(OLED_SDA) == HIGH) {
    serialLogPrintln("[I2C][RECOVERY] SDA is HIGH; bus clear not required");
    return true;
  }

  serialLogPrintln("[I2C][RECOVERY] SDA is LOW; attempting bus clear");
  pinMode(OLED_SDA, OUTPUT_OPEN_DRAIN);
  pinMode(OLED_SCL, OUTPUT_OPEN_DRAIN);
  digitalWrite(OLED_SDA, HIGH); // отпустить SDA
  digitalWrite(OLED_SCL, HIGH); // отпустить SCL
  delayMicroseconds(5);

  bool sclReleased = digitalRead(OLED_SCL) == HIGH;
  for (uint8_t pulse = 0; pulse < 9 && digitalRead(OLED_SDA) == LOW; ++pulse) {
    digitalWrite(OLED_SCL, LOW);
    delayMicroseconds(5);
    digitalWrite(OLED_SCL, HIGH); // open-drain: отпустить линию

    const unsigned long waitStartedUs = micros();
    while (digitalRead(OLED_SCL) == LOW &&
           static_cast<unsigned long>(micros() - waitStartedUs) < 1000UL) {
      delayMicroseconds(5);
    }
    sclReleased = digitalRead(OLED_SCL) == HIGH;
    if (!sclReleased) break; // ведомое устройство удерживает SCL (clock stretching/fault)
    delayMicroseconds(5);
  }

  // Сформировать STOP: SDA LOW -> SCL HIGH -> SDA HIGH.
  if (sclReleased) {
    digitalWrite(OLED_SDA, LOW);
    delayMicroseconds(5);
    digitalWrite(OLED_SCL, HIGH);
    delayMicroseconds(5);
    digitalWrite(OLED_SDA, HIGH);
    delayMicroseconds(5);
  }

  pinMode(OLED_SDA, INPUT_PULLUP);
  pinMode(OLED_SCL, INPUT_PULLUP);
  const bool recovered = sclReleased && digitalRead(OLED_SDA) == HIGH;
  serialLogPrintf("[I2C][RECOVERY] bus clear %s; SDA=%d SCL=%d\n",
                  recovered ? "succeeded" : "failed",
                  digitalRead(OLED_SDA), digitalRead(OLED_SCL));
  return recovered;
}

// ---------- Инициализация ----------

static const char *resetReasonName(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_UNKNOWN: return "UNKNOWN";
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_EXT: return "EXTERNAL";
    case ESP_RST_SW: return "SOFTWARE";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_SDIO: return "SDIO";
    default: return "OTHER";
  }
}

void setup() {
  // Временная диагностика FeatherWing доступна в Serial Monitor на 115200 baud.
  serialLogBegin(115200);
  delay(200);
  serialLogPrintln("");
  const esp_reset_reason_t resetReason = esp_reset_reason();
  serialLogPrintf("[FW] reset_reason=%d (%s)\n",
      static_cast<int>(resetReason), resetReasonName(resetReason));
  serialLogPrintln("[FW] LEGO Technic ESP32 boot; FeatherWing diagnostics enabled");

  // 1. Безопасное состояние единственного прямого TB6612FNG (каналы C/D).
  pinMode(TB_STBY, OUTPUT);
  digitalWrite(TB_STBY, LOW);

  pinMode(TB_AIN1, OUTPUT);
  pinMode(TB_AIN2, OUTPUT);
  pinMode(TB_BIN1, OUTPUT);
  pinMode(TB_BIN2, OUTPUT);

  digitalWrite(TB_AIN1, LOW);
  digitalWrite(TB_AIN2, LOW);
  digitalWrite(TB_BIN1, LOW);
  digitalWrite(TB_BIN2, LOW);

  // Каналы C/D используют прямой PWM ESP32. A/B/E/F идут через PCA9685.
  // Частота 1600 Гц применяется только к отдельному TB6612FNG.
  ledcSetup(LEDC_CH_C, TB6612FNG_PWM_FREQUENCY_HZ, 8);
  ledcAttachPin(TB_PWMA, LEDC_CH_C);
  ledcSetup(LEDC_CH_D, TB6612FNG_PWM_FREQUENCY_HZ, 8);
  ledcAttachPin(TB_PWMB, LEDC_CH_D);

  // 4. Инициализация рулевого сервопривода.
  steerServo.setPeriodHertz(50);
  // Keep the full 500..2500 us command range for +/-90-degree center trim and steering.
  steerServo.attach(SERVO_PIN, 500, 2500);

  // 5. Перед Wire.begin() пытаемся освободить шину, если ведомое устройство
  // удерживает SDA в LOW после предыдущего сбоя питания или I2C-транзакции.
  recoverI2cBusBeforeBegin();

  // Запуск общей I2C-шины для OLED и PCA9685 FeatherWing.
  Wire.begin(OLED_SDA, OLED_SCL);
  Wire.setTimeOut(50);

  // Инициализируем PCA9685 до OLED, чтобы создать общую блокировку Wire.
  // Отсутствующий FeatherWing не должен останавливать запуск Wi-Fi/OLED.
  const bool featherWingReady = i2cMotorBackendBegin(Wire);
  serialLogPrintf("[FW][PCA9685] setup result: %s\n", featherWingReady ? "READY" : "NOT READY");

  const bool displayLockAcquired = i2cMotorBackendLockSharedI2c(1000);
  oledAvailable = displayLockAcquired && display.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  if (displayLockAcquired) {
    i2cMotorBackendUnlockSharedI2c();
  }

  if (oledAvailable) {
    // Фирменная заставка появляется только после успешного определения OLED.
    showBootLogo();
    delay(1000);

    // Оставляем экран запуска на время инициализации периферии и сети.
    showInitialisingScreen();
  }

  // 6. Открытие хранилища и загрузка настроек.
  // prefs.begin() обязательно выполняется до loadPreferences().
  prefs.begin("cfg", false);
  loadPreferences();

  // Аналоговая обратная связь позиционного мотора C (GPIO35).
  positionalServoBegin();
  positionalServoSetSpeedPercent(pfServoSpeedPercent);

  // Свет пока не управляется физически, функция оставлена
  // для совместимости с веб-командами.
  applyLeds();

  // 7. Запуск точки доступа Wi-Fi.
  WiFi.softAP(AP_SSID, AP_PASSWORD);

  // 8. Настройка WebSocket и HTTP-сервера.
  ws.onEvent(onWsEvent);
  server.addHandler(&ws);

  // Главная страница веб-интерфейса.
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
    req->send_P(200, "text/html", PAGE_HTML);
  });

  // Диагностический буфер доступен через Wi-Fi, без USB-UART.
  server.on("/logs", HTTP_GET, [](AsyncWebServerRequest *req) {
    uint32_t after = 0;
    if (req->hasParam("after")) after = static_cast<uint32_t>(req->getParam("after")->value().toInt());
    req->send(200, "application/json; charset=utf-8", serialLogReadJson(after));
  });

  /*
   * ВРЕМЕННО ОТКЛЮЧЁННЫЙ ЭНДПОИНТ /calib
   *
   * В текущем web_page.cpp обращений к /calib нет.
   * Настройки руля и реверса обрабатываются через WebSocket.
   *
   * Если в будущем появится клиент, использующий GET /calib,
   * этот блок можно раскомментировать. Перед включением
   * проверьте соответствие формата JSON клиенту.
   *
   * server.on("/calib", HTTP_GET, [](AsyncWebServerRequest *req) {
   *   String json =
   *       "{\"trim\":" + String(steerCenterUs - 1500) +
   *       ",\"maxdeg\":" + String(steerMaxAngleDeg) +
   *       ",\"revA\":" + String(reverseA ? 1 : 0) +
   *       ",\"revB\":" + String(reverseB ? 1 : 0) +
   *       ",\"revC\":" + String(reverseC ? 1 : 0) +
   *       ",\"revD\":" + String(reverseD ? 1 : 0) +
   *       ",\"ledF\":" + String(ledFrontOn ? 1 : 0) +
   *       ",\"ledR\":" + String(ledRearOn ? 1 : 0) + "}";
   *
   *   req->send(200, "application/json", json);
   * });
   */

  // 9. Настройка OTA и явный запуск HTTP-сервера.
  // ElegantOTA регистрирует OTA-маршруты, но не заменяет server.begin().
  ElegantOTA.begin(&server, OTA_USERNAME, OTA_PASSWORD);
  server.begin();

  // 10. Приводим моторы и руль в начальное состояние.
  stopAll("startup");

  // Первичное обновление данных мониторинга.
  updateStatus();

  // Запускаем отсчёт тайм-аутов после завершения инициализации.
  lastCmdMillis = millis();
  lastDisplayStatusMillis = millis();
  startDisplayStartupAnimation();
}

// ---------- Основной цикл ----------

void loop() {

  // WebSocket callback не управляет моторами и не выполняет I2C/NVS:
  // одна команда за проход переносится сюда, в основной поток.
  processPendingWsMessages();

  // I²C-команда включения OLED обрабатывается только из loop(), не из AsyncTCP.
  processDisplayControl();

  // Если первоначальная инициализация FeatherWing не удалась, периодически
  // повторяем её. Это восстанавливает backend после временно недоступного PCA9685.
  static constexpr unsigned long FEATHERWING_RETRY_INTERVAL_MS = 3000;
  static unsigned long lastFeatherWingRetryMs = 0;
  const unsigned long featherWingNow = millis();
  if ((unsigned long)(featherWingNow - lastFeatherWingRetryMs) >= FEATHERWING_RETRY_INTERVAL_MS) {
    lastFeatherWingRetryMs = featherWingNow;
    if (!i2cMotorBackendIsReady()) {
      serialLogPrintln("[FW][MOTOR SHIELD] Backend not ready; retrying initialization");
      const bool restored = i2cMotorBackendBegin(Wire);
      serialLogPrintf("[FW][MOTOR SHIELD] Recovery attempt: %s\n",
                      restored ? "READY" : "NOT READY");
    }
  }

  // Автопозиционирование C выполняется независимо от частоты WebSocket heartbeat.
  positionalServoUpdate();

  // Единственная защита управления: остановить выходы, если пакет с командами
  // и heartbeat не поступал более 500 мс. Повторная проверка исключает гонку
  // с асинхронным WebSocket-обработчиком, который мог обновить метку между чтениями.
  const unsigned long watchdogNow = millis();
  const unsigned long lastCommandAt = lastCmdMillis;
  if ((unsigned long)(watchdogNow - lastCommandAt) > CMD_TIMEOUT_MS) {
    const bool outputsActive = motorAVal != 0 ||
        motorBVal != 0 ||
        (motorCVal != 0 && !positionalServoIsMoving()) ||
        motorDVal != 0 ||
        motorEVal != 0 ||
        motorFVal != 0 ||
        servoVal != 0 ||
        engineSimOn;
    if (outputsActive &&
        (unsigned long)(millis() - lastCmdMillis) > CMD_TIMEOUT_MS) {
      stopAll("watchdog timeout");
    }
  }

  // Анимация запуска обновляется без блокировки WebSocket, OTA и watchdog.
  const bool startupAnimating = updateDisplayStartup();

  // Телеметрия веб-интерфейса обновляется независимо от ADC и цикла OLED.
  // positionalServoGetStatus() читает только последнее измерение, не запускает ADC.
  if ((unsigned long)(millis() - lastWebStatusMillis) >= 100) {
    lastWebStatusMillis = millis();
    if (ws.count() > 0) {
      char buf[384];
      buildStatus(buf, sizeof(buf));
      ws.textAll(buf);
    }
  }

  // Периодическое обновление мониторинга и OLED.
  if (millis() - lastDisplayStatusMillis > 1000) {
    lastDisplayStatusMillis = millis();

    updateStatus();
    if (!startupAnimating) {
      updateDisplay();
    }

  }

  // Обслуживание OTA и очистка отключившихся клиентов.
  ElegantOTA.loop();
  ws.cleanupClients();
}