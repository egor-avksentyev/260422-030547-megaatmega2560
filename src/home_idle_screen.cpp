#include "home_idle_screen.h"
#include "hardware_settings.h"
#include "display_logic.h"
#include "main.h"
#include "voltage_sensor.h"
#include "frame_mirror.h"
#include <string.h>
#include <stdio.h>

namespace {

// Одно деление — маленькая точка (не горит) или кружок покрупнее (горит). Монохромный экран:
// "горит/не горит" только через размер, никогда через яркость/цвет. Раньше это была чёрточка
// переменной длины — пользователь прямо поправил 2026-11-09: та же дуговая шкала из отдельных
// делений, что и раньше, просто каждое деление теперь кружок, а не линия
void drawGaugeTick(int x, int y, bool lit) {
  u8g2.drawDisc(x, y, (lit ? GAUGE_TICK_LIT_DIAMETER : GAUGE_TICK_UNLIT_DIAMETER) / 2);
}

// Сколько делений (0..GAUGE_DB_STEPS) горит в сторону текущего знака value — округление к
// ближайшему, не усечение, чтобы деление "честно" загоралось на середине своего шага
int dbLitSteps(int value) {
  int absValue = abs(value);
  int steps = (absValue * GAUGE_DB_STEPS + GAUGE_DB_RANGE / 2) / GAUGE_DB_RANGE;
  return (steps > GAUGE_DB_STEPS) ? GAUGE_DB_STEPS : steps;
}

// Bass/High — двусторонняя дуга (9 делений, центр = 0dB), заливка от центра в сторону знака
// value — тот же принцип, что у renderDbRing() на NeoPixel-кольце (neopixel.cpp), просто на OLED
void drawDbGauge(const uint8_t ticks[9][2], int value) {
  int steps = dbLitSteps(value);
  int sign = (value > 0) - (value < 0);
  for (int i = 0; i < 9; i++) {
    int offset = i - GAUGE_DB_STEPS; // -4..+4
    bool lit;
    if (offset == 0) {
      lit = true; // 0dB — всегда горит, опорная точка
    } else if (sign > 0) {
      lit = (offset > 0) && (offset <= steps);
    } else if (sign < 0) {
      lit = (offset < 0) && (-offset <= steps);
    } else {
      lit = false;
    }
    drawGaugeTick(ticks[i][0], ticks[i][1], lit);
  }
}

// Volume — одностороняя дуга (16 делений), заливка от начала шкалы (нижний левый разрыв) —
// тот же принцип, что у updateVolumeRing() на NeoPixel-кольце, просто делений больше (пиксели
// экрана, не отдельные светодиоды)
void drawVolumeGauge(int percent) {
  int litCount = (percent * VOLUME_GAUGE_TICK_COUNT + 50) / 100;
  if (litCount > VOLUME_GAUGE_TICK_COUNT) litCount = VOLUME_GAUGE_TICK_COUNT;
  if (litCount < 0) litCount = 0;
  for (int i = 0; i < VOLUME_GAUGE_TICK_COUNT; i++) {
    drawGaugeTick(volumeGaugeTicks[i][0], volumeGaugeTicks[i][1], i < litCount);
  }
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

  printCentered(HOME_IDLE_PATHFINDER_CENTER_X, HOME_IDLE_PATHFINDER_Y, "Pathfinder");

  char voltageText[8];
  snprintf(voltageText, sizeof(voltageText), "%dV", cachedMainsVoltage());
  u8g2.setCursor(HOME_IDLE_VOLTAGE_RIGHT_X - u8g2.getStrWidth(voltageText), HOME_IDLE_STATUS_Y);
  u8g2.print(voltageText);

  // --- Единицы измерения — одной строкой НАД шкалами (не под каждым числом — см. правку
  // пользователя 2026-11-08: "сами единицы измерения... все на одной линии находятся сверху") ---
  u8g2.setFont(HOME_IDLE_UNIT_FONT);
  printCentered(HOME_IDLE_BASS_UNIT_X, HOME_IDLE_UNIT_Y, "dB");
  printCentered(HOME_IDLE_VOLUME_UNIT_X, HOME_IDLE_UNIT_Y, "%");
  printCentered(HOME_IDLE_HIGH_UNIT_X, HOME_IDLE_UNIT_Y, "dB");

  // --- Сами дуги (деления-кружки, см. drawDbGauge()/drawVolumeGauge() выше) ---
  drawDbGauge(bassGaugeTicks, bassValue);
  drawVolumeGauge(volumePercent);
  drawDbGauge(highGaugeTicks, highValue);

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
int lastDrawnSource = kNotDrawnYet;
} // namespace

void homeIdleResetLiveCache() {
  lastDrawnBass = kNotDrawnYet;
  lastDrawnHigh = kNotDrawnYet;
  lastDrawnVolume = kNotDrawnYet;
  lastDrawnShowOff = false;
  lastDrawnBypassOn = false;
  lastDrawnSource = kNotDrawnYet;
}

void homeIdleUpdateLive(int bassValue, int highValue, int volumePercent) {
  bool bypassOn = settings[4] == 1;
  bool showOff = bypassOn && ((millis() / HOME_IDLE_BYPASS_OFF_CYCLE_MS) % 2 == 1);
  // Источник (settings[sourceMenuIndex()]) не меняется от вращения ручек — раньше не входил в
  // этот dirty-check вообще, из-за чего смена Source голосом (CMD:O, settings[] меняется
  // напрямую, не через физическое вращение) молча игнорировалась: Bass/High/Volume/Bypass не
  // менялись, функция считала "на экране ничего не изменилось" и пропускала перерисовку, хотя
  // drawHomeIdleScreen() сам по себе рисует источник правильно (живая жалоба 2026-12-20)
  int sourceIdx = constrain(settings[sourceMenuIndex()], 0, SOURCE_COUNT - 1);
  if (bassValue == lastDrawnBass && highValue == lastDrawnHigh && volumePercent == lastDrawnVolume
      && showOff == lastDrawnShowOff && bypassOn == lastDrawnBypassOn && sourceIdx == lastDrawnSource) {
    return; // Ничего, что видно на экране, не изменилось — не дёргаем SPI зря
  }
  lastDrawnBass = bassValue;
  lastDrawnHigh = highValue;
  lastDrawnVolume = volumePercent;
  lastDrawnShowOff = showOff;
  lastDrawnBypassOn = bypassOn;
  lastDrawnSource = sourceIdx;
  drawHomeIdleScreen(bassValue, highValue, volumePercent);
}
