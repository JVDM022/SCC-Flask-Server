# SCC-V1.4 Arduino Firmware

This firmware controls the Arduino Uno side of the SCC controller and emits CSV
telemetry over UART.

## Startup and Power Commands

The controller always boots with the heater and pump off. Nothing runs until
it receives a start command over UART:

| Command | Effect |
| --- | --- |
| `SET_ON 1` / `SET_ON 0` | Heater and pump on / both off |
| `SET_HEATER 1` / `SET_HEATER 0` | Heater only; the pump is left as it is |
| `SET_PUMP 1` / `SET_PUMP 0` | Pump only; the heater is left as it is |
| `KILL 1` / `KILL 0` | Latch / release the emergency stop |
| `SETPOINT 126.50` | Set the target temperature (120.00 to 128.50 C, otherwise ignored) |

`KILL 1` turns both outputs off and latches the emergency stop; after `KILL 0`
the rig stays off until a new start command arrives. Start commands are
refused while the emergency stop, a sensor fault, or the runtime limit is
active.

The first heater start runs the relay autotune. Later heater restarts keep the
tuned gains and go straight to the PID ramp instead of repeating the autotune.

The setpoint is not stored on the Arduino and returns to 125 C at every boot.
The Intel NUC gateway sends the operator's last setpoint again whenever it sees
the Arduino boot (its CSV header line).

Pump behaviour depends on the heater:

- **Heater on:** the pump is temperature-gated. It doses only once the bath
  reaches the setpoint (125 C by default) and stops 2 C below it, never lower
  than 120 C, so it never cools a bath that is still heating.
- **Heater off (pump only):** the pump runs its normal dosing cycle
  (1 s every 30 s) whatever the bath temperature. The 130 C hard kill still
  applies.

## ESP32-Driven Firmware Update Prep

The optional `ENABLE_SOFTWARE_BOOTLOADER_ENTRY` feature adds a small UART command
entry point for an ESP32 to request a safe reset handoff before programming the
Arduino.

This does not flash the Arduino from the Arduino firmware. The ESP32 must act as
the programmer and provide the upload protocol.

When enabled, the Arduino accepts either command line:

```text
ENTER_BOOTLOADER
OTA_PREPARE
```

On a recognized command, the firmware:

- sets heater PWM to `0`
- turns the motor/pump off
- disables normal control outputs
- prints `OTA_READY`
- flushes serial output
- triggers an ATmega328P watchdog reset

The feature is disabled by default so normal builds keep UART output as CSV
telemetry only. Enable it explicitly at compile time, for example:

```ini
build_flags =
  -DENABLE_SOFTWARE_BOOTLOADER_ENTRY=1
```

For a reliable production update path, wire an ESP32 GPIO to the Arduino RESET
line and use that GPIO for bootloader entry/reset timing. Software reset into the
bootloader is bootloader-dependent and can be less reliable than a hardware
reset pulse.
