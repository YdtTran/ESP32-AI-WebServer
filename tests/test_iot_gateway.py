"""Unit tests for standalone Local IoT Gateway (T08, T10, T14, T15)."""

import importlib.util
import json
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parent.parent
PKG_DIR = ROOT / "iot-gateway"

# Load iot-gateway package under valid Python identifier 'iot_gateway'
spec = importlib.util.spec_from_file_location(
    "iot_gateway",
    str(PKG_DIR / "__init__.py"),
    submodule_search_locations=[str(PKG_DIR)],
)
iot_gateway_pkg = importlib.util.module_from_spec(spec)
sys.modules["iot_gateway"] = iot_gateway_pkg
spec.loader.exec_module(iot_gateway_pkg)

from iot_gateway.core import (  # noqa: E402
    LocalIoTGateway,
    normalize_tasmota_version,
    parse_power_fields,
    parse_sensor_payload,
    resolve_rpc_command,
)


class TestIoTGateway(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp_dir = Path("/tmp/test_iot_gateway_data")
        self.tmp_dir.mkdir(parents=True, exist_ok=True)
        self.gw = LocalIoTGateway(
            config_path=PKG_DIR / "devices.json",
            data_dir=self.tmp_dir,
            ota_packages_dir=PKG_DIR / "ota_packages",
            host_ip="192.168.1.9",
            connect_clients=False,
        )
        self.published_coreiot = []
        self.published_local = []
        self.gw._publish_coreiot = lambda topic, payload: self.published_coreiot.append((topic, payload))
        self.gw._publish_local = lambda topic, payload: self.published_local.append((topic, payload))

    def test_sensor_and_relay_parsing(self) -> None:
        sns = parse_sensor_payload({
            "AHT2X": {"Temperature": 30.8, "Humidity": 75.4, "DewPoint": 25.9},
            "InnoLux": {"Illuminance": 412.5},
        })
        self.assertEqual(sns["temperature"], 30.8)
        self.assertEqual(sns["humidity"], 75.4)
        self.assertEqual(sns["illuminance"], 412.5)

        relays = parse_power_fields({"POWER1": "ON", "POWER2": "OFF", "POWER3": "ON"})
        self.assertEqual(relays, {1: True, 2: False, 3: True})
        self.assertEqual(normalize_tasmota_version("16.0.1(tasmota)"), "16.0.1")

    def test_rpc_resolution(self) -> None:
        cfg = {"floor": 1, "relays": ["porchLightOn", "livingRoomLampOn", "livingRoomFanOn"]}
        app_map = self.gw.appliance_map

        self.assertEqual(
            resolve_rpc_command("setAppliancePower", {"target": {"areaId": "living_room", "applianceId": "ceiling_fan"}, "state": True}, cfg, app_map),
            ("power", 3, "ON"),
        )
        self.assertEqual(resolve_rpc_command("setPower2", False, cfg, app_map), ("power", 2, "OFF"))
        self.assertEqual(resolve_rpc_command("setLivingRoomLampOn", True, cfg, app_map), ("power", 2, "ON"))
        self.assertEqual(resolve_rpc_command("getState", None, cfg, app_map), ("get_state", None, None))

    def test_mqtt_ingest_and_ota_completion(self) -> None:
        self.gw.coreiot_connected = True
        self.gw.mosquitto_connected = True

        self.gw.handle_local_mqtt_message("tele", "floor2", "LWT", "Online")
        self.assertTrue(self.gw.nodes["floor2"].online)
        self.assertTrue(any(t == "v1/gateway/connect" and p["device"] == "tasmota-esp32s3-deed00" for t, p in self.published_coreiot))

        self.gw.handle_local_mqtt_message(
            "tele",
            "floor2",
            "SENSOR",
            json.dumps({"AHT2X": {"Temperature": 29.5, "Humidity": 70.0}, "InnoLux": {"Illuminance": 180.0}}),
        )
        self.assertEqual(self.gw.nodes["floor2"].sensors["temperature"], 29.5)
        self.assertEqual(self.gw.nodes["floor2"].sensors["illuminance"], 180.0)

        # Simulate active OTA updating -> node reboots with 16.0.1(tasmota)
        node = self.gw.nodes["floor2"]
        node.ota_state = "UPDATING"
        node.ota_target_title = "tasmota32s3-gateway"
        node.ota_target_version = "16.0.1"
        node.ota_started_at = 100.0

        self.gw.handle_local_mqtt_message(
            "stat",
            "floor2",
            "STATUS2",
            json.dumps({"StatusFWR": {"Version": "16.0.1(tasmota)"}}),
        )
        self.assertEqual(node.fw_version, "16.0.1")
        self.assertEqual(node.ota_state, "UPDATED")
        self.assertTrue(
            any(
                t == "v1/gateway/telemetry"
                and p.get("tasmota-esp32s3-deed00", [{}])[0].get("values", {}).get("fw_state") == "UPDATED"
                for t, p in self.published_coreiot
            )
        )


if __name__ == "__main__":
    unittest.main()
