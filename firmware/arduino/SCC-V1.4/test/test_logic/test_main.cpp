#include <Arduino.h>
#include <unity.h>
#include "config.h"
#include "bootloader_entry.h"
#include "mpc_override.h"
#include "pump_policy.h"
#include "telemetry_schema.h"
#include "temperature.h"

// Keep function tests explicit so the native suite does not need to build
// the Arduino sketch entrypoint in src/main.cpp.
#include "../../src/controller.cpp"
#include "../../src/bootloader_entry.cpp"
#include "../../src/temperature.cpp"

static uint8_t countCsvColumns(const char *header) {
  uint8_t columns = 1;
  while (*header) {
    if (*header == ',') {
      columns++;
    }
    header++;
  }
  return columns;
}

static const char *csvColumnAt(const char *header, uint8_t index, char *buf, size_t bufLen) {
  uint8_t current = 0;
  size_t out = 0;

  while (*header && current < index) {
    if (*header == ',') {
      current++;
    }
    header++;
  }

  while (*header && *header != ',' && out < (bufLen - 1)) {
    buf[out++] = *header++;
  }
  buf[out] = '\0';
  return buf;
}

void test_adc_to_temp_uses_calibrated_fit() {
  TEST_ASSERT_EQUAL_INT16(16797, adcToTempCx100(0));
  TEST_ASSERT_EQUAL_INT16(9313, adcToTempCx100(400));
}

void test_adc_to_temp_rounds_negative_values() {
  TEST_ASSERT_EQUAL_INT16(-5, adcToTempCx100(898));
}

void test_adc_to_temp_clamps_low_end() {
  TEST_ASSERT_EQUAL_INT16(MIN_Cx100, adcToTempCx100(1023));
}

void test_adc_sensor_fault_detects_rail_values() {
  TEST_ASSERT_TRUE(adcIndicatesSensorFault(0));
  TEST_ASSERT_TRUE(adcIndicatesSensorFault(ADC_SENSOR_FAULT_LOW));
  TEST_ASSERT_FALSE(adcIndicatesSensorFault(ADC_SENSOR_FAULT_LOW + 1));
  TEST_ASSERT_FALSE(adcIndicatesSensorFault(ADC_SENSOR_FAULT_HIGH - 1));
  TEST_ASSERT_TRUE(adcIndicatesSensorFault(ADC_SENSOR_FAULT_HIGH));
  TEST_ASSERT_TRUE(adcIndicatesSensorFault(1023));
}

void test_adc_sensor_fault_uses_recovery_hysteresis() {
  TEST_ASSERT_TRUE(adcIndicatesSensorFault(ADC_SENSOR_RECOVER_LOW, true));
  TEST_ASSERT_FALSE(adcIndicatesSensorFault(ADC_SENSOR_RECOVER_LOW + 1, true));
  TEST_ASSERT_FALSE(adcIndicatesSensorFault(ADC_SENSOR_RECOVER_HIGH - 1, true));
  TEST_ASSERT_TRUE(adcIndicatesSensorFault(ADC_SENSOR_RECOVER_HIGH, true));
}

void test_pump_temperature_gate_enables_with_headroom() {
  TEST_ASSERT_FALSE(nextPumpTempAllowed(false, PUMP_ENABLE_Cx100 - 1));
  TEST_ASSERT_TRUE(nextPumpTempAllowed(false, PUMP_ENABLE_Cx100));
  TEST_ASSERT_TRUE(nextPumpTempAllowed(false, SAFE_TEMP_HIGH_Cx100 - 1));
}

void test_pump_temperature_gate_can_wait_for_ml_preheat_target() {
  TEST_ASSERT_FALSE(nextPumpTempAllowedAt(false, MPC_PREHEAT_LIMIT_Cx100 - 1,
                                         MPC_PREHEAT_LIMIT_Cx100));
  TEST_ASSERT_TRUE(nextPumpTempAllowedAt(false, MPC_PREHEAT_LIMIT_Cx100,
                                        MPC_PREHEAT_LIMIT_Cx100));
}

void test_pump_enable_threshold_matches_operating_setpoint() {
  TEST_ASSERT_EQUAL_INT16(SETPOINT_Cx100, PUMP_ENABLE_Cx100);
}

void test_pump_temperature_gate_uses_low_hysteresis() {
  TEST_ASSERT_TRUE(nextPumpTempAllowed(true, PUMP_DISABLE_Cx100 + 1));
  TEST_ASSERT_FALSE(nextPumpTempAllowed(true, PUMP_DISABLE_Cx100));
}

void test_pump_window_follows_setpoint() {
  // Default 125 C setpoint keeps the original 125 C / 123 C window.
  TEST_ASSERT_EQUAL_INT16(PUMP_DISABLE_Cx100, pumpDisableForSetpoint(SETPOINT_Cx100));
  // A 127 C setpoint stops the pump at 125 C.
  TEST_ASSERT_EQUAL_INT16(12500, pumpDisableForSetpoint(12700));
  TEST_ASSERT_FALSE(nextPumpTempAllowedBand(false, 12650, 12700, 12500));
  TEST_ASSERT_TRUE(nextPumpTempAllowedBand(false, 12700, 12700, 12500));
  TEST_ASSERT_FALSE(nextPumpTempAllowedBand(true, 12500, 12700, 12500));
  // A 121 C setpoint never lets the pump pull the bath below the safe low limit.
  TEST_ASSERT_EQUAL_INT16(SAFE_TEMP_LOW_Cx100, pumpDisableForSetpoint(12100));
}

void test_pump_temperature_gate_blocks_upper_limit() {
  TEST_ASSERT_FALSE(nextPumpTempAllowed(false, SAFE_TEMP_HIGH_Cx100));
  TEST_ASSERT_FALSE(nextPumpTempAllowed(true, SAFE_TEMP_HIGH_Cx100));
}

void test_pump_pwm_has_startup_kick_then_normal_pwm() {
  TEST_ASSERT_TRUE(MOTOR_START_MS < MOTOR_ON_MS);
  TEST_ASSERT_EQUAL_UINT8(MOTOR_START_PWM, pumpPwmForPhase(0));
  TEST_ASSERT_EQUAL_UINT8(MOTOR_START_PWM, pumpPwmForPhase(MOTOR_START_MS - 1));
  TEST_ASSERT_EQUAL_UINT8(MOTOR_PWM, pumpPwmForPhase(MOTOR_START_MS));
  TEST_ASSERT_EQUAL_UINT8(MOTOR_PWM, pumpPwmForPhase(MOTOR_ON_MS - 1));
  TEST_ASSERT_EQUAL_UINT8(0, pumpPwmForPhase(MOTOR_ON_MS));
}

void test_motor_timer_uses_enabled_state_and_cycle_phase() {
  motorEnabled = false;
  motorCycleStart = 1000;
  TEST_ASSERT_FALSE(isMotorOnNow(1000));

  motorEnabled = true;
  TEST_ASSERT_TRUE(isMotorOnNow(1000));
  TEST_ASSERT_TRUE(isMotorOnNow(1000 + MOTOR_ON_MS - 1));
  TEST_ASSERT_FALSE(isMotorOnNow(1000 + MOTOR_ON_MS));
}

void test_motor_prebias_window_is_only_before_cycle_end() {
  motorEnabled = false;
  motorCycleStart = 5000;
  TEST_ASSERT_FALSE(isMotorPrebiasWindow(5000 + MOTOR_PERIOD_MS - 1));

  motorEnabled = true;
  TEST_ASSERT_FALSE(isMotorPrebiasWindow(5000));
  TEST_ASSERT_FALSE(isMotorPrebiasWindow(5000 + MOTOR_PERIOD_MS - MOTOR_PREBIAS_MS - 1));
  TEST_ASSERT_TRUE(isMotorPrebiasWindow(5000 + MOTOR_PERIOD_MS - MOTOR_PREBIAS_MS));
  TEST_ASSERT_TRUE(isMotorPrebiasWindow(5000 + MOTOR_PERIOD_MS - 1));
  TEST_ASSERT_FALSE(isMotorPrebiasWindow(5000 + MOTOR_PERIOD_MS));
}

void test_motor_bias_adds_prebias_and_on_bias_with_pwm_clamp() {
  motorEnabled = true;
  motorCycleStart = 1000;

  TEST_ASSERT_EQUAL_UINT8(10 + MOTOR_HEAT_BIAS_ON, applyMotorBias(10, 1000));
  TEST_ASSERT_EQUAL_UINT8(10 + MOTOR_HEAT_BIAS_PRE,
                          applyMotorBias(10, 1000 + MOTOR_PERIOD_MS - MOTOR_PREBIAS_MS));
  TEST_ASSERT_EQUAL_UINT8(HEATER_PWM_MAX, applyMotorBias(HEATER_PWM_MAX, 1000));
}

void test_mpc_override_clamps_to_firmware_heater_limit() {
  MpcOverrideState state = {false, 0, 0, 0};
  setMpcOverride(state, 255, MPC_PREHEAT_LIMIT_Cx100, SETPOINT_Cx100, 1000);

  TEST_ASSERT_TRUE(state.active);
  TEST_ASSERT_EQUAL_UINT8(HEATER_PWM_MAX, state.pwm);
  TEST_ASSERT_EQUAL_INT16(MPC_PREHEAT_LIMIT_Cx100, state.preheatTargetCx100);
}

void test_mpc_override_expires_and_can_be_cleared() {
  MpcOverrideState state = {false, 0, 0, 0};
  setMpcOverride(state, 128, MPC_PREHEAT_LIMIT_Cx100 + 500, SETPOINT_Cx100, 1000);

  TEST_ASSERT_TRUE(mpcOverrideFresh(state, 1000 + MPC_COMMAND_TIMEOUT_MS));
  TEST_ASSERT_FALSE(mpcOverrideFresh(state, 1000 + MPC_COMMAND_TIMEOUT_MS + 1));
  clearMpcOverride(state);
  TEST_ASSERT_FALSE(mpcOverrideFresh(state, 1001));
  TEST_ASSERT_EQUAL_UINT8(0, state.pwm);
  TEST_ASSERT_EQUAL_INT16(0, state.preheatTargetCx100);
}

void test_mpc_preheat_limit_never_pushes_below_operator_setpoint() {
  MpcOverrideState state = {false, 0, 0, 0};
  int16_t raisedOperatorSetpoint = MPC_PREHEAT_LIMIT_Cx100 + 25;
  setMpcOverride(state, 128, MPC_PREHEAT_LIMIT_Cx100,
                 raisedOperatorSetpoint, 1000);

  TEST_ASSERT_EQUAL_INT16(raisedOperatorSetpoint, state.preheatTargetCx100);
}

void test_mpc_temperature_ceiling_is_bounded_by_lockout() {
  TEST_ASSERT_EQUAL_INT16(SETPOINT_Cx100 + MPC_MAX_OVERSHOOT_Cx100,
                          mpcTemperatureCeilingCx100(SETPOINT_Cx100));
  TEST_ASSERT_EQUAL_INT16(OFF_LOCKOUT_HIGH_Cx100,
                          mpcTemperatureCeilingCx100(OFF_LOCKOUT_HIGH_Cx100));
}

void test_telemetry_mode_reports_off_until_system_is_enabled() {
  controlMode = CTRL_AUTOTUNE_WARMUP;
  heaterEnabled = false;
  motorEnabled = false;
  TEST_ASSERT_EQUAL_UINT8(0, telemetryControlModeCode());

  // Pump-only operation leaves the thermal controller mode OFF.
  motorEnabled = true;
  TEST_ASSERT_EQUAL_UINT8(0, telemetryControlModeCode());

  heaterEnabled = true;
  TEST_ASSERT_EQUAL_UINT8(1, telemetryControlModeCode());
  controlMode = CTRL_PID_HOLD;
  TEST_ASSERT_EQUAL_UINT8(4, telemetryControlModeCode());
}

void test_reset_autotune_restores_initial_controller_state() {
  activeSetpointCx100 = SETPOINT_Cx100;
  controlMode = CTRL_PID_HOLD;
  pidIntegral = 12.0f;
  heaterLockout = true;
  heating = true;

  resetAutotune(12345);

  TEST_ASSERT_EQUAL_UINT8(CTRL_AUTOTUNE_WARMUP, controlMode);
  TEST_ASSERT_EQUAL_UINT32(12345, autotuneStartMs);
  TEST_ASSERT_EQUAL_INT16(PID_RAMP_START_Cx100, activeSetpointCx100);
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, pidIntegral);
  TEST_ASSERT_FALSE(heaterLockout);
  TEST_ASSERT_FALSE(heating);
}

void test_autotune_warmup_pwm_and_relay_transition() {
  resetAutotune(1000);

  TEST_ASSERT_EQUAL_UINT8(AUTOTUNE_HEAT_PWM, computeAutotunePwm(AUTOTUNE_WARMUP_Cx100 - 1, 1100));
  TEST_ASSERT_EQUAL_UINT8(AUTOTUNE_HEAT_PWM, computeAutotunePwm(AUTOTUNE_WARMUP_Cx100, 1200));
  TEST_ASSERT_EQUAL_UINT8(CTRL_AUTOTUNE_RELAY, controlMode);
}

void test_autotune_timeout_switches_to_pid_ramp() {
  resetAutotune(1000);

  TEST_ASSERT_EQUAL_UINT8(0, computeAutotunePwm(AUTOTUNE_WARMUP_Cx100 - 1,
                                                1000 + AUTOTUNE_TIMEOUT_MS + 1));
  TEST_ASSERT_EQUAL_UINT8(CTRL_PID_RAMP, controlMode);
  TEST_ASSERT_EQUAL_INT16(PID_RAMP_START_Cx100, activeSetpointCx100);
}

void test_heater_restart_before_autotune_runs_autotune() {
  autotuneDone = false;
  controlMode = CTRL_PID_HOLD;

  resumeHeaterControl(5000);

  TEST_ASSERT_FALSE(autotuneCompleted());
  TEST_ASSERT_EQUAL_UINT8(CTRL_AUTOTUNE_WARMUP, controlMode);
  TEST_ASSERT_EQUAL_UINT32(5000, autotuneStartMs);
}

void test_heater_restart_after_autotune_resumes_pid_ramp() {
  resetAutotune(1000);
  (void)computeAutotunePwm(AUTOTUNE_WARMUP_Cx100 - 1, 1000 + AUTOTUNE_TIMEOUT_MS + 1);
  TEST_ASSERT_TRUE(autotuneCompleted());

  controlMode = CTRL_PID_HOLD;
  activeSetpointCx100 = SETPOINT_Cx100;
  pidIntegral = 25.0f;
  pidLastMs = 4000;
  heaterLockout = true;

  resumeHeaterControl(9000);

  TEST_ASSERT_EQUAL_UINT8(CTRL_PID_RAMP, controlMode);
  TEST_ASSERT_EQUAL_INT16(PID_RAMP_START_Cx100, activeSetpointCx100);
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, pidIntegral);
  TEST_ASSERT_EQUAL_UINT32(0, pidLastMs);
  TEST_ASSERT_FALSE(heaterLockout);
  autotuneDone = false;
}

void test_standalone_pump_ignores_low_bath_temperature() {
  TEST_ASSERT_TRUE(standalonePumpAllowed(2500));
  TEST_ASSERT_TRUE(standalonePumpAllowed(PUMP_DISABLE_Cx100));
  TEST_ASSERT_FALSE(standalonePumpAllowed(SAFE_TEMP_HIGH_Cx100));
}

void test_pid_first_sample_initializes_without_output() {
  resetAutotune(1000);
  controlMode = CTRL_PID_RAMP;
  pidLastMs = 0;

  TEST_ASSERT_EQUAL_UINT8(0, computePidPwm(PID_RAMP_START_Cx100 - 100, 2000));
  TEST_ASSERT_EQUAL_UINT32(2000, pidLastMs);
}

void test_pid_lockout_disables_output_and_clears_integral() {
  resetAutotune(1000);
  controlMode = CTRL_PID_HOLD;
  activeSetpointCx100 = SETPOINT_Cx100;
  pidIntegral = 30.0f;
  pidLastMs = 2000;
  pidLastTempC = OFF_LOCKOUT_HIGH_Cx100 / 100.0f;

  TEST_ASSERT_EQUAL_UINT8(0, computePidPwm(OFF_LOCKOUT_HIGH_Cx100, 3000));
  TEST_ASSERT_TRUE(heaterLockout);
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.0f, pidIntegral);
}

void test_pid_ramp_advances_to_final_hold() {
  resetAutotune(1000);
  controlMode = CTRL_PID_RAMP;
  targetSetpointCx100 = SETPOINT_Cx100;
  activeSetpointCx100 = targetSetpointCx100 - 1;
  pidLastMs = 2000;
  pidLastTempC = (targetSetpointCx100 - 200) / 100.0f;

  (void)computePidPwm(targetSetpointCx100 - 200, 3000);

  TEST_ASSERT_EQUAL_INT16(targetSetpointCx100, activeSetpointCx100);
  TEST_ASSERT_EQUAL_UINT8(CTRL_PID_HOLD, controlMode);
}

void test_runtime_setpoint_rejects_out_of_safe_band() {
  targetSetpointCx100 = SETPOINT_Cx100;

  TEST_ASSERT_FALSE(setTargetSetpointCx100(SAFE_TEMP_LOW_Cx100 - 1));
  TEST_ASSERT_FALSE(setTargetSetpointCx100(OFF_LOCKOUT_HIGH_Cx100 + 1));
  TEST_ASSERT_EQUAL_INT16(SETPOINT_Cx100, targetSetpointCx100);
}

void test_continuous_operation_build_disables_runtime_limit() {
  TEST_ASSERT_EQUAL_INT(0, ENABLE_RUNTIME_LIMIT);
}

void test_runtime_setpoint_updates_target_and_can_restart_ramp() {
  resetAutotune(1000);
  controlMode = CTRL_PID_HOLD;
  activeSetpointCx100 = SAFE_TEMP_LOW_Cx100;

  TEST_ASSERT_TRUE(setTargetSetpointCx100(SAFE_TEMP_LOW_Cx100 + 200));

  TEST_ASSERT_EQUAL_INT16(SAFE_TEMP_LOW_Cx100 + 200, targetSetpointCx100);
  TEST_ASSERT_EQUAL_UINT8(CTRL_PID_RAMP, controlMode);
}

void test_telemetry_header_column_count_matches_schema_constant() {
  TEST_ASSERT_EQUAL_UINT8(TELEMETRY_CSV_COLUMNS, countCsvColumns(TELEMETRY_CSV_HEADER));
}

void test_telemetry_header_uses_expected_column_order() {
  const char *expected[] = {
    "event",
    "ms",
    "temp_c",
    "adc",
    "dtemp_c_per_s",
    "setpoint_c",
    "mode",
    "heater_pwm",
    "heating",
    "heater_lockout",
    "pump_enabled",
    "pump_allowed",
    "pump_on",
    "motor_pwm",
    "motor_on_ms",
    "motor_period_ms",
    "temp_before_pump_c",
    "min_temp_after_pump_c",
    "last_pump_drop_c",
    "recovery_time_s",
    "manual_kill",
    "hard_kill",
    "uptime_s",
  };
  char column[32];

  for (uint8_t i = 0; i < TELEMETRY_CSV_COLUMNS; i++) {
    TEST_ASSERT_EQUAL_STRING(expected[i], csvColumnAt(TELEMETRY_CSV_HEADER, i, column, sizeof(column)));
  }
}

void test_bootloader_entry_accepts_supported_commands() {
  TEST_ASSERT_TRUE(isBootloaderEntryCommand("ENTER_BOOTLOADER"));
  TEST_ASSERT_TRUE(isBootloaderEntryCommand("OTA_PREPARE"));
  TEST_ASSERT_TRUE(isBootloaderEntryCommand(" enter_bootloader "));
  TEST_ASSERT_TRUE(isBootloaderEntryCommand("\tota_prepare\t"));
}

void test_bootloader_entry_rejects_other_lines() {
  TEST_ASSERT_FALSE(isBootloaderEntryCommand(NULL));
  TEST_ASSERT_FALSE(isBootloaderEntryCommand(""));
  TEST_ASSERT_FALSE(isBootloaderEntryCommand("STATUS"));
  TEST_ASSERT_FALSE(isBootloaderEntryCommand("OTA_PREPARE_NOW"));
  TEST_ASSERT_FALSE(isBootloaderEntryCommand("ENTER_BOOTLOADER EXTRA"));
}

static void runFunctionTests() {
  RUN_TEST(test_adc_to_temp_uses_calibrated_fit);
  RUN_TEST(test_adc_to_temp_rounds_negative_values);
  RUN_TEST(test_adc_to_temp_clamps_low_end);
  RUN_TEST(test_adc_sensor_fault_detects_rail_values);
  RUN_TEST(test_adc_sensor_fault_uses_recovery_hysteresis);
  RUN_TEST(test_pump_temperature_gate_enables_with_headroom);
  RUN_TEST(test_pump_temperature_gate_can_wait_for_ml_preheat_target);
  RUN_TEST(test_pump_enable_threshold_matches_operating_setpoint);
  RUN_TEST(test_pump_temperature_gate_uses_low_hysteresis);
  RUN_TEST(test_pump_window_follows_setpoint);
  RUN_TEST(test_pump_temperature_gate_blocks_upper_limit);
  RUN_TEST(test_pump_pwm_has_startup_kick_then_normal_pwm);
  RUN_TEST(test_motor_timer_uses_enabled_state_and_cycle_phase);
  RUN_TEST(test_motor_prebias_window_is_only_before_cycle_end);
  RUN_TEST(test_motor_bias_adds_prebias_and_on_bias_with_pwm_clamp);
  RUN_TEST(test_mpc_override_clamps_to_firmware_heater_limit);
  RUN_TEST(test_mpc_override_expires_and_can_be_cleared);
  RUN_TEST(test_mpc_preheat_limit_never_pushes_below_operator_setpoint);
  RUN_TEST(test_mpc_temperature_ceiling_is_bounded_by_lockout);
  RUN_TEST(test_telemetry_mode_reports_off_until_system_is_enabled);
  RUN_TEST(test_reset_autotune_restores_initial_controller_state);
  RUN_TEST(test_autotune_warmup_pwm_and_relay_transition);
  RUN_TEST(test_autotune_timeout_switches_to_pid_ramp);
  RUN_TEST(test_heater_restart_before_autotune_runs_autotune);
  RUN_TEST(test_heater_restart_after_autotune_resumes_pid_ramp);
  RUN_TEST(test_standalone_pump_ignores_low_bath_temperature);
  RUN_TEST(test_pid_first_sample_initializes_without_output);
  RUN_TEST(test_pid_lockout_disables_output_and_clears_integral);
  RUN_TEST(test_pid_ramp_advances_to_final_hold);
  RUN_TEST(test_runtime_setpoint_rejects_out_of_safe_band);
  RUN_TEST(test_continuous_operation_build_disables_runtime_limit);
  RUN_TEST(test_runtime_setpoint_updates_target_and_can_restart_ramp);
  RUN_TEST(test_telemetry_header_column_count_matches_schema_constant);
  RUN_TEST(test_telemetry_header_uses_expected_column_order);
  RUN_TEST(test_bootloader_entry_accepts_supported_commands);
  RUN_TEST(test_bootloader_entry_rejects_other_lines);
}

#ifdef ARDUINO
void setup() {
  delay(2000);
  UNITY_BEGIN();
  runFunctionTests();
  UNITY_END();
}

void loop() {
}
#else
int main() {
  UNITY_BEGIN();
  runFunctionTests();
  return UNITY_END();
}
#endif
