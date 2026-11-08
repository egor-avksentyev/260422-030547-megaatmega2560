#include "on_off_logic.h"
#include "hardware_settings.h"
#include "main.h"
#include "display_logic.h"
#include "neopixel.h"
#include "relay.h"
#include "motor_driver_logic.h"
#include "motor_position.h"
#include "animation_logic.h"
#include "animations/boot_animation.h"
#include "esp32_link.h"
#include <EEPROM.h>

bool powerOff = false; // Флаг для состояния питания

// --- Долговременная память положения Bass/High (EEPROM) ---
// Сохраняется при КАЖДОМ выключении питания (независимо от Bypass — переключение Bypass
// больше не двигает Bass/High физически, см. triggerBypassAnim() в animation_logic.cpp),
// восстанавливается при следующем включении (см. powerOnDevices()).
struct SavedBassHighPosition {
  uint16_t magic; // Отличает "данные есть" от чистой/незаписанной EEPROM — иначе неинициализированные 0xFF читались бы как случайное валидное положение
  int bassRaw;
  int highRaw;
};
#define SAVED_POSITION_MAGIC 0xB055

void saveBassHighPositionOnShutdown() {
  int bassRaw, highRaw;
  readBassPotPercent(&bassRaw);
  readHighPotPercent(&highRaw);
  SavedBassHighPosition data = {SAVED_POSITION_MAGIC, bassRaw, highRaw};
  EEPROM.put(EEPROM_BASS_HIGH_POSITION_ADDR, data); // Побайтно сравнивает с уже записанным и не трогает EEPROM, если ничего не изменилось
}

static bool loadSavedBassHighPosition(int* bassRawOut, int* highRawOut) {
  SavedBassHighPosition data;
  EEPROM.get(EEPROM_BASS_HIGH_POSITION_ADDR, data);
  if (data.magic != SAVED_POSITION_MAGIC) {
    return false;
  }
  *bassRawOut = data.bassRaw;
  *highRawOut = data.highRaw;
  return true;
}

// --- Долговременная память состояния Bypass (EEPROM) ---
// В отличие от положения Bass/High, сохраняется ПРИ КАЖДОМ выключении (не только когда
// Bypass выключен) — восстанавливается при следующем включении вместо того, чтобы всегда
// сбрасываться в "выключено"
struct SavedBypassState {
  uint16_t magic;
  uint8_t bypassOn;
};
#define SAVED_BYPASS_MAGIC 0xB1A5

void saveBypassStateOnShutdown() {
  SavedBypassState data = {SAVED_BYPASS_MAGIC, (uint8_t)(settings[4] != 0 ? 1 : 0)};
  EEPROM.put(EEPROM_BYPASS_STATE_ADDR, data);
}

// false (то есть Bypass выключен) для самого первого включения, пока в EEPROM ничего не записано
static bool loadSavedBypassState() {
  SavedBypassState data;
  EEPROM.get(EEPROM_BYPASS_STATE_ADDR, data);
  return (data.magic == SAVED_BYPASS_MAGIC) && (data.bypassOn != 0);
}

// --- Долговременная память настроек Dimmer/Color (EEPROM) ---
// В отличие от двух блоков выше, эти три значения пишутся сразу при КАЖДОМ изменении (см.
// saveSettings() в main.cpp), а не только при выключении питания — EEPROM.put сам сравнивает
// побайтно и не трогает физическую ячейку, если значение не изменилось, так что частые
// вызовы не изнашивают память сильнее, чем реальные изменения настройки
struct SavedDimmerColorSettings {
  uint16_t magic;
  uint8_t ringDimmerPercent;
  uint8_t displayBrightnessPercent;
  uint8_t ringColorIndex;
};
#define SAVED_DIMMER_COLOR_MAGIC 0xD1C0

void saveDimmerColorSettings() {
  SavedDimmerColorSettings data = {
    SAVED_DIMMER_COLOR_MAGIC,
    (uint8_t)settings[dimmerMenuIndex()],
    (uint8_t)displayBrightness,
    (uint8_t)settings[colorMenuIndex()]
  };
  EEPROM.put(EEPROM_DIMMER_COLOR_ADDR, data);
}

// Не трогает settings[]/displayBrightness, если в EEPROM ничего не записано (magic не
// совпал) — остаются значения по умолчанию, заданные в main.cpp
void loadDimmerColorSettings() {
  SavedDimmerColorSettings data;
  EEPROM.get(EEPROM_DIMMER_COLOR_ADDR, data);
  if (data.magic != SAVED_DIMMER_COLOR_MAGIC) {
    return;
  }
  settings[dimmerMenuIndex()] = data.ringDimmerPercent;
  displayBrightness = data.displayBrightnessPercent;
  settings[colorMenuIndex()] = data.ringColorIndex;
}

// --- Долговременная память выбранного источника (Source, EEPROM) ---
// Как Bypass выше — сохраняется ТОЛЬКО при выключении питания (не на каждое изменение,
// в отличие от Dimmer/Color, см. saveDimmerColorSettings()), восстанавливается при
// следующем включении (см. powerOnDevices())
struct SavedSourceState {
  uint16_t magic;
  uint8_t sourceIndex;
};
#define SAVED_SOURCE_MAGIC 0x50A5

void saveSourceStateOnShutdown() {
  SavedSourceState data = {SAVED_SOURCE_MAGIC, (uint8_t)settings[sourceMenuIndex()]};
  EEPROM.put(EEPROM_SOURCE_STATE_ADDR, data);
}

// Ограничивает возвращаемый индекс текущим SOURCE_COUNT — если прошивку с бОльшим числом
// источников когда-нибудь заменят на версию с меньшим, старое сохранённое значение не
// должно уйти за пределы sourceNames[]/реле
static bool loadSavedSourceState(int* sourceIndexOut) {
  SavedSourceState data;
  EEPROM.get(EEPROM_SOURCE_STATE_ADDR, data);
  if (data.magic != SAVED_SOURCE_MAGIC) {
    return false;
  }
  *sourceIndexOut = constrain(data.sourceIndex, 0, SOURCE_COUNT - 1);
  return true;
}

// --- Долговременная память состояния VU Meter (EEPROM) ---
// Как Source выше — сохраняется ТОЛЬКО при выключении питания, восстанавливается при
// следующем включении (см. powerOnDevices())
struct SavedVuMeterState {
  uint16_t magic;
  uint8_t vuMeterOn;
};
#define SAVED_VU_METER_MAGIC 0x7EE7

void saveVuMeterStateOnShutdown() {
  SavedVuMeterState data = {SAVED_VU_METER_MAGIC, (uint8_t)(settings[vuMeterMenuIndex()] != 0 ? 1 : 0)};
  EEPROM.put(EEPROM_VU_METER_STATE_ADDR, data);
}

// true (включено) для самого первого включения, пока в EEPROM ничего не записано —
// сохраняет прежнее поведение "VU Meter включён по умолчанию" (в отличие от Bypass,
// который по умолчанию выключен)
static bool loadSavedVuMeterState() {
  SavedVuMeterState data;
  EEPROM.get(EEPROM_VU_METER_STATE_ADDR, data);
  if (data.magic != SAVED_VU_METER_MAGIC) {
    return true;
  }
  return data.vuMeterOn != 0;
}

// --- Долговременная память выбранного EQ-пресета (EEPROM) ---
// В отличие от Source/Bypass/VU Meter выше, тут два поля: индекс пресета и флаг "активен ли
// он ещё". Если пользователь применил пресет, а потом вручную поправил Bass или High —
// isEqSelectionActive() (motor_driver_logic.cpp) вернёт false, и eqActive пишется как 0:
// при следующем включении приоритет получит сырое положение Bass/High (см.
// saveBassHighPositionOnShutdown()/loadSavedBassHighPosition() выше), а не пресет, который
// физически уже не описывает ручки. Сам индекс пишется всегда — чтобы курсор списка EQ на
// экране остался там же, даже если пресет сейчас не "активен"
struct SavedEqState {
  uint16_t magic;
  uint8_t eqIndex;
  uint8_t eqActive;
};
#define SAVED_EQ_MAGIC 0xE9A0

void saveEqStateOnShutdown() {
  SavedEqState data = {SAVED_EQ_MAGIC, (uint8_t)settings[eqMenuIndex()], (uint8_t)(isEqSelectionActive() ? 1 : 0)};
  EEPROM.put(EEPROM_EQ_STATE_ADDR, data);
}

static bool loadSavedEqState(int* eqIndexOut, bool* eqActiveOut) {
  SavedEqState data;
  EEPROM.get(EEPROM_EQ_STATE_ADDR, data);
  if (data.magic != SAVED_EQ_MAGIC) {
    return false;
  }
  *eqIndexOut = constrain(data.eqIndex, 0, EQ_COUNT - 1);
  *eqActiveOut = data.eqActive != 0;
  return true;
}

// --- Долговременная память состояния реле Streamer (EEPROM) ---
// Как Source/VU Meter выше — сохраняется ТОЛЬКО при выключении питания, восстанавливается
// при следующем включении (см. powerOnDevices()). Раньше Streamer был частью
// SavedSourceState (4-й вариант Source) — теперь независимое реле, свой собственный слот
struct SavedStreamerState {
  uint16_t magic;
  uint8_t streamerOn;
};
#define SAVED_STREAMER_MAGIC 0x57EA

void saveStreamerStateOnShutdown() {
  // НЕ streamerRelayOn напрямую — если выключить питание прямо во время воспроизведения, это
  // поле временно поднято автоматикой (см. streamerPersistentPreference() в main.h за
  // подробным объяснением), а не отражает настоящую пользовательскую настройку. Раньше
  // сохранялось именно оно — из-за этого реле включалось при каждом следующем включении
  // питания независимо от того, играет ли что-то на самом деле в этот момент
  SavedStreamerState data = {SAVED_STREAMER_MAGIC, (uint8_t)(streamerPersistentPreference() ? 1 : 0)};
  EEPROM.put(EEPROM_STREAMER_STATE_ADDR, data);
}

// false (выключено) для самого первого включения, пока в EEPROM ничего не записано —
// тот же принцип по умолчанию, что у Bypass
static bool loadSavedStreamerState() {
  SavedStreamerState data;
  EEPROM.get(EEPROM_STREAMER_STATE_ADDR, data);
  return (data.magic == SAVED_STREAMER_MAGIC) && (data.streamerOn != 0);
}

void powerOffScreen() {
  playBootAnimation();
}

void powerOnScreen() {
  playBootAnimation();
}

void powerOffDevices() {
  // Принудительно выходим из режима настроек — иначе если выключили питание, пока был
  // открыт экран Bass/High/Volume, main.cpp продолжает каждые 200мс перерисовывать
  // кольцо этого пункта (тот блок не проверяет powerOff) и оно зажигается заново
  inSettingsMode = false;
  resetCursor();
  nowPlayingActive = false; // На случай выключения прямо во время показа/визита в меню с Now Playing
  nowPlayingMenuVisitActive = false;
  homeIdleActive = false; // На случай выключения прямо во время показа экрана простоя (main.h)

  pinMode(LED_BASS_PIN, OUTPUT);
  pinMode(LED_HIGH_PIN, OUTPUT);
  pinMode(LED_VOLUME_PIN, OUTPUT);

  // Явно размыкаем все реле (LOW = выключено при активной по HIGH логике)
  pinMode(RELAY_PIN_STANDBY, OUTPUT);
  pinMode(RELAY_PIN_VU_METER, OUTPUT);
  pinMode(RELAY_PIN_LED, OUTPUT);
  pinMode(RELAY_PIN_MUTE, OUTPUT);
  digitalWrite(RELAY_PIN_STANDBY, LOW);
  digitalWrite(RELAY_PIN_VU_METER, LOW);
  digitalWrite(RELAY_PIN_LED, LOW);
  digitalWrite(RELAY_PIN_MUTE, LOW);
  digitalWrite(SOURCE_RELAY_1_PIN, LOW); // Гасим все реле источников — взаимоисключающий выбор на паузе
  digitalWrite(SOURCE_RELAY_2_PIN, LOW);
  digitalWrite(SOURCE_RELAY_3_PIN, LOW);
  digitalWrite(STREAMER_RELAY_PIN, LOW); // Независимое реле Streamer — тоже гасим при выключении
  digitalWrite(BYPASS_LED_PIN, LOW); // Гасим индикатор Bypass вместе со всем остальным
  bypassAnimMode = 0; // Прерываем анимацию колец, если она была активна на момент выключения

  stopAllMotors();
  cancelBassRecenter(); // Не продолжать автовозврат (к 0dB/сохранённому положению/целевой громкости) после включения питания заново
  cancelHighRecenter();
  cancelVolumeSeek();
  delay(100); // Небольшая задержка для гарантированного отключения
  u8g2.setPowerSave(1); // Выключаем дисплей

  volumeRing.clear(); // Гасим кольца Volume/Bass/High
  volumeRing.show();
  bassRing.clear();
  bassRing.show();
  highRing.clear();
  highRing.show();

  // Светодиоды Bass/High/Volume — специально ПОСЛЕДНИЕ, кто гаснет, а не вместе со всем
  // остальным выше. К этому моменту реле/кольца/дисплей уже выключены — то есть система
  // визуально "полностью потухла", и только после этого, с задержкой
  // MENU_LED_SHUTDOWN_DELAY_MS, гаснут и они
  delay(MENU_LED_SHUTDOWN_DELAY_MS);
  digitalWrite(LED_BASS_PIN, LOW);
  digitalWrite(LED_HIGH_PIN, LOW);
  digitalWrite(LED_VOLUME_PIN, LOW);
}

void powerOnDevices() {
  // Единая точка для обеих копий (IR_POWER в remote_control.cpp и case 'P' в esp32_link.cpp
  // зовут именно эту функцию) — не нужно дублировать отправку, в отличие от esp32LinkSendPower(false)
  // в самих copies выключения (см. esp32_link.h за объяснением, почему тот шлётся раньше)
  esp32LinkSendPower(true);

  // Сброс фронт-детектора Now Playing (main.cpp) — ДО всего остального, чтобы уже на первой
  // же итерации updateNowPlaying() после включения честно увидеть восходящий фронт "не играло ->
  // играет", даже если PLAY:1 от ESP32 придёт очень быстро (см. resetNowPlayingEdgeState())
  resetNowPlayingEdgeState();
  // Само включение — уже активность: таймер простоя Home-idle стартует заново, а не с
  // устаревшего значения (homeIdleActive тут и так уже false, пока ждали включения — см.
  // touchUserActivityAndWake() в main.h)
  touchUserActivityAndWake();

  // Включение всех подключенных устройств
  u8g2.setPowerSave(0); // Включаем дисплей
  powerOnScreen(); // Отображаем "POWER ON"
  pinMode(LED_BASS_PIN, OUTPUT);
  pinMode(LED_HIGH_PIN, OUTPUT);
  pinMode(LED_VOLUME_PIN, OUTPUT);
  digitalWrite(LED_BASS_PIN, HIGH);
  digitalWrite(LED_HIGH_PIN, HIGH);
  digitalWrite(LED_VOLUME_PIN, HIGH);

  pinMode(RELAY_PIN_STANDBY, OUTPUT);
  pinMode(RELAY_PIN_VU_METER, OUTPUT);
  pinMode(RELAY_PIN_LED, OUTPUT);
  pinMode(RELAY_PIN_MUTE, OUTPUT);
  digitalWrite(RELAY_PIN_STANDBY, HIGH); // Включаем Standby
  digitalWrite(RELAY_PIN_MUTE, LOW); // Оставляем Mute выключенным

  settings[vuMeterMenuIndex()] = loadSavedVuMeterState() ? 1 : 0; // Восстанавливаем VU Meter, как было перед выключением
  digitalWrite(RELAY_PIN_VU_METER, settings[vuMeterMenuIndex()] == 1 ? HIGH : LOW);

  settings[4] = loadSavedBypassState() ? 1 : 0; // Восстанавливаем Bypass, как было перед выключением
  applyBypassState(); // Синхронизирует и реле, и индикаторный светодиод

  int savedSourceIndex;
  if (loadSavedSourceState(&savedSourceIndex)) {
    settings[sourceMenuIndex()] = savedSourceIndex; // Переживает настоящее отключение питания (не только Standby)
  }
  applySourceSelection();

  streamerRelayOn = loadSavedStreamerState(); // Восстанавливаем реле Streamer, как было перед выключением
  applyStreamerRelay();

  if (settings[4] == 1) {
    // Bypass восстановлен включённым — центр колец Bass/High должен быть красным (как при
    // живом включении Bypass через triggerBypassAnim()), а не обычным зелёным нулевым цветом.
    // Ставим режим 2 напрямую (не через triggerBypassAnim()) — тот ещё и запросил бы
    // автовозврат к 0dB, что перезаписало бы восстановление Bass/High из EEPROM ниже
    bypassAnimMode = 2;
    bypassAnimStart = millis();
  }

  // Volume всегда стартует с фиксированного значения (независимо от Bypass/EEPROM)
  requestVolumeSeek(VOLUME_POWERON_TARGET_PERCENT);

  // Bass/High восстанавливаются одним из двух способов, в зависимости от того, что было
  // последним перед выключением — выбор EQ-пресета или ручная правка (см. saveEqStateOnShutdown()):
  // если пресет ещё "активен" (isEqSelectionActive() было true на момент выключения) —
  // приоритет у него, иначе — у сырого сохранённого положения потенциометров. Курсор списка
  // EQ (settings[eqMenuIndex()]) восстанавливается в любом случае, даже если сам пресет
  // сейчас не "активен" — просто без повторного применения к моторам
  int savedEqIndex;
  bool savedEqActive;
  bool eqRestored = loadSavedEqState(&savedEqIndex, &savedEqActive);
  if (eqRestored) {
    settings[eqMenuIndex()] = savedEqIndex;
  }
  if (eqRestored && savedEqActive) {
    applyEqPreset(savedEqIndex);
  } else {
    int savedBassRaw, savedHighRaw;
    if (loadSavedBassHighPosition(&savedBassRaw, &savedHighRaw)) {
      requestBassSeek(savedBassRaw);
      requestHighSeek(savedHighRaw);
    }
  }

  // Первое, что видно после "POWER ON" — сразу Home-idle, не карусель (прямое требование
  // пользователя 2026-11-09) — тот же путь входа, что и у обычного срабатывания по таймеру
  // простоя (main.cpp, loop())
  enterHomeIdle();
}
