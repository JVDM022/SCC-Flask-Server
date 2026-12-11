# scc-control-platform

A small SCADA-like research control platform for a thermal SCC/corrosion test rig. Arduino SCC firmware owns rig safety and fallback control, while an Intel NUC USB gateway handles communications to the Flask backend. PostgreSQL stores the time series, and the backend derives alarms, pump-cycle statistics, ML temperature predictions, and guarded MPC heater PWM recommendations. The React HMI dashboard provides live monitoring, trends, alarms, events, ML predictions, MPC output, firmware updates, and equipment health views.

## Architecture

```text
Arduino SCC controller -> USB serial -> Intel NUC gateway -> Flask API -> PostgreSQL
                                                                  |-> alarms and events
                                                                  |-> pump-cycle extraction
                                                                  |-> ML prediction
                                                                  |-> guarded MPC (opt-in)
                                                                  |-> React HMI dashboard
```


## Docker Setup

```bash
docker compose up --build
```

Backend: `http://localhost:5050`  
Frontend: `http://localhost:5173`

## Frontend HMI

The HMI is a React + Vite + TypeScript app in `frontend/hmi-dashboard`. It uses React Query for API polling, Plotly for dark engineering charts, and modular dashboard pages for operations, analytics, ML models, MPC, digital twin simulation, equipment health, event intelligence, and settings.

```bash
cd frontend/hmi-dashboard
npm install
npm run dev
```

## Live Telemetry

The default live path reads Arduino CSV telemetry over USB on the Intel NUC and posts parsed JSON to Flask:

```bash
cd backend
python -m app.services.nuc_gateway --serial-port /dev/ttyACM0 --api-base-url http://localhost:5000
```

Set `API_WRITE_KEY` in both the backend and gateway environment when write authentication is enabled. Common NUC gateway variables:

```text
NUC_SERIAL_PORT=/dev/ttyACM0
NUC_SERIAL_BAUD=115200
SCC_API_BASE_URL=http://localhost:5000
NUC_DEVICE_ID=intel-nuc-gateway
NUC_AVRDUDE_COMMAND=avrdude
NUC_ARDUINO_UPLOAD_BAUD=115200
```

Legacy ESP32 relay telemetry is still supported through MQTT. Devices publish JSON to:

```text
scc/site/<site_id>/rig/<rig_id>/device/<device_id>/telemetry
```

The Flask backend subscribes to Mosquitto when `MQTT_ENABLED=1`, parses MQTT payloads, stores telemetry, and derives alarms, pump-cycle records, ML predictions, and MPC recommendations.

## API Endpoints

- `GET /api/latest`: latest telemetry row.
- `GET /api/history?minutes=60`: telemetry history for plotting.
- `GET /api/events?limit=100`: pump and hard-kill events.
- `GET /api/alarms/active`: active alarms.
- `GET /api/pump-cycles`: extracted pump cycle statistics.
- `GET /api/ml/prediction`: predicted temperatures for +1s, +5s, and +10s when models exist.
- `GET /api/mpc/status`: closed-loop enablement, model horizons, watchdog, and latest command state.
- `GET /api/mpc/recommendation`: advisory heater PWM recommendation.
- `GET /api/control/setpoint`: current operator target temperature and allowed range.
- `POST /api/control/setpoint`: queue a new target temperature (120 to 128.5 C).
- `POST /api/control/power`: queue a whole-system (heater + pump) on/off command through the Intel NUC gateway.
- `POST /api/control/heater`: queue a heater-only on/off command.
- `POST /api/control/pump`: queue a pump-only on/off command.
- `POST /api/control/manual-kill`: latch or release the emergency stop.
- `GET /api/control/commands`: recent control commands and whether the NUC gateway has delivered them.
- `POST /api/telemetry`: JSON telemetry ingest used by the Intel NUC gateway and development tools.
- `POST /api/telemetry/csv`: development/manual CSV import, not the live ESP32 path.

## Telemetry Format

Live MQTT telemetry is JSON. The development CSV import endpoint accepts CSV with or without a header. Headerless rows are parsed using this exact order:

```text
event,ms,temp_c,adc,dtemp_c_per_s,setpoint_c,mode,heater_pwm,heating,heater_lockout,pump_enabled,pump_allowed,pump_on,motor_pwm,motor_on_ms,motor_period_ms,temp_before_pump_c,min_temp_after_pump_c,last_pump_drop_c,recovery_time_s,manual_kill,hard_kill,uptime_s
```

Example:

```text
0,123456,126.42,222,-0.1300,125.00,3,184,1,0,1,1,0,155,150,30000,127.20,124.80,2.40,18.50,0,0,300
```

Event codes: `0` normal sample, `1` pump start, `2` pump end, `3` pump recovered, `4` hard kill, `5` sensor fault.

## Safety Philosophy

Arduino firmware and hardware own hard safety. Flask, ML, MPC, and the Intel NUC gateway are never the only protection layer. Closed-loop MPC is disabled by default (`MPC_CLOSED_LOOP_ENABLED=0`). When enabled, it only sends PWM overrides in PID-hold mode with ten contiguous telemetry samples and a loaded 5-second model. The Arduino expires an override after 3.5 seconds and returns to local PID. Heater lockout, a target-plus-0.5 C ceiling, manual kill, sensor fault, the optional runtime limit, and hard kill remain local firmware overrides.

The continuous-operation build sets `ENABLE_RUNTIME_LIMIT=0`, so it does not force a shutdown after 96 hours. Set the flag to `1` to restore that behavior. Manual kill, ADC/thermistor fault detection, heater lockout, and the hard temperature kill remain active regardless of this setting. Arduino `millis()` telemetry wraps normally after approximately 49.7 days.

The trained model is observational, so the backend also enforces a physically directed recovery floor: at least PWM 184 when temperature is 2 C or more below setpoint, and at least PWM 128 when it is 0.5 C or more below setpoint. This prevents a reverse-causality artifact in the training data from selecting zero heat during recovery.

Before each pump cycle, the backend also probes the 5-second model with a simulated pump-start state. It combines the predicted drop with the last measured pump drop and calculates `preheat target = setpoint + drop`, capped by `MPC_PREHEAT_MAX_C`. The Arduino waits for this target before re-enabling the pump. Its compile-time `MPC_PREHEAT_LIMIT_Cx100`, lockout, and hard-kill thresholds remain independent limits; changing the validated safety envelope requires reviewing all of them together.


## Manual Emergency Control

The Arduino starts in a fail-safe OFF state. The Operations HMI queues `SET_ON 1` to enable both heater control and the pump timer, and `SET_ON 0` to turn both outputs off. `KILL 1` immediately latches the system OFF; after `KILL 0`, the operator must deliberately select Turn On again. Set `API_WRITE_KEY` on the backend and `VITE_API_WRITE_KEY` on the frontend to the same value when command authentication is enabled. The NUC gateway polls:

```text
/api/firmware/commands/next?device=nuc
```

Pending manual kill and setpoint commands are delivered through that endpoint before Arduino OTA commands. Existing ESP32 relay firmware can still poll with `device=esp32` for legacy deployments.

## Dependency Explanation

- Flask: API server
- SQLAlchemy: ORM
- PostgreSQL: database
- pandas/numpy: data processing
- scikit-learn: ML models
- joblib: model persistence
- matplotlib/plotly: visualization
- APScheduler: background jobs
- pytest: testing
- xgboost/lightgbm: advanced ML models
