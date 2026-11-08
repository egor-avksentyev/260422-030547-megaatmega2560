#pragma once

// ============================================================================
// home_idle_screen.h — экран простоя (см. HOME_IDLE_TIMEOUT_MS в hardware_settings.h и
// touchUserActivity()/exitHomeIdleToMenu() в main.h): Bass/High/Volume круговыми делениями (как у
// NeoPixel-колец, но на OLED), строка статуса (источник/"Pathfinder"/напряжение) и индикатор
// Bypass. Редрав — только когда что-то реально изменилось (см. homeIdleUpdateLive() в .cpp),
// без собственного постоянного таймера перерисовки.
// ============================================================================

// Полная перерисовка — вызывать при первом показе экрана (main.cpp, loop()) и из
// homeIdleUpdateLive() ниже, когда что-то изменилось. bassPercent/highPercent — уже в дБ (см.
// readBassPotPercent()/readHighPotPercent()), volumePercent — в % (0-100)
void drawHomeIdleScreen(int bassValue, int highValue, int volumePercent);

// Вызывать из loop() (main.cpp) на каждом тике опроса потенциометров (RING_UPDATE_INTERVAL_MS),
// ПОКА homeIdleActive — переиспользует уже прочитанные bassPercent/highPercent/volumePercent
// (не делает собственных analogRead()). Сама решает, изменилось ли что-то (включая
// Bypass-ON мигание OFF/цифра) и достаточно ли сервисного времени после последней полной
// передачи на дисплей (см. DISPLAY_REDRAW_MIN_GAP_MS) — если нет, просто ничего не делает
void homeIdleUpdateLive(int bassValue, int highValue, int volumePercent);

// Форсирует перерисовку на следующем вызове homeIdleUpdateLive(), даже если значения не
// менялись — вызывать при самом входе в Home-idle (main.cpp), чтобы кэш "последнего
// нарисованного" не совпал случайно с текущими значениями и не съел самую первую отрисовку
void homeIdleResetLiveCache();
