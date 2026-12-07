"""Idempotently provision CoreIOT Gateway device and Tasmota OTA packages."""

import hashlib
import json
import os
from pathlib import Path
from typing import Any, Dict, Optional

import httpx


def load_env(env_path: Path) -> Dict[str, str]:
    env: Dict[str, str] = {}
    if env_path.exists():
        for line in env_path.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if line and not line.startswith("#") and "=" in line:
                k, v = line.split("=", 1)
                env[k.strip()] = v.strip().strip("'").strip('"')
    for k in ("THINGSBOARD_HOST", "THINGSBOARD_API_KEY"):
        if os.getenv(k):
            env[k] = os.environ[k]
    return env


def ensure_gateway_device(client: httpx.Client, tb_host: str, headers: Dict[str, str]) -> Dict[str, Any]:
    resp = client.get(f"{tb_host}/api/tenant/devices?pageSize=100&page=0", headers=headers)
    resp.raise_for_status()
    devices = resp.json().get("data") or []
    gateway = next((d for d in devices if d.get("name") == "pc-iot-gateway"), None)

    profiles_resp = client.get(f"{tb_host}/api/deviceProfiles?pageSize=50&page=0", headers=headers)
    profiles_resp.raise_for_status()
    profiles = profiles_resp.json().get("data") or []
    gw_profile = next((p for p in profiles if p.get("name") == "default"), None)

    if gateway is None:
        payload: Dict[str, Any] = {
            "name": "pc-iot-gateway",
            "type": "default",
            "label": "PC Local IoT Gateway",
            "additionalInfo": {
                "gateway": True,
                "overwriteActivityTime": False,
                "description": "Laptop Local IoT Gateway (T08/T10/T14/T15)",
            },
        }
        if gw_profile:
            payload["deviceProfileId"] = gw_profile["id"]
        create_resp = client.post(f"{tb_host}/api/device", headers=headers, json=payload)
        create_resp.raise_for_status()
        gateway = create_resp.json()
    else:
        add_info = dict(gateway.get("additionalInfo") or {})
        if not add_info.get("gateway"):
            add_info["gateway"] = True
            gateway["additionalInfo"] = add_info
            upd_resp = client.post(f"{tb_host}/api/device", headers=headers, json=gateway)
            upd_resp.raise_for_status()
            gateway = upd_resp.json()

    gw_id = gateway["id"]["id"]
    creds_resp = client.get(f"{tb_host}/api/device/{gw_id}/credentials", headers=headers)
    creds_resp.raise_for_status()
    creds = creds_resp.json()
    return {
        "id": gw_id,
        "name": gateway["name"],
        "gateway": (gateway.get("additionalInfo") or {}).get("gateway"),
        "has_token": bool(creds.get("credentialsId")),
    }


def ensure_gateway_relations(
    client: httpx.Client,
    tb_host: str,
    headers: Dict[str, str],
    gw_id: str,
    child_names: tuple[str, ...] = ("tasmota-esp32s3-29544c", "tasmota-esp32s3-deed00"),
) -> list[str]:
    resp = client.get(f"{tb_host}/api/tenant/devices?pageSize=100&page=0", headers=headers)
    resp.raise_for_status()
    devs = {d["name"]: d["id"]["id"] for d in (resp.json().get("data") or []) if d.get("name")}
    linked: list[str] = []
    for name in child_names:
        child_id = devs.get(name)
        if not child_id:
            continue
        rel_payload = {
            "from": {"entityType": "DEVICE", "id": gw_id},
            "to": {"entityType": "DEVICE", "id": child_id},
            "type": "Created",
            "typeGroup": "COMMON",
        }
        r = client.post(f"{tb_host}/api/relation", headers=headers, json=rel_payload)
        r.raise_for_status()
        linked.append(name)
    return linked


def _build_set_appliance_power_schema(area_id: str, description: str) -> Dict[str, Any]:
    return {
        "methods": {
            "setAppliancePower": {
                "description": description,
                "params": {
                    "type": "object",
                    "additionalProperties": False,
                    "required": ["target", "state"],
                    "properties": {
                        "target": {
                            "oneOf": [
                                {
                                    "type": "object",
                                    "additionalProperties": False,
                                    "required": ["areaId", "applianceId"],
                                    "properties": {
                                        "areaId": {"const": area_id},
                                        "applianceId": {"const": "ceiling_light"},
                                    },
                                },
                                {
                                    "type": "object",
                                    "additionalProperties": False,
                                    "required": ["areaId", "applianceId"],
                                    "properties": {
                                        "areaId": {"const": area_id},
                                        "applianceId": {"const": "ceiling_fan"},
                                    },
                                },
                            ]
                        },
                        "state": {"type": "boolean"},
                    },
                },
            },
            "getState": {
                "description": "Read current room telemetry and appliance state",
                "params": {"type": "object", "properties": {}, "additionalProperties": False},
            },
        }
    }


def ensure_device_rpc_capabilities(
    client: httpx.Client,
    tb_host: str,
    headers: Dict[str, str],
) -> list[str]:
    resp = client.get(f"{tb_host}/api/tenant/devices?pageSize=100&page=0", headers=headers)
    resp.raise_for_status()
    devs = {d["name"]: d["id"]["id"] for d in (resp.json().get("data") or []) if d.get("name")}
    specs = {
        "tasmota-esp32s3-29544c": _build_set_appliance_power_schema(
            "living_room", "Control appliances in Gian 1 (Phòng khách)"
        ),
        "tasmota-esp32s3-deed00": _build_set_appliance_power_schema(
            "bedroom", "Control appliances in Gian 2 (Phòng ngủ)"
        ),
    }
    updated: list[str] = []
    for name, caps in specs.items():
        dev_id = devs.get(name)
        if not dev_id:
            continue
        r = client.post(
            f"{tb_host}/api/plugins/telemetry/DEVICE/{dev_id}/attributes/SERVER_SCOPE",
            headers=headers,
            json={"rpcCapabilities": caps},
        )
        r.raise_for_status()
        updated.append(name)
    return updated


def ensure_ota_package(
    client: httpx.Client,
    tb_host: str,
    headers: Dict[str, str],
    title: str,
    version: str,
    bin_path: Path,
    profile_id: str,
) -> Dict[str, Any]:
    list_resp = client.get(f"{tb_host}/api/otaPackages?pageSize=50&page=0", headers=headers)
    list_resp.raise_for_status()
    existing = next(
        (
            p
            for p in (list_resp.json().get("data") or [])
            if p.get("title") == title and p.get("version") == version
        ),
        None,
    )

    if existing and existing.get("hasData") and existing.get("dataSize"):
        return {
            "id": existing["id"]["id"],
            "title": title,
            "version": version,
            "dataSize": existing["dataSize"],
            "status": "existing",
        }

    if existing is None:
        info_payload = {
            "deviceProfileId": {"entityType": "DEVICE_PROFILE", "id": profile_id},
            "type": "FIRMWARE",
            "title": title,
            "version": version,
            "tag": f"{title} {version}",
            "isURL": False,
            "additionalInfo": {"description": f"Tasmota {title} {version} (I2C + InnoLux BLE)"},
        }
        create_resp = client.post(f"{tb_host}/api/otaPackage", headers=headers, json=info_payload)
        create_resp.raise_for_status()
        existing = create_resp.json()

    pkg_id = existing["id"]["id"]
    raw = bin_path.read_bytes()
    sha256 = hashlib.sha256(raw).hexdigest()

    # ThingsBoard / CoreIOT expects POST /api/otaPackage/{id}?checksum=...&checksumAlgorithm=SHA256
    # with multipart file field "file"; fallback to /data if needed.
    upload_headers = {"X-Authorization": headers["X-Authorization"]}
    params = {"checksum": sha256, "checksumAlgorithm": "SHA256"}
    files = {"file": (bin_path.name, raw, "application/octet-stream")}
    up_resp = client.post(
        f"{tb_host}/api/otaPackage/{pkg_id}",
        headers=upload_headers,
        params=params,
        files=files,
        timeout=60.0,
    )
    if up_resp.status_code == 404 or up_resp.status_code == 405:
        up_resp = client.post(
            f"{tb_host}/api/otaPackage/{pkg_id}/data",
            headers=upload_headers,
            params=params,
            files=files,
            timeout=60.0,
        )
    up_resp.raise_for_status()
    pkg = up_resp.json()
    return {
        "id": pkg["id"]["id"],
        "title": pkg.get("title"),
        "version": pkg.get("version"),
        "dataSize": pkg.get("dataSize"),
        "status": "uploaded",
    }


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    env = load_env(root / ".env")
    tb_host = env["THINGSBOARD_HOST"].rstrip("/")
    headers = {"X-Authorization": f"ApiKey {env['THINGSBOARD_API_KEY']}"}

    with httpx.Client(timeout=20.0) as client:
        gw = ensure_gateway_device(client, tb_host, headers)
        print("Gateway:", json.dumps(gw))
        linked = ensure_gateway_relations(client, tb_host, headers, gw["id"])
        print("Relations:", json.dumps(linked))
        caps_updated = ensure_device_rpc_capabilities(client, tb_host, headers)
        print("Capabilities:", json.dumps(caps_updated))

        profiles_resp = client.get(f"{tb_host}/api/deviceProfiles?pageSize=50&page=0", headers=headers)
        profiles_resp.raise_for_status()
        profiles = profiles_resp.json().get("data") or []
        tasmota_profile = next((p for p in profiles if p.get("name") == "Tasmota-ESP32S3"), profiles[0])
        profile_id = tasmota_profile["id"]["id"]

        ota_dir = Path(__file__).resolve().parent / "ota_packages"
        for ver in ("16.0.0", "16.0.1"):
            bin_path = ota_dir / f"tasmota32s3-gateway-{ver}.bin"
            if bin_path.exists():
                res = ensure_ota_package(
                    client, tb_host, headers, "tasmota32s3-gateway", ver, bin_path, profile_id
                )
                print("OTA Package:", json.dumps(res))
            else:
                print(f"Missing binary for {ver}: {bin_path}")


if __name__ == "__main__":
    main()
