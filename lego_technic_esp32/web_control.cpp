#include <Arduino.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <Preferences.h>

#include "motor_control.h"
#include "web_control.h"
#include "steering_control.h"
#include "preferences_manager.h"
#include "positional_servo.h"
#include "display_control.h"
#include "serial_log.h"
#include "i2c_motor_backend.h"

// ---------- Состояние, объявленное в lego_technic_esp32.ino ----------

extern Mode currentMode;
extern volatile unsigned long lastCmdMillis;
extern Preferences prefs;

extern int motorAVal;
extern int motorBVal;
extern int motorCVal;
extern int motorDVal;
extern int motorEVal;
extern int motorFVal;
extern int servoVal;

extern bool reverseA;
extern bool reverseB;
extern bool reverseC;
extern bool reverseD;
extern bool reverseE;
extern bool reverseF;

extern uint8_t motorModeA;
extern uint8_t motorModeB;
extern uint8_t motorModeC;
extern uint8_t motorModeD;
extern uint8_t motorModeE;
extern uint8_t motorModeF;

extern bool ledFrontOn;
extern bool ledRearOn;
extern bool engineSimOn;

extern int steerCenterUs;
extern int steerMaxAngleDeg;
extern int pfServoSpeedPercent;

// ---------- Функции из других модулей ----------

extern void applyLeds();
extern void buildStatus(char *buf, size_t n);

extern AsyncWebSocket ws;
extern bool motionArmed;

namespace {
constexpr size_t WS_MAX_MESSAGE_SIZE = 256;
constexpr uint8_t WS_COMMAND_QUEUE_SIZE = 16;
constexpr uint32_t WS_CONTROL_TIMEOUT_MS = 500;

struct QueuedWsMessage {
  uint16_t length;
  uint32_t clientId;
  uint32_t receivedAt;
  uint8_t data[WS_MAX_MESSAGE_SIZE];
};

QueuedWsMessage wsCommandQueue[WS_COMMAND_QUEUE_SIZE];
QueuedWsMessage wsHeartbeatMailbox;
QueuedWsMessage wsPriorityMailbox;
uint8_t wsQueueHead = 0;
uint8_t wsQueueTail = 0;
uint8_t wsQueueCount = 0;
bool wsHeartbeatPending = false;
bool wsPriorityPending = false;
bool wsEmergencyStopPending = false;
portMUX_TYPE wsQueueMux = portMUX_INITIALIZER_UNLOCKED;

bool isValidHeartbeat(const JsonDocument &doc) {
  if (!doc["hb"].is<int>() || doc["hb"].as<int>() != 1 || doc.size() != 8) return false;
  const char *channels[] = {"A", "B", "C", "D", "E", "F", "S"};
  for (const char *channel : channels) {
    if (!doc[channel].is<int>()) return false;
    const int value = doc[channel].as<int>();
    if (value < -100 || value > 100) return false;
  }
  return true;
}

bool requestsPriorityStop(const JsonDocument &doc) {
  if (doc.containsKey("reset")) {
    return doc.size() == 1 && doc["reset"].is<int>() && doc["reset"].as<int>() == 1;
  }
  if (doc.containsKey("mode")) {
    if (!doc["mode"].is<int>()) return false;
    const int mode = doc["mode"].as<int>();
    return mode >= MODE_TANK && mode <= MODE_CAR;
  }
  return false;
}

void copyQueuedMessage(QueuedWsMessage &target, AsyncWebSocketClient *client,
                       const uint8_t *data, size_t len, uint32_t receivedAt) {
  target.length = static_cast<uint16_t>(len);
  target.clientId = client ? client->id() : 0;
  target.receivedAt = receivedAt;
  memcpy(target.data, data, len);
}

void pushWsCommandLocked(const QueuedWsMessage &message) {
  if (wsQueueCount == WS_COMMAND_QUEUE_SIZE) {
    // При переполнении отбрасываем самую старую команду: свежие действия важнее.
    wsQueueHead = static_cast<uint8_t>((wsQueueHead + 1) % WS_COMMAND_QUEUE_SIZE);
    --wsQueueCount;
  }
  wsCommandQueue[wsQueueTail] = message;
  wsQueueTail = static_cast<uint8_t>((wsQueueTail + 1) % WS_COMMAND_QUEUE_SIZE);
  ++wsQueueCount;
}

bool popWsCommandLocked(QueuedWsMessage &message) {
  if (wsQueueCount == 0) return false;
  message = wsCommandQueue[wsQueueHead];
  wsQueueHead = static_cast<uint8_t>((wsQueueHead + 1) % WS_COMMAND_QUEUE_SIZE);
  --wsQueueCount;
  return true;
}

void refreshControlTimestamp(uint32_t receivedAt) {
  // Не позволяем более старой команде откатить watchdog назад.
  if (static_cast<int32_t>(receivedAt - lastCmdMillis) > 0) {
    lastCmdMillis = receivedAt;
  }
}
} // namespace


// ---------- Обработка входящих команд WebSocket ----------

static void processWsMessage(uint8_t *data, size_t len,
                             uint32_t messageMillis, uint32_t clientId) {
  StaticJsonDocument<256> doc;

  if (deserializeJson(doc, data, len) != DeserializationError::Ok) {
    return;
  }

  const bool staleControlMessage =
      static_cast<uint32_t>(millis() - messageMillis) > WS_CONTROL_TIMEOUT_MS;

  // Reset persistent ESP32 settings and restore safe defaults.
  if (doc.containsKey("reset")) {
    if (doc.size() != 1 || !doc["reset"].is<int>() || doc["reset"].as<int>() != 1) {
      return;
    }

    prefs.clear();
    loadPreferences(); // Defaults: center 1500 us, max angle 45 deg, PF Servo speed 50%, reversals/lights off.
    positionalServoSetSpeedPercent(pfServoSpeedPercent);
    engineSimOn = false;
    applyLeds();

    if (clientId != 0) {
      AsyncWebSocketClient *client = ws.client(clientId);
      if (client) client->text("{\"reset\":1}");
    }
    return;
  }

  // Управление OLED действует только до перезагрузки и не записывается в NVS.
  if (doc.containsKey("oled")) {
    if (doc.size() != 1 || !doc["oled"].is<int>()) return;
    const int requestedState = doc["oled"].as<int>();
    if (requestedState != 0 && requestedState != 1) return;
    setOledDisplayEnabled(requestedState == 1);
    return;
  }

  // Смена конфигурации не отправляет команду мотору и допускается только на остановленном канале.
  if (doc.containsKey("cfgA") || doc.containsKey("cfgB") ||
      doc.containsKey("cfgD") ||
      doc.containsKey("cfgE") || doc.containsKey("cfgF")) {
    if (doc.size() != 1) return;
    if (doc.containsKey("cfgA")) {
      if (!doc["cfgA"].is<int>() || doc["cfgA"].as<int>() < 0 || doc["cfgA"].as<int>() > 1 || motorAVal != 0) return;
      motorModeA = (uint8_t)doc["cfgA"].as<int>(); saveMotorModeA(motorModeA);
    } else if (doc.containsKey("cfgB")) {
      if (!doc["cfgB"].is<int>() || doc["cfgB"].as<int>() < 0 || doc["cfgB"].as<int>() > 1 || motorBVal != 0) return;
      motorModeB = (uint8_t)doc["cfgB"].as<int>(); saveMotorModeB(motorModeB);
    } else if (doc.containsKey("cfgD")) {
      if (!doc["cfgD"].is<int>() || doc["cfgD"].as<int>() < 0 || doc["cfgD"].as<int>() > 1 || motorDVal != 0) return;
      motorModeD = (uint8_t)doc["cfgD"].as<int>(); saveMotorModeD(motorModeD);
    } else if (doc.containsKey("cfgE")) {
      if (!doc["cfgE"].is<int>() || doc["cfgE"].as<int>() < 0 || doc["cfgE"].as<int>() > 1 || motorEVal != 0) return;
      motorModeE = (uint8_t)doc["cfgE"].as<int>(); saveMotorModeE(motorModeE);
    } else {
      if (!doc["cfgF"].is<int>() || doc["cfgF"].as<int>() < 0 || doc["cfgF"].as<int>() > 1 || motorFVal != 0) return;
      motorModeF = (uint8_t)doc["cfgF"].as<int>(); saveMotorModeF(motorModeF);
    }
    return;
  }

  // Настройка максимальной скорости PF Servo. Изменение действует и во время движения.
  if (doc.containsKey("pfSpeed")) {
    if (doc.size() != 1 || !doc["pfSpeed"].is<int>()) return;
    pfServoSpeedPercent = constrain(doc["pfSpeed"].as<int>(), 10, 100);
    positionalServoSetSpeedPercent(pfServoSpeedPercent);
    savePfServoSpeedPercent(pfServoSpeedPercent);
    return;
  }

  // Команда автоматического позиционирования мотора C.
  // Серверная защита дополняет блокировку кнопок в Web GUI и ограничивает
  // частоту команд даже при нескольких одновременно подключённых клиентах.
  static unsigned long lastPosCRequestMs = 0;
  static bool posCRequestSeen = false;
  constexpr unsigned long POS_C_COOLDOWN_MS = 750;
  if (doc.containsKey("posC")) {
    if (doc.size() != 1 || !doc["posC"].is<const char*>() || motorModeC != 2) return;
    const char* target = doc["posC"].as<const char*>();
    PositionalServoTarget positionTarget;
    if (strcmp(target, "left") == 0) {
      positionTarget = PositionalServoTarget::Left;
    } else if (strcmp(target, "center") == 0) {
      positionTarget = PositionalServoTarget::Center;
    } else if (strcmp(target, "right") == 0) {
      positionTarget = PositionalServoTarget::Right;
    } else {
      return;
    }
    if (!motionArmed || staleControlMessage) return;
    if (posCRequestSeen &&
        (unsigned long)(messageMillis - lastPosCRequestMs) < POS_C_COOLDOWN_MS) {
      return;
    }
    posCRequestSeen = true;
    lastPosCRequestMs = messageMillis;
    refreshControlTimestamp(messageMillis);
    positionalServoRequest(positionTarget);
    return;
  }

  // Heartbeat одновременно передаёт актуальные значения всех каналов.
  // Поэтому команды управления продолжают обновляться, даже если пользователь
  // держит слайдер неподвижно и браузер не генерирует новые input-события.
  if (doc.containsKey("hb")) {
    if (!doc["hb"].is<int>() ||
        doc["hb"].as<int>() != 1 ||
        doc.size() != 8 ||
        !doc["A"].is<int>() ||
        !doc["B"].is<int>() ||
        !doc["C"].is<int>() ||
        !doc["D"].is<int>() ||
        !doc["E"].is<int>() ||
        !doc["F"].is<int>() ||
        !doc["S"].is<int>()) {
      return;
    }

    const int a = doc["A"].as<int>();
    const int b = doc["B"].as<int>();
    const int c = doc["C"].as<int>();
    const int d = doc["D"].as<int>();
    const int e = doc["E"].as<int>();
    const int f = doc["F"].as<int>();
    const int steer = doc["S"].as<int>();
    if (a < -100 || a > 100 || b < -100 || b > 100 ||
        c < -100 || c > 100 || d < -100 || d > 100 ||
        e < -100 || e > 100 || f < -100 || f > 100 ||
        steer < -100 || steer > 100) {
      return;
    }

    if (staleControlMessage) return;

    if (!motionArmed) {
      const bool neutral = a == 0 && b == 0 && c == 0 && d == 0 &&
          e == 0 && f == 0 && steer == 0;
      if (!neutral) return;

      // Повторяем RELEASE, если предыдущая аварийная остановка не смогла
      // получить I2C mutex. До успешного вызова всех четырёх RELEASE
      // движение остаётся заблокированным.
      if (!i2cMotorBackendStopAll()) return;

      applyMotorA(0);
      applyMotorB(0);
      if (motorModeC != 2) applyMotorC(0);
      applyMotorD(0);
      applyMotorE(0);
      applyMotorF(0);
      applySteer(0);
      updateDriverStandby();
      motionArmed = true;
      refreshControlTimestamp(messageMillis);
      serialLogPrintln("[FW][CONTROL] Neutral heartbeat received; motion re-armed");
      return;
    }

    applyMotorA(a);
    if (!engineSimOn) applyMotorB(b);
    // В позиционном режиме канал C принадлежит автономному регулятору.
    if (motorModeC != 2) applyMotorC(c);
    applyMotorD(d);
    applyMotorE(e);
    applyMotorF(f);
    applySteer(steer);
    updateDriverStandby();
    refreshControlTimestamp(messageMillis);
    return;
  }

  // Переключение режима
  if (doc.containsKey("mode")) {
    if (!doc["mode"].is<int>()) return;

    int requestedMode = doc["mode"].as<int>();

    if (requestedMode < MODE_TANK || requestedMode > MODE_CAR) {
      return;
    }

    currentMode = static_cast<Mode>(requestedMode);
    engineSimOn = false;
    return;
  }

  // Центр рулевого сервопривода
  if (doc.containsKey("trim")) {
    if (!doc["trim"].is<int>()) return;

    // Center calibration shifts the neutral position by up to +/-90 degrees.
    // The 500..2500 us command range then retains room for +/-90-degree steering.
    const int trimDegrees = constrain(doc["trim"].as<int>(), -90, 90);
    const int trimOffsetUs = (trimDegrees * 1000 + (trimDegrees >= 0 ? 90 : -90)) / 180;
    steerCenterUs = 1500 + trimOffsetUs;

    saveSteeringCenter(steerCenterUs);
    applySteer(servoVal);
    return;
  }

  // Максимальный угол рулевого управления
  if (doc.containsKey("maxdeg")) {
    if (!doc["maxdeg"].is<int>()) return;

    steerMaxAngleDeg = constrain(doc["maxdeg"].as<int>(), 45, 90);

    saveSteeringMaxAngle(steerMaxAngleDeg);
    applySteer(servoVal);
    return;
  }

  // Проверка команды управления каналом
  bool hasChannel = doc.containsKey("ch");
  const char* ch = "";
  int val = 0;

  if (hasChannel) {
    if (!doc["ch"].is<const char*>() || !doc["val"].is<int>()) {
      return;
    }

    ch = doc["ch"].as<const char*>();
    val = doc["val"].as<int>();

    if (val < -100 || val > 100) return;
    if (strcmp(ch, "C") == 0 && motorModeC == 2) return;
    if (staleControlMessage || (!motionArmed && val != 0)) return;

    if (strcmp(ch, "A") != 0 &&
        strcmp(ch, "B") != 0 &&
        strcmp(ch, "C") != 0 &&
        strcmp(ch, "D") != 0 &&
        strcmp(ch, "E") != 0 &&
        strcmp(ch, "F") != 0 &&
        strcmp(ch, "S") != 0) {
      return;
    }
  }

  // Настройки реверса моторов
  if (doc.containsKey("revA")) {
    if (!doc["revA"].is<int>()) return;

    reverseA = doc["revA"].as<int>() == 1;
    saveReverseA(reverseA);
  }

  if (doc.containsKey("revB")) {
    if (!doc["revB"].is<int>()) return;

    const bool requestedReverseB = doc["revB"].as<int>() == 1;
    if (requestedReverseB != reverseB) {
      reverseB = requestedReverseB;
      saveReverseB(reverseB);
      // Применяем новый реверс сразу, но не выводим мотор из STOP.
      // При disarmed состояние обновится при штатном нейтральном re-arm.
      if (motionArmed) applyMotorB(motorBVal);
    }
  }

  if (doc.containsKey("revC")) {
    if (!doc["revC"].is<int>()) return;

    reverseC = doc["revC"].as<int>() == 1;
    saveReverseC(reverseC);
  }

  if (doc.containsKey("revD")) {
    if (!doc["revD"].is<int>()) return;

    reverseD = doc["revD"].as<int>() == 1;
    saveReverseD(reverseD);
  }

  if (doc.containsKey("revE")) {
    if (!doc["revE"].is<int>()) return;

    reverseE = doc["revE"].as<int>() == 1;
    saveReverseE(reverseE);
  }

  if (doc.containsKey("revF")) {
    if (!doc["revF"].is<int>()) return;

    reverseF = doc["revF"].as<int>() == 1;
    saveReverseF(reverseF);
  }

  // Передний и задний свет. Физическая реализация applyLeds() пока пустая.
  if (doc.containsKey("ledF")) {
    if (!doc["ledF"].is<int>()) return;

    ledFrontOn = doc["ledF"].as<int>() == 1;
    saveLedFront(ledFrontOn);
    applyLeds();
  }

  if (doc.containsKey("ledR")) {
    if (!doc["ledR"].is<int>()) return;

    ledRearOn = doc["ledR"].as<int>() == 1;
    saveLedRear(ledRearOn);
    applyLeds();
  }

  // Имитация ДВС разрешена только в режиме классического автомобиля.
  // При выключении B обязательно получает нулевую команду.
  if (doc.containsKey("eng")) {
    if (!doc["eng"].is<int>()) return;

    bool requestedEngineSim = doc["eng"].as<int>() == 1;
    if (requestedEngineSim && (!motionArmed || staleControlMessage)) return;
    engineSimOn = requestedEngineSim && currentMode == MODE_CAR;
    serialLogPrintf("[ENG][WS] request=%s mode=%d accepted=%s A=%d B=%d\n",
        requestedEngineSim ? "ON" : "OFF", (int)currentMode,
        engineSimOn ? "YES" : "NO", motorAVal, motorBVal);

    if (!engineSimOn) {
      motorBVal = 0;
      applyMotorB(0);
    } else {
      applyMotorA(motorAVal);
    }
  }

  // Применяем команду управления только после проверки
  if (hasChannel) {
    if (motionArmed) refreshControlTimestamp(messageMillis);

    if (strcmp(ch, "A") == 0) {
      applyMotorA(val);
    } else if (strcmp(ch, "B") == 0 && !engineSimOn) {
      applyMotorB(val);
    } else if (strcmp(ch, "C") == 0) {
      applyMotorC(val);
    } else if (strcmp(ch, "D") == 0) {
      applyMotorD(val);
    } else if (strcmp(ch, "E") == 0) {
      applyMotorE(val);
    } else if (strcmp(ch, "F") == 0) {
      applyMotorF(val);
    } else if (strcmp(ch, "S") == 0) {
      applySteer(val);
    }
  }

  updateDriverStandby();
}

// ---------- Очередь WebSocket: callback только принимает данные ----------

void handleWsMessage(AsyncWebSocketClient *client, uint8_t *data, size_t len) {
  if (!data || len == 0 || len >= WS_MAX_MESSAGE_SIZE) return;

  StaticJsonDocument<256> doc;
  if (deserializeJson(doc, data, len) != DeserializationError::Ok) return;

  const bool heartbeat = doc.containsKey("hb");
  if (heartbeat && !isValidHeartbeat(doc)) return;

  QueuedWsMessage message = {};
  copyQueuedMessage(message, client, data, len, millis());

  portENTER_CRITICAL(&wsQueueMux);
  if (requestsPriorityStop(doc)) {
    // Сброс/смена режима вытесняют накопившиеся команды движения.
    wsEmergencyStopPending = true;
    wsQueueHead = wsQueueTail = wsQueueCount = 0;
    wsHeartbeatPending = false;
    wsPriorityMailbox = message;
    wsPriorityPending = true;
  } else if (heartbeat) {
    // Heartbeat не накапливаются: хранится только самое свежее состояние.
    wsHeartbeatMailbox = message;
    wsHeartbeatPending = true;
  } else {
    pushWsCommandLocked(message);
  }
  portEXIT_CRITICAL(&wsQueueMux);
}

void processPendingWsMessages() {
  QueuedWsMessage message;
  bool haveMessage = false;
  bool emergencyStop = false;

  portENTER_CRITICAL(&wsQueueMux);
  emergencyStop = wsEmergencyStopPending;
  wsEmergencyStopPending = false;

  if (wsPriorityPending) {
    message = wsPriorityMailbox;
    wsPriorityPending = false;
    haveMessage = true;
  } else if (wsQueueCount > 0 && wsHeartbeatPending) {
    const int32_t order = static_cast<int32_t>(
        wsCommandQueue[wsQueueHead].receivedAt - wsHeartbeatMailbox.receivedAt);
    if (order <= 0) {
      haveMessage = popWsCommandLocked(message);
    } else {
      message = wsHeartbeatMailbox;
      wsHeartbeatPending = false;
      haveMessage = true;
    }
  } else if (wsQueueCount > 0) {
    haveMessage = popWsCommandLocked(message);
  } else if (wsHeartbeatPending) {
    message = wsHeartbeatMailbox;
    wsHeartbeatPending = false;
    haveMessage = true;
  }
  portEXIT_CRITICAL(&wsQueueMux);

  if (emergencyStop) {
    stopAll("web emergency request");
  }

  if (haveMessage) {
    processWsMessage(message.data, message.length,
                     message.receivedAt, message.clientId);
  }
}

// ---------- События WebSocket ----------

void onWsEvent(
  AsyncWebSocket *server,
  AsyncWebSocketClient *client,
  AwsEventType type,
  void *arg,
  uint8_t *data,
  size_t len
) {
  if (type == WS_EVT_CONNECT) {
    char buf[384];
    buildStatus(buf, sizeof(buf));
    client->text(buf);
  } else if (type == WS_EVT_DATA) {
    handleWsMessage(client, data, len);
  }
}
