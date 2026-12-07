"""Unit tests for standalone Local IoT Gateway (T08, T10, T14, T15)."""

import hashlib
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
        cfg = {"floor": 1, "relays": ["livingRoomLampOn", "livingRoomFanOn"]}
        app_map = self.gw.appliance_map

        self.assertEqual(
            resolve_rpc_command("setAppliancePower", {"target": {"areaId": "living_room", "applianceId": "ceiling_fan"}, "state": True}, cfg, app_map),
            ("power", 2, "ON"),
        )
        self.assertEqual(resolve_rpc_command("setPower2", False, cfg, app_map), ("power", 2, "OFF"))
        self.assertEqual(resolve_rpc_command("setLivingRoomLampOn", True, cfg, app_map), ("power", 1, "ON"))
        self.assertEqual(resolve_rpc_command("getState", None, cfg, app_map), ("get_state", None, None))

        cfg_floor2 = {"floor": 2, "relays": ["bedroom2LightOn", "bedroom2FanOn"]}
        self.assertEqual(
            resolve_rpc_command("setAppliancePower", {"target": {"areaId": "bedroom", "applianceId": "ceiling_light"}, "state": True}, cfg_floor2, app_map),
            ("power", 1, "ON"),
        )
        self.assertEqual(
            resolve_rpc_command("setAppliancePower", {"target": {"areaId": "bedroom", "applianceId": "ceiling_fan"}, "state": False}, cfg_floor2, app_map),
            ("power", 2, "OFF"),
        )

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

    def test_coreiot_ota_stages_without_auto_flash_and_manual_flash(self) -> None:
        fake_bin = b"TASMOTA_TEST_BIN_" * 20
        sha = hashlib.sha256(fake_bin).hexdigest()
        self.gw.tb_host = "https://app.coreiot.io"
        self.gw.tb_api_key = "test_key"
        self.gw.coreiot_connected = True
        self.gw._download_coreiot_firmware = lambda device_name, title, version: fake_bin
        self.gw.nodes["floor2"].fw_version = "16.0.0"

        staged_file = self.gw.ota_cache_dir / "tasmota32s3-gateway-16.0.9.bin"
        if staged_file.exists():
            staged_file.unlink()

        self.gw._run_ota_workflow("floor2", "tasmota32s3-gateway", "16.0.9", sha, "SHA256", auto_flash=False)
        node = self.gw.nodes["floor2"]
        self.assertEqual(node.ota_state, "VERIFIED")
        self.assertTrue(staged_file.is_file())
        self.assertEqual(self.published_local, [])
        self.assertTrue(any(p["version"] == "16.0.9" for p in self.gw.list_local_ota_packages()))

        res = self.gw.trigger_ota_via_coreiot_or_local("floor2", "tasmota32s3-gateway", "16.0.9")
        self.assertTrue(res["ok"])
        self.assertEqual(res["mode"], "gateway")
        self.assertEqual(node.ota_state, "UPDATING")
        self.assertTrue(any(t == "cmnd/floor2/Backlog" and "Upgrade 1" in p for t, p in self.published_local))
        staged_file.unlink(missing_ok=True)

    def test_sync_coreiot_ota_packages_downloads_new_firmware(self) -> None:
        from unittest.mock import patch

        fake_bin = b"NEW_COREIOT_FW_" * 16
        sha = hashlib.sha256(fake_bin).hexdigest()
        self.gw.tb_host = "https://app.coreiot.io"
        self.gw.tb_api_key = "test_key"

        dest_file = self.gw.ota_cache_dir / "tasmota32s3-gateway-16.0.10.bin"
        dest_file.unlink(missing_ok=True)

        class FakeResp:
            def __init__(self, json_data=None, content=b""):
                self._json = json_data
                self.content = content

            def raise_for_status(self):
                return None

            def json(self):
                return self._json

        class FakeClient:
            def __init__(self, *a, **kw):
                pass

            def __enter__(self):
                return self

            def __exit__(self, *a):
                return False

            def get(self, url, **kw):
                if "/api/otaPackages" in url:
                    return FakeResp({
                        "data": [
                            {
                                "id": {"id": "pkg-1"},
                                "type": "FIRMWARE",
                                "hasData": True,
                                "title": "tasmota32s3-gateway",
                                "version": "16.0.10",
                                "checksum": sha,
                                "checksumAlgorithm": "SHA256",
                            }
                        ]
                    })
                return FakeResp(content=fake_bin)

        with patch("iot_gateway.core.httpx.Client", FakeClient):
            synced = self.gw.sync_coreiot_ota_packages()

        self.assertEqual(synced, 1)
        self.assertTrue(dest_file.is_file())
        self.assertTrue(any(p["version"] == "16.0.10" for p in self.gw.list_local_ota_packages()))
        dest_file.unlink(missing_ok=True)


if __name__ == "__main__":
    unittest.main()
