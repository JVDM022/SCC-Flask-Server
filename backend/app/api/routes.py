from __future__ import annotations

from datetime import datetime, timedelta

from flask import Blueprint, current_app, jsonify, request

from ..alarms.lifecycle import sync_active_alarms
from ..alarms.rules import evaluate_alarms
from ..database.db import db
from ..database.models import Alarm, ControlCommand, Device, Event, MpcRecommendation, MqttMessageLog, PumpCycle, Telemetry
from ..services.firmware_ota import record_event, status_summary, upsert_heartbeat
from ..services.mqtt_subscriber import mqtt_status
from ..services.mpc_control import (
    get_predictor,
    process_closed_loop,
    recent_telemetry_history,
    recommendation_for,
    runtime_status,
)
from ..services.notification_email import notify_critical_alarms
from ..services.pump_cycles import extract_pump_cycle_from_event
from ..services.telemetry_parser import TELEMETRY_COLUMNS, parse_csv_batch
from .auth import require_api_key

api = Blueprint("api", __name__, url_prefix="/api")

EVENT_NAMES = {
    0: "normal sample",
    1: "pump start",
    2: "pump end",
    3: "pump recovered",
    4: "hard kill",
    5: "sensor fault",
}


def _filter_telemetry_payload(payload: dict) -> dict:
    if not any(key in payload for key in TELEMETRY_COLUMNS):
        raise ValueError("Telemetry payload did not include any telemetry fields.")
    row = {key: payload.get(key) for key in TELEMETRY_COLUMNS}
    for key in ("site_id", "rig_id", "device_id", "mqtt_topic", "raw_payload"):
        if key in payload:
            row[key] = payload[key]
    return row


def _store_telemetry(row: dict, commit: bool = True, run_control: bool = False) -> Telemetry:
    telemetry = Telemetry(**_filter_telemetry_payload(row))
    db.session.add(telemetry)
    db.session.flush()

    event_code = row.get("event")
    if event_code is not None and int(event_code) != 0:
        event_code = int(event_code)
        event_name = EVENT_NAMES.get(event_code, "unknown")
        db.session.add(
            Event(
                event_code=event_code,
                event_name=event_name,
                severity="critical" if event_code in {4, 5} else "info",
                message=f"ESP32 event: {event_name}",
                telemetry_id=telemetry.id,
            )
        )

    alarms = evaluate_alarms(row)
    sync_active_alarms(telemetry, alarms)

    extract_pump_cycle_from_event(telemetry)
    if run_control:
        process_closed_loop(telemetry)
    if commit:
        db.session.commit()
        notify_critical_alarms(current_app._get_current_object(), telemetry, alarms)
    return telemetry


@api.get("/health")
def health():
    return jsonify({"status": "ok"})


@api.get("/mqtt/status")
def api_mqtt_status():
    status = mqtt_status()
    status.update(
        {
            "host": current_app.config["MQTT_HOST"],
            "port": current_app.config["MQTT_PORT"],
            "client_id": current_app.config["MQTT_CLIENT_ID"],
            "base_topic": current_app.config["MQTT_BASE_TOPIC"],
        }
    )
    return jsonify(status)


@api.get("/mqtt/messages")
def api_mqtt_messages():
    limit = request.args.get("limit", default=100, type=int)
    rows = MqttMessageLog.query.order_by(MqttMessageLog.created_at.desc(), MqttMessageLog.id.desc()).limit(max(1, min(limit, 500))).all()
    return jsonify([row.to_dict() for row in rows])


@api.get("/devices")
def api_devices():
    rows = Device.query.order_by(Device.updated_at.desc(), Device.device_id.asc()).all()
    return jsonify([row.to_dict() for row in rows])


@api.get("/devices/<device_id>")
def api_device_detail(device_id: str):
    device = db.session.get(Device, device_id)
    if device is None:
        return jsonify({"status": "not_found", "message": f"Device {device_id} was not found."}), 404
    return jsonify(device.to_dict())


@api.get("/telemetry/latest")
def api_telemetry_latest():
    telemetry = Telemetry.query.order_by(Telemetry.created_at.desc(), Telemetry.id.desc()).first()
    return jsonify(telemetry.to_dict() if telemetry else {"status": "unavailable"})


def firmware_payload() -> tuple[dict, tuple | None]:
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict):
        return {}, (jsonify({"status": "error", "message": "Expected JSON object."}), 400)
    return payload, None


def firmware_response(work):
    try:
        result = work()
        return jsonify(result)
    except ValueError as exc:
        db.session.rollback()
        return jsonify({"status": "error", "message": str(exc)}), 400


@api.post("/telemetry")
@require_api_key
def post_telemetry():
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict):
        return jsonify({"status": "error", "message": "Expected JSON telemetry object."}), 400
    try:
        is_live_nuc_sample = (payload.get("raw_payload") or {}).get("source") == "arduino_usb"
        telemetry = _store_telemetry(payload, run_control=is_live_nuc_sample)
    except ValueError as exc:
        db.session.rollback()
        return jsonify({"status": "error", "message": str(exc)}), 400
    return jsonify({"status": "ok", "id": telemetry.id})


@api.get("/firmware/devices")
def firmware_devices():
    return jsonify({"devices": status_summary()["devices"]})


@api.get("/firmware/status")
def firmware_status():
    return jsonify(status_summary())


@api.post("/firmware/heartbeat")
@require_api_key
def firmware_heartbeat():
    payload, error = firmware_payload()
    if error:
        return error
    return firmware_response(lambda: upsert_heartbeat(payload).to_dict())


@api.post("/firmware/ota-started")
@require_api_key
def firmware_ota_started():
    payload, error = firmware_payload()
    if error:
        return error
    return firmware_response(lambda: record_event(payload, "ota_started", "OTA started").to_dict())


@api.post("/firmware/ota-complete")
@require_api_key
def firmware_ota_complete():
    payload, error = firmware_payload()
    if error:
        return error
    return firmware_response(lambda: record_event(payload, "ota_complete", payload.get("ota_status") or "Version verified").to_dict())


@api.post("/firmware/ota-failed")
@require_api_key
def firmware_ota_failed():
    payload, error = firmware_payload()
    if error:
        return error
    return firmware_response(lambda: record_event(payload, "ota_failed", "Failed").to_dict())


@api.post("/telemetry/csv")
@require_api_key
def post_telemetry_csv():
    text = request.get_data(as_text=True)
    if not text and request.is_json:
        body = request.get_json(silent=True) or {}
        text = body.get("csv", "")
    try:
        rows = parse_csv_batch(text)
        telemetry_ids = [_store_telemetry(row, commit=False).id for row in rows]
        db.session.commit()
    except ValueError as exc:
        db.session.rollback()
        return jsonify({"status": "error", "message": str(exc)}), 400
    return jsonify({"status": "ok", "rows_stored": len(telemetry_ids), "ids": telemetry_ids})


@api.get("/latest")
def latest():
    telemetry = Telemetry.query.order_by(Telemetry.created_at.desc(), Telemetry.id.desc()).first()
    return jsonify(telemetry.to_dict() if telemetry else {"status": "unavailable"})


@api.get("/history")
def history():
    minutes = request.args.get("minutes", default=60, type=int)
    since = datetime.utcnow() - timedelta(minutes=max(1, minutes))
    rows = (
        Telemetry.query.filter(Telemetry.created_at >= since)
        .order_by(Telemetry.created_at.asc(), Telemetry.id.asc())
        .all()
    )
    return jsonify([row.to_dict() for row in rows])


@api.get("/events")
def events():
    limit = request.args.get("limit", default=100, type=int)
    rows = Event.query.order_by(Event.created_at.desc(), Event.id.desc()).limit(max(1, limit)).all()
    return jsonify([row.to_dict() for row in rows])


@api.get("/alarms/active")
def active_alarms():
    rows = Alarm.query.filter_by(active=True).order_by(Alarm.created_at.desc(), Alarm.id.desc()).all()
    return jsonify([row.to_dict() for row in rows])


@api.get("/pump-cycles")
def pump_cycles():
    rows = PumpCycle.query.order_by(PumpCycle.id.desc()).limit(200).all()
    return jsonify([row.to_dict() for row in rows])


@api.get("/ml/prediction")
def ml_prediction():
    telemetry = Telemetry.query.order_by(Telemetry.created_at.desc(), Telemetry.id.desc()).first()
    if telemetry is None:
        return jsonify({"status": "unavailable", "message": "No telemetry rows are available."})
    predictor = get_predictor()
    history = recent_telemetry_history(telemetry)
    return jsonify(predictor.predict_all(telemetry.to_dict(), history=history))


@api.get("/mpc/recommendation")
def mpc_recommendation():
    telemetry = Telemetry.query.order_by(Telemetry.created_at.desc(), Telemetry.id.desc()).first()
    if telemetry is None:
        return jsonify({"status": "unavailable", "message": "No telemetry rows are available."})
    result = recommendation_for(telemetry)
    db.session.add(
        MpcRecommendation(
            current_temp_c=telemetry.temp_c,
            setpoint_c=telemetry.setpoint_c,
            current_pwm=telemetry.heater_pwm,
            recommended_pwm=result.recommended_pwm,
            predicted_temp_c=result.predicted_temp_c,
            cost=result.cost,
        )
    )
    db.session.commit()
    return jsonify(result.to_dict())


@api.get("/mpc/status")
def mpc_status():
    return jsonify(runtime_status())


# Must match the firmware's accepted range (SAFE_TEMP_LOW .. OFF_LOCKOUT_HIGH in
# firmware/arduino/SCC-V1.4/include/config.h); values outside it are ignored there.
SETPOINT_MIN_C = 120.0
SETPOINT_MAX_C = 128.5
DEFAULT_SETPOINT_C = 125.0


def _latest_setpoint_command() -> ControlCommand | None:
    return (
        ControlCommand.query.filter_by(command_type="SETPOINT")
        .order_by(ControlCommand.created_at.desc(), ControlCommand.id.desc())
        .first()
    )


def _setpoint_response(command: ControlCommand | None) -> dict:
    return {
        "setpoint_c": command.setpoint_c if command else DEFAULT_SETPOINT_C,
        "requested": command is not None,
        "applied": bool(command.applied) if command else True,
        "id": command.id if command else None,
        "created_at": command.created_at.isoformat() if command and command.created_at else None,
        "min_c": SETPOINT_MIN_C,
        "max_c": SETPOINT_MAX_C,
        "default_c": DEFAULT_SETPOINT_C,
    }


@api.get("/control/setpoint")
def get_control_setpoint():
    """Operator target temperature (the most recent SETPOINT request)."""
    return jsonify(_setpoint_response(_latest_setpoint_command()))


@api.post("/control/setpoint")
@require_api_key
def control_setpoint():
    payload = request.get_json(silent=True) or {}
    raw = payload.get("setpoint_c")
    if isinstance(raw, bool):
        raw = None
    try:
        setpoint_c = round(float(raw), 2)
    except (TypeError, ValueError):
        return jsonify({"status": "error", "message": "setpoint_c must be provided as a number."}), 400
    if not SETPOINT_MIN_C <= setpoint_c <= SETPOINT_MAX_C:
        return jsonify(
            {
                "status": "error",
                "message": f"Setpoint must be between {SETPOINT_MIN_C:g} and {SETPOINT_MAX_C:g} C.",
            }
        ), 400

    # Only the newest unsent setpoint matters.
    ControlCommand.query.filter_by(command_type="SETPOINT", applied=False).delete(synchronize_session=False)
    command = ControlCommand(command_type="SETPOINT", value=0, setpoint_c=setpoint_c)
    db.session.add(command)
    db.session.commit()
    return jsonify(
        {
            "status": "queued",
            **_setpoint_response(command),
            "warning": "Arduino firmware safety limits, heater lockout, manual kill, and hard kill still dominate.",
        }
    )


ACTUATOR_COMMAND_TYPES = ("SET_ON", "SET_HEATER", "SET_PUMP")
MPC_COMMAND_TYPES = ("MPC_PWM", "MPC_CONTROL")
CONTROL_COMMAND_TYPES = ("KILL", "SETPOINT", *ACTUATOR_COMMAND_TYPES, *MPC_COMMAND_TYPES)


def _enabled_from_request() -> tuple[bool | None, tuple | None]:
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict) or not isinstance(payload.get("enabled"), bool):
        return None, (jsonify({"status": "error", "message": "enabled must be provided as a boolean"}), 400)
    return payload["enabled"], None


def _drop_unsent(command_types) -> None:
    ControlCommand.query.filter(
        ControlCommand.command_type.in_(list(command_types)),
        ControlCommand.applied.is_(False),
    ).delete(synchronize_session=False)


def _queue_command(command_type: str, enabled: bool, superseded: tuple[str, ...], warning: str, **extra):
    # Queued commands describe desired state and are delivered in order by the
    # Intel NUC gateway. Only commands made obsolete by this one are dropped.
    _drop_unsent(superseded)
    command = ControlCommand(command_type=command_type, value=1 if enabled else 0, setpoint_c=0.0)
    db.session.add(command)
    db.session.commit()
    return jsonify(
        {
            "status": "queued",
            "id": command.id,
            "type": command_type,
            "value": command.value,
            "enabled": enabled,
            **extra,
            "warning": warning,
        }
    )


@api.post("/control/manual-kill")
@require_api_key
def control_manual_kill():
    enabled, error = _enabled_from_request()
    if error:
        return error
    # Keep only the newest unsent kill state. An emergency stop also cancels
    # any queued start command so it cannot run after the stop is released.
    superseded = ("KILL", *ACTUATOR_COMMAND_TYPES, *MPC_COMMAND_TYPES) if enabled else ("KILL",)
    return _queue_command(
        "KILL",
        enabled,
        superseded,
        "Manual kill commands are polled by the Intel NUC gateway and enforced by Arduino firmware.",
        manual_kill=enabled,
    )


@api.post("/control/power")
@require_api_key
def control_power():
    enabled, error = _enabled_from_request()
    if error:
        return error
    # Whole-system state replaces every unsent heater/pump/MPC request.
    return _queue_command(
        "SET_ON",
        enabled,
        (*ACTUATOR_COMMAND_TYPES, *MPC_COMMAND_TYPES),
        "Power commands are polled by the Intel NUC gateway and enforced by Arduino firmware safety limits.",
    )


def _queue_actuator_command(command_type: str, enabled: bool):
    # The newest request for one actuator replaces an older unsent request for
    # the same actuator. A pending whole-system SET_ON is kept and delivered
    # first, so "Turn On" followed by "Pump Off" leaves the heater running.
    superseded = (command_type, *MPC_COMMAND_TYPES) if command_type == "SET_HEATER" else (command_type,)
    return _queue_command(
        command_type,
        enabled,
        superseded,
        "The Arduino firmware continues to enforce emergency, sensor, temperature, and runtime safety limits.",
    )


@api.post("/control/heater")
@require_api_key
def control_heater():
    enabled, error = _enabled_from_request()
    if error:
        return error
    return _queue_actuator_command("SET_HEATER", enabled)


@api.post("/control/pump")
@require_api_key
def control_pump():
    enabled, error = _enabled_from_request()
    if error:
        return error
    return _queue_actuator_command("SET_PUMP", enabled)


@api.get("/control/commands")
def control_commands():
    """Recent operator/MPC control commands and their delivery state.

    Lets the HMI show whether a button press is still waiting for the Intel NUC
    gateway or has been written to the Arduino.
    """
    limit = request.args.get("limit", default=20, type=int)
    rows = (
        ControlCommand.query.filter(ControlCommand.command_type.in_(CONTROL_COMMAND_TYPES))
        .order_by(ControlCommand.created_at.desc(), ControlCommand.id.desc())
        .limit(max(1, min(limit, 200)))
        .all()
    )
    pending = ControlCommand.query.filter(
        ControlCommand.command_type.in_(CONTROL_COMMAND_TYPES),
        ControlCommand.applied.is_(False),
    ).order_by(ControlCommand.created_at.asc()).first()
    pending_count = ControlCommand.query.filter(
        ControlCommand.command_type.in_(CONTROL_COMMAND_TYPES),
        ControlCommand.applied.is_(False),
    ).count()
    return jsonify(
        {
            "pending_count": pending_count,
            "oldest_pending_at": pending.created_at.isoformat() if pending else None,
            "server_time": datetime.utcnow().isoformat(),
            "commands": [
                {
                    "id": row.id,
                    "type": row.command_type,
                    "value": row.value,
                    "setpoint_c": row.setpoint_c,
                    "applied": bool(row.applied),
                    "created_at": row.created_at.isoformat() if row.created_at else None,
                    "sent_at": row.sent_at.isoformat() if row.sent_at else None,
                }
                for row in rows
            ],
        }
    )
