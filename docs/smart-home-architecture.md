# Smart home system architecture

This document describes the active Wi-Fi MQTT + PC Local IoT Gateway + CoreIOT architecture and the standalone `ES3C28P` XiaoZhi voice and local Webserver node. Use it as the architectural reference when configuring, operating, or extending firmware and platform services.

## Overview and system topology

The system separates local environmental sensing and relay actuation on **Tasmota (`tasmota32s3-gateway`)** floor nodes from local aggregation, monitoring, OTA distribution, and CoreIOT cloud synchronization on a **PC Local IoT Gateway (`iot-gateway` + `iot-mosquitto`)**, while the **`ES3C28P`** board operates independently as a XiaoZhi Voice/LLM assistant with a 2-tab LVGL touch interface and its own port-80 local Webserver (**T07**).

```mermaid
flowchart LR
    Cloud["CoreIOT / ThingsBoard (app.coreiot.io)"]
    GW["PC Local IoT Gateway (:8090) + Mosquitto (:1883)"]
    N1["Floor 1 Node (floor1 · MAC 30:ED:A0:29:54:4C)"]
    N2["Floor 2 Node (floor2 · MAC 80:B5:4E:DE:ED:00)"]
    ES3["ES3C28P Voice & T07 Webserver (:80 · MAC 1C:29:04:2F:15:F4)"]
    PB["XiaoZhi AI Stack (platform-bridge :8005 / xiaozhi-server :8003)"]

    GW <-->|"MQTT Gateway API (v1/gateway/*) + OTA HTTP"| Cloud
    N1 <-->|"Wi-Fi STA · MQTT (:1883) + HTTP OTA (:8090)"| GW
    N2 <-->|"Wi-Fi STA · MQTT (:1883) + HTTP OTA (:8090)"| GW
    ES3 <-->|"Wi-Fi STA · WebSocket Audio + HTTP (:8005)"| PB
```

### Node roles and physical devices

Floor nodes run **Tasmota (`tasmota32s3-gateway`)** built with `USE_AHT2x` (DHT20 I2C sensor) and `USE_INNOLUX_BLE` (`xdrv_101_innolux_ble.ino`, InnoLab BLE light sensor), with ESP-NOW disabled. Actuator outputs map directly to Tasmota `Power1..Power3`.

| Kit | Firmware | MAC address | Role | Sensors, outputs & interfaces |
| --- | --- | --- | --- | --- |
| PC Local IoT Gateway | `iot-gateway/` + `eclipse-mosquitto:2` | Host LAN (`<HOST_IP>`) | Local MQTT aggregation, Web UI (`:8090`), CoreIOT Gateway sync, OTA server | `v1/gateway/*` MQTT, `GET /`, `GET /api/state`, `POST /api/control`, `GET /ota/*.bin` |
| Floor 1 Node (`floor1`) | Tasmota `tasmota32s3-gateway` | `30:ED:A0:29:54:4C` | Floor 1 relay & sensor node (`tasmota-esp32s3-29544c`) | `Power1` (`porchLightOn`), `Power2` (`livingRoomLampOn`), `Power3` (`livingRoomFanOn`), optional I2C/BLE |
| Floor 2 Node (`floor2`) | Tasmota `tasmota32s3-gateway` | `80:B5:4E:DE:ED:00` | Floor 2 sensor & relay node (`tasmota-esp32s3-deed00`) | DHT20 (`AHT2X` I2C), optional `InnoLux` BLE, `Power1` (`masterLightOn`), `Power2` (`bedroom2LightOn`), `Power3` (`bedroom2FanOn`) |
| `ES3C28P` | Custom ESP-IDF (`firmware/xiaozhi`) | `1C:29:04:2F:15:F4` | Standalone Voice AI, 2-tab LVGL Touch UI (`Voice \| Settings`), Local Webserver (`:80`) | ILI9341 240x320 LCD, FT6336 Touch, ES8311 Audio, `GET /`, `GET /api/state`, `POST /api/control`, `GET /api/bench` |

## PC Local IoT Gateway and CoreIOT flow

1. **Local MQTT ingestion (`T08`):** Each Tasmota node connects over Wi-Fi to `iot-mosquitto` (`<HOST_IP>:1883`) and publishes `tele/<topic>/LWT`, `tele/<topic>/STATE`, `tele/<topic>/SENSOR` (`AHT2X` I2C and `InnoLux` BLE), `stat/<topic>/RESULT`, and `stat/<topic>/STATUS2`. Direct cloud MQTT on Tasmota is unused; all traffic passes through the PC Gateway.
2. **CoreIOT Gateway synchronization (`T15`):** `local-iot-gateway` connects to `app.coreiot.io:1883` using the single gateway access token of `pc-iot-gateway` (`gateway: true`), registers child devices (`v1/gateway/connect` / `v1/gateway/disconnect`), uploads aggregated telemetry (`v1/gateway/telemetry`) and attributes (`v1/gateway/attributes`), and routes `v1/gateway/rpc` (`setAppliancePower`, `setPower1..3`, `getState`) and shared-attribute commands back to local Mosquitto.
3. **Local Web Console (`T10`):** `http://<HOST_IP>:8090` monitors connection health, per-node I2C/BLE telemetry, `Power1..3` controls (operational even without internet), live packet logs, and Chapter 4 latency statistics (`Min / Avg / Max`).
4. **CoreIOT OTA orchestration (`T14`):** When a firmware package (`tasmota32s3-gateway` `16.0.0` / `16.0.1`) is assigned on CoreIOT, `local-iot-gateway` receives `fw_title` and `fw_version` via `v1/gateway/attributes`, downloads and SHA256-verifies the binary from CoreIOT, serves it at `http://<HOST_IP>:8090/ota/<file>.bin`, triggers `OtaUrl` + `Upgrade 1` over local MQTT, and reports `fw_state` (`DOWNLOADING` → `VERIFIED` → `UPDATING` → `UPDATED`) and `last_ota_duration_s` once the node reconnects with the new version.

## Operational commands

1. **Provision CoreIOT gateway and OTA packages:**
   ```bash
   python3 iot-gateway/provision_coreiot.py
   ```
2. **Start Mosquitto and the Local IoT Gateway:**
   ```bash
   docker compose -f docker-compose.gateway.yml up -d --build
   ```
3. **Configure a physical Tasmota node over serial (`%prefix%/%topic%/`):**
   ```text
   Backlog SSId1 <SSID>; Password1 <WIFI_PASSWORD>; MqttHost <HOST_IP>; MqttPort 1883; MqttUser <MQTT_USER>; MqttPassword <MQTT_PASSWORD>; FullTopic %prefix%/%topic%/; TelePeriod 10; SetOption78 1
   ```
4. **Build and flash `ES3C28P` (`T07` + `N01`–`N03`):**
   ```bash
   docker run --rm -e HOST_IP=<HOST_IP> -v "$PWD/firmware/xiaozhi:/project" -w /project espressif/idf:v5.4.2 idf.py -B build_es3c28p build
   esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 460800 write_flash --flash_mode dio --flash_freq 80m --flash_size 16MB 0xd000 firmware/xiaozhi/build_es3c28p/ota_data_initial.bin 0x100000 firmware/xiaozhi/build_es3c28p/xiaozhi.bin
   ```

## Rubric alignment

| Rubric item | Weight | Implementation component |
| --- | --- | --- |
| **T01** | 0.5 pt | I2C `AHT2X` (DHT20) temperature/humidity sensor on Tasmota (`USE_AHT2x`) |
| **T03** | 1.5 pts | BLE `InnoLux` light sensor client on Tasmota (`xdrv_101_innolux_ble.ino`) |
| **T07** | 1.0 pt | Custom flash-resident HTTP Webserver on port 80 inside `ES3C28P` (`local_web_server.cc` + `web_ui.html`) |
| **T08** | 1.0 pt | PC Local IoT Gateway (`iot-gateway/core.py` + `iot-mosquitto`) aggregating local telemetry and distributing cloud commands |
| **T10** | 1.0 pt | Standalone local monitoring & control UI at `:8090` (`iot-gateway/static/index.html`) |
| **T14** | 2.0 pts | CoreIOT OTA package distribution orchestrated via PC Gateway HTTP `/ota/*.bin` to Tasmota nodes |
| **T15** | 2.0 pts | CoreIOT MQTT Gateway (`pc-iot-gateway`, `v1/gateway/*`) synchronized with local Tasmota nodes |
| **N01–N03** | 1.0 pt (cap) | Standalone `ES3C28P` XiaoZhi Voice + LLM (`N01`/`N02`) and 2-tab LVGL Touch UI (`N03`) |
