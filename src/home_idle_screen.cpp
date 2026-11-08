#include "home_idle_screen.h"
#include "hardware_settings.h"
#include "display_logic.h"
#include "main.h"
#include "voltage_sensor.h"
#include "frame_mirror.h"
#include <string.h>
#include <stdio.h>

namespace {

// Деления (горящие/негорящие чёрточки) заменены одной окружностью, растущей в диаметре —
// прямое требование пользователя 2026-11-09. Не закрашенная (не drawDisc()) специально:
// заполненная точка такого диаметра перекрыла бы цифру значения внутри (см. вызовы ниже,
// обе рисуются вокруг одного и того же центра) — контур же оставляет цифру читаемой
//
// absValue/maxValue -> значение, линейно растянутое на диапазон minOut..maxOut (округление к
// ближайшему, тот же приём, что раньше был в dbLitSteps()/litCount)
int scaledForMagnitude(int absValue, int maxValue, int minOut, int maxOut) {
  int clamped = (absValue > maxValue) ? maxValue : absValue;
  int span = maxOut - minOut;
  return minOut + (clamped * span + maxValue / 2) / maxValue;
}

// Bass/High — двусторонние (-10..+10dB): диаметр растёт с |value|, а центр окружности
// СМЕЩАЕТСЯ от centerX влево (отрицательные) или вправо (положительные) — одна лишь величина
// диаметра знак не показывает, поэтому знак передаётся смещением (прямой ответ пользователя на
// уточняющий вопрос 2026-11-09)
void drawDbDot(int centerX, int value) {
  int absValue = abs(value);
  int diameter = scaledForMagnitude(absValue, GAUGE_DB_RANGE, GAUGE_DOT_MIN_DIAMETER, GAUGE_DOT_MAX_DIAMETER);
  int offset = scaledForMagnitude(absValue, GAUGE_DB_RANGE, 0, GAUGE_DOT_MAX_OFFSET_X);
  int sign = (value > 0) - (value < 0);
  u8g2.drawCircle(centerX + sign * offset, GAUGE_DOT_CENTER_Y, diameter / 2);
}

// Volume — односторонний (0-100%): центр не смещается (знака нет), растёт только диаметр
void drawVolumeDot(int centerX, int percent) {
  int diameter = scaledForMagnitude(percent, 100, GAUGE_DOT_MIN_DIAMETER, GAUGE_DOT_MAX_DIAMETER);
  u8g2.drawCircle(centerX, GAUGE_DOT_CENTER_Y, diameter / 2);
}

// Центрирует уже отформатированный текст текущим шрифтом вокруг x (baseline — y)
void printCentered(int x, int y, const char* text) {
  u8g2.setCursor(x - u8g2.getStrWidth(text) / 2, y);
  u8g2.print(text);
}

} // namespace

void drawHomeIdleScreen(int bassValue, int highValue, int volumePercent) {
  waitForDisplayRedrawGap();
  u8g2.clearBuffer();

  bool bypassOn = settings[4] == 1;
  // Bypass включён -> Bass/High чередуют реальное значение и "OFF" — темброблок физически вне
  // тракта, статичная цифра тут была бы нечестной (см. HOME_IDLE_BYPASS_OFF_CYCLE_MS)
  bool showOff = bypassOn && ((millis() / HOME_IDLE_BYPASS_OFF_CYCLE_MS) % 2 == 1);

  // --- Строка статуса: источник (слева) / "Pathfinder" (по центру) / напряжение сети (справа) ---
  u8g2.setFont(HOME_IDLE_STATUS_FONT);
  const char* sourceName = sourceNames[constrain(settings[sourceMenuIndex()], 0, SOURCE_COUNT - 1)];
  u8g2.setCursor(HOME_IDLE_SOURCE_X, HOME_IDLE_STATUS_Y);
  u8g2.print(sourceName);

  printCentered(HOME_IDLE_PATHFINDER_CENTER_X, HOME_IDLE_STATUS_Y, "Pathfinder");

  char voltageText[8];
  snprintf(voltageText, sizeof(voltageText), "%dV", cachedMainsVoltage());
  u8g2.setCursor(HOME_IDLE_VOLTAGE_RIGHT_X - u8g2.getStrWidth(voltageText), HOME_IDLE_STATUS_Y);
  u8g2.print(voltageText);

  u8g2.drawHLine(2, HOME_IDLE_HAIRLINE_Y, 124);

  // --- Единицы измерения — одной строкой НАД шкалами (не под каждым числом — см. правку
  // пользователя 2026-11-08: "сами единицы измерения... все на одной линии находятся сверху") ---
  u8g2.setFont(HOME_IDLE_UNIT_FONT);
  printCentered(HOME_IDLE_BASS_UNIT_X, HOME_IDLE_UNIT_Y, "dB");
  printCentered(HOME_IDLE_VOLUME_UNIT_X, HOME_IDLE_UNIT_Y, "%");
  printCentered(HOME_IDLE_HIGH_UNIT_X, HOME_IDLE_UNIT_Y, "dB");

  // --- Сами индикаторы (растущие окружности, см. drawDbDot()/drawVolumeDot() выше) ---
  drawDbDot(HOME_IDLE_BASS_VALUE_X, bassValue);
  drawVolumeDot(HOME_IDLE_VOLUME_VALUE_X, volumePercent);
  drawDbDot(HOME_IDLE_HIGH_VALUE_X, highValue);

  // --- Число/OFF ВНУТРИ каждой дуги (не под ней) ---
  char bassText[5];
  strcpy(bassText, showOff ? "OFF" : "");
  if (!showOff) {
    snprintf(bassText, sizeof(bassText), "%d", bassValue);
  }
  u8g2.setFont(HOME_IDLE_VALUE_FONT);
  printCentered(HOME_IDLE_BASS_VALUE_X, HOME_IDLE_GAUGE_VALUE_Y, bassText);

  char highText[5];
  if (showOff) {
    strcpy(highText, "OFF");
  } else {
    snprintf(highText, sizeof(highText), "%d", highValue);
  }
  printCentered(HOME_IDLE_HIGH_VALUE_X, HOME_IDLE_GAUGE_VALUE_Y, highText);

  char volumeText[5];
  snprintf(volumeText, sizeof(volumeText), "%d", volumePercent);
  u8g2.setFont(HOME_IDLE_VALUE_FONT); // Тот же шрифт, что у Bass/High — см. hardware_settings.h
  printCentered(HOME_IDLE_VOLUME_VALUE_X, HOME_IDLE_GAUGE_VALUE_Y, volumeText);

  // Отдельной надписи "BYPASS" на этом экране больше нет (прямое требование пользователя
  // 2026-11-09) — состояние уже и так понятно по цвету центра колец Bass/High (красный вместо
  // зелёного) и мини-анимации мигания (см. applyBypassState()/triggerBypassAnim()), плюс
  // чередование числа и "OFF" прямо здесь (bypassOn/showOff выше остаются нужны именно для этого)

  frameMirrorRequestSend(FRAME_MIRROR_ICON_NONE, FRAME_MIRROR_SCREEN_OTHER);
  u8g2.sendBuffer();
}

namespace {
// Сентинел вместо INT32_MIN — int на AVR 16-битный, см. аналогичный приём у
// knobOverlayLastDrawnValue в main.cpp
const int kNotDrawnYet = -32000;
int lastDrawnBass = kNotDrawnYet;
int lastDrawnHigh = kNotDrawnYet;
int lastDrawnVolume = kNotDrawnYet;
bool lastDrawnShowOff = false;
bool lastDrawnBypassOn = false;
} // namespace

void homeIdleResetLiveCache() {
  lastDrawnBass = kNotDrawnYet;
  lastDrawnHigh = kNotDrawnYet;
  lastDrawnVolume = kNotDrawnYet;
  lastDrawnShowOff = false;
  lastDrawnBypassOn = false;
}

void homeIdleUpdateLive(int bassValue, int highValue, int volumePercent) {
  bool bypassOn = settings[4] == 1;
  bool showOff = bypassOn && ((millis() / HOME_IDLE_BYPASS_OFF_CYCLE_MS) % 2 == 1);
  if (bassValue == lastDrawnBass && highValue == lastDrawnHigh && volumePercent == lastDrawnVolume
      && showOff == lastDrawnShowOff && bypassOn == lastDrawnBypassOn) {
    return; // Ничего, что видно на экране, не изменилось — не дёргаем SPI зря
  }
  lastDrawnBass = bassValue;
  lastDrawnHigh = highValue;
  lastDrawnVolume = volumePercent;
  lastDrawnShowOff = showOff;
  lastDrawnBypassOn = bypassOn;
  drawHomeIdleScreen(bassValue, highValue, volumePercent);
}
