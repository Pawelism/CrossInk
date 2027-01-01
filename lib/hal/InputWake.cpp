#include "InputWake.h"

#include <Arduino.h>
#include <InputManager.h>

#if defined(ARDUINO_ARCH_ESP32)
#include <BoardConfig.h>
#include <Logging.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>

namespace {
// Static task/queue storage avoids heap allocation in input and page-turn paths.
StaticSemaphore_t wakeStorage;
SemaphoreHandle_t wakeSignal = nullptr;
StaticSemaphore_t sampleStorage, stoppedStorage, modeStorage;
SemaphoreHandle_t sampleSignal = nullptr, stoppedSignal = nullptr, modeMutex = nullptr;
uint64_t wakePins = 0;
bool allDigitalPinsInterruptBacked = true;
constexpr uint32_t ADC_POLL_MS = 10;
constexpr uint32_t CAPTURE_STACK_BYTES = 2048;
// A separate, never-begun decoder reads existing SDK button mappings without
// initializing touch/I2C a second time. Only this task accesses its state.
InputManager captureDecoder;
ButtonInputBuffer buttonBuffer;
portMUX_TYPE bufferMux = portMUX_INITIALIZER_UNLOCKED;
StaticTask_t captureTaskStorage;
StackType_t captureStack[CAPTURE_STACK_BYTES / sizeof(StackType_t)];
TaskHandle_t captureTask = nullptr;
std::atomic<bool> stopRequested{false};
bool captureEnabled = false;  // Main-task owned; the ISR only signals semaphores.

void IRAM_ATTR onInputChange(void*) {
  BaseType_t taskWoken = pdFALSE;
  xSemaphoreGiveFromISR(wakeSignal, &taskWoken);
  xSemaphoreGiveFromISR(sampleSignal, &taskWoken);
  if (taskWoken == pdTRUE) portYIELD_FROM_ISR();
}

bool addWakePin(const int8_t pin) {
  if (pin < 0) return true;
  if (pin >= 64) {
    LOG_ERR("INPUT", "Invalid input wake GPIO%d", pin);
    return false;
  }
#if CONFIG_IDF_TARGET_ESP32
  // Original ESP32 GPIO36/39 can produce false edges with ADC/Wi-Fi activity.
  // CrossInk's C3/S3 targets do not have that erratum; retain timed fallback
  // if a custom firmware board uses these original-ESP32 inputs.
  if (pin == 36 || pin == 39) {
    allDigitalPinsInterruptBacked = false;
    return true;
  }
#endif
  const uint64_t bit = uint64_t{1} << pin;
  if (wakePins & bit) return true;
  const auto gpioPin = static_cast<gpio_num_t>(pin);
  // Permanent edge handlers latch changes throughout the main loop. Arming
  // against a freshly read level only at wait() would miss an earlier press.
  if (gpio_set_intr_type(gpioPin, GPIO_INTR_ANYEDGE) != ESP_OK ||
      gpio_isr_handler_add(gpioPin, onInputChange, nullptr) != ESP_OK) {
    gpio_intr_disable(gpioPin);
    LOG_ERR("INPUT", "Could not attach input wake to GPIO%d", pin);
    return false;
  }
  wakePins |= bit;
  return true;
}

void removeWakePins() {
  for (uint8_t pin = 0; pin < 64; ++pin) {
    if (!(wakePins & (uint64_t{1} << pin))) continue;
    gpio_isr_handler_remove(static_cast<gpio_num_t>(pin));
  }
  wakePins = 0;
}

bool waitForSignal(const uint32_t timeoutMs) {
  if (wakePins == 0) {
    delay(timeoutMs);
    return false;
  }
  // Never drain before blocking: an edge during earlier work must stay latched.
  const TickType_t ticks = pdMS_TO_TICKS(timeoutMs);
  return xSemaphoreTake(wakeSignal, timeoutMs == 0 || ticks > 0 ? ticks : 1) == pdTRUE;
}

uint8_t readLadderButtons(InputManager& input) {
  // The SDK owns the ADC bands and maps each ladder to a BTN_* index.
  InputManager::ButtonAdcSample front{}, side{};
  input.readButtonAdc(front, side);
  uint8_t state = 0;
  for (const int button : {front.button, side.button}) {
    if (button >= InputManager::BTN_BACK && button < InputManager::BTN_POWER) state |= 1u << button;
  }
  const auto& pins = BoardConfig::ACTIVE.input;
  if (pins.power >= 0) {
#if FREEINK_MCU_C3
    // The X3/X4 power pin is already configured as GPIO by InputManager::begin().
    const int level = gpio_get_level(static_cast<gpio_num_t>(pins.power));
#else
    const int level = digitalRead(pins.power);
#endif
    if (level == (pins.powerActiveHigh ? HIGH : LOW)) state |= 1u << InputManager::BTN_POWER;
  }
  return state;
}

bool analogButtonsChanged(InputManager& input) {
  const uint8_t state = readLadderButtons(input);
  const int last = BoardConfig::ACTIVE.input.power >= 0 ? InputManager::BTN_POWER : InputManager::BTN_DOWN;
  for (int button = InputManager::BTN_BACK; button <= last; ++button) {
    if (static_cast<bool>(state & (1u << button)) != input.isPressed(button)) return true;
  }
  return false;
}

uint8_t sampleButtons(uint8_t& pulses, uint32_t& heldMs, uint32_t& powerMs) {
  pulses = 0;
  heldMs = powerMs = 0;
#if FREEINK_MCU_C3
  // These Xteink boards have two physical ladders and power, not a touch
  // controller or a board button hook. Keep callbacks out of the capture task.
  if (BoardConfig::ACTIVE.inputStyle == BoardConfig::InputStyle::XteinkAdcLadder)
    return readLadderButtons(captureDecoder);
#endif
  if (BoardConfig::ACTIVE.inputStyle != BoardConfig::InputStyle::DigitalConfirmPowerHold) {
    // getState() shares the SDK's pin maps and ADC bands. Firmware debounce
    // below runs on capture time, rather than on unpredictable UI polls.
    return captureDecoder.getState();
  }
  xSemaphoreTake(modeMutex, portMAX_DELAY);
  captureDecoder.update();
  uint8_t state = 0;
  for (uint8_t button = 0; button < ButtonInputBuffer::BUTTON_COUNT; ++button) {
    if (captureDecoder.isPressed(button)) state |= 1u << button;
    if (captureDecoder.wasPressed(button) && captureDecoder.wasReleased(button)) pulses |= 1u << button;
  }
  heldMs = captureDecoder.getHeldTime();
  powerMs = captureDecoder.getPowerButtonHeldTime();
  xSemaphoreGive(modeMutex);
  return state;
}

void captureButtons(void*) {
  constexpr uint32_t ANALOG_IDLE_AFTER_MS = 1500;
  constexpr uint32_t ANALOG_IDLE_POLL_MS = 25;
  uint32_t lastActivityMs = millis();
  for (;;) {
    if (stopRequested.load()) {
      xSemaphoreGive(stoppedSignal);
      vTaskSuspend(nullptr);  // Main deletes us only after all locks are released.
      continue;
    }
    uint8_t pulses;
    uint32_t heldMs, powerMs;
    const uint8_t raw = sampleButtons(pulses, heldMs, powerMs);
    const uint32_t now = millis();
    portENTER_CRITICAL(&bufferMux);
    const bool changed = buttonBuffer.sample(raw, now, heldMs, powerMs);
    buttonBuffer.pulse(pulses, heldMs, now);
    const bool debouncing = buttonBuffer.debouncing();
    const bool held = buttonBuffer.held();
    portEXIT_CRITICAL(&bufferMux);
    if (changed || pulses) xSemaphoreGive(wakeSignal);
    if (raw != 0 || changed || pulses || debouncing || held) lastActivityMs = now;
    const bool analog = BoardConfig::ACTIVE.inputStyle == BoardConfig::InputStyle::XteinkAdcLadder;
    const bool sharedHeld = BoardConfig::ACTIVE.inputStyle == BoardConfig::InputStyle::DigitalConfirmPowerHold &&
                            captureDecoder.isPowerButtonPhysicallyPressed();
    const bool analogIdle = analog && !debouncing && !held && (now - lastActivityMs >= ANALOG_IDLE_AFTER_MS);
    const bool eventDrivenIdle =
        !analog && !debouncing && !held && !sharedHeld && wakePins != 0 && allDigitalPinsInterruptBacked;
    if (eventDrivenIdle) {
      xSemaphoreTake(sampleSignal, portMAX_DELAY);
    } else {
      const uint32_t waitMs = debouncing || (analog && held)          ? 2
                              : analogIdle                            ? ANALOG_IDLE_POLL_MS
                              : analog || sharedHeld || wakePins == 0 ? 10
                                                                      : 250;
      const TickType_t ticks = pdMS_TO_TICKS(waitMs);
      xSemaphoreTake(sampleSignal, ticks > 0 ? ticks : 1);
    }
  }
}
}  // namespace

bool InputWake::begin() {
  if (wakePins != 0) return true;
  allDigitalPinsInterruptBacked = true;
  const auto& board = BoardConfig::ACTIVE;
  if (wakeSignal == nullptr) wakeSignal = xSemaphoreCreateBinaryStatic(&wakeStorage);
  if (sampleSignal == nullptr) sampleSignal = xSemaphoreCreateBinaryStatic(&sampleStorage);
  if (wakeSignal == nullptr || sampleSignal == nullptr) {
    LOG_ERR("INPUT", "Could not initialize input wake signal");
    return false;
  }
  // The display may already own the shared GPIO ISR service. Do not replace it.
#ifdef ARDUINO_ISR_FLAG
  const auto result = gpio_install_isr_service(ARDUINO_ISR_FLAG);
#else
  const auto result = gpio_install_isr_service(0);
#endif
  if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
    LOG_ERR("INPUT", "Could not initialize input wake interrupts (%d)", static_cast<int>(result));
    return false;
  }
  // Analog ladders cannot reliably raise GPIO edges for every key. Their power
  // and toggle pins are still digital; wait() samples the ladders separately.
  const bool analog = board.inputStyle == BoardConfig::InputStyle::XteinkAdcLadder ||
                      board.inputStyle == BoardConfig::InputStyle::OnePageAdcLadder;
  if (!analog) {
    for (const int8_t pin : {board.input.back, board.input.confirm, board.input.left, board.input.right, board.input.up,
                             board.input.down}) {
      if (!addWakePin(pin)) {
        removeWakePins();
        return false;
      }
    }
  }
  for (const int8_t pin : {board.input.power, board.input.toggleSwitch}) {
    if (!addWakePin(pin)) {
      removeWakePins();
      return false;
    }
  }
  if (board.touch.controller == BoardConfig::TouchController::Gt911 && !addWakePin(board.touch.irq)) {
    removeWakePins();
    return false;
  }
  return wakePins != 0;
}

bool InputWake::wait(const uint32_t timeoutMs, InputManager& input) {
  if (captureEnabled) {
    portENTER_CRITICAL(&bufferMux);
    const bool pending = buttonBuffer.pending();
    portEXIT_CRITICAL(&bufferMux);
    if (pending) return true;
    const TickType_t ticks = pdMS_TO_TICKS(timeoutMs);
    return xSemaphoreTake(wakeSignal, timeoutMs == 0 || ticks > 0 ? ticks : 1) == pdTRUE;
  }
  if (input.isDebouncePending()) return true;
  if (BoardConfig::ACTIVE.inputStyle != BoardConfig::InputStyle::XteinkAdcLadder) {
    return waitForSignal(timeoutMs);
  }
  const uint32_t startedAt = millis();
  do {
    if (analogButtonsChanged(input)) return true;
    const uint32_t elapsed = millis() - startedAt;
    if (elapsed >= timeoutMs) return waitForSignal(0);
    if (waitForSignal(std::min(ADC_POLL_MS, timeoutMs - elapsed))) return true;
  } while (true);
}

bool InputWake::startCapture() {
  if (captureEnabled) return true;
  if (captureTask || !wakeSignal || !sampleSignal) return false;
  const auto style = BoardConfig::ACTIVE.inputStyle;
  if (style != BoardConfig::InputStyle::XteinkAdcLadder && style != BoardConfig::InputStyle::DigitalButtons &&
      style != BoardConfig::InputStyle::DigitalConfirmPowerHold) {
    LOG_ERR("INPUT", "Button capture unavailable for this input style; using polling fallback");
    return false;
  }
  if (!stoppedSignal) stoppedSignal = xSemaphoreCreateBinaryStatic(&stoppedStorage);
  if (!modeMutex) modeMutex = xSemaphoreCreateMutexStatic(&modeStorage);
  if (!stoppedSignal || !modeMutex) {
    LOG_ERR("INPUT", "Could not initialize button capture; using polling fallback");
    return false;
  }
  uint8_t pulses;
  uint32_t heldMs, powerMs;
  const uint8_t raw = sampleButtons(pulses, heldMs, powerMs);
  buttonBuffer.reset(raw, millis());  // Absorb startup/wake holds without injecting a click.
  stopRequested.store(false);
  captureTask = xTaskCreateStatic(captureButtons, "ButtonCapture", CAPTURE_STACK_BYTES, nullptr, 2, captureStack,
                                  &captureTaskStorage);
  captureEnabled = captureTask != nullptr;
  if (!captureEnabled)
    LOG_ERR("INPUT", "Could not start button capture; using polling fallback");
  else
    LOG_INF("INPUT", "Button capture started: %u-byte stack, %u buffered frames", CAPTURE_STACK_BYTES,
            static_cast<unsigned>(ButtonInputBuffer::CAPACITY));
  return captureEnabled;
}

void InputWake::stopCapture() {
  if (!captureEnabled) return;
  stopRequested.store(true);
  xSemaphoreGive(sampleSignal);
  if (xSemaphoreTake(stoppedSignal, pdMS_TO_TICKS(100)) == pdTRUE) {
    vTaskDelete(captureTask);
    captureTask = nullptr;
  } else {
    LOG_ERR("INPUT", "Button capture did not stop before sleep");
  }
  captureEnabled = false;
}

bool InputWake::capturing() { return captureEnabled; }

bool InputWake::hasQueuedFrames() {
  if (!captureEnabled) return false;
  portENTER_CRITICAL(&bufferMux);
  const bool pending = buttonBuffer.pending();
  portEXIT_CRITICAL(&bufferMux);
  return pending;
}

bool InputWake::hasPendingEdge() { return wakeSignal && uxSemaphoreGetCount(wakeSignal) != 0; }

bool InputWake::hasPendingButtons() {
  if (!captureEnabled) return false;
  portENTER_CRITICAL(&bufferMux);
  const bool busy = buttonBuffer.pending() || buttonBuffer.debouncing() || buttonBuffer.held();
  portEXIT_CRITICAL(&bufferMux);
  return busy;
}

ButtonInputBuffer::Frame InputWake::takeFrame() {
  static uint32_t reportedLost = 0;
  static uint32_t lastStackReport = 0;
  portENTER_CRITICAL(&bufferMux);
  const auto frame = buttonBuffer.take(millis());
  const auto lost = buttonBuffer.lostEdges();
  portEXIT_CRITICAL(&bufferMux);
  if (lost != reportedLost) {
    LOG_ERR("INPUT", "Button FIFO exceeded %u frames (%lu edges lost)",
            static_cast<unsigned>(ButtonInputBuffer::CAPACITY), static_cast<unsigned long>(lost));
    reportedLost = lost;
  }
  const uint32_t now = millis();
  if (captureTask && now - lastStackReport >= 10000) {
    lastStackReport = now;
    LOG_DBG("INPUT", "Button capture stack minimum free: %u bytes",
            static_cast<unsigned>(uxTaskGetStackHighWaterMark(captureTask)));
  }
  return frame;
}

void InputWake::setSharedConfirmPowerShortPressEmitsPower(bool enabled) {
  if (modeMutex) xSemaphoreTake(modeMutex, portMAX_DELAY);
  InputManager::setSharedConfirmPowerShortPressEmitsPower(enabled);
  if (modeMutex) xSemaphoreGive(modeMutex);
}

InputWake::LightSleepResult InputWake::lightSleep(const uint32_t timeoutMs) {
#if defined(CONFIG_SOC_LIGHT_SLEEP_SUPPORTED) && CONFIG_SOC_LIGHT_SLEEP_SUPPORTED
  if (timeoutMs == 0 || wakePins == 0 || !allDigitalPinsInterruptBacked ||
      BoardConfig::ACTIVE.inputStyle != BoardConfig::InputStyle::DigitalButtons) {
    return LightSleepResult::NotEntered;
  }
  if (hasQueuedFrames() || hasPendingButtons() || hasPendingEdge()) {
    // Let the caller fall through to InputWake::wait(), which drains any
    // latched wakeSignal edge in 0 ms so readerInputWakePending() cannot
    // remain stuck true across light-sleep wake loops.
    return LightSleepResult::NotEntered;
  }

  const auto& board = BoardConfig::ACTIVE;
  const auto wakeLevelForPin = [&](const uint8_t pin) -> gpio_int_type_t {
    if (board.input.power >= 0 && pin == static_cast<uint8_t>(board.input.power) && board.input.powerActiveHigh) {
      return GPIO_INTR_HIGH_LEVEL;
    }
    return GPIO_INTR_LOW_LEVEL;
  };
  const auto pinIsPressed = [&](const uint8_t pin) -> bool {
    const int activeLevel = wakeLevelForPin(pin) == GPIO_INTR_HIGH_LEVEL ? 1 : 0;
    return gpio_get_level(static_cast<gpio_num_t>(pin)) == activeLevel;
  };

  uint64_t maskedPins = 0;
  uint64_t armedWakePins = 0;
  bool inputDetected = false;
  bool setupOk = true;

  // Mask runtime CPU edge interrupts BEFORE switching to level-triggered light
  // sleep wakeups so a held button cannot trap the CPU in a level interrupt storm.
  for (uint8_t pin = 0; pin < 64; ++pin) {
    const uint64_t bit = uint64_t{1} << pin;
    if (!(wakePins & bit)) continue;
    const auto gpioPin = static_cast<gpio_num_t>(pin);
    if (gpio_intr_disable(gpioPin) != ESP_OK) {
      setupOk = false;
      break;
    }
    maskedPins |= bit;
    if (pinIsPressed(pin)) {
      inputDetected = true;
      break;
    }
    if (gpio_wakeup_enable(gpioPin, wakeLevelForPin(pin)) != ESP_OK) {
      setupOk = false;
      break;
    }
    armedWakePins |= bit;
  }

  if (setupOk && !inputDetected) {
    if (esp_sleep_enable_gpio_wakeup() != ESP_OK ||
        esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(timeoutMs) * 1000ULL) != ESP_OK) {
      setupOk = false;
    }
  }

  esp_err_t sleepErr = ESP_FAIL;
  esp_sleep_wakeup_cause_t wakeCause = ESP_SLEEP_WAKEUP_UNDEFINED;
  if (setupOk && !inputDetected) {
    // Hold board peripheral, SD power-enable, and display control pins across
    // light sleep so the panel rail (GPIO1), active-low SDMMC gate (GPIO6),
    // RST_N, and CS_N cannot glitch while the CPU sleeps.
    const int8_t holdPins[5] = {
        board.power.latch0, board.power.latch1, board.sd.powerEnable, board.display.rst, board.display.cs,
    };
    uint64_t heldMask = 0;
    for (const int8_t pin : holdPins) {
      if (pin < 0 || pin >= 64) continue;
      const uint64_t bit = uint64_t{1} << pin;
      if (heldMask & bit) continue;
      if (gpio_hold_en(static_cast<gpio_num_t>(pin)) == ESP_OK) heldMask |= bit;
    }

    sleepErr = esp_light_sleep_start();
    wakeCause = esp_sleep_get_wakeup_cause();

    for (uint8_t pin = 0; pin < 64; ++pin) {
      if (heldMask & (uint64_t{1} << pin)) gpio_hold_dis(static_cast<gpio_num_t>(pin));
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  } else {
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  }

  // Always restore edge-triggered interrupts on every pin we touched.
  for (uint8_t pin = 0; pin < 64; ++pin) {
    const uint64_t bit = uint64_t{1} << pin;
    const auto gpioPin = static_cast<gpio_num_t>(pin);
    if (armedWakePins & bit) gpio_wakeup_disable(gpioPin);
    if (maskedPins & bit) {
      gpio_set_intr_type(gpioPin, GPIO_INTR_ANYEDGE);
      gpio_intr_enable(gpioPin);
    }
  }

  if (!inputDetected) {
    if (wakeCause == ESP_SLEEP_WAKEUP_GPIO) {
      inputDetected = true;
    } else {
      for (uint8_t pin = 0; pin < 64; ++pin) {
        if ((wakePins & (uint64_t{1} << pin)) && pinIsPressed(pin)) {
          inputDetected = true;
          break;
        }
      }
    }
  }

  if (inputDetected) {
    // Immediately wake priority-2 ButtonCapture so it samples and debounces the
    // button press that interrupted light sleep.
    if (sampleSignal) xSemaphoreGive(sampleSignal);
    if (wakeSignal) xSemaphoreGive(wakeSignal);
    return LightSleepResult::WokeByInput;
  }
  if (!setupOk || sleepErr != ESP_OK) {
    return LightSleepResult::NotEntered;
  }
  return LightSleepResult::WokeByTimer;
#else
  (void)timeoutMs;
  return LightSleepResult::NotEntered;
#endif
}

#else
bool InputWake::begin() { return false; }
bool InputWake::wait(const uint32_t timeoutMs, InputManager&) {
  delay(timeoutMs);
  return false;
}
bool InputWake::startCapture() { return false; }
void InputWake::stopCapture() {}
bool InputWake::capturing() { return false; }
bool InputWake::hasQueuedFrames() { return false; }
bool InputWake::hasPendingButtons() { return false; }
bool InputWake::hasPendingEdge() { return false; }
ButtonInputBuffer::Frame InputWake::takeFrame() { return {}; }
void InputWake::setSharedConfirmPowerShortPressEmitsPower(bool enabled) {
  InputManager::setSharedConfirmPowerShortPressEmitsPower(enabled);
}
InputWake::LightSleepResult InputWake::lightSleep(uint32_t) { return LightSleepResult::NotEntered; }
#endif
