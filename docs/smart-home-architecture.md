# Smart home 3-kit system architecture

This document describes the production 3-kit smart home hardware topology, Tasmota + ESP-NOW communication protocol, gateway memory budget, and cloud integration for the 2-story XiaoZhi AI and IoT system. Use it as the architectural reference when implementing or extending firmware and platform services.

## Overview and 3-kit topology

The system separates voice interaction, local touch control, and local web serving on a custom ESP-IDF gateway (`ES3C28P`) from room sensing and relay actuation on two **Tasmota (`tasmota32s3-gateway`)** floor nodes communicating over 2.4 GHz ESP-NOW.

```mermaid
flowchart LR
    Cloud["CoreIOT / ThingsBoard + 3D House UI"]
    PC["PC IoT Gateway (platform-bridge :8005 / xiaozhi-server :8003 / console)"]
    GW["Gateway Kit: ES3C28P (Custom ESP-IDF, MAC 1C:29:04:2F:15:F4, Wi-Fi Ch 9)"]
    N1["Floor 1 Node: floor1 (Tasmota tasmota32s3-gateway, MAC 30:ED:A0:29:54:4C)"]
    N2["Floor 2 Node: floor2 (Tasmota tasmota32s3-gateway, MAC 80:B5:4E:DE:ED:00)"]

    PC <-->|"HTTPS / MQTT / WebSocket"| Cloud
    GW <-->|"Wi-Fi STA Ch 9 (WebSocket Audio + HTTP)"| PC
    GW <-->|"ESP-NOW 2.4 GHz Ch 9 (xdrv_100_espnow_link)"| N1
    GW <-->|"ESP-NOW 2.4 GHz Ch 9 (xdrv_100_espnow_link)"| N2
```

### Node roles and physical devices

Floor nodes run **Tasmota (`tasmota32s3-gateway`)** with built-in `xdrv_100_espnow_link.ino` (`USE_ESPNOW_LINK`) and `USE_AHT2x` (DHT20), with `InnoLuxName 0` unless an InnoLab BLE light sensor is attached. Actuator outputs map directly to Tasmota `Power1..Power3` and align with the [2-story 3D smart home model](virtual-house-3d.html):

| Kit | Firmware | MAC address | Role | Sensors & Tasmota outputs |
| --- | --- | --- | --- | --- |
| Gateway (`ES3C28P`) | Custom ESP-IDF (`firmware/xiaozhi`) | `1C:29:04:2F:15:F4` | Coordinator, Voice AI, Touch UI (`Voice \| T1 \| T2 \| ⚙`), Webserver (`:80`) | ILI9341 240x320 LCD, FT6336 Touch, ES8311 Audio |
| Floor 1 Node (`floor1`) | Tasmota `tasmota32s3-gateway` | `30:ED:A0:29:54:4C` | Tầng 1 sensor & relay node | DHT20 (`AHT2X`), `Power1` (`porchLightOn`), `Power2` (`livingRoomLampOn`), `Power3` (`livingRoomFanOn`) |
| Floor 2 Node (`floor2`) | Tasmota `tasmota32s3-gateway` | `80:B5:4E:DE:ED:00` | Tầng 2 sensor & relay node | DHT20 (`AHT2X`), `Power1` (`masterLightOn`), `Power2` (`bedroom2LightOn`), `Power3` (`bedroom2FanOn`) |

## ESP-NOW protocol (`xdrv_100_espnow_link.ino`)

All ESP-NOW frames operate on the same 2.4 GHz channel as the gateway AP (`Channel 9`, or fixed `EspNowChannel 9` in router-less mode) and stay within the 250-byte ESP-NOW v1 payload limit.

### Packet schemas

1. **Node → Gateway telemetry (`EspNowNode 1C29042F15F4`):** Every `TelePeriod` (minimum 10 s), each node broadcasts its Tasmota sensor JSON prefixed by `@<Topic>`:

```text
@floor1 {"AHT2X":{"Temperature":27.9,"Humidity":65.2,"DewPoint":20.8},"TempUnit":"C"}
```

2. **Gateway → Node control:** The `ES3C28P` gateway sends plain Tasmota command strings (single or `Backlog`), which the node executes via `Rule1 ON EspNow#Data DO %value% ENDON`:

```text
Power1 1
Backlog Power1 1; Power2 0; Power3 1
```

3. **Node → Gateway actuator state sync:** Whenever `Power1`, `Power2`, or `Power3` changes on a node (by Voice, Touch, WebUI, or physical switch), `Rule2` immediately notifies the gateway via `EspNowSend 1C29042F15F4`:

```text
@floor1 {"Power1":1}
@floor2 {"Power3":0}
```

### Channel synchronization and discovery

- **Router mode (`EspNowChannel 0`):** Both `ES3C28P` and Tasmota nodes connect to the same Wi-Fi AP (`Channel 9`), automatically locking ESP-NOW to the AP channel. Tasmota nodes retain WebUI and OTA access while exchanging ESP-NOW frames.
- **Router-less / bench mode (`EspNowChannel 9`):** Pins Tasmota ESP-NOW to Channel 9 without requiring an active router connection.
- **Offline detection:** The gateway tracks the last packet timestamp per floor and marks a node offline if neither telemetry nor state feedback arrives within 2.5× `TelePeriod` (25 s).

### Control and telemetry flow

```mermaid
sequenceDiagram
    participant User as Voice / Touch UI / Web UI
    participant GW as Gateway (ES3C28P HouseState)
    participant Node as Tasmota Node (floor1 / floor2)
    participant Cloud as PC Bridge & CoreIOT

    User->>GW: Toggle actuator (e.g. livingRoomFanOn = true)
    GW->>GW: Update static HouseState struct
    GW->>Node: ESP-NOW cmd: "Power3 1" (Ch 9)
    Node->>Node: Rule1 triggers EspNow#Data -> Power3 1
    Node-->>GW: ESP-NOW Rule2 state: @floor1 {"Power3":1}
    GW-->>User: Sync LVGL active tab & Webserver clients
    Node-->>GW: Periodic TelePeriod: @floor1 {"AHT2X":{...}}
    GW->>Cloud: Forward telemetry & shared attributes
```

## Gateway memory architecture

Benchmarks on the `ES3C28P` during active XiaoZhi voice sessions (`listening` / `speaking`) established the following baseline headroom:

- **Internal SRAM:** ~121–123 KB free (`118 KB` min watermark, `62 KB` largest contiguous block).
- **PSRAM:** ~7.43 MB free.
- **CPU load:** ~8.1%–12.8% combined across both cores.

To preserve contiguous internal SRAM for Wi-Fi, ESP-NOW, and audio DMA buffers, the gateway uses a tiered allocation model:

1. **Static `HouseState` C struct (~64 B) in internal SRAM:** Stores sensor readings (`temperature`, `humidity`), boolean actuator states (`Power1..Power3` per floor), sequence counters, and last-seen timestamps with zero heap fragmentation.
2. **Single reusable LVGL Floor panel (`T1` / `T2`):** One floor view instance (3 horizontal actuator rows + temperature/humidity header) is shared and rebound when switching between `T1` and `T2`.
3. **Lazy-created Settings screen (`⚙`):** Built only when opened (volume, brightness, IP/channel/SRAM/ESP-NOW diagnostics, 2-tap Wi-Fi reset and reboot) and deleted or hidden when leaving.
4. **PSRAM LVGL draw buffers:** Large display frame/draw buffers reside in the 7.43 MB PSRAM pool.
5. **Flash-resident T07 Webserver assets:** HTML, CSS, and JS for the local port-80 Webserver are embedded via CMake `EMBED_TXTFILES` in `.rodata` flash and streamed directly without PSRAM or heap duplication.

## Rubric alignment

| Rubric item | Weight | Implementation component |
| --- | --- | --- |
| **T06** | 1.5 pts | ESP-NOW 2.4 GHz Channel 9 link between custom `ES3C28P` gateway and Tasmota nodes (`xdrv_100_espnow_link.ino`) |
| **T07** | 1.0 pt | Flash-resident HTTP Webserver on port 80 inside `ES3C28P` synced to `HouseState` |
| **T08–T10** | 3.0 pts | PC IoT Gateway (`platform-bridge`, `xiaozhi-server`, `xiaozhi-console`), CoreIOT / ThingsBoard integration, and local AI voice routing |
