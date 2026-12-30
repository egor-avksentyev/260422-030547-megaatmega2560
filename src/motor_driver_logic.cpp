#include "motor_driver_logic.h"
#include "hardware_settings.h"
#include "motor_position.h"
#include "main.h"
#include "neopixel.h"
#include "animation_logic.h"

// Смотри MOTOR_REVERSE_BRAKE_MS (hardware_settings.h) за причиной паузы при развороте.
// motorControl() обслуживает два разных мотора (Bass/High) через один и тот же код — по
// одной ячейке "последнее направление" на каждый физический pinPWM (естественный ключ,
// уникальный для каждого мотора), с линейным поиском по маленькому статическому массиву
static void bracePwmReversal(byte pinIN, byte pinPWM, int newSign) {
  static byte trackedPin[2] = {0, 0};
  static int trackedSign[2] = {0, 0};
  static byte trackedCount = 0;

  int slot = -1;
  for (byte i = 0; i < trackedCount; i++) {
    if (trackedPin[i] == pinPWM) {
      slot = i;
      break;
    }
  }
  if (slot < 0 && trackedCount < 2) {
    slot = trackedCount++;
    trackedPin[slot] = pinPWM;
    trackedSign[slot] = 0;
  }
  if (slot >= 0) {
    if (trackedSign[slot] != 0 && newSign != 0 && trackedSign[slot] != newSign) {
      digitalWrite(pinIN, LOW);
      digitalWrite(pinPWM, LOW);
      delay(MOTOR_REVERSE_BRAKE_MS);
    }
    trackedSign[slot] = newSign;
  }
}

void motorControl(int val, byte pinIN, byte pinPWM) {
  val = map(val, -50, 50, -255, 255);
  bracePwmReversal(pinIN, pinPWM, val > 0 ? 1 : (val < 0 ? -1 : 0));

  if (val > 0) {  // Вперёд
    analogWrite(pinPWM, val);
    digitalWrite(pinIN, LOW);
  } else if (val < 0) {  // Назад
    analogWrite(pinPWM, 255 + val);
    digitalWrite(pinIN, HIGH);
  } else {  // Стоп
    digitalWrite(pinIN, LOW);
    digitalWrite(pinPWM, LOW);
  }
}

void motorControl2(int val, byte pinIN1, byte pinIN2, byte pinPWM1, byte pinPWM2) {
  val = map(val, -50, 50, -255, 255);

  // Только Volume использует этот интерфейс (единственный вызов на паре pinPWM1/pinPWM2) —
  // одной статической переменной достаточно, в отличие от motorControl() выше
  static int lastSign = 0;
  int newSign = val > 0 ? 1 : (val < 0 ? -1 : 0);
  if (lastSign != 0 && newSign != 0 && lastSign != newSign) {
    analogWrite(pinPWM1, 0);
    analogWrite(pinPWM2, 0);
    digitalWrite(pinIN1, LOW);
    digitalWrite(pinIN2, LOW);
    delay(MOTOR_REVERSE_BRAKE_MS);
  }
  lastSign = newSign;

  if (val > 0) {  // Вперёд
    analogWrite(pinPWM1, val);
    analogWrite(pinPWM2, 0);
    digitalWrite(pinIN1, HIGH);
    digitalWrite(pinIN2, LOW);
  } else if (val < 0) {  // Назад
    analogWrite(pinPWM1, 0);
    analogWrite(pinPWM2, -val);
    digitalWrite(pinIN1, LOW);
    digitalWrite(pinIN2, HIGH);
  } else {  // Стоп
    analogWrite(pinPWM1, 0);
    analogWrite(pinPWM2, 0);
    digitalWrite(pinIN1, LOW);
    digitalWrite(pinIN2, LOW);
  }
}

void stopAllMotors() {
  motorControl(0, MOTOR1_IN, MOTOR1_PWM);
  motorControl(0, MOTOR2_IN, MOTOR2_PWM);
  motorControl2(0, MOTOR3_IN1, MOTOR3_IN2, MOTOR3_PWM1, MOTOR3_PWM2);
}

static bool bassSeeking = false;
static int bassSeekTargetRaw = 0;
static bool highSeeking = false;
static int highSeekTargetRaw = 0;
static bool volumeSeeking = false;
static int volumeSeekTargetPercent = 0;
// Отражает, соответствует ли текущее физическое положение Bass/High последнему применённому
// EQ-пресету — сбрасывается в cancelBassRecenter()/cancelHighRecenter() (вызываются при ЛЮБОМ
// ручном вмешательстве в Bass или High), устанавливается заново в applyEqPreset()
static bool eqActive = false;

// Допуск остановки мотора для КОНКРЕТНОЙ цели автовозврата: если цель — это ноль (или
// достаточно близко к нему, чтобы экран всё равно показал бы 0dB/зелёный), используем ТОТ
// ЖЕ допуск, что даёт зелёный цвет на экране (*_POT_ZERO_SNAP_RAW, шире) — гонять мотор
// за точностью, которую экран не отображает (MOTOR_RECENTER_RAW_EPSILON, ýже), только
// заставляет его проскакивать мимо узкого окна из-за инерции мотора+редуктора и докручивать
// обратно ("то влево то вправо" — особенно заметно на восстановлении к нулю после
// включения/Bypass). Для произвольных (не нулевых) целей — например восстановленное из
// EEPROM ненулевое положение — экранного "снапа" нет, там точность MOTOR_RECENTER_RAW_EPSILON
// имеет смысл (сравниваем по raw, а не по "снапнутому" отображаемому значению — иначе
// мотор останавливался на краю широкой зоны, недокручивая несколько градусов до истинной цели)
static int recenterEpsilonFor(int targetRaw, int zeroRaw, int zeroSnapRaw) {
  if (abs(targetRaw - zeroRaw) <= zeroSnapRaw) {
    return zeroSnapRaw;
  }
  return MOTOR_RECENTER_RAW_EPSILON;
}

void requestBassSeek(int targetRaw) {
  int raw;
  readBassPotPercent(&raw);
  bassSeekTargetRaw = targetRaw;
  bassSeeking = abs(raw - targetRaw) > recenterEpsilonFor(targetRaw, bassZeroRaw(), BASS_POT_ZERO_SNAP_RAW);
}

void requestHighSeek(int targetRaw) {
  int raw;
  readHighPotPercent(&raw);
  highSeekTargetRaw = targetRaw;
  highSeeking = abs(raw - targetRaw) > recenterEpsilonFor(targetRaw, highZeroRaw(), HIGH_POT_ZERO_SNAP_RAW);
}

// Нужны, чтобы отличить физическое движение ручки РУКОЙ (см. main.cpp, knobIndicatorActiveItem)
// от движения, которое сейчас двигает сам автовозврат/EQ-seek — иначе фоновый seek после
// Bypass/питания/EQ-пресета ошибочно принимался бы за ручное вращение
bool isBassSeeking() {
  return bassSeeking;
}

bool isHighSeeking() {
  return highSeeking;
}

bool isVolumeSeeking() {
  return volumeSeeking;
}

void cancelBassRecenter() {
  bassSeeking = false;
  eqActive = false; // Ручное вмешательство в Bass — выбранный EQ-пресет больше не актуален
  // Пункт меню EQ должен визуально откатываться на "Flat" (индекс 0), раз физическое
  // положение больше не соответствует выбранному пресету (2026-12-20, жалоба live — после
  // ручной правки Bass/High экран EQ продолжал показывать старый пресет). Безопасно и при
  // выключении питания (см. единственный не-"ручной" вызов этой функции, on_off_logic.cpp
  // powerOffDevices()) — saveEqStateOnShutdown() к этому моменту уже отработал раньше
  settings[eqMenuIndex()] = 0;
}

void cancelHighRecenter() {
  highSeeking = false;
  eqActive = false; // Ручное вмешательство в High — выбранный EQ-пресет больше не актуален
  settings[eqMenuIndex()] = 0; // Симметрично cancelBassRecenter() выше
}

void updateBassHighRecenter() {
  if (bassSeeking) {
    int raw;
    readBassPotPercent(&raw);
    int epsilon = recenterEpsilonFor(bassSeekTargetRaw, bassZeroRaw(), BASS_POT_ZERO_SNAP_RAW);
    if (abs(raw - bassSeekTargetRaw) <= epsilon) {
      motorControl(0, MOTOR1_IN, MOTOR1_PWM);
      bassSeeking = false;
    } else {
      // Если крутит в обратную сторону — поменяй знак здесь
      motorControl(raw > bassSeekTargetRaw ? -MOTOR_SEEK_SPEED : MOTOR_SEEK_SPEED, MOTOR1_IN, MOTOR1_PWM);
      lastMotorInputTime = millis();
    }
  }
  if (highSeeking) {
    int raw;
    readHighPotPercent(&raw);
    int epsilon = recenterEpsilonFor(highSeekTargetRaw, highZeroRaw(), HIGH_POT_ZERO_SNAP_RAW);
    if (abs(raw - highSeekTargetRaw) <= epsilon) {
      motorControl(0, MOTOR2_IN, MOTOR2_PWM);
      highSeeking = false;
    } else {
      // Если крутит в обратную сторону — поменяй знак здесь
      motorControl(raw > highSeekTargetRaw ? -MOTOR_SEEK_SPEED : MOTOR_SEEK_SPEED, MOTOR2_IN, MOTOR2_PWM);
      lastMotorInputTime = millis();
    }
  }
}

void requestVolumeSeek(int targetPercent) {
  int percent = readVolumePotPercent();
  volumeSeekTargetPercent = targetPercent;
  volumeSeeking = abs(percent - targetPercent) > VOLUME_SEEK_EPSILON_PERCENT;
}

void cancelVolumeSeek() {
  volumeSeeking = false;
}

void updateVolumeSeek() {
  if (!volumeSeeking) {
    return;
  }
  int percent = readVolumePotPercent();
  if (abs(percent - volumeSeekTargetPercent) <= VOLUME_SEEK_EPSILON_PERCENT) {
    motorControl2(0, MOTOR3_IN1, MOTOR3_IN2, MOTOR3_PWM1, MOTOR3_PWM2);
    volumeSeeking = false;
  } else {
    // Если крутит в обратную сторону — поменяй знак здесь
    int dir = percent > volumeSeekTargetPercent ? -MOTOR_SEEK_SPEED : MOTOR_SEEK_SPEED;
    motorControl2(dir, MOTOR3_IN1, MOTOR3_IN2, MOTOR3_PWM1, MOTOR3_PWM2);
    lastMotorInputTime = millis();
  }
}

void applyEqPreset(int index) {
  index = constrain(index, 0, EQ_COUNT - 1);
  requestBassSeek(valueToRaw(eqPresets[index].bassDb, bassPotCalRaw, bassPotCalValue, bassPotCalPoints));
  requestHighSeek(valueToRaw(eqPresets[index].highDb, highPotCalRaw, highPotCalValue, highPotCalPoints));
  eqActive = true;
}

bool isEqSelectionActive() {
  return eqActive;
}

// Как и обычная перерисовка в main.cpp, уважает bypassAnimMode — если Bypass включён
// (режим 2, центр держится красным всё время, пока Bypass включён), кольца Bass/High не
// должны на секунду переключаться на обычный зелёный нулевой цвет только потому, что
// система в этот момент выключается
static void renderShutdownRings() {
  int bassPercent = readBassPotPercent();
  int highPercent = readHighPotPercent();
  if (bypassAnimMode == 0) {
    renderDbRing(bassRing, bassPercent, bassRingState);
    renderDbRing(highRing, highPercent, highRingState);
  } else {
    unsigned long elapsed = millis() - bypassAnimStart;
    if (bypassAnimMode == 1) {
      renderBypassFillAnim(bassRing, elapsed);
      renderBypassFillAnim(highRing, elapsed);
    } else {
      renderBypassBlinkAnim(bassRing, elapsed, bassPercent);
      renderBypassBlinkAnim(highRing, elapsed, highPercent);
    }
  }
  updateVolumeRing(readVolumePotPercent());
}

void seekBassHighVolumeToZeroBlocking() {
  requestBassSeek(bassZeroRaw());
  requestHighSeek(highZeroRaw());
  requestVolumeSeek(0);
  unsigned long start = millis();
  while (millis() - start < MOTOR_ZERO_TIMEOUT_MS && (bassSeeking || highSeeking || volumeSeeking)) {
    updateBassHighRecenter();
    updateVolumeSeek();
    // Кольца иначе не обновляются — этот цикл сам не даёт дойти до обычной перерисовки
    // в main.cpp, а ручки при этом реально едут в ноль
    renderShutdownRings();
    delay(5);
  }
  // Мёртвая зона низа шкалы Volume (см. VOLUME_ZERO_DEADZONE_PERCENT) — обычный seek по
  // проценту не видит разницы внутри неё и мог остановиться, ещё не доехав до истинного
  // физического нуля. Слепой доворот без сверки с потенциометром — единственный способ
  // гарантированно дойти до упора, раз обратная связь тут ничего не показывает
  if (readVolumePotPercent() <= VOLUME_ZERO_DEADZONE_PERCENT) {
    motorControl2(-MOTOR_SEEK_SPEED, MOTOR3_IN1, MOTOR3_IN2, MOTOR3_PWM1, MOTOR3_PWM2);
    unsigned long blindStart = millis();
    while (millis() - blindStart < VOLUME_ZERO_BLIND_PUSH_MS) {
      renderShutdownRings();
      delay(5);
    }
  }
  stopAllMotors(); // Предохранитель: гарантированно стоп, даже если что-то не успело доехать до таймаута
  renderShutdownRings(); // Финальный кадр — на случай если моторы остановились чуть раньше последней отрисовки выше
}
