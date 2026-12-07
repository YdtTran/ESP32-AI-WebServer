"""Core state, MQTT broker/CoreIOT gateway coordinator, and OTA manager."""

from collections import deque
from dataclasses import dataclass, field
import hashlib
import json
import logging
import os
from pathlib import Path
import re
import threading
import time
from typing import Any, Callable, Deque, Dict, List, Optional, Tuple

import httpx
import paho.mqtt.client as mqtt

logger = logging.getLogger("iot_gateway.core")


def normalize_tasmota_version(raw: Any) -> str:
    """Extract semantic version like '16.0.1' from '16.0.1(tasmota)'."""
    if not isinstance(raw, str):
        return ""
    text = raw.strip()
    m = re.match(r"^([0-9]+(?:\.[0-9]+)+)", text)
    return m.group(1) if m else text


def parse_bool_cmd(value: Any) -> Optional[str]:
    """Convert bool/string/int command value into Tasmota POWER payload ('ON'/'OFF'/'TOGGLE')."""
    if isinstance(value, bool):
        return "ON" if value else "OFF"
    if isinstance(value, (int, float)):
        return "ON" if value != 0 else "OFF"
    if isinstance(value, str):
        low = value.strip().lower()
        if low in {"on", "1", "true"}:
            return "ON"
        if low in {"off", "0", "false"}:
            return "OFF"
        if low in {"toggle", "2"}:
            return "TOGGLE"
    return None


def parse_sensor_payload(data: Dict[str, Any]) -> Dict[str, Any]:
    """Extract normalized I2C (T01) and BLE (T03) telemetry from Tasmota SENSOR/STATUS8 JSON."""
    if not isinstance(data, dict):
        return {}
    sns = data.get("StatusSNS") if isinstance(data.get("StatusSNS"), dict) else data
    out: Dict[str, Any] = {}

    aht = sns.get("AHT2X")
    if isinstance(aht, dict):
        if aht.get("Temperature") is not None:
            out["temperature"] = float(aht["Temperature"])
        if aht.get("Humidity") is not None:
            out["humidity"] = float(aht["Humidity"])
        if aht.get("DewPoint") is not None:
            out["dew_point"] = float(aht["DewPoint"])

    inno = sns.get("InnoLux")
    if isinstance(inno, dict) and inno.get("Illuminance") is not None:
        out["illuminance"] = float(inno["Illuminance"])

    for key in ("BH1750", "BME280", "SHT3X", "BMP280"):
        block = sns.get(key)
        if isinstance(block, dict):
            for field_name, norm_key in (
                ("Temperature", "temperature"),
                ("Humidity", "humidity"),
                ("Pressure", "pressure"),
                ("Illuminance", "illuminance"),
            ):
                if block.get(field_name) is not None and norm_key not in out:
                    out[norm_key] = float(block[field_name])
    return out


def parse_power_fields(data: Dict[str, Any]) -> Dict[int, bool]:
    """Extract relay states {1: bool, 2: bool, 3: bool} from STATE/RESULT/StatusSTS."""
    if not isinstance(data, dict):
        return {}
    src = data.get("StatusSTS") if isinstance(data.get("StatusSTS"), dict) else data
    relays: Dict[int, bool] = {}
    if src.get("POWER") in ("ON", "OFF"):
        relays[1] = src["POWER"] == "ON"
    for idx in (1, 2, 3, 4):
        val = src.get(f"POWER{idx}")
        if val in ("ON", "OFF"):
            relays[idx] = val == "ON"
    return relays


def resolve_rpc_command(
    method: str,
    params: Any,
    node_cfg: Dict[str, Any],
    appliance_map: Dict[str, Any],
) -> Tuple[str, Optional[int], Optional[str]]:
    """Resolve CoreIOT RPC into (kind, relay_num, tasmota_payload).

    kind is one of: 'get_state', 'power', 'unsupported'.
    """
    m = (method or "").strip()
    m_low = m.lower()
    if m_low in {"getstate", "getpower"}:
        return ("get_state", None, None)

    if m == "setAppliancePower" and isinstance(params, dict):
        target = params.get("target") or {}
        floor_key = str(node_cfg.get("floor", ""))
        area = target.get("areaId", "")
        appliance = target.get("applianceId", "")
        relay = (appliance_map.get(floor_key) or {}).get(f"{area}:{appliance}")
        cmd = parse_bool_cmd(params.get("state"))
        if isinstance(relay, int) and cmd:
            return ("power", relay, cmd)
        return ("unsupported", None, None)

    if m_low in {"togglepower"}:
        return ("power", 1, "TOGGLE")

    m_toggle = re.match(r"^togglepower([1-4])$", m_low)
    if m_toggle:
        return ("power", int(m_toggle.group(1)), "TOGGLE")

    m_relay = re.match(r"^(?:setpower|power)([1-4])?$", m_low)
    if m_relay or m_low == "setvalue":
        relay = int(m_relay.group(1)) if (m_relay and m_relay.group(1)) else 1
        if isinstance(params, dict):
            if isinstance(params.get("relay"), int):
                relay = params["relay"]
            val = params.get("state", params.get("value", params.get("power")))
        else:
            val = params
        cmd = parse_bool_cmd(val)
        if 1 <= relay <= 4 and cmd:
            return ("power", relay, cmd)

    # Match semantic relay names e.g. setPorchLightOn / livingRoomFanOn
    semantic_names = [r.lower() for r in (node_cfg.get("relays") or [])]
    clean = m_low[3:] if m_low.startswith("set") else m_low
    if clean in semantic_names:
        relay = semantic_names.index(clean) + 1
        val = params.get("state", params.get("value")) if isinstance(params, dict) else params
        cmd = parse_bool_cmd(val)
        if cmd:
            return ("power", relay, cmd)

    return ("unsupported", None, None)


class MetricSeries:
    """Rolling min/avg/max/count statistics for Chapter 4 measurements."""

    def __init__(self, maxlen: int = 200) -> None:
        self._samples: Deque[float] = deque(maxlen=maxlen)

    def add(self, value: float) -> None:
        self._samples.append(round(float(value), 2))

    def summary(self) -> Dict[str, Any]:
        if not self._samples:
            return {"count": 0, "min": None, "avg": None, "max": None, "last": None}
        vals = list(self._samples)
        return {
            "count": len(vals),
            "min": round(min(vals), 2),
            "avg": round(sum(vals) / len(vals), 2),
            "max": round(max(vals), 2),
            "last": vals[-1],
        }


@dataclass
class NodeState:
    topic: str
    device_name: str
    device_type: str = "Tasmota-ESP32S3"
    floor: Optional[int] = None
    label: str = ""
    relay_names: List[str] = field(default_factory=lambda: ["power1", "power2", "power3"])
    online: bool = False
    ip_address: str = ""
    mac_address: str = ""
    rssi: Optional[int] = None
    fw_raw_version: str = ""
    fw_version: str = ""
    relays: Dict[int, bool] = field(default_factory=lambda: {1: False, 2: False, 3: False})
    sensors: Dict[str, Any] = field(default_factory=dict)
    last_seen_ts: float = 0.0
    last_uplink_ts: float = 0.0
    ota_state: str = "IDLE"
    ota_target_title: str = ""
    ota_target_version: str = ""
    ota_started_at: float = 0.0
    ota_error: str = ""
    last_ota_duration_s: Optional[float] = None
    pending_ota: Dict[str, Any] = field(default_factory=dict)
    probed_boot: bool = False

    def to_dict(self) -> Dict[str, Any]:
        return {
            "topic": self.topic,
            "device_name": self.device_name,
            "device_type": self.device_type,
            "floor": self.floor,
            "label": self.label or self.device_name,
            "relay_names": self.relay_names,
            "online": self.online,
            "ip_address": self.ip_address,
            "mac_address": self.mac_address,
            "rssi": self.rssi,
            "fw_raw_version": self.fw_raw_version,
            "fw_version": self.fw_version,
            "relays": {str(k): v for k, v in sorted(self.relays.items())},
            "sensors": dict(self.sensors),
            "last_seen_ts": int(self.last_seen_ts * 1000) if self.last_seen_ts else None,
            "ota": {
                "state": self.ota_state,
                "target_title": self.ota_target_title,
                "target_version": self.ota_target_version,
                "last_duration_s": self.last_ota_duration_s,
                "error": self.ota_error,
            },
        }


@dataclass
class PendingCommand:
    topic: str
    relay: int
    event: threading.Event = field(default_factory=threading.Event)
    started_at: float = field(default_factory=time.monotonic)
    result_power: Optional[str] = None


class LocalIoTGateway:
    """Coordinates local Tasmota MQTT devices, Web UI, CoreIOT Gateway MQTT, and OTA."""

    def __init__(
        self,
        config_path: Path,
        data_dir: Path,
        ota_packages_dir: Path,
        host_ip: str = "",
        ui_port: int = 8090,
        mqtt_host: str = "iot-mosquitto",
        mqtt_port: int = 1883,
        mqtt_user: str = "",
        mqtt_pass: str = "",
        tb_host: str = "",
        tb_api_key: str = "",
        tb_gateway_token: str = "",
        tb_mqtt_port: int = 1883,
        connect_clients: bool = True,
    ) -> None:
        self.config_path = config_path
        self.data_dir = data_dir
        self.ota_cache_dir = data_dir / "ota"
        self.ota_packages_dir = ota_packages_dir
        self.ota_cache_dir.mkdir(parents=True, exist_ok=True)

        self.host_ip = host_ip.strip()
        self.ui_port = ui_port
        self.mqtt_host = mqtt_host
        self.mqtt_port = mqtt_port
        self.mqtt_user = mqtt_user
        self.mqtt_pass = mqtt_pass
        self.tb_host = tb_host.strip().rstrip("/")
        self.tb_api_key = tb_api_key.strip()
        self.tb_gateway_token = tb_gateway_token.strip()
        self.tb_mqtt_port = tb_mqtt_port

        cfg = json.loads(config_path.read_text(encoding="utf-8"))
        self.appliance_map: Dict[str, Any] = cfg.get("appliance_rpc_map") or {}
        self.lock = threading.RLock()
        self.nodes: Dict[str, NodeState] = {}
        self.by_device_name: Dict[str, str] = {}
        for topic, d in (cfg.get("devices") or {}).items():
            relay_names = list(d.get("relays") or ["power1", "power2"])
            node = NodeState(
                topic=topic,
                device_name=d["name"],
                device_type=d.get("type", "Tasmota-ESP32S3"),
                floor=d.get("floor"),
                label=d.get("label", d["name"]),
                relay_names=relay_names,
                relays={i + 1: False for i in range(len(relay_names))},
            )
            self.nodes[topic] = node
            self.by_device_name[node.device_name] = topic

        self.started_at = time.monotonic()
        self.mosquitto_connected = False
        self.coreiot_connected = False
        self.counters = {"local_mqtt_rx": 0, "coreiot_tx": 0, "rpc_handled": 0}
        self.metrics: Dict[str, MetricSeries] = {
            "local_cmd_rtt_ms": MetricSeries(),
            "coreiot_rpc_rtt_ms": MetricSeries(),
            "uplink_interval_ms": MetricSeries(),
            "ota_duration_s": MetricSeries(maxlen=50),
        }
        self.events: Deque[Dict[str, Any]] = deque(maxlen=120)
        self._pending_cmds: Dict[Tuple[str, int], Deque[PendingCommand]] = {}
        self._attr_req_id = 0
        self._device_tokens: Dict[str, str] = {}
        self._stop_event = threading.Event()
        self._bg_thread: Optional[threading.Thread] = None

        self.local_client: Optional[mqtt.Client] = None
        self.coreiot_client: Optional[mqtt.Client] = None

        if connect_clients:
            self._init_clients()

    def log_event(self, source: str, message: str, level: str = "info") -> None:
        entry = {
            "ts": int(time.time() * 1000),
            "time_str": time.strftime("%H:%M:%S"),
            "source": source,
            "level": level,
            "message": message,
        }
        with self.lock:
            self.events.appendleft(entry)
        getattr(logger, level if level in {"info", "warning", "error"} else "info")("[%s] %s", source, message)

    def _resolve_gateway_token(self) -> str:
        if self.tb_gateway_token:
            return self.tb_gateway_token
        if not (self.tb_host and self.tb_api_key):
            return ""
        try:
            headers = {"X-Authorization": f"ApiKey {self.tb_api_key}"}
            with httpx.Client(timeout=10.0) as client:
                r = client.get(f"{self.tb_host}/api/tenant/devices?pageSize=100&page=0", headers=headers)
                r.raise_for_status()
                devs = r.json().get("data") or []
                gw = next((d for d in devs if d.get("name") == "pc-iot-gateway"), None)
                if not gw:
                    gw = next((d for d in devs if (d.get("additionalInfo") or {}).get("gateway")), None)
                if not gw:
                    return ""
                cr = client.get(f"{self.tb_host}/api/device/{gw['id']['id']}/credentials", headers=headers)
                cr.raise_for_status()
                tok = str(cr.json().get("credentialsId") or "")
                self.tb_gateway_token = tok
                return tok
        except Exception as exc:
            self.log_event("COREIOT", f"Failed resolving gateway token: {exc}", "warning")
            return ""

    def _init_clients(self) -> None:
        self.local_client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="pc-iot-gateway-local")
        if self.mqtt_user:
            self.local_client.username_pw_set(self.mqtt_user, self.mqtt_pass)
        self.local_client.on_connect = self._on_local_connect
        self.local_client.on_disconnect = self._on_local_disconnect
        self.local_client.on_message = self._on_local_message
        self.local_client.reconnect_delay_set(1, 10)
        self.local_client.connect_async(self.mqtt_host, self.mqtt_port, keepalive=30)
        self.local_client.loop_start()

        tok = self._resolve_gateway_token()
        if self.tb_host and tok:
            tb_mqtt_host = self.tb_host.replace("https://", "").replace("http://", "").split("/")[0].split(":")[0]
            self.coreiot_client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="pc-iot-gateway-cloud")
            self.coreiot_client.username_pw_set(tok)
            self.coreiot_client.on_connect = self._on_coreiot_connect
            self.coreiot_client.on_disconnect = self._on_coreiot_disconnect
            self.coreiot_client.on_message = self._on_coreiot_message
            self.coreiot_client.reconnect_delay_set(2, 15)
            self.coreiot_client.connect_async(tb_mqtt_host, self.tb_mqtt_port, keepalive=30)
            self.coreiot_client.loop_start()
        else:
            self.log_event("COREIOT", "CoreIOT MQTT disabled (missing THINGSBOARD_HOST or gateway token)", "warning")

        self._bg_thread = threading.Thread(target=self._housekeeping_loop, daemon=True)
        self._bg_thread.start()

    def stop(self) -> None:
        self._stop_event.set()
        if self.local_client:
            try:
                self.local_client.disconnect()
                self.local_client.loop_stop()
            except Exception:
                pass
        if self.coreiot_client:
            try:
                self.coreiot_client.disconnect()
                self.coreiot_client.loop_stop()
            except Exception:
                pass

    def _housekeeping_loop(self) -> None:
        last_self_telemetry = 0.0
        last_ota_sync = -30.0
        while not self._stop_event.wait(2.0):
            now = time.monotonic()
            with self.lock:
                for node in self.nodes.values():
                    if node.ota_state == "UPDATING" and node.ota_started_at and (now - node.ota_started_at) > 240.0:
                        node.ota_state = "FAILED"
                        node.ota_error = "OTA verification timed out (>240s)"
                        self.log_event("OTA", f"{node.topic}: OTA timed out after 240s", "error")
                        self._publish_coreiot_telemetry(
                            node.device_name,
                            {"fw_state": "FAILED", "fw_error": node.ota_error},
                        )

            if self.tb_host and self.tb_api_key and (now - last_ota_sync) >= 30.0:
                last_ota_sync = now
                self.sync_coreiot_ota_packages()

            if self.coreiot_connected and (now - last_self_telemetry) >= 10.0:
                last_self_telemetry = now
                with self.lock:
                    online_cnt = sum(1 for n in self.nodes.values() if n.online)
                    payload = {
                        "uptime_s": int(now - self.started_at),
                        "online_nodes": online_cnt,
                        "total_nodes": len(self.nodes),
                        "mosquitto_connected": self.mosquitto_connected,
                        "local_mqtt_rx": self.counters["local_mqtt_rx"],
                        "coreiot_tx": self.counters["coreiot_tx"],
                        "rpc_handled": self.counters["rpc_handled"],
                    }
                self._publish_coreiot("v1/devices/me/telemetry", payload)

    def _publish_local(self, topic: str, payload: str) -> None:
        if self.local_client and self.mosquitto_connected:
            self.local_client.publish(topic, payload, qos=1)

    def _publish_coreiot(self, topic: str, payload: Dict[str, Any]) -> None:
        if self.coreiot_client and self.coreiot_connected:
            self.coreiot_client.publish(topic, json.dumps(payload), qos=1)
            with self.lock:
                self.counters["coreiot_tx"] += 1

    def _publish_coreiot_telemetry(self, device_name: str, values: Dict[str, Any]) -> None:
        if not values:
            return
        self._publish_coreiot(
            "v1/gateway/telemetry",
            {device_name: [{"ts": int(time.time() * 1000), "values": values}]},
        )

    def _get_or_register_node(self, topic: str) -> NodeState:
        with self.lock:
            node = self.nodes.get(topic)
            if node is None:
                node = NodeState(topic=topic, device_name=topic, label=f"Discovered ({topic})")
                self.nodes[topic] = node
                self.by_device_name[topic] = topic
                self.log_event("DISCOVERY", f"Auto-registered Tasmota node '{topic}'")
            return node

    def _on_local_connect(self, client: mqtt.Client, userdata: Any, flags: Any, reason: Any, properties: Any = None) -> None:
        if reason.is_failure:
            self.mosquitto_connected = False
            self.log_event("MOSQUITTO", f"Connect failed: {reason}", "error")
            return
        self.mosquitto_connected = True
        for sub in ("tele/+/LWT", "tele/+/STATE", "tele/+/SENSOR", "tele/+/INFO1", "tele/+/INFO2", "stat/+/RESULT", "stat/+/STATUS2", "stat/+/STATUS5", "stat/+/STATUS8", "stat/+/STATUS11", "stat/+/UPGRADE"):
            client.subscribe(sub)
        self.log_event("MOSQUITTO", f"Connected to {self.mqtt_host}:{self.mqtt_port}")

    def _on_local_disconnect(self, client: mqtt.Client, userdata: Any, flags: Any, reason: Any, properties: Any = None) -> None:
        self.mosquitto_connected = False
        self.log_event("MOSQUITTO", f"Disconnected: {reason}", "warning")

    def _on_coreiot_connect(self, client: mqtt.Client, userdata: Any, flags: Any, reason: Any, properties: Any = None) -> None:
        if reason.is_failure:
            self.coreiot_connected = False
            self.log_event("COREIOT", f"Gateway MQTT connect failed: {reason}", "error")
            return
        self.coreiot_connected = True
        client.subscribe("v1/gateway/rpc")
        client.subscribe("v1/gateway/attributes")
        client.subscribe("v1/gateway/attributes/response")
        self.log_event("COREIOT", "Connected to CoreIOT MQTT Gateway API (v1/gateway/*)")

        with self.lock:
            online_nodes = [n for n in self.nodes.values() if n.online]
        for node in online_nodes:
            self._sync_node_connect_to_coreiot(node)

    def _on_coreiot_disconnect(self, client: mqtt.Client, userdata: Any, flags: Any, reason: Any, properties: Any = None) -> None:
        self.coreiot_connected = False
        self.log_event("COREIOT", f"Disconnected from CoreIOT: {reason}", "warning")

    def _sync_node_connect_to_coreiot(self, node: NodeState) -> None:
        self._publish_coreiot("v1/gateway/connect", {"device": node.device_name, "type": node.device_type})
        attrs: Dict[str, Any] = {"tasmota_topic": node.topic, "online": node.online}
        if node.ip_address:
            attrs["ip_address"] = node.ip_address
        if node.mac_address:
            attrs["mac_address"] = node.mac_address
        if node.fw_raw_version:
            attrs["fw_raw_version"] = node.fw_raw_version
        self._publish_coreiot("v1/gateway/attributes", {node.device_name: attrs})
        for key in ("fw_title", "fw_version", "fw_checksum", "fw_checksum_algorithm", "fw_size"):
            with self.lock:
                self._attr_req_id += 1
                req_id = self._attr_req_id
            self._publish_coreiot(
                "v1/gateway/attributes/request",
                {"id": req_id, "device": node.device_name, "client": False, "key": key},
            )

    def _on_local_message(self, client: mqtt.Client, userdata: Any, msg: mqtt.MQTTMessage) -> None:
        parts = msg.topic.split("/")
        if len(parts) < 3:
            return
        prefix, topic, suffix = parts[0], parts[1], parts[-1]
        raw = msg.payload.decode("utf-8", errors="replace").strip()
        self.handle_local_mqtt_message(prefix, topic, suffix, raw)

    def handle_local_mqtt_message(self, prefix: str, topic: str, suffix: str, raw: str) -> None:
        """Process one local Tasmota MQTT message (also directly unit-testable)."""
        node = self._get_or_register_node(topic)
        now = time.monotonic()
        with self.lock:
            self.counters["local_mqtt_rx"] += 1
            node.last_seen_ts = time.time()

        if suffix == "LWT":
            online = raw.lower() == "online"
            with self.lock:
                changed = node.online != online
                node.online = online
                if not online:
                    node.probed_boot = False
            if online:
                self.log_event("ESP32", f"{topic} -> Online")
                self._sync_node_connect_to_coreiot(node)
                self._publish_local(f"cmnd/{topic}/Backlog", "Status 2; Status 5; Status 8; Status 11")
            elif changed:
                self.log_event("ESP32", f"{topic} -> Offline", "warning")
                self._publish_coreiot_telemetry(node.device_name, {"online": False})
                self._publish_coreiot("v1/gateway/disconnect", {"device": node.device_name})
            return

        try:
            data = json.loads(raw)
        except ValueError:
            return
        if not isinstance(data, dict):
            return

        telemetry: Dict[str, Any] = {}
        client_attrs: Dict[str, Any] = {}
        became_online = False
        need_probe = False

        with self.lock:
            if not node.online:
                node.online = True
                became_online = True
            if not node.probed_boot:
                node.probed_boot = True
                need_probe = True

        if became_online:
            self._sync_node_connect_to_coreiot(node)
        if need_probe:
            self._publish_local(f"cmnd/{topic}/Backlog", "Status 2; Status 5; Status 8; Status 11")

        # Version / Network info
        raw_ver = None
        if isinstance(data.get("StatusFWR"), dict):
            raw_ver = data["StatusFWR"].get("Version")
        elif isinstance(data.get("Info1"), dict):
            raw_ver = data["Info1"].get("Version")
        if isinstance(raw_ver, str) and raw_ver.strip():
            norm_ver = normalize_tasmota_version(raw_ver)
            ota_completed = False
            ota_dur: Optional[float] = None
            ota_title = ""
            with self.lock:
                node.fw_raw_version = raw_ver.strip()
                node.fw_version = norm_ver
                client_attrs["fw_raw_version"] = node.fw_raw_version
                telemetry["fw_version"] = norm_ver
                if node.ota_state == "UPDATING" and node.ota_target_version and norm_ver == node.ota_target_version:
                    ota_completed = True
                    ota_title = node.ota_target_title
                    ota_dur = round(now - node.ota_started_at, 2) if node.ota_started_at else 0.0
                    node.last_ota_duration_s = ota_dur
                    node.ota_state = "UPDATED"
                    node.ota_error = ""
                    self.metrics["ota_duration_s"].add(ota_dur)
            if ota_completed:
                self.log_event("OTA", f"{topic} upgraded to {norm_ver} in {ota_dur}s")
                telemetry.update({
                    "current_fw_title": ota_title,
                    "current_fw_version": norm_ver,
                    "fw_state": "UPDATED",
                    "last_ota_duration_s": ota_dur,
                })

        ip_addr = ""
        mac_addr = ""
        if isinstance(data.get("StatusNET"), dict):
            ip_addr = str(data["StatusNET"].get("IPAddress") or "")
            mac_addr = str(data["StatusNET"].get("Mac") or "")
        elif isinstance(data.get("Info2"), dict):
            ip_addr = str(data["Info2"].get("IPAddress") or "")
        if ip_addr or mac_addr:
            with self.lock:
                if ip_addr and ip_addr != "0.0.0.0":
                    node.ip_address = ip_addr
                    client_attrs["ip_address"] = ip_addr
                if mac_addr:
                    node.mac_address = mac_addr
                    client_attrs["mac_address"] = mac_addr

        if suffix == "UPGRADE" and isinstance(data.get("Upgrade"), str):
            msg_txt = data["Upgrade"]
            self.log_event("OTA", f"{topic} Upgrade: {msg_txt}", "warning" if "fail" in msg_txt.lower() else "info")
            if "fail" in msg_txt.lower():
                with self.lock:
                    node.ota_state = "FAILED"
                    node.ota_error = msg_txt
                telemetry["fw_state"] = "FAILED"
                telemetry["fw_error"] = msg_txt

        # RSSI
        wifi = data.get("Wifi")
        if isinstance(wifi, dict) and wifi.get("RSSI") is not None:
            rssi_val = int(wifi["RSSI"])
            with self.lock:
                node.rssi = rssi_val
            telemetry["rssi"] = rssi_val

        # Relays
        relays = parse_power_fields(data)
        if relays:
            with self.lock:
                for idx, state in relays.items():
                    node.relays[idx] = state
                    telemetry[f"power{idx}"] = state
                    if idx - 1 < len(node.relay_names):
                        telemetry[node.relay_names[idx - 1]] = state
                    if suffix == "RESULT":
                        q = self._pending_cmds.get((topic, idx))
                        while q:
                            pending = q.popleft()
                            pending.result_power = "ON" if state else "OFF"
                            pending.event.set()
                            break

        # Sensors (I2C + BLE)
        sns_vals = parse_sensor_payload(data)
        if sns_vals:
            with self.lock:
                node.sensors.update(sns_vals)
                if node.last_uplink_ts:
                    self.metrics["uplink_interval_ms"].add((now - node.last_uplink_ts) * 1000.0)
                node.last_uplink_ts = now
            telemetry.update(sns_vals)
            self.log_event("TELEMETRY", f"{topic} -> {json.dumps(sns_vals)}")

        if client_attrs:
            self._publish_coreiot("v1/gateway/attributes", {node.device_name: client_attrs})
        if telemetry:
            telemetry["online"] = True
            self._publish_coreiot_telemetry(node.device_name, telemetry)

    def send_relay_command(
        self,
        topic: str,
        relay: int,
        payload: str,
        source: str = "LOCAL_UI",
        wait_timeout: float = 4.0,
    ) -> Dict[str, Any]:
        """Send Tasmota POWER command over local Mosquitto and wait for RESULT RTT."""
        node = self.nodes.get(topic)
        if not node:
            return {"ok": False, "error": f"Unknown node '{topic}'"}
        if not self.mosquitto_connected:
            return {"ok": False, "error": "Local Mosquitto broker disconnected"}
        if not node.online:
            return {"ok": False, "error": f"Node '{topic}' is offline"}

        pending = PendingCommand(topic=topic, relay=relay)
        with self.lock:
            q = self._pending_cmds.setdefault((topic, relay), deque())
            q.append(pending)

        cmnd_topic = f"cmnd/{topic}/POWER{relay}"
        self._publish_local(cmnd_topic, payload)

        acked = pending.event.wait(timeout=wait_timeout)
        rtt_ms = round((time.monotonic() - pending.started_at) * 1000.0, 2)
        if acked:
            if source == "LOCAL_UI":
                self.metrics["local_cmd_rtt_ms"].add(rtt_ms)
            self.log_event(source, f"{topic} POWER{relay}={pending.result_power} (RTT {rtt_ms} ms)")
            return {
                "ok": True,
                "topic": topic,
                "relay": relay,
                "power": pending.result_power,
                "rtt_ms": rtt_ms,
            }

        with self.lock:
            q = self._pending_cmds.get((topic, relay))
            if q and pending in q:
                q.remove(pending)
        self.log_event(source, f"{topic} POWER{relay}={payload} timed out ({wait_timeout}s)", "warning")
        return {"ok": False, "topic": topic, "relay": relay, "error": "Timeout waiting for ESP32 RESULT", "rtt_ms": rtt_ms}

    def _on_coreiot_message(self, client: mqtt.Client, userdata: Any, msg: mqtt.MQTTMessage) -> None:
        try:
            payload = json.loads(msg.payload.decode("utf-8"))
        except Exception:
            return

        if msg.topic == "v1/gateway/rpc":
            threading.Thread(target=self._handle_coreiot_rpc, args=(payload,), daemon=True).start()
        elif msg.topic == "v1/gateway/attributes":
            device_name = payload.get("device")
            data = payload.get("data")
            if isinstance(device_name, str) and isinstance(data, dict):
                self._handle_coreiot_attributes(device_name, data)
        elif msg.topic == "v1/gateway/attributes/response":
            device_name = payload.get("device")
            if isinstance(device_name, str) and "value" in payload and "key" in payload:
                self._handle_coreiot_attributes(device_name, {payload["key"]: payload["value"]})

    def _handle_coreiot_rpc(self, msg: Dict[str, Any]) -> None:
        device_name = msg.get("device")
        data = msg.get("data")
        if not isinstance(device_name, str) or not isinstance(data, dict):
            return
        req_id = data.get("id")
        method = str(data.get("method") or "")
        params = data.get("params")

        topic = self.by_device_name.get(device_name) or (device_name if device_name in self.nodes else None)
        if not topic:
            if req_id is not None:
                self._publish_coreiot("v1/gateway/rpc", {"device": device_name, "id": req_id, "data": {"error": "Unknown child device"}})
            return

        node = self.nodes[topic]
        node_cfg = {"floor": node.floor, "relays": node.relay_names}
        kind, relay, cmd = resolve_rpc_command(method, params, node_cfg, self.appliance_map)

        with self.lock:
            self.counters["rpc_handled"] += 1

        if kind == "get_state":
            reply = {
                "online": node.online,
                "fw_version": node.fw_version,
                **{f"power{k}": v for k, v in node.relays.items()},
                **node.sensors,
            }
            if req_id is not None:
                self._publish_coreiot("v1/gateway/rpc", {"device": device_name, "id": req_id, "data": reply})
            return

        if kind != "power" or relay is None or cmd is None:
            if req_id is not None:
                self._publish_coreiot(
                    "v1/gateway/rpc",
                    {"device": device_name, "id": req_id, "data": {"error": f"Unsupported RPC method: {method}"}},
                )
            return

        res = self.send_relay_command(topic, relay, cmd, source="COREIOT_RPC")
        if res.get("ok"):
            self.metrics["coreiot_rpc_rtt_ms"].add(res["rtt_ms"])
        if req_id is not None:
            self._publish_coreiot("v1/gateway/rpc", {"device": device_name, "id": req_id, "data": res})

    def _handle_coreiot_attributes(self, device_name: str, data: Dict[str, Any]) -> None:
        topic = self.by_device_name.get(device_name) or (device_name if device_name in self.nodes else None)
        if not topic:
            return
        node = self.nodes[topic]

        # Relay shared attribute control
        for k, v in data.items():
            low = k.lower()
            relay = None
            if low in {"power", "power1"}:
                relay = 1
            elif low in {"power2"}:
                relay = 2
            elif low in {"power3"}:
                relay = 3
            else:
                sem = [r.lower() for r in node.relay_names]
                if low in sem:
                    relay = sem.index(low) + 1
            if relay is not None:
                cmd = parse_bool_cmd(v)
                if cmd:
                    threading.Thread(
                        target=self.send_relay_command,
                        args=(topic, relay, cmd, "COREIOT_ATTR"),
                        daemon=True,
                    ).start()

        # CoreIOT OTA shared attributes
        ota_keys = {"fw_title", "fw_version", "fw_checksum", "fw_checksum_algorithm", "fw_size"}
        if any(k in data for k in ota_keys):
            with self.lock:
                for k in ota_keys:
                    if k in data and data[k] is not None:
                        node.pending_ota[k] = data[k]
                title = str(node.pending_ota.get("fw_title") or "")
                version = str(node.pending_ota.get("fw_version") or "")
                checksum = str(node.pending_ota.get("fw_checksum") or "")
                alg = str(node.pending_ota.get("fw_checksum_algorithm") or "SHA256")
            if title and version:
                self._maybe_start_ota(topic, title, version, checksum, alg)

    def _maybe_start_ota(
        self,
        topic: str,
        title: str,
        version: str,
        checksum: str,
        alg: str,
        auto_flash: bool = False,
    ) -> None:
        safe_file = re.sub(r"[^a-zA-Z0-9._-]+", "_", f"{title}-{version}.bin")
        with self.lock:
            node = self.nodes.get(topic)
            if not node:
                return
            if node.fw_version and node.fw_version == version:
                if node.ota_state != "UPDATED":
                    node.ota_state = "UPDATED"
                    node.ota_target_title = title
                    node.ota_target_version = version
                    self._publish_coreiot_telemetry(
                        node.device_name,
                        {"current_fw_title": title, "current_fw_version": version, "fw_state": "UPDATED"},
                    )
                return
            if node.ota_state in {"DOWNLOADING", "UPDATING"} and node.ota_target_version == version:
                return
            if (
                not auto_flash
                and node.ota_state == "VERIFIED"
                and node.ota_target_version == version
                and (self.ota_cache_dir / safe_file).is_file()
            ):
                return
            node.ota_state = "DOWNLOADING"
            node.ota_target_title = title
            node.ota_target_version = version
            node.ota_error = ""

        threading.Thread(
            target=self._run_ota_workflow,
            args=(topic, title, version, checksum, alg, auto_flash),
            daemon=True,
        ).start()

    def _fetch_child_token(self, device_name: str) -> str:
        if device_name in self._device_tokens:
            return self._device_tokens[device_name]
        if not (self.tb_host and self.tb_api_key):
            return ""
        headers = {"X-Authorization": f"ApiKey {self.tb_api_key}"}
        with httpx.Client(timeout=10.0) as client:
            r = client.get(f"{self.tb_host}/api/tenant/devices?pageSize=100&page=0", headers=headers)
            r.raise_for_status()
            dev = next((d for d in (r.json().get("data") or []) if d.get("name") == device_name), None)
            if not dev:
                return ""
            cr = client.get(f"{self.tb_host}/api/device/{dev['id']['id']}/credentials", headers=headers)
            cr.raise_for_status()
            tok = str(cr.json().get("credentialsId") or "")
            if tok:
                self._device_tokens[device_name] = tok
            return tok

    def _download_coreiot_firmware(self, device_name: str, title: str, version: str) -> bytes:
        child_tok = self._fetch_child_token(device_name)
        if child_tok:
            url = f"{self.tb_host}/api/v1/{child_tok}/firmware"
            with httpx.Client(timeout=60.0) as client:
                r = client.get(url, params={"title": title, "version": version})
                if r.status_code == 200 and len(r.content) > 10000:
                    return r.content

        headers = {"X-Authorization": f"ApiKey {self.tb_api_key}"}
        with httpx.Client(timeout=60.0) as client:
            lr = client.get(f"{self.tb_host}/api/otaPackages?pageSize=50&page=0", headers=headers)
            lr.raise_for_status()
            pkg = next(
                (p for p in (lr.json().get("data") or []) if p.get("title") == title and p.get("version") == version),
                None,
            )
            if not pkg:
                raise RuntimeError(f"OTA package {title} {version} not found on CoreIOT")
            dr = client.get(f"{self.tb_host}/api/otaPackage/{pkg['id']['id']}/download", headers=headers)
            dr.raise_for_status()
            return dr.content

    def _flash_staged_binary(self, topic: str, title: str, version: str, safe_file: str, size_bytes: int) -> None:
        if not self.host_ip:
            raise RuntimeError("HOST_IP is unset; cannot construct LAN OtaUrl for ESP32")
        node = self.nodes[topic]
        ota_url = f"http://{self.host_ip}:{self.ui_port}/ota/{safe_file}"
        with self.lock:
            node.ota_state = "UPDATING"
            node.ota_target_title = title
            node.ota_target_version = version
            node.ota_error = ""
            node.ota_started_at = time.monotonic()

        self._publish_coreiot_telemetry(node.device_name, {"fw_state": "UPDATING"})
        self.log_event("OTA", f"{topic}: Serving {size_bytes} bytes at {ota_url} -> triggering Upgrade 1")
        self._publish_local(f"cmnd/{topic}/Backlog", f"SetOption78 1; OtaUrl {ota_url}; Upgrade 1")

    def _run_ota_workflow(
        self,
        topic: str,
        title: str,
        version: str,
        checksum: str,
        alg: str,
        auto_flash: bool = False,
    ) -> None:
        node = self.nodes[topic]
        safe_file = re.sub(r"[^a-zA-Z0-9._-]+", "_", f"{title}-{version}.bin")
        dest_file = self.ota_cache_dir / safe_file

        try:
            self.log_event("OTA", f"{topic}: Downloading {title} v{version} from CoreIOT...")
            self._publish_coreiot_telemetry(node.device_name, {"fw_state": "DOWNLOADING"})

            if self.tb_host and self.tb_api_key:
                raw = self._download_coreiot_firmware(node.device_name, title, version)
            else:
                local_bin = self.ota_packages_dir / safe_file
                if not local_bin.exists():
                    raise RuntimeError(f"Offline and missing local binary {local_bin}")
                raw = local_bin.read_bytes()

            if checksum:
                alg_low = (alg or "SHA256").lower()
                digest = hashlib.md5(raw).hexdigest() if alg_low == "md5" else hashlib.sha256(raw).hexdigest()
                if digest.lower() != checksum.lower():
                    raise RuntimeError(f"Checksum mismatch ({alg}): expected {checksum}, got {digest}")

            dest_file.write_bytes(raw)
            self._publish_coreiot_telemetry(node.device_name, {"fw_state": "VERIFIED"})

            if not auto_flash:
                with self.lock:
                    node.ota_state = "VERIFIED"
                    node.ota_target_title = title
                    node.ota_target_version = version
                    node.ota_error = ""
                self.log_event("OTA", f"{topic}: Staged {title} v{version} ({len(raw)} bytes) on Gateway; ready to flash")
                return

            self._flash_staged_binary(topic, title, version, safe_file, len(raw))
        except Exception as exc:
            with self.lock:
                node.ota_state = "FAILED"
                node.ota_error = str(exc)
            self.log_event("OTA", f"{topic} OTA failed: {exc}", "error")
            self._publish_coreiot_telemetry(node.device_name, {"fw_state": "FAILED", "fw_error": str(exc)})

    def trigger_ota_via_coreiot_or_local(self, topic: str, title: str, version: str) -> Dict[str, Any]:
        """Flash a staged/local OTA binary to the node, or download from CoreIOT if not cached."""
        node = self.nodes.get(topic)
        if not node:
            return {"ok": False, "error": f"Unknown node '{topic}'"}

        safe_file = re.sub(r"[^a-zA-Z0-9._-]+", "_", f"{title}-{version}.bin")
        staged = next(
            (d / safe_file for d in (self.ota_cache_dir, self.ota_packages_dir) if (d / safe_file).is_file()),
            None,
        )
        if staged is not None:
            try:
                self._flash_staged_binary(topic, title, version, safe_file, staged.stat().st_size)
                return {"ok": True, "mode": "gateway", "title": title, "version": version}
            except Exception as exc:
                return {"ok": False, "error": str(exc)}

        if self.tb_host and self.tb_api_key and self.coreiot_connected:
            self._maybe_start_ota(topic, title, version, "", "SHA256", auto_flash=True)
            return {"ok": True, "mode": "coreiot", "title": title, "version": version}

        return {"ok": False, "error": f"OTA binary not found: {safe_file}"}

    def sync_coreiot_ota_packages(self) -> int:
        """Download any new FIRMWARE packages from CoreIOT into ota_cache_dir."""
        if not (self.tb_host and self.tb_api_key):
            return 0
        headers = {"X-Authorization": f"ApiKey {self.tb_api_key}"}
        synced = 0
        try:
            with httpx.Client(timeout=30.0) as client:
                lr = client.get(f"{self.tb_host}/api/otaPackages?pageSize=50&page=0", headers=headers)
                lr.raise_for_status()
                for pkg in lr.json().get("data") or []:
                    if pkg.get("type") != "FIRMWARE" or not pkg.get("hasData"):
                        continue
                    title = str(pkg.get("title") or "").strip()
                    version = str(pkg.get("version") or "").strip()
                    if not (title and version):
                        continue
                    safe_file = re.sub(r"[^a-zA-Z0-9._-]+", "_", f"{title}-{version}.bin")
                    if any((d / safe_file).is_file() for d in (self.ota_cache_dir, self.ota_packages_dir)):
                        continue
                    dr = client.get(f"{self.tb_host}/api/otaPackage/{pkg['id']['id']}/download", headers=headers, timeout=60.0)
                    dr.raise_for_status()
                    raw = dr.content
                    checksum = str(pkg.get("checksum") or "").strip()
                    alg = str(pkg.get("checksumAlgorithm") or "SHA256").lower()
                    if checksum:
                        digest = hashlib.md5(raw).hexdigest() if alg == "md5" else hashlib.sha256(raw).hexdigest()
                        if digest.lower() != checksum.lower():
                            self.log_event("OTA", f"Skipped {safe_file}: checksum mismatch", "warning")
                            continue
                    dest = self.ota_cache_dir / safe_file
                    tmp = dest.with_suffix(".bin.tmp")
                    tmp.write_bytes(raw)
                    tmp.replace(dest)
                    synced += 1
                    self.log_event("OTA", f"Synced {title} v{version} ({len(raw)} bytes) from CoreIOT")
        except Exception as exc:
            logger.debug("CoreIOT OTA sync failed: %s", exc)
        return synced

    def list_local_ota_packages(self) -> List[Dict[str, Any]]:
        by_name: Dict[str, Dict[str, Any]] = {}
        for base_dir in (self.ota_cache_dir, self.ota_packages_dir):
            if not base_dir.exists():
                continue
            for p in sorted(base_dir.glob("*.bin")):
                m = re.match(r"^(.+)-([0-9]+(?:\.[0-9]+)+)\.bin$", p.name)
                if m:
                    by_name[p.name] = {
                        "title": m.group(1),
                        "version": m.group(2),
                        "file": p.name,
                        "size": p.stat().st_size,
                    }
        return [by_name[k] for k in sorted(by_name)]

    def get_snapshot(self) -> Dict[str, Any]:
        with self.lock:
            return {
                "uptime_s": int(time.monotonic() - self.started_at),
                "host_ip": self.host_ip,
                "ui_port": self.ui_port,
                "connections": {
                    "mosquitto_connected": self.mosquitto_connected,
                    "mosquitto_host": f"{self.mqtt_host}:{self.mqtt_port}",
                    "coreiot_connected": self.coreiot_connected,
                    "coreiot_host": self.tb_host or None,
                    "gateway_device": "pc-iot-gateway",
                },
                "counters": dict(self.counters),
                "metrics": {k: v.summary() for k, v in self.metrics.items()},
                "nodes": [n.to_dict() for n in self.nodes.values()],
                "ota_packages": self.list_local_ota_packages(),
                "events": list(self.events)[:40],
            }
