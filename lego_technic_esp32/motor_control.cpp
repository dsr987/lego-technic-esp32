
#include <Arduino.h>

#include "hardware_config.h"
#include "motor_control.h"
#include "steering_control.h"
#include "positional_servo.h"
#include "i2c_motor_backend.h"
#include "serial_log.h"

// Состояние объявлено и определяется в lego_technic_esp32.ino
extern uint8_t motorModeC;
extern Mode currentMode;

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
extern bool engineSimOn;
extern bool motionArmed;


// ---------- Базовое управление мостом TB6612FNG ----------

static void setDCBridge(int in1, int in2, int pwmChannel, int val) {
  val = constrain(val, -100, 100);
  // ESP32 LEDC can behave unexpectedly at the exact 100% duty endpoint (255 at 8-bit resolution).
  // Cap PWM at 254: this is effectively full power but avoids the timer overflow edge case.
  int duty = map(abs(val), 0, 100, 0, 254);

  if (val > 0) {
    digitalWrite(in1, HIGH);
    digitalWrite(in2, LOW);
  } else if (val < 0) {
    digitalWrite(in1, LOW);
    digitalWrite(in2, HIGH);
  } else {
    digitalWrite(in1, LOW);
    digitalWrite(in2, LOW);
  }

  ledcWrite(pwmChannel, duty);
}


// Общая точка применения логического состояния B с учётом reverseB.
static void applyMotorBOutput();

// ---------- Мотор A ----------

void applyMotorA(int val) {
  motorAVal = constrain(val, -100, 100);

  i2cMotorBackendSetMotor(
    I2CMotorChannel::A,
    reverseA ? -motorAVal : motorAVal
  );

  if (engineSimOn && currentMode == MODE_CAR) {
    int aux = (int)(
      33.0 + 67.0 * abs(motorAVal) / 100.0 + 0.5
    );

    const int previousB = motorBVal;
    motorBVal = aux;
    if (previousB != motorBVal) {
      serialLogPrintf("[ENG][OUTPUT] throttleA=%d motorB=%d reverseB=%d\n",
          motorAVal, motorBVal, reverseB ? 1 : 0);
    }

    applyMotorBOutput();
  }
}


// ---------- Мотор B ----------

// motorBVal всегда хранит логическую команду до применения reverseB.
// Единственная точка преобразования задаёт физическое направление FeatherWing.
static void applyMotorBOutput() {
  i2cMotorBackendSetMotor(
    I2CMotorChannel::B,
    reverseB ? -motorBVal : motorBVal
  );
}

void applyMotorB(int val) {
  const int previousB = motorBVal;
  motorBVal = constrain(val, -100, 100);
  if (!engineSimOn && previousB != motorBVal) {
    serialLogPrintf("[MOTOR B][MANUAL] command=%d reverse=%d\n",
        motorBVal, reverseB ? 1 : 0);
  }

  applyMotorBOutput();
}


// ---------- Мотор C ----------

void applyMotorC(int val) {
  motorCVal = constrain(val, -100, 100);

  setDCBridge(
    TB_AIN1,
    TB_AIN2,
    LEDC_CH_C,
    (motorModeC == 2) ? motorCVal : (reverseC ? -motorCVal : motorCVal)
  );
}


// ---------- Мотор D ----------

void applyMotorD(int val) {
  motorDVal = constrain(val, -100, 100);

  setDCBridge(
    TB_BIN1,
    TB_BIN2,
    LEDC_CH_D,
    reverseD ? -motorDVal : motorDVal
  );
}


// ---------- Моторы E/F на FeatherWing ----------

void applyMotorE(int val) {
  motorEVal = constrain(val, -100, 100);
  i2cMotorBackendSetMotor(
    I2CMotorChannel::E,
    reverseE ? -motorEVal : motorEVal
  );
}

void applyMotorF(int val) {
  motorFVal = constrain(val, -100, 100);
  i2cMotorBackendSetMotor(
    I2CMotorChannel::F,
    reverseF ? -motorFVal : motorFVal
  );
}


// ---------- Общее включение драйверов ----------

void updateDriverStandby() {
  // STBY относится только к прямому TB6612 каналов C/D.
  // FeatherWing A/B/E/F управляется независимо через PCA9685.
  const bool directDriverActive = motorCVal != 0 || motorDVal != 0;
  digitalWrite(TB_STBY, directDriverActive ? HIGH : LOW);
}


// ---------- Аварийная остановка ----------

void stopAll(const char *reason) {
  motionArmed = false;
  serialLogPrintf("[FW][STOP] reason=%s\n", reason ? reason : "unspecified");
  // Отменяем автоматическое позиционирование C перед общей остановкой.
  positionalServoCancel();

  // Отключаем имитацию двигателя.
  engineSimOn = false;

  // Сначала запрашиваем STOP на FeatherWing. При занятом I2C запрос остаётся
  // pending, а ненулевые значения сохраняются для повторной попытки watchdog.
  const bool featherWingStopIssued = i2cMotorBackendStopAll();
  if (featherWingStopIssued) {
    motorAVal = 0;
    motorBVal = 0;
    motorEVal = 0;
    motorFVal = 0;
  }

  // Прямые каналы C/D останавливаются независимо от состояния I2C.
  motorCVal = 0;
  motorDVal = 0;
  setDCBridge(TB_AIN1, TB_AIN2, LEDC_CH_C, 0);
  setDCBridge(TB_BIN1, TB_BIN2, LEDC_CH_D, 0);

  applySteer(0);
  updateDriverStandby();
}
