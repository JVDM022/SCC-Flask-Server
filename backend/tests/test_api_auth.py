from __future__ import annotations

import pytest

from app import create_app
from app.database.db import db
from app.database.models import Alarm, ControlCommand, Telemetry


ROW = "0,123456,126.42,222,-0.1300,125.00,3,184,1,0,1,1,0,155,150,30000,127.20,124.80,2.40,18.50,0,0,300"


class TestConfig:
    TESTING = True
    SQLALCHEMY_DATABASE_URI = "sqlite:///:memory:"
    SQLALCHEMY_TRACK_MODIFICATIONS = False
    MODEL_DIR = "./models"
    CORS_ORIGINS = "*"
    API_WRITE_KEY = "test-write-key"
    FIRMWARE_SOURCE_DIR = "/app/firmware"
    FIRMWARE_PLATFORMIO_ENV = "esp32doit-devkit-v1"
    FIRMWARE_OTA_PORT = ""
    FIRMWARE_STORAGE_DIR = "/tmp/scc-test-firmware"
    MQTT_ENABLED = False
    MQTT_HOST = "localhost"
    MQTT_PORT = 1883
    MQTT_CLIENT_ID = "test"
    MQTT_BASE_TOPIC = "scc"
    MQTT_USERNAME = ""
    MQTT_PASSWORD = ""
    PUBLIC_BASE_URL = "http://localhost:5000"


@pytest.fixture()
def client():
    app = create_app(TestConfig)
    with app.app_context():
        db.create_all()
    with app.test_client() as test_client:
        yield test_client
    with app.app_context():
        db.drop_all()


def test_read_endpoint_does_not_require_api_key(client):
    response = client.get("/api/health")

    assert response.status_code == 200
    assert response.get_json()["status"] == "ok"


def test_telemetry_csv_rejects_missing_api_key(client):
    response = client.post("/api/telemetry/csv", data=ROW, content_type="text/plain")

    assert response.status_code == 401
    assert "API key" in response.get_json()["message"]


def test_telemetry_csv_accepts_x_api_key(client):
    response = client.post(
        "/api/telemetry/csv",
        data=ROW,
        content_type="text/plain",
        headers={"X-API-Key": "test-write-key"},
    )

    assert response.status_code == 200
    assert response.get_json()["rows_stored"] == 1


def test_telemetry_csv_accepts_bearer_api_key(client):
    response = client.post(
        "/api/telemetry/csv",
        data=ROW,
        content_type="text/plain",
        headers={"Authorization": "Bearer test-write-key"},
    )

    assert response.status_code == 200
    assert response.get_json()["rows_stored"] == 1


def test_telemetry_json_keeps_gateway_metadata(client):
    values = ROW.split(",")
    payload = {
        "event": int(values[0]),
        "ms": int(values[1]),
        "temp_c": float(values[2]),
        "adc": int(values[3]),
        "dtemp_c_per_s": float(values[4]),
        "setpoint_c": float(values[5]),
        "mode": int(values[6]),
        "heater_pwm": int(values[7]),
        "heating": int(values[8]),
        "heater_lockout": int(values[9]),
        "pump_enabled": int(values[10]),
        "pump_allowed": int(values[11]),
        "pump_on": int(values[12]),
        "motor_pwm": int(values[13]),
        "motor_on_ms": int(values[14]),
        "motor_period_ms": int(values[15]),
        "temp_before_pump_c": float(values[16]),
        "min_temp_after_pump_c": float(values[17]),
        "last_pump_drop_c": float(values[18]),
        "recovery_time_s": float(values[19]),
        "manual_kill": int(values[20]),
        "hard_kill": int(values[21]),
        "uptime_s": int(values[22]),
        "site_id": "site-01",
        "rig_id": "rig-01",
        "device_id": "intel-nuc-gateway",
        "raw_payload": {"source": "arduino_usb", "line": ROW},
    }

    response = client.post("/api/telemetry", json=payload, headers={"X-API-Key": "test-write-key"})

    assert response.status_code == 200
    with client.application.app_context():
        telemetry = Telemetry.query.first()
        assert telemetry.device_id == "intel-nuc-gateway"
        assert telemetry.site_id == "site-01"
        assert telemetry.raw_payload["source"] == "arduino_usb"


def test_telemetry_json_accepts_partial_payload(client):
    response = client.post(
        "/api/telemetry",
        json={"event": 0, "ms": 123456, "temp_c": 126.42},
        headers={"X-API-Key": "test-write-key"},
    )

    assert response.status_code == 200
    with client.application.app_context():
        telemetry = Telemetry.query.order_by(Telemetry.id.desc()).first()
        assert telemetry.temp_c == 126.42
        assert telemetry.adc is None


def test_power_control_queues_turn_on_command(client):
    response = client.post(
        "/api/control/power",
        json={"enabled": True},
        headers={"X-API-Key": "test-write-key"},
    )

    assert response.status_code == 200
    assert response.get_json()["enabled"] is True
    with client.application.app_context():
        command = ControlCommand.query.one()
        assert command.command_type == "SET_ON"
        assert command.value == 1


def test_power_control_queues_turn_off_command(client):
    response = client.post(
        "/api/control/power",
        json={"enabled": False},
        headers={"X-API-Key": "test-write-key"},
    )

    assert response.status_code == 200
    assert response.get_json()["enabled"] is False
    with client.application.app_context():
        command = ControlCommand.query.one()
        assert command.command_type == "SET_ON"
        assert command.value == 0


@pytest.mark.parametrize(
    ("endpoint", "command_type"),
    [("heater", "SET_HEATER"), ("pump", "SET_PUMP")],
)
def test_individual_actuator_control_queues_command(client, endpoint, command_type):
    response = client.post(
        f"/api/control/{endpoint}",
        json={"enabled": True},
        headers={"X-API-Key": "test-write-key"},
    )

    assert response.status_code == 200
    assert response.get_json()["enabled"] is True
    with client.application.app_context():
        command = ControlCommand.query.one()
        assert command.command_type == command_type
        assert command.value == 1


@pytest.mark.parametrize("endpoint", ["heater", "pump"])
@pytest.mark.parametrize("payload", [{}, {"enabled": "false"}, {"enabled": 1}])
def test_individual_actuator_control_rejects_non_boolean_state(client, endpoint, payload):
    response = client.post(
        f"/api/control/{endpoint}",
        json=payload,
        headers={"X-API-Key": "test-write-key"},
    )

    assert response.status_code == 400
    with client.application.app_context():
        assert ControlCommand.query.count() == 0


@pytest.mark.parametrize("payload", [{}, {"enabled": "false"}, {"enabled": 1}])
def test_power_control_rejects_non_boolean_state(client, payload):
    response = client.post(
        "/api/control/power",
        json=payload,
        headers={"X-API-Key": "test-write-key"},
    )

    assert response.status_code == 400
    with client.application.app_context():
        assert ControlCommand.query.count() == 0


def test_latest_power_command_supersedes_older_unsent_state(client):
    headers = {"X-API-Key": "test-write-key"}
    assert client.post("/api/control/power", json={"enabled": True}, headers=headers).status_code == 200
    assert client.post("/api/control/power", json={"enabled": False}, headers=headers).status_code == 200

    with client.application.app_context():
        commands = ControlCommand.query.all()
        assert len(commands) == 1
        assert commands[0].command_type == "SET_ON"
        assert commands[0].value == 0


def test_individual_actuator_command_keeps_pending_full_system_command_in_order(client):
    headers = {"X-API-Key": "test-write-key"}
    assert client.post("/api/control/power", json={"enabled": True}, headers=headers).status_code == 200
    assert client.post("/api/control/pump", json={"enabled": False}, headers=headers).status_code == 200

    with client.application.app_context():
        commands = ControlCommand.query.order_by(ControlCommand.id.asc()).all()
        assert [(c.command_type, c.value) for c in commands] == [("SET_ON", 1), ("SET_PUMP", 0)]


def test_heater_and_pump_commands_are_independent(client):
    headers = {"X-API-Key": "test-write-key"}
    assert client.post("/api/control/heater", json={"enabled": True}, headers=headers).status_code == 200
    assert client.post("/api/control/pump", json={"enabled": True}, headers=headers).status_code == 200
    assert client.post("/api/control/heater", json={"enabled": False}, headers=headers).status_code == 200

    with client.application.app_context():
        commands = ControlCommand.query.order_by(ControlCommand.id.asc()).all()
        assert [(c.command_type, c.value) for c in commands] == [("SET_PUMP", 1), ("SET_HEATER", 0)]


def test_power_command_supersedes_pending_actuator_commands(client):
    headers = {"X-API-Key": "test-write-key"}
    assert client.post("/api/control/heater", json={"enabled": True}, headers=headers).status_code == 200
    assert client.post("/api/control/pump", json={"enabled": True}, headers=headers).status_code == 200
    assert client.post("/api/control/power", json={"enabled": False}, headers=headers).status_code == 200

    with client.application.app_context():
        commands = ControlCommand.query.all()
        assert [(c.command_type, c.value) for c in commands] == [("SET_ON", 0)]


def test_control_commands_reports_pending_delivery(client):
    headers = {"X-API-Key": "test-write-key"}
    assert client.post("/api/control/heater", json={"enabled": True}, headers=headers).status_code == 200

    body = client.get("/api/control/commands").get_json()
    assert body["pending_count"] == 1
    assert body["oldest_pending_at"] is not None
    assert body["commands"][0]["type"] == "SET_HEATER"
    assert body["commands"][0]["applied"] is False


def test_emergency_stop_cancels_unsent_start_command(client):
    headers = {"X-API-Key": "test-write-key"}
    assert client.post("/api/control/power", json={"enabled": True}, headers=headers).status_code == 200
    assert client.post("/api/control/manual-kill", json={"enabled": True}, headers=headers).status_code == 200

    with client.application.app_context():
        commands = ControlCommand.query.all()
        assert len(commands) == 1
        assert commands[0].command_type == "KILL"
        assert commands[0].value == 1


def test_emergency_stop_cancels_individual_actuator_commands(client):
    headers = {"X-API-Key": "test-write-key"}
    assert client.post("/api/control/heater", json={"enabled": True}, headers=headers).status_code == 200
    assert client.post("/api/control/pump", json={"enabled": True}, headers=headers).status_code == 200
    assert client.post("/api/control/manual-kill", json={"enabled": True}, headers=headers).status_code == 200

    with client.application.app_context():
        commands = ControlCommand.query.all()
        assert len(commands) == 1
        assert commands[0].command_type == "KILL"


def test_repeated_alarm_condition_keeps_one_active_alarm(client):
    payload = {"event": 0, "temp_c": 126.0, "setpoint_c": 125.0, "adc": 222, "heater_lockout": 1}
    headers = {"X-API-Key": "test-write-key"}

    assert client.post("/api/telemetry", json=payload, headers=headers).status_code == 200
    assert client.post("/api/telemetry", json=payload, headers=headers).status_code == 200

    with client.application.app_context():
        assert Alarm.query.filter_by(alarm_code="HEATER_LOCKOUT", active=True).count() == 1


def test_alarm_clears_when_condition_returns_to_normal(client):
    headers = {"X-API-Key": "test-write-key"}
    active_payload = {"event": 0, "temp_c": 126.0, "setpoint_c": 125.0, "adc": 222, "heater_lockout": 1}
    clear_payload = {**active_payload, "heater_lockout": 0}

    assert client.post("/api/telemetry", json=active_payload, headers=headers).status_code == 200
    assert client.post("/api/telemetry", json=clear_payload, headers=headers).status_code == 200

    with client.application.app_context():
        alarm = Alarm.query.filter_by(alarm_code="HEATER_LOCKOUT").one()
        assert alarm.active is False
        assert alarm.cleared_at is not None


@pytest.mark.parametrize("value", [119.9, 128.6, "abc", None, True])
def test_setpoint_rejects_values_outside_firmware_range(client, value):
    response = client.post(
        "/api/control/setpoint", json={"setpoint_c": value}, headers={"X-API-Key": "test-write-key"}
    )
    assert response.status_code == 400
    with client.application.app_context():
        assert ControlCommand.query.count() == 0


def test_setpoint_keeps_only_newest_unsent_value_and_reports_it(client):
    headers = {"X-API-Key": "test-write-key"}
    assert client.get("/api/control/setpoint").get_json()["setpoint_c"] == 125.0
    assert client.post("/api/control/setpoint", json={"setpoint_c": 122}, headers=headers).status_code == 200
    assert client.post("/api/control/setpoint", json={"setpoint_c": "126.5"}, headers=headers).status_code == 200

    with client.application.app_context():
        commands = ControlCommand.query.filter_by(command_type="SETPOINT").all()
        assert [c.setpoint_c for c in commands] == [126.5]
    body = client.get("/api/control/setpoint").get_json()
    assert body["setpoint_c"] == 126.5
    assert body["applied"] is False
