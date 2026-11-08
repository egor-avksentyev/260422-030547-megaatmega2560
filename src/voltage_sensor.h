#pragma once

// ============================================================================
// voltage_sensor.h — напряжение сети (модуль трансформатор+LM358, см. VOLTAGE_SENSOR_PIN
// в hardware_settings.h), обслуживает пункт меню "Info".
// ============================================================================

// Усреднённый analogRead() + интерполяция по mainsVoltageCalRaw[]/mainsVoltageCalValue[]
// (см. potRawToPercent() в motor_position.cpp — переиспользуется как есть). rawOut — сырое
// значение ADC, если нужно для калибровки/отладки через Serial. Блокирует ~40мс (400
// analogRead(), см. .cpp) — каждый вызов также обновляет кэш для cachedMainsVoltage() ниже
int readMainsVoltage(int* rawOut = nullptr);

// Последнее значение, посчитанное readMainsVoltage() (0 — до самого первого вызова, см.
// main.cpp setup()/loop()) — НЕ запускает новый замер, просто отдаёт то, что уже посчитано
// существующими периодическими вызовами (drawInfoScreen()/esp32LinkSendSensors() в main.cpp).
// Для Home-idle screen (home_idle_screen.cpp) — показывать напряжение в строке статуса на
// каждый живой тик (~100мс), не добавляя собственный блокирующий замер
int cachedMainsVoltage();
