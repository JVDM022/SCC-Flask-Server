#include <Arduino.h>
#include "actuators.h"
#include "bootloader_entry.h"
#include "config.h"
#include "controller.h"
#include "mpc_override.h"
#include "pump_policy.h"
#include "telemetry_schema.h"
#include "temperature.h"

#if ENABLE_SOFTWARE_BOOTLOADER_ENTRY && defined(__AVR__)
#include <avr/wdt.h>
#endif

static uint32_t lastControlMs = 0;
static uint32_t programStartMs = 0;
static bool runtimeExpired = false;
static bool pumpTempAllowed = false;
static bool hardKillActive = false;
static bool sensorFaultActive = false;
static bool manualKillActive = false;
static char serialCommandBuf[32];
static uint8_t serialCommandIdx = 0;
static MpcOverrideState mpcOverride = {false, 0, 0, 0};

static bool pumpOnCmd = false;
static bool pumpWasOn = false;
static bool postPumpTracking = false;
static bool recoveryComplete = false;
static uint8_t pumpCmdPwm = 0;
static uint32_t lastPumpStartMs = 0;
static uint32_t lastPumpEndMs = 0;
static uint32_t recoveryTimeMs = 0;
static int16_t tempBeforeLastPumpCx100 = -32768;
static int16_t minTempAfterLastPumpCx100 = -32768;
static float tempRateCPerSec = 0.0f;
static uint32_t lastRateMs = 0;
static int16_t lastRateTempCx100 = 0;

#if ENABLE_SOFTWARE_BOOTLOADER_ENTRY
static bool bootloaderEntryPending = false;
#endif

enum CsvEvent : uint8_t {
  CSV_SAMPLE = 0,
  CSV_PUMP_START = 1,
  CSV_PUMP_END = 2,
  CSV_PUMP_RECOVERED = 3,
  CSV_HARD_KILL = 4,
  CSV_SENSOR_FAULT = 5
};

static void printCx100(int16_t valueCx100) {
  Serial.print(valueCx100 * 0.01f, 2);
}

static void printCx100OrBlank(int16_t valueCx100) {
  if (valueCx100 == -32768) {
    Serial.print(F("nan"));
    return;
  }
  printCx100(valueCx100);
}

static uint8_t controlModeCode() {
  return telemetryControlModeCode();
}

static uint8_t computePumpPwm(uint32_t now) {
  return pumpPwmForPhase(now - motorCycleStart);
}

static void printCsvHeader() {
  Serial.println(F(TELEMETRY_CSV_HEADER));
}

static void printCsvRow(uint8_t eventCode, uint32_t now, uint16_t adc, int16_t tempCx100) {
  int16_t dropCx100 = -32768;
  if (tempBeforeLastPumpCx100 != -32768 && minTempAfterLastPumpCx100 != -32768) {
    dropCx100 = tempBeforeLastPumpCx100 - minTempAfterLastPumpCx100;
  }

  Serial.print(eventCode);
  Serial.print(',');
  Serial.print(now);
  Serial.print(',');
  printCx100(tempCx100);
  Serial.print(',');
  Serial.print(adc);
  Serial.print(',');
  Serial.print(tempRateCPerSec, 4);
  Serial.print(',');
  printCx100(activeSetpointCx100);
  Serial.print(',');
  Serial.print(controlModeCode());
  Serial.print(',');
  Serial.print(lastPwm);
  Serial.print(',');
  Serial.print(heating ? 1 : 0);
  Serial.print(',');
  Serial.print(heaterLockout ? 1 : 0);
  Serial.print(',');
  Serial.print(motorEnabled ? 1 : 0);
  Serial.print(',');
  Serial.print(pumpTempAllowed ? 1 : 0);
  Serial.print(',');
  Serial.print(pumpOnCmd ? 1 : 0);
  Serial.print(',');
  Serial.print(pumpCmdPwm);
  Serial.print(',');
  Serial.print(MOTOR_ON_MS);
  Serial.print(',');
  Serial.print(MOTOR_PERIOD_MS);
  Serial.print(',');
  printCx100OrBlank(tempBeforeLastPumpCx100);
  Serial.print(',');
  printCx100OrBlank(minTempAfterLastPumpCx100);
  Serial.print(',');
  printCx100OrBlank(dropCx100);
  Serial.print(',');
  if (recoveryComplete) {
    Serial.print(recoveryTimeMs / 1000.0f, 2);
  } else {
    Serial.print(F("nan"));
  }
  Serial.print(',');
  Serial.print(manualKillActive ? 1 : 0);
  Serial.print(',');
  Serial.print(hardKillActive ? 1 : 0);
  Serial.print(',');
  Serial.println((now - programStartMs) / 1000);
}

static void stopHeater() {
  clearMpcOverride(mpcOverride);
  heaterSet(0);
  heaterEnabled = false;
  heating = false;
  // Lockout is a thermal hysteresis flag recomputed by the controller; leaving
  // it set here would raise a false HEATER_LOCKOUT alarm during pump-only runs.
  heaterLockout = false;
  pidIntegral = 0.0f;
}

static void stopPump() {
  motorSet(false);
  motorEnabled = false;
  pumpTempAllowed = false;
  pumpOnCmd = false;
  pumpCmdPwm = 0;
}

static void forceSystemOff() {
  // This is the single fail-safe shutdown path used by boot, the web OFF
  // command, emergency stop, faults, and runtime expiry.
  stopHeater();
  stopPump();
}

static bool systemCanStart() {
  return !manualKillActive && !runtimeExpired && !sensorFaultActive;
}

static void startHeater(uint32_t now) {
  if (!heaterEnabled) {
    resumeHeaterControl(now);
    heaterEnabled = true;
  }
}

static void startPump(uint32_t now) {
  if (motorEnabled) return;
  motorCycleStart = now;
  pumpTempAllowed = false;
  pumpOnCmd = false;
  pumpCmdPwm = 0;
  motorEnabled = true;
}

static void startSystem(uint32_t now) {
  // Every deliberate full-system start enables both independently controlled
  // actuators while preserving all controller safety gates.
  startHeater(now);
  startPump(now);
}

#if ENABLE_SOFTWARE_BOOTLOADER_ENTRY
static void resetForBootloaderEntry() {
#if defined(__AVR__)
  wdt_enable(WDTO_15MS);
  while (true) {
  }
#else
  while (true) {
    delay(1);
  }
#endif
}

static void prepareForBootloaderEntry() {
  bootloaderEntryPending = true;
  forceSystemOff();

  Serial.println(F("OTA_READY"));
  Serial.flush();
  resetForBootloaderEntry();
}
#endif

static void handleSerialCommandLine(char *line) {
#if ENABLE_SOFTWARE_BOOTLOADER_ENTRY
  if (isBootloaderEntryCommand(line)) {
    prepareForBootloaderEntry();
    return;
  }
#endif

  if (strncmp(line, "KILL", 4) == 0) {
    int value = atoi(line + 4);
    manualKillActive = value != 0;
    if (manualKillActive) {
      // Emergency stop is latched OFF. Releasing it does not restart the rig;
      // a separate SET_ON 1 command is required.
      forceSystemOff();
    }
    return;
  }

  if (strncmp(line, "SET_ON", 6) == 0) {
    int value = atoi(line + 6);
    if (value == 1 && systemCanStart()) {
      // Treat delivery retries as idempotent so an acknowledgement/network
      // failure cannot repeatedly restart autotune.
      if (!heaterEnabled || !motorEnabled) {
        startSystem(millis());
      }
    } else {
      // SET_ON 0 and malformed values both fail safely to OFF. A start request
      // is also rejected while an emergency stop, runtime limit, or sensor
      // fault is active.
      forceSystemOff();
    }
    return;
  }

  if (strncmp(line, "SET_HEATER", 10) == 0) {
    int value = atoi(line + 10);
    if (value == 1 && systemCanStart()) {
      startHeater(millis());
    } else {
      stopHeater();
    }
    return;
  }

  if (strncmp(line, "SET_PUMP", 8) == 0) {
    int value = atoi(line + 8);
    if (value == 1 && systemCanStart()) {
      startPump(millis());
    } else {
      stopPump();
    }
    return;
  }

  if (strncmp(line, "MPC_CONTROL", 11) == 0) {
    char *cursor = line + 11;
    int value = (int)strtol(cursor, &cursor, 10);
    float preheatC = atof(cursor);
    int32_t preheatCx100 = (int32_t)((preheatC * 100.0f) + 0.5f);
    int16_t preheatUpperBoundCx100 = targetSetpointCx100 > MPC_PREHEAT_LIMIT_Cx100
        ? targetSetpointCx100
        : MPC_PREHEAT_LIMIT_Cx100;
    if (value >= 0 && value <= HEATER_PWM_MAX && preheatCx100 >= targetSetpointCx100 &&
        preheatCx100 <= preheatUpperBoundCx100 && systemCanStart() && heaterEnabled) {
      setMpcOverride(mpcOverride, value, preheatCx100, targetSetpointCx100, millis());
    } else {
      clearMpcOverride(mpcOverride);
    }
    return;
  }

  if (strncmp(line, "MPC_PWM", 7) == 0) {
    int value = atoi(line + 7);
    if (value >= 0 && value <= HEATER_PWM_MAX && systemCanStart() && heaterEnabled) {
      setMpcOverride(mpcOverride, value, targetSetpointCx100, targetSetpointCx100, millis());
    } else {
      clearMpcOverride(mpcOverride);
    }
    return;
  }

  if (strncmp(line, "SETPOINT", 8) == 0) {
    float valueC = atof(line + 8);
    int16_t valueCx100 = (int16_t)((valueC * 100.0f) + (valueC >= 0.0f ? 0.5f : -0.5f));
    if (setTargetSetpointCx100(valueCx100)) {
      Serial.print(F("SETPOINT_OK "));
      Serial.println(targetSetpointCx100 / 100.0f, 2);
    } else {
      Serial.println(F("SETPOINT_REJECTED"));
    }
  }
}

static bool serialCommandServiceBlocked() {
#if ENABLE_SOFTWARE_BOOTLOADER_ENTRY
  return bootloaderEntryPending;
#else
  return false;
#endif
}

static void serviceSerialCommands() {
  while (!serialCommandServiceBlocked() && Serial.available() > 0) {
    char c = Serial.read();

    if (c == '\r') {
      continue;
    }

    if (c == '\n') {
      serialCommandBuf[serialCommandIdx] = '\0';
      handleSerialCommandLine(serialCommandBuf);
      serialCommandIdx = 0;
      continue;
    }

    if (serialCommandIdx < (sizeof(serialCommandBuf) - 1)) {
      serialCommandBuf[serialCommandIdx++] = c;
    } else {
      serialCommandIdx = 0;
    }
  }
}

static void updatePumpTelemetry(uint32_t now, uint16_t adc, int16_t tempCx100) {
  if (pumpOnCmd && !pumpWasOn) {
    lastPumpStartMs = now;
    tempBeforeLastPumpCx100 = tempCx100;
    minTempAfterLastPumpCx100 = tempCx100;
    recoveryTimeMs = 0;
    recoveryComplete = false;
    postPumpTracking = false;
    printCsvRow(CSV_PUMP_START, now, adc, tempCx100);
  }

  if (pumpOnCmd && tempCx100 < minTempAfterLastPumpCx100) {
    minTempAfterLastPumpCx100 = tempCx100;
  }

  if (!pumpOnCmd && pumpWasOn) {
    lastPumpEndMs = now;
    postPumpTracking = true;
    if (tempCx100 < minTempAfterLastPumpCx100) {
      minTempAfterLastPumpCx100 = tempCx100;
    }
    printCsvRow(CSV_PUMP_END, now, adc, tempCx100);
  }

  if (postPumpTracking) {
    if (tempCx100 < minTempAfterLastPumpCx100) {
      minTempAfterLastPumpCx100 = tempCx100;
    }
    if (!recoveryComplete && tempBeforeLastPumpCx100 != -32768 &&
        tempCx100 >= tempBeforeLastPumpCx100) {
      recoveryTimeMs = now - lastPumpEndMs;
      recoveryComplete = true;
      postPumpTracking = false;
      printCsvRow(CSV_PUMP_RECOVERED, now, adc, tempCx100);
    }
  }

  pumpWasOn = pumpOnCmd;
}

void setup() {
  pinMode(HEATER_PWM_PIN, OUTPUT);
  pinMode(MOTOR_PIN, OUTPUT);

  heaterSet(0);
  motorSet(false);
  heaterEnabled = false;
  motorEnabled = false; // fail-safe boot: SET_ON / SET_HEATER / SET_PUMP required

  Serial.begin(115200);

  uint32_t now = millis();
  lastControlMs = now;
  motorCycleStart = now;
  programStartMs = now;
  runtimeExpired = false;
  pumpTempAllowed = false;
  hardKillActive = false;
  sensorFaultActive = false;
  manualKillActive = false;
  serialCommandIdx = 0;
  pumpOnCmd = false;
  pumpCmdPwm = 0;
  pumpWasOn = false;
  postPumpTracking = false;
  recoveryComplete = false;
  lastRateMs = 0;
  lastRateTempCx100 = 0;
  clearMpcOverride(mpcOverride);

  resetAutotune(now);
  forceSystemOff();

  printCsvHeader();
}

void loop() {
  uint32_t now = millis();

  serviceSerialCommands();
#if ENABLE_SOFTWARE_BOOTLOADER_ENTRY
  if (bootloaderEntryPending) {
    delay(1);
    return;
  }
#endif

#if ENABLE_RUNTIME_LIMIT
  if (!runtimeExpired && (now - programStartMs >= MAX_RUNTIME_MS)) {
    runtimeExpired = true;
    forceSystemOff();
  }
#endif

  // ----- READ TEMP -----
  uint16_t adc = readAdcAvg();
  bool wasSensorFaultActive = sensorFaultActive;
  sensorFaultActive = adcIndicatesSensorFault(adc, sensorFaultActive);
  int16_t tempCx100 = adcToTempCx100(adc);

  if (lastRateMs == 0) {
    lastRateMs = now;
    lastRateTempCx100 = tempCx100;
    tempRateCPerSec = 0.0f;
  } else if (now != lastRateMs) {
    float dt = (now - lastRateMs) / 1000.0f;
    tempRateCPerSec = ((tempCx100 - lastRateTempCx100) * 0.01f) / dt;
    lastRateMs = now;
    lastRateTempCx100 = tempCx100;
  }

  if (runtimeExpired) {
    pumpOnCmd = false;
    updatePumpTelemetry(now, adc, tempCx100);
    static uint32_t lastRuntimePrint = 0;
    if (now - lastRuntimePrint > 1000) {
      lastRuntimePrint = now;
      printCsvRow(CSV_SAMPLE, now, adc, tempCx100);
    }
    delay(1000);
    return;
  }

  if (sensorFaultActive) {
    forceSystemOff();
    if (!wasSensorFaultActive) {
      printCsvRow(CSV_SENSOR_FAULT, now, adc, tempCx100);
    }
    updatePumpTelemetry(now, adc, tempCx100);
    static uint32_t lastSensorFaultPrint = 0;
    if (now - lastSensorFaultPrint > 1000) {
      lastSensorFaultPrint = now;
      printCsvRow(CSV_SAMPLE, now, adc, tempCx100);
    }
    delay(1000);
    return;
  }

  if (manualKillActive) {
    forceSystemOff();
    updatePumpTelemetry(now, adc, tempCx100);
    static uint32_t lastManualKillPrint = 0;
    if (now - lastManualKillPrint > 1000) {
      lastManualKillPrint = now;
      printCsvRow(CSV_SAMPLE, now, adc, tempCx100);
    }
    delay(1000);
    return;
  }

  if (!heaterEnabled && !motorEnabled) {
    // Remain observably OFF while continuing to service serial commands and
    // publish telemetry. No controller or pump output is evaluated here.
    forceSystemOff();
    updatePumpTelemetry(now, adc, tempCx100);
    static uint32_t lastOffPrint = 0;
    if (now - lastOffPrint > 1000) {
      lastOffPrint = now;
      printCsvRow(CSV_SAMPLE, now, adc, tempCx100);
    }
    delay(1);
    return;
  }

  // ----- CONTROL UPDATE TIMING -----
  if ((now - lastControlMs) >= CONTROL_DT_MS) {
    lastControlMs = now;

    // Note: sensorBad is not meaningful here because adcToTempCx100() clamps.
    bool hardKill  = (tempCx100 >= HEATER_KILL_Cx100);
    bool wasHardKillActive = hardKillActive;
    hardKillActive = hardKill;
    uint8_t pwmCmd = 0;

    if (hardKill) {
      forceSystemOff();
      pwmCmd = 0;
      if (!wasHardKillActive) {
        printCsvRow(CSV_HARD_KILL, now, adc, tempCx100);
      }
    } else if (heaterEnabled) {
      if (controlMode == CTRL_PID_RAMP || controlMode == CTRL_PID_HOLD) {
        bool useMpc = controlMode == CTRL_PID_HOLD && mpcOverrideFresh(mpcOverride, now);
        if (useMpc) {
          int16_t mpcControlTargetCx100 = mpcOverride.preheatTargetCx100;
          if (tempCx100 >= OFF_LOCKOUT_HIGH_Cx100) heaterLockout = true;
          if (heaterLockout && tempCx100 <= OFF_LOCKOUT_LOW_Cx100) heaterLockout = false;

          if (heaterLockout || tempCx100 >= mpcTemperatureCeilingCx100(mpcControlTargetCx100)) {
            pwmCmd = 0;
          } else {
            pwmCmd = mpcOverride.pwm;
            if (tempCx100 < HEATER_BIAS_MAX_Cx100) {
              pwmCmd = applyMotorBias(pwmCmd, now);
            }
          }

          // Keep the local controller ready for a smooth watchdog fallback.
          pidIntegral = 0.0f;
          pidLastTempC = tempCx100 / 100.0f;
          pidLastMs = now;
        } else {
          if (mpcOverride.active) clearMpcOverride(mpcOverride);
          pwmCmd = computePidPwm(tempCx100, now);
          if (tempCx100 < HEATER_BIAS_MAX_Cx100) {
            pwmCmd = applyMotorBias(pwmCmd, now);
          }
        }
      } else {
        // During autotune, keep motor ON as required, but do not distort relay data
        // with extra feedforward bias. Warmup/relay remains clean heater command.
        pwmCmd = computeAutotunePwm(tempCx100, now);
      }
      heating = (pwmCmd > 0);
    } else {
      heating = false;
      pwmCmd = 0;
    }

    if (!heating) pwmCmd = 0;
    heaterSet(pwmCmd);
  }

  // ----- MOTOR TIMER -----
  bool pumpWasAllowed = pumpTempAllowed;
  // The pump window follows the operator setpoint (SETPOINT command).
  int16_t pumpEnableCx100 = targetSetpointCx100;
  int16_t pumpDisableCx100 = pumpDisableForSetpoint(targetSetpointCx100);
  if (controlMode == CTRL_PID_HOLD && mpcOverrideFresh(mpcOverride, now) &&
      mpcOverride.preheatTargetCx100 > pumpEnableCx100) {
    pumpEnableCx100 = mpcOverride.preheatTargetCx100;
  }
  bool mlPreheatWaiting = pumpEnableCx100 > targetSetpointCx100 &&
      !pumpOnCmd && tempCx100 < pumpEnableCx100;
  if (!heaterEnabled) {
    // Pump-only operation: not gated on bath temperature.
    pumpTempAllowed = standalonePumpAllowed(tempCx100);
  } else if (mlPreheatWaiting) {
    pumpTempAllowed = false;
  } else {
    pumpTempAllowed = nextPumpTempAllowedBand(pumpTempAllowed, tempCx100,
                                              pumpEnableCx100, pumpDisableCx100);
  }

  if (!pumpWasAllowed && pumpTempAllowed) {
    motorCycleStart = now;
  }

  if (motorEnabled && pumpTempAllowed) {
    if ((now - motorCycleStart) >= MOTOR_PERIOD_MS) {
      motorCycleStart = now;
    }
    pumpOnCmd = isMotorOnNow(now);
    if (pumpOnCmd) {
      pumpCmdPwm = computePumpPwm(now);
      motorSetPwm(pumpCmdPwm);
    } else {
      pumpCmdPwm = 0;
      motorSet(false);
    }
  } else {
    pumpOnCmd = false;
    pumpCmdPwm = 0;
    motorSet(false);
  }

  updatePumpTelemetry(now, adc, tempCx100);


  if (lastPwm == 0) {
    digitalWrite(HEATER_PWM_PIN, LOW);
  }

  static uint32_t lastPrint = 0;
  if (now - lastPrint > 1000) {
    lastPrint = now;

    printCsvRow(CSV_SAMPLE, now, adc, tempCx100);
  }
}
