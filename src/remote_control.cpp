#include "remote_control.h"
#include "hardware_settings.h"
#include "main.h"
#include "display_logic.h"
#include "neopixel.h"
#include "relay.h"
#include "animation_logic.h"
#include "motor_driver_logic.h"
#include "on_off_logic.h"
#include "encoder.h"
#include "animations/mute_animation.h"
#include "animations/unmute_animation.h"
#include "rc5_icu.h"
#include "esp32_link.h"

void initRemoteControl() {
  rc5IcuInit(); // Input Capture Timer4 (пин 49) — см. rc5_icu.h. Заменил IRremote/IrReceiver
  // (таймерный опрос IR_PIN=19) — тот терял кадры во время NeoPixel.show() (см. историю
  // чата/тест с параллельным rc5_icu на ветке experiment/icu-rc5-decoder: из 28 кадров
  // подряд во время работы колец IRremote потерял 3, ICU — ни одного)
}

// Один вызов rc5IcuGetFrame() с отброшенным результатом — отбрасывает "подвисший" кадр,
// накопленный ISR-ом за время блокирующего вызова (Unmute/Power-анимации ниже), чтобы
// он не был принят за новое нажатие сразу на следующей итерации loop() — тот же приём,
// что раньше был через "if (IrReceiver.decode()) IrReceiver.resume();"
static void drainPendingRc5Frame() {
  uint8_t address, command;
  bool toggle;
  rc5IcuGetFrame(address, command, toggle);
}

// Перерисовка drawArrowIndicator() (кружок+стрелка+кольцо) на КАЖДЫЙ repeat-кадр Up/Down
// (~раз в 114мс, пока держишь кнопку) была лишней — тот же экран и так обновляется отдельным
// таймером в loop() (main.cpp, "живое обновление положения ручки", каждые 200мс). Хуже того:
// updateVolumeRing()/renderDbRing() внутри дёргают NeoPixel .show(), который на AVR ненадолго
// выключает прерывания ради тайминга протокола ленты — если это окно изредка накладывалось на
// приём очередного RC5-кадра, кадр терялся, и мотор коротко останавливался (пока не придёт
// следующий кадр в пределах SLIDER_MOTOR_IDLE_TIMEOUT) — снаружи выглядело как "мотор дёрнулся
// и продолжил" при удержании Up/Down. Троттлинг ЭТОЙ перерисовки (не команды на мотор и не
// lastMotorInputTime — они обновляются всегда, без троттлинга) убирает лишние .show() без
// потери отзывчивости движения
static void throttledSliderRedraw(bool showArrowRight, bool showArrowLeft) {
  static unsigned long lastRedrawTime = 0;
  if (millis() - lastRedrawTime >= 150) {
    lastRedrawTime = millis();
    drawArrowIndicator(0, showArrowRight, showArrowLeft);
  }
}

static unsigned long lastValidIrFrameTime = 0;

unsigned long lastIrFrameTime() {
  return lastValidIrFrameTime;
}

void handleRemoteInput() {
  {
    uint8_t icuAddress, icuCommand;
    bool icuToggle;
    if (!rc5IcuGetFrame(icuAddress, icuCommand, icuToggle)) {
      return;
    }
    if (icuAddress != IR_ADDRESS) {
      // Не наш пульт: наводка (например от моторов), случайно задекодированная как
      // валидный RC5-кадр с чужим адресом — реальная кнопка всегда приходит с
      // Address=IR_ADDRESS. Само по себе не-RC5 "не декодируется" вообще — rc5IcuGetFrame()
      // просто не возвращает true, пока протокольная таблица переходов не соберёт
      // все 14 валидных бит, отбрасывать отдельно нечего
      return;
    }

    lastValidIrFrameTime = millis(); // см. lastIrFrameTime() — признак "пульт активно используется"

    // Раньше здесь стоял флаг IRDATA_FLAGS_IS_REPEAT от IRremote — RC5-декодер на ICU
    // такого флага не даёт (протокол сам предоставляет только toggle-бит, а этот
    // конкретный переобученный пульт, как уже задокументировано в проекте, не всегда
    // надёжно держит toggle постоянным во время удержания — поэтому вместо toggle
    // используется то же самое: повтор той же команды в пределах короткого окна). 400мс —
    // с запасом перекрывает и номинальный период повтора RC5 (~114мс), и реально
    // замеренный на этом пульте (~300мс, см. тест на ветке experiment/icu-rc5-decoder)
    static uint8_t lastFrameCommand = 0xFF;
    static unsigned long lastFrameTime = 0;
    bool isRepeat = (icuCommand == lastFrameCommand) && (millis() - lastFrameTime < 400);
    lastFrameCommand = icuCommand;
    lastFrameTime = millis();
    uint16_t irCommand = icuCommand;

    // Долгое нажатие шлёт кучу repeat-кадров подряд, пока держишь кнопку — для
    // одноразовых действий гасим их у большинства кнопок. Но для Power они нужны, чтобы
    // отслеживать длительность удержания (см. case IR_POWER), для Up/Down — чтобы мотор
    // двигался непрерывно, пока держишь кнопку, а для Right/Left/Enter/Set — потому что
    // пульт-обучалка не всегда корректно повторяет toggle-бит RC5 между отдельными
    // нажатиями одной кнопки: настоящее новое нажатие иногда прилетает с флагом repeat,
    // и раньше такой кадр тут же отбрасывался (жалоба "не всегда срабатывает с первого
    // раза" на навигации, устойчиво воспроизводилась даже после переобучения пульта).
    // Пропускаем их в switch — там у каждой такой кнопки свой антидребезг по времени
    // (LAST_*_ACTION_TIME), который и отличает настоящее новое нажатие от кадров
    // реально удерживаемой кнопки
    if (isRepeat && irCommand != IR_POWER && irCommand != IR_UP && irCommand != IR_DOWN
        && irCommand != IR_RIGHT && irCommand != IR_LEFT && irCommand != IR_ENTER && irCommand != IR_SET) {
      return;
    }

    // Пока система выключена (powerOff), должна работать ТОЛЬКО кнопка Power — раньше остальные
    // кнопки пульта продолжали молча менять currentMenuItem/settings[]/inSettingsMode (экран
    // просто спит, не показывая этого), а IR_UP/IR_DOWN могли даже physически провернуть мотор,
    // хотя реле и дисплей уже обесточены
    if (powerOff && irCommand != IR_POWER) {
      return;
    }

    // Пока Mute включён, экран целиком занят непрерывной MUTE-анимацией (см. animateMuteFrame()
    // в main.cpp) — навигация по меню/настройкам недоступна, чтобы не бороться за экран с этой
    // анимацией. Сам Mute (чтобы выключить) и Power — работают всегда
    if (isMuted && irCommand != IR_MUTE && irCommand != IR_POWER) {
      return;
    }

    // Пока показан полноэкранный Now Playing (см. main.h/esp32_link.h) — тот же принцип, что
    // у Mute выше: не бороться за экран с этим режимом. Enter — единственная кнопка, которая
    // из него выпускает (см. case IR_ENTER ниже); Power/Mute продолжают работать всегда.
    // Up/Down тоже пропущены — регулировка громкости пультом (см. case IR_UP/IR_DOWN, ветка
    // "иначе" = карусель — inSettingsMode здесь всегда false, см. updateNowPlaying() в
    // main.cpp, так что Up/Down естественно попадают именно в неё, отдельного кейса под Now
    // Playing не нужно). Экран временного показа Volume защищён от порчи тикерами
    // Now Playing тем же способом, что и ручное вращение кноба — см. main.cpp
    if (nowPlayingActive && !nowPlayingMenuVisitActive
        && irCommand != IR_ENTER && irCommand != IR_MUTE && irCommand != IR_POWER
        && irCommand != IR_UP && irCommand != IR_DOWN) {
      return;
    }
    // Любая прошедшая сюда команда — активность и для "визита" из Now Playing, и для таймера
    // Home-idle (см. main.h)
    touchUserActivity();
    if (homeIdleActive) {
      if (irCommand == IR_ENTER) {
        // Один из трёх явных способов попасть в меню из Home-idle (прямое требование
        // пользователя 2026-11-09) — вращение сюда не относится, остальные см. ниже
        exitHomeIdleToMenu();
      }
      // Mute/Power — исключение, применяются сразу независимо от Home-idle, тем же принципом,
      // что уже применяется к ним на Now Playing (см. гейт чуть выше) — осознанные,
      // всегда-действующие кнопки, не просто навигация. Enter сам только что показал карусель
      // (если было что показывать) и дальше НЕ применяется ещё и как обычный клик Enter — иначе
      // одно нажатие сразу вело бы внутрь конкретной настройки, минуя карусель. Up/Down
      // (громкость) тоже исключение — должны реально крутить мотор даже при показанном
      // Home-idle (прямое требование пользователя 2026-11-09: "громкость должна работать,
      // просто экран не покажется"), их case ниже сам проверяет homeIdleActive, чтобы не звать
      // beginVolumeOverlay()/throttledSliderRedraw(). Set — тоже исключение: осознанный
      // быстрый шорткат переключения источника (как Mute/Power), а не просто навигация — иначе
      // с пульта было бы невозможно переключить источник, пока показан Home-idle (прямая жалоба
      // пользователя 2026-11-09 — "раньше всё переключалось" — она про CMD:'S' с кнопа, но
      // пульт страдал бы той же болезнью). beginSourceOverlay() сам знает про homeIdleActive и
      // корректно вернётся обратно на Home-idle после показа (см. main.cpp). Right/Left просто
      // игнорируются
      if (irCommand != IR_MUTE && irCommand != IR_POWER && irCommand != IR_UP && irCommand != IR_DOWN
          && irCommand != IR_SET) {
        return;
      }
    }

    // Общий антидребезг для Right/Left — теперь через них проходят и repeat-кадры (см.
    // комментарий выше), нужно отличить настоящее удержание (кадры каждые ~114мс) от
    // одного осознанного нажатия. 200мс — тот же порядок, что у Enter/Mute/Set ниже
    static unsigned long lastRightActionTime = 0;
    static unsigned long lastLeftActionTime = 0;

    switch (irCommand) {
      case IR_RIGHT:
        if (millis() - lastRightActionTime <= 200) {
          break;
        }
        lastRightActionTime = millis();
        Serial.println("Right button pressed"); // Отладочный вывод
        if (!inSettingsMode) {
          currentMenuItem = (currentMenuItem + 1) % MENU_ITEM_COUNT;
          Serial.print("Current Menu Item: ");
          Serial.println(currentMenuItem); // Отладочный вывод
          drawMenu();
        } else {
          if (menuItems[currentMenuItem] == "VU Meter" || menuItems[currentMenuItem] == "Bypass") {
            settings[currentMenuItem] = 1;
            drawToggleSwitch(true);
            if (menuItems[currentMenuItem] == "VU Meter") {
              digitalWrite(RELAY_PIN_VU_METER, HIGH);
            } else if (menuItems[currentMenuItem] == "Bypass") {
              applyBypassState();
              triggerBypassAnim();
            }
          } else if (menuItems[currentMenuItem] == "Dimmer") {
            if (dimmerEditingDisplay) {
              displayBrightness = constrain(displayBrightness + 5, 0, 100);
              applyDisplayBrightness();
            } else {
              settings[currentMenuItem] = constrain(settings[currentMenuItem] + 5, 0, 100);
              applyRingDimmer();
            }
            drawDimmerScreen();
            saveSettings();
          } else if (menuItems[currentMenuItem] == "Color") {
            settings[currentMenuItem] = (settings[currentMenuItem] + 1) % RING_COLOR_COUNT;
            applyRingColorScheme();
            drawColorScreen(settings[currentMenuItem]);
            saveSettings();
          } else if (menuItems[currentMenuItem] == "Info" && settings[currentMenuItem] == INFO_STREAMER_ROW_INDEX) {
            // Right на строке Streamer — включить (единственная togglable строка в Info,
            // остальные — просто чтение показаний, Right/Left на них ничего не делает)
            streamerRelayOn = true;
            applyStreamerRelay();
            drawInfoScreen();
          }
          // Source больше не переключается Right/Left — теперь это список (drawSourceScreen()),
          // навигация Up/Down, см. case IR_UP/IR_DOWN ниже
        }
        break;
      case IR_LEFT:
        if (millis() - lastLeftActionTime <= 200) {
          break;
        }
        lastLeftActionTime = millis();
        Serial.println("Left button pressed"); // Отладочный вывод
        if (!inSettingsMode) {
          currentMenuItem = (currentMenuItem - 1 + MENU_ITEM_COUNT) % MENU_ITEM_COUNT;
          Serial.print("Current Menu Item: ");
          Serial.println(currentMenuItem); // Отладочный вывод
          drawMenu();
        } else {
          if (menuItems[currentMenuItem] == "VU Meter" || menuItems[currentMenuItem] == "Bypass") {
            settings[currentMenuItem] = 0;
            drawToggleSwitch(false);
            if (menuItems[currentMenuItem] == "VU Meter") {
              digitalWrite(RELAY_PIN_VU_METER, LOW);
            } else if (menuItems[currentMenuItem] == "Bypass") {
              applyBypassState();
              triggerBypassAnim();
            }
          } else if (menuItems[currentMenuItem] == "Dimmer") {
            if (dimmerEditingDisplay) {
              displayBrightness = constrain(displayBrightness - 5, 0, 100);
              applyDisplayBrightness();
            } else {
              settings[currentMenuItem] = constrain(settings[currentMenuItem] - 5, 0, 100);
              applyRingDimmer();
            }
            drawDimmerScreen();
            saveSettings();
          } else if (menuItems[currentMenuItem] == "Color") {
            settings[currentMenuItem] = (settings[currentMenuItem] - 1 + RING_COLOR_COUNT) % RING_COLOR_COUNT;
            applyRingColorScheme();
            drawColorScreen(settings[currentMenuItem]);
            saveSettings();
          } else if (menuItems[currentMenuItem] == "Info" && settings[currentMenuItem] == INFO_STREAMER_ROW_INDEX) {
            // Left на строке Streamer — выключить, симметрично IR_RIGHT
            streamerRelayOn = false;
            applyStreamerRelay();
            drawInfoScreen();
          }
          // Source больше не переключается Right/Left — см. комментарий в case IR_RIGHT
        }
        break;
      case IR_ENTER: {
        // Та же защита от "бита" пульта, что у IR_POWER/IR_MUTE — изредка одно физическое
        // нажатие шлёт два самостоятельных не-repeat кадра подряд. Без защиты второй кадр
        // сразу отменяет действие первого (вошли в настройки — тут же вышли, и наоборот) —
        // выглядит как "не сработало с первого раза". Окно как у Mute (200мс) — Enter такое
        // же нечастое осознанное действие, длинное окно Power (800мс) тут не нужно
        static unsigned long lastEnterActionTime = 0;
        if (millis() - lastEnterActionTime > 200) {
          lastEnterActionTime = millis();
          Serial.println("Enter button pressed"); // Отладочный вывод
          if (nowPlayingActive && !nowPlayingMenuVisitActive) {
            // Средняя кнопка с полноэкранного Now Playing — переход в обычную карусель
            // (см. main.h) вместо обычного toggle inSettingsMode ниже
            exitNowPlayingToMenu();
          } else if (!inSettingsMode) {
            inSettingsMode = true;
            if (menuItems[currentMenuItem] == "VU Meter" || menuItems[currentMenuItem] == "Bypass") {
              drawToggleSwitch(settings[currentMenuItem] == 1);
            } else if (menuItems[currentMenuItem] == "Dimmer") {
              dimmerEditingDisplay = false; // Каждый новый вход в Dimmer начинается со строки LED
              dimmerRowLocked = false; // ...и с выбора строки, а не редактирования значения (энкодер)
              drawDimmerScreen();
            } else if (menuItems[currentMenuItem] == "Color") {
              drawColorScreen(settings[currentMenuItem]);
            } else if (menuItems[currentMenuItem] == "Source") {
              drawSourceScreen(settings[currentMenuItem]);
            } else if (menuItems[currentMenuItem] == "EQ") {
              drawEqScreen(settings[currentMenuItem]);
            } else if (menuItems[currentMenuItem] == "Info") {
              infoRowLocked = false; // Каждый новый вход в Info начинается с выбора строки (см. main.h)
              drawInfoScreen();
            } else {
              drawArrowIndicator(settings[currentMenuItem], false, false);
            }
          } else {
            inSettingsMode = false;
            resetCursor();
            encoderValue = 0;
            stopAllMotors();
            drawMenu();
          }
        }
        break;
      }
      case IR_MUTE: {
        // Та же защита от "бита" пульта, что у IR_POWER (см. case IR_POWER ниже) — изредка
        // одно физическое нажатие шлёт два самостоятельных не-repeat кадра подряд. Без этой
        // защиты второй кадр сразу переключает Mute обратно — выглядит как "сработало не с
        // первого раза" (на самом деле сработало, но тут же откатилось). Окно короче, чем у
        // Power (800мс) — Mute, в отличие от Power, часто хочется переключать быстро туда-сюда,
        // и длинное окно само начинает глушить осознанные повторные нажатия
        static unsigned long lastMuteActionTime = 0;
        if (millis() - lastMuteActionTime > 200) {
          lastMuteActionTime = millis();
          Serial.println("Mute button pressed"); // Отладочный вывод
          isMuted = !isMuted; // Переключаем состояние Mute
          digitalWrite(RELAY_PIN_MUTE, isMuted ? HIGH : LOW); // Управляем реле Mute
          esp32LinkSendMute(isMuted); // Фаза 4 KnobControl — сразу, тем же принципом, что Power
          if (isMuted) {
            // Экран сразу займёт непрерывная анимация — см. animateMuteFrame() в main.cpp
            // (крутится, пока Mute включён), перерисовывать текущий экран смысла нет —
            // его тут же перекроет следующая же итерация loop(). resetMuteAnimation()
            // форсирует полную перерисовку на первом кадре (стирает то, что было на экране
            // до Mute) — далее animateMuteFrame() сама переключится на частичные тайлы
            resetMuteAnimation();
          } else {
            playUnmuteAnimation(); // Разовый переход обратно к обычному экрану — блокирует ~800мс
            // playUnmuteAnimation() не отдаёт управление в loop() всё это время, но приём ИК
            // работает по таймеру независимо от loop() — если за эти ~800мс пользователь успел
            // нажать что-то ещё (например Mute второй раз, не дождавшись), IRremote всё равно
            // это поймал и держит декодированным в своём буфере; без явного сброса здесь
            // handleRemoteInput() увидел бы этот "подвисший" кадр как новое нажатие сразу же на
            // следующей итерации loop() — то есть Mute мгновенно переключился бы обратно.
            // Отсюда и ощущение "нужно нажать несколько раз, чтобы попасть в нужный момент"
            drainPendingRc5Frame();
            // Надпись "mute" рисуется на всех экранах (см. drawStatusIndicators() в
            // display_logic.cpp) — перерисовываем ТЕКУЩИЙ экран (не всегда drawMenu(), иначе
            // это скачок в карусель меню и обратно). Now Playing, если ещё активен и его не
            // покидали через Enter — тоже "текущий экран" в этом смысле, см. main.h
            if (nowPlayingActive && !nowPlayingMenuVisitActive) {
              drawNowPlayingScreen();
            } else if (!inSettingsMode) {
              drawMenu();
            } else if (menuItems[currentMenuItem] == "VU Meter" || menuItems[currentMenuItem] == "Bypass") {
              drawToggleSwitch(settings[currentMenuItem] == 1);
            } else if (menuItems[currentMenuItem] == "Dimmer") {
              // Просто перерисовка текущего экрана после Unmute — dimmerEditingDisplay НЕ
              // сбрасываем (в отличие от свежего входа через Enter), строка остаётся той же
              drawDimmerScreen();
            } else if (menuItems[currentMenuItem] == "Color") {
              drawColorScreen(settings[currentMenuItem]);
            } else if (menuItems[currentMenuItem] == "Source") {
              drawSourceScreen(settings[currentMenuItem]);
            } else if (menuItems[currentMenuItem] == "EQ") {
              drawEqScreen(settings[currentMenuItem]);
            } else if (menuItems[currentMenuItem] == "Info") {
              drawInfoScreen();
            } else {
              drawArrowIndicator(settings[currentMenuItem], false, false);
            }
          }
        }
        break;
      }
      case IR_UP: // Двигает мотор, пока держишь — repeat-кадры разрешены выше, а
                  // останавливает существующий таймаут простоя в main.cpp (SLIDER_MOTOR_IDLE_TIMEOUT),
                  // когда новые кадры перестают приходить (кнопку отпустили)
        if (homeIdleActive) {
          // Пока показан Home-idle, Up/Down всегда крутят громкость напрямую — глобальный
          // шорткат, независимо от того, что сохранено под inSettingsMode (экран всё равно
          // скрыт). Без beginVolumeOverlay()/throttledSliderRedraw() — Home-idle уже сам живьём
          // отражает реальное положение Volume (см. homeIdleUpdateLive() в main.cpp)
          cancelVolumeSeek();
          motorControl2(SLIDER_MOTOR_SPEED, MOTOR3_IN1, MOTOR3_IN2, MOTOR3_PWM1, MOTOR3_PWM2);
          lastMotorInputTime = millis();
          homeIdleVolumeMotorActive = true; // main.cpp сам остановит мотор по таймауту (см. main.h)
        } else if (inSettingsMode) {
          if (menuItems[currentMenuItem] == "Bass") {
            cancelBassRecenter(); // Ручное управление пультом отменяет автовозврат после Bypass
            motorControl(SLIDER_MOTOR_SPEED, MOTOR1_IN, MOTOR1_PWM);
            lastMotorInputTime = millis();
            throttledSliderRedraw(true, false);
          } else if (menuItems[currentMenuItem] == "High") {
            cancelHighRecenter(); // Ручное управление пультом отменяет автовозврат после Bypass
            motorControl(SLIDER_MOTOR_SPEED, MOTOR2_IN, MOTOR2_PWM);
            lastMotorInputTime = millis();
            throttledSliderRedraw(true, false);
          } else if (menuItems[currentMenuItem] == "Volume") {
            cancelVolumeSeek(); // Ручное управление пультом отменяет автовозврат к целевой громкости после включения питания
            motorControl2(SLIDER_MOTOR_SPEED, MOTOR3_IN1, MOTOR3_IN2, MOTOR3_PWM1, MOTOR3_PWM2);
            lastMotorInputTime = millis();
            throttledSliderRedraw(true, false);
          } else if (menuItems[currentMenuItem] == "Dimmer" && dimmerEditingDisplay) {
            // Up — выбрать верхнюю строку (яркость колец); внутри Dimmer Up/Down не
            // трогают Volume вообще (см. main.h у dimmerEditingDisplay)
            dimmerEditingDisplay = false;
            drawDimmerScreen();
          } else if (menuItems[currentMenuItem] == "Source") {
            // Source — теперь список (drawSourceScreen()), Up двигает подсветку вверх
            // (к предыдущему источнику); Right/Left тут больше не действуют
            settings[currentMenuItem] = (settings[currentMenuItem] - 1 + SOURCE_COUNT) % SOURCE_COUNT;
            applySourceSelection();
            drawSourceScreen(settings[currentMenuItem]);
          } else if (menuItems[currentMenuItem] == "EQ") {
            // EQ — тоже список (drawEqScreen()), тот же принцип навигации, что у Source;
            // Right/Left тут не действуют
            settings[currentMenuItem] = (settings[currentMenuItem] - 1 + EQ_COUNT) % EQ_COUNT;
            applyEqPreset(settings[currentMenuItem]);
            drawEqScreen(settings[currentMenuItem]);
          } else if (menuItems[currentMenuItem] == "Info") {
            // Info — список строк (drawInfoScreen()), Up двигает курсор вверх по кругу.
            // В отличие от Source/EQ выше, движение курсора само по себе ничего не
            // применяет — Left/Right применяют, только когда курсор на строке Streamer
            settings[currentMenuItem] = (settings[currentMenuItem] - 1 + INFO_ROW_COUNT) % INFO_ROW_COUNT;
            drawInfoScreen();
          }
        } else {
          // На карусели (не в настройках) Up/Down крутят Volume прямо отсюда, без захода
          // в сам пункт — временно показываем экран Volume (см. beginVolumeOverlay()),
          // возвращаемся в карусель по тому же таймауту простоя мотора, что и обычно
          beginVolumeOverlay();
          cancelVolumeSeek();
          motorControl2(SLIDER_MOTOR_SPEED, MOTOR3_IN1, MOTOR3_IN2, MOTOR3_PWM1, MOTOR3_PWM2);
          lastMotorInputTime = millis();
          throttledSliderRedraw(true, false);
        }
        break;
      case IR_DOWN: // Симметрично IR_UP, в другую сторону
        if (homeIdleActive) {
          // Симметрично case IR_UP выше
          cancelVolumeSeek();
          motorControl2(-SLIDER_MOTOR_SPEED, MOTOR3_IN1, MOTOR3_IN2, MOTOR3_PWM1, MOTOR3_PWM2);
          lastMotorInputTime = millis();
          homeIdleVolumeMotorActive = true;
        } else if (inSettingsMode) {
          if (menuItems[currentMenuItem] == "Bass") {
            cancelBassRecenter();
            motorControl(-SLIDER_MOTOR_SPEED, MOTOR1_IN, MOTOR1_PWM);
            lastMotorInputTime = millis();
            throttledSliderRedraw(false, true);
          } else if (menuItems[currentMenuItem] == "High") {
            cancelHighRecenter();
            motorControl(-SLIDER_MOTOR_SPEED, MOTOR2_IN, MOTOR2_PWM);
            lastMotorInputTime = millis();
            throttledSliderRedraw(false, true);
          } else if (menuItems[currentMenuItem] == "Volume") {
            cancelVolumeSeek();
            motorControl2(-SLIDER_MOTOR_SPEED, MOTOR3_IN1, MOTOR3_IN2, MOTOR3_PWM1, MOTOR3_PWM2);
            lastMotorInputTime = millis();
            throttledSliderRedraw(false, true);
          } else if (menuItems[currentMenuItem] == "Dimmer" && !dimmerEditingDisplay) {
            // Down — выбрать нижнюю строку (яркость дисплея)
            dimmerEditingDisplay = true;
            drawDimmerScreen();
          } else if (menuItems[currentMenuItem] == "Source") {
            // Down — двигает подсветку вниз (к следующему источнику), симметрично IR_UP
            settings[currentMenuItem] = (settings[currentMenuItem] + 1) % SOURCE_COUNT;
            applySourceSelection();
            drawSourceScreen(settings[currentMenuItem]);
          } else if (menuItems[currentMenuItem] == "EQ") {
            // Down — двигает подсветку вниз (к следующему пресету), симметрично IR_UP
            settings[currentMenuItem] = (settings[currentMenuItem] + 1) % EQ_COUNT;
            applyEqPreset(settings[currentMenuItem]);
            drawEqScreen(settings[currentMenuItem]);
          } else if (menuItems[currentMenuItem] == "Info") {
            // Down — двигает курсор вниз по кругу, симметрично IR_UP
            settings[currentMenuItem] = (settings[currentMenuItem] + 1) % INFO_ROW_COUNT;
            drawInfoScreen();
          }
        } else {
          beginVolumeOverlay();
          cancelVolumeSeek();
          motorControl2(-SLIDER_MOTOR_SPEED, MOTOR3_IN1, MOTOR3_IN2, MOTOR3_PWM1, MOTOR3_PWM2);
          lastMotorInputTime = millis();
          throttledSliderRedraw(false, true);
        }
        break;
      case IR_SET: {
        // Прямой шорткат переключения источника — не важно, где сейчас курсор карусели
        // или в каком экране настройки ты находишься, Set переключает Source на следующий
        // и показывает его название на весь экран (AUX/CD/DAT, см. sourceNames[] в
        // hardware_settings.h) на SOURCE_OVERLAY_DURATION_MS, потом сам возвращается туда,
        // где был экран до нажатия (см. beginSourceOverlay()/updateSourceOverlay() в
        // main.cpp). Та же защита от дубль-кадра, что у Enter/Mute — иначе одно нажатие
        // могло бы перескочить сразу на 2 источника
        static unsigned long lastSetActionTime = 0;
        if (millis() - lastSetActionTime > 200) {
          lastSetActionTime = millis();
          Serial.println("Set button pressed"); // Отладочный вывод
          beginSourceOverlay(); // Запоминает, куда вернуться, ДО того как currentMenuItem поменяется
          for (int i = 0; i < MENU_ITEM_COUNT; i++) {
            if (menuItems[i] == "Source") {
              currentMenuItem = i;
              break;
            }
          }
          settings[currentMenuItem] = (settings[currentMenuItem] + 1) % SOURCE_COUNT;
          applySourceSelection();
          drawSourceScreen(settings[currentMenuItem]);
        }
        break;
      }
      case IR_POWER: {
        // Одно нажатие — сразу, без удержания. Игнорируем repeat-кадры, иначе удержание
        // кнопки будет непрерывно включать/выключать обратно. Отдельно от repeat: изредка
        // пульт/наводка шлёт по одному нажатию два самостоятельных (не repeat-) кадра —
        // без доп. защиты это включает и тут же снова выключает, выглядит как "не сработало".
        static unsigned long lastPowerActionTime = 0;
        if (!isRepeat && millis() - lastPowerActionTime > 800) {
          lastPowerActionTime = millis();
          Serial.println("Power button pressed"); // Отладочный вывод
          if (powerOff) {
            powerOnDevices(); // Блокирует несколько секунд (анимация POWER ON)
            powerOff = false;
            // Та же ловушка "подвисшего" ИК-кадра, что у Unmute (см. case IR_MUTE выше) —
            // приём ИК работает по таймеру независимо от loop(), пока мы тут блокированы
            drainPendingRc5Frame();
          } else {
            // Отключение устройств, затем отображение "POWER OFF". Светодиоды Bass/High/
            // Volume специально НЕ гасим здесь — они должны оставаться последним, что ещё
            // светится, и погаснуть только в самом конце, через MENU_LED_SHUTDOWN_DELAY_MS
            // после того, как всё остальное уже потухло (см. powerOffDevices())
            // Сразу, до многосекундной анимации POWER OFF ниже — иначе ESP32 (и веб-страница)
            // узнают о выключении на несколько секунд позже реального нажатия (см. esp32_link.h)
            esp32LinkSendPower(false);
            saveBypassStateOnShutdown(); // Восстанавливается при следующем включении, независимо от значения
            saveBassHighPositionOnShutdown(); // Пока моторы ещё не сдвинуты — иначе тут же перезапишет 0dB/0%
            saveSourceStateOnShutdown(); // Переживает настоящее отключение питания, не только Standby
            saveVuMeterStateOnShutdown(); // Аналогично Source/Bypass
            saveEqStateOnShutdown(); // Приоритет сохранения — EQ-пресет или ручная правка Bass/High, смотря что было последним (см. on_off_logic.cpp)
            saveStreamerStateOnShutdown(); // Реле Streamer (строка в Info) — тот же паттерн, что у Source/Bypass/VU Meter
            saveDimmerColorSettings(); // Уже пишется на каждое изменение (see main.cpp), но лишний раз не помешает
            seekBassHighVolumeToZeroBlocking(); // Сначала все моторы едут в ноль...
            delay(100); // Небольшая задержка для гарантированного отключения
            powerOffScreen();
            delay(3000); // 3 секунды для отображения "POWER OFF"
            powerOffDevices(); // ...и только потом обесточивается система
            powerOff = true;
            // Та же ловушка — несколько секунд блокирующих вызовов выше могли накопить
            // "подвисший" кадр (например ещё одно Power, пока ждали выключения)
            drainPendingRc5Frame();
          }
        }
        break;
      }
      default:
        Serial.println("Unknown button pressed"); // Отладочный вывод
        break;
    }
  }
}
