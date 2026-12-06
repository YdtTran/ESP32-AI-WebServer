# XiaoZhi Full-Local AI Backend & Multi-Agent IoT Platform 🤖🎙️

> **Version 1.0 — AI Console & LLM Integrated Pipeline Release**  
> Complete full-local AI voice assistant backend integrated with a production-grade Multi-Agent Web Console, ThingsBoard IoT Model Context Protocol (MCP) server, and native ESP32 firmware provisioning.

A **full-local** AI backend system acting as a smart voice conversation server for **XiaoZhi ESP32** devices, optimized for local compute resources:

- 🧠 **LLM (Ollama)**: Runs `qwen2.5:3b-instruct` on an **NVIDIA GPU (CUDA)** (**~70 tokens/s** generation speed), or optionally on CPU via `docker-compose.cpu.yml`.
- 👂 **STT (Faster-Whisper)**: Runs on **CPU** (AVX-512 optimized, `int8` quantization, 4 threads, Vietnamese speech recognition with VAD noise filtering).
- 🗣️ **TTS (Piper)**: Runs on **CPU** (fast Vietnamese voice synthesis with `vi_VN-vais1000-medium`, **~0.15s** for a 4s utterance).
- 🎛️ **Modern Web Console (`xiaozhi-console`)**: React + TypeScript + Tailwind dashboard for managing multiple agents, IoT device mappings, and live conversation testing.
- 🌉 **Platform Integration Bridge (`platform-bridge`)**: FastAPI bridge (Port `8005`) serving `xiaozhi-console`, the `manager-api` protocol, 6-digit activation codes, device WebSocket proxying (`/xiaozhi/v1/`) to `xiaozhi-server`, and the in-process ThingsBoard MCP pipeline.
- 🔌 **ThingsBoard MCP (`thingsboard-mcp`)**: Mounted read-only into `platform-bridge` so the LLM can query sensors and control IoT devices on ThingsBoard (`https://codehelpers.tech` by default); standalone SSE mode on Port `8009` (`thingsboard-mcp/docker-compose.yml`) is optional.
- ⚡ **ESP32 Firmware Provisioning**: C++ firmware with built-in 6-digit activation code provisioning, NVS token persistence, and periodic heartbeats.

---

## 📸 Screenshots & Visual Overview

### 1. XiaoZhi Multi-Agent Management Console
Multi-agent management dashboard to configure individual agent personas (Nova, Luna, Aero), assign ThingsBoard IoT device mappings, and test conversations directly:
![XiaoZhi Multi-Agent Web Console](docs/images/xiaozhi-agent-console-overview.png)

### 2. Model Context Protocol (MCP) Concept Architecture
Upstream XiaoZhi MCP concept diagram ([`firmware/xiaozhi/docs/mcp-based-graph.jpg`](firmware/xiaozhi/docs/mcp-based-graph.jpg) — illustrates the historical device-side and cloud MCP flow; the current deployment routes through `platform-bridge` on port `8005` and `thingsboard-mcp`):
![Historical XiaoZhi MCP Concept Illustration](docs/images/mcp-architecture-graph.jpg)

### 3. YOLO UNO & Audio Hardware Wiring
I2S pinout diagram for the YOLO UNO (ESP32-S3) microcontroller, INMP441 MEMS microphone, and MAX98357A audio amplifier:
![YOLO UNO Audio Pinout](docs/images/yolo-uno-audio-pinout.png)

![Hardware Compatibility & GPIO Mapping](docs/images/hardware-compatibility-gpio.png)

---

## 🏗️ System Architecture

The default deployment runs the entire stack on a **single Linux host** using two Compose files (`docker-compose.yml` and `docker-compose.deploy.yml`) sharing the `iot_assignment_default` Docker network. Both ESP32 devices and web browsers connect through port **8005** on `platform-bridge`.

```
[ XiaoZhi ESP32 Device ]                     [ Web Browser (Console) ]
  │  OTA: http://<HOST_IP>:8005/xiaozhi/ota/     │  http://<HOST_IP>:8005
  │  WS : ws://<HOST_IP>:8005/xiaozhi/v1/        │
  └──────────────────────────┬───────────────────┘
                             ▼
┌──────────────────────────────────────────────────────────────────────┐
│ Platform Stack (docker-compose.deploy.yml)                           │
│                                                                      │
│  ┌────────────────────────────────────────────────────────────────┐  │
│  │ platform-bridge (Port 8005)                                    │  │
│  │ • Serves xiaozhi-console, multi-user auth & 6-digit pairing    │  │
│  │ • Proxies device WebSockets to xiaozhi-server                  │  │
│  │ • ThingsBoard MCP pipeline (in-process) ──► ThingsBoard Cloud  │  │
│  └─────────────────────────┬──────────────────────────────────────┘  │
│                            │ Internal WS (port 8002) & manager-api   │
│                            ▼                                         │
│  ┌────────────────────────────────────────────────────────────────┐  │
│  │ xiaozhi-server (Port 8003 HTTP / 8002 internal WS)             │  │
│  │ • Opus voice sessions & VAD                                    │  │
│  └────────┬───────────────────────┬───────────────────────┬───────┘  │
└───────────┼───────────────────────┼───────────────────────┼──────────┘
            │ /v1/chat/*            │ /v1/audio/            │ /v1/audio/
            │ (internal)            │ transcriptions        │ speech
            ▼                       ▼                       ▼
┌──────────────────────────────────────────────────────────────────────┐
│ Core AI Stack (docker-compose.yml; CPU: docker-compose.cpu.yml)      │
│                                                                      │
│  ┌─────────────────┐     ┌─────────────────┐     ┌────────────────┐  │
│  │ mcp-gateway     │     │ faster-whisper  │     │ piper-tts      │  │
│  │ (internal :8008)│     │ (CPU int8)      │     │ (CPU ONNX)     │  │
│  └────────┬────────┘     │ Port: 8000      │     │ Port: 10200    │  │
│           │              └─────────────────┘     └────────────────┘  │
│           ▼                                                          │
│  ┌─────────────────┐                                                 │
│  │ ollama          │                                                 │
│  │ qwen2.5:3b-inst │                                                 │
│  │ Port: 11434     │                                                 │
│  └─────────────────┘                                                 │
└──────────────────────────────────────────────────────────────────────┘
```

> **Note:** The retired two-machine standalone gateway topology (port `8080`) is no longer used in the standard deployment and is kept only for historical reference in [`docs/README.md#archived-deployment-guides`](docs/README.md#archived-deployment-guides) (the `gateway` container still runs internally in `docker-compose.yml` for compatibility with `mic_test.py`).

---

## Project index

Start here to find a workflow, the code that owns it, or the files it uses. See the [documentation index](docs/README.md) for guides and writing conventions, [GLOSSARY.md](GLOSSARY.md) for domain terms, or [AGENTS.md](AGENTS.md) for contributor instructions.

### Workflows

| Workflow | Start here | What it uses |
| --- | --- | --- |
| Main platform and ESP32 provisioning | [Core Compose](docker-compose.yml), optionally with the [CPU override](docker-compose.cpu.yml), then [platform Compose](docker-compose.deploy.yml) | The platform bridge serves the console and proxies device WebSockets to the XiaoZhi runtime. The bridge and runtime call speech and MCP services directly. |
| React console development | [Console package](xiaozhi-console/package.json) | Vite serves the React source. The deployed bridge serves the tracked bundle under `platform-bridge/console_dist/`. |
| YOLO UNO and other ESP32 boards | [Firmware guide](firmware/xiaozhi/README_en.md), [board definitions](firmware/xiaozhi/main/boards/), [hardware tools](firmware/xiaozhi/scripts/) | ESP-IDF builds using the selected board configuration. See the deployment guide for the YOLO UNO OTA fallback. [`firmware/xiaozhi/scripts/flash.sh`](firmware/xiaozhi/scripts/flash.sh) is a historical upstream helper targeting a hardcoded `v0.9.9_bread-compact-wifi` binary rather than local `idf.py` builds. |
| Device workbench and apartment demo | [Workbench Compose](docker-compose.simulator.yml), [apartment demo script](scripts/apartment_demo.sh) | Separate simulator workflow. The workbench receives its private device file through `DEVICE_WORKBENCH_CONFIG`. |
| Tasmota MQTT simulation and ThingsBoard RPC | [Tasmota Compose](docker-compose.tasmota.yml), [RPC contract](docs/thingsboard-rpc-contract.md), [standalone launcher](start-tasmota-sim.sh) | The simulator uses Python tools and Mosquitto. The optional ThingsBoard bridge uses the `thingsboard` profile. |
| PC Local IoT Gateway and CoreIOT OTA | [Gateway Compose](docker-compose.gateway.yml), [Gateway app](iot-gateway/app.py), [Architecture guide](docs/smart-home-architecture.md) | Runs `iot-mosquitto` (`:1883`) and `local-iot-gateway` (`:8090`) to aggregate physical Tasmota nodes, sync with CoreIOT MQTT Gateway (`v1/gateway/*`), and serve OTA binaries. |
| Physical Tasmota board | [ESP32-S3 setup and customization](Tasmota/InnoLux_Tasmota_ESP32S3_Setup_Guide.md), [ThingsBoard setup](docs/tasmota-thingsboard-setup.md) | The checked-in Tasmota tree contains the hardware firmware, PlatformIO settings, and Berry script. |
| Unified gateway and laptop microphone | [Gateway implementation](gateway/server.py), [mic client](mic_test.py) | Compatibility workflow from the earlier standalone Windows gateway setup (`start_all.bat`, `run_mic_test.bat`, `scripts/init_models.bat`). Core Compose runs `gateway` on internal port 8080; `mic_test.py` requires a reachable `GATEWAY_URL`. |

### Where the code lives

| Area | Paths |
| --- | --- |
| Accounts, provisioning, console hosting, and device WebSocket proxy | [`platform-bridge/`](platform-bridge/), with [account and device setup](docs/multi-user-auth.md) |
| Console UI, API client, and assets | [`xiaozhi-console/src/`](xiaozhi-console/src/), with shared UI in [`src/components/`](xiaozhi-console/src/components/) |
| XiaoZhi server, conversation handling, and provider configuration | [`deploy/xiaozhi-runtime/`](deploy/xiaozhi-runtime/), the image source for the deployed `xiaozhi-server` container |
| Unified gateway and voice services | [`gateway/`](gateway/) and [`services/`](services/), with [`mcp_gateway.py`](services/mcp_gateway.py) as the MCP entry point |
| PC Local IoT Gateway (`:8090`) and CoreIOT OTA | [`iot-gateway/`](iot-gateway/) and [`docker-compose.gateway.yml`](docker-compose.gateway.yml) |
| ThingsBoard integration and standalone MCP server | [`thingsboard-mcp/`](thingsboard-mcp/), with the client and tools in [`src/`](thingsboard-mcp/src/) |
| Speech-to-text and text-to-speech | [`faster-whisper/`](faster-whisper/) and [`piper/src/python_run/`](piper/src/python_run/) |
| Hardware and board-specific code | [`firmware/xiaozhi/main/`](firmware/xiaozhi/main/), [`firmware/esp32-telemetry-node/`](firmware/esp32-telemetry-node/), and [`Tasmota/`](Tasmota/) |
| Device simulation and diagnostic tools | [`tools/`](tools/), plus the legacy [`platform-bridge/static_test/`](platform-bridge/static_test/) browser tester (compatibility/historical reference; not mounted alongside the React console or enabled in multi-user mode) |
| Setup and demo orchestration | [`scripts/`](scripts/), plus [`start-tasmota-sim.sh`](start-tasmota-sim.sh) and the legacy Windows compatibility launchers ([`start_all.bat`](start_all.bat), [`run_mic_test.bat`](run_mic_test.bat), [`scripts/init_models.bat`](scripts/init_models.bat)) |
| Integration tests and component tests | [`tests/`](tests/) and [`thingsboard-mcp/tests/`](thingsboard-mcp/tests/) |
| Guides, plans, and shared diagrams | [`docs/`](docs/), with component-specific docs alongside their source. Local OpenSpec work is under `openspec/`. |

### Local state and build output

| Paths | Purpose and cleanup rule |
| --- | --- |
| `.env*`, local device credential files | Private machine configuration. [`.env.example`](.env.example) is the tracked template. Keep credentials and device tokens out of Git. |
| `iot_platform_data` (`PLATFORM_DATA_VOLUME`), `deploy/xiaozhi-data/`, Docker volumes (`ollama-data`, optional `tasmota-bridge-data`, `capability-data`) | **Compose state.** `iot_platform_data` mounts at `/app/data` in `platform-bridge` (`accounts.db`, `devices.db`, `capabilities.sqlite3`, `agents.json`) and survives repo re-clones (`deploy/platform-data/` holds only pre-volume local backups/migrations). `deploy/xiaozhi-data/` mounts at `/app/data` in `xiaozhi-server` (`.config.yaml`, `.mcp_server_settings.json`). Back up persistent data before moving it. |
| `data/` | **Host data.** Default `PLATFORM_DATA_DIR` when `platform-bridge` runs directly on the host outside Docker (`accounts.db`, `devices.db`, `capabilities.sqlite3`, `agents.json`). Keep separate from the `iot_platform_data` Compose volume. |
| `agent_profile.json` | **MCP profile export.** Written in the bridge working directory by `PlatformStore.sync_to_agent_profile_json()` on agent updates and read by default by standalone `thingsboard-mcp`. Not bind-mounted into the deployed `platform-bridge` container, which passes per-agent credentials in-process. |
| `whisper-models/`, `piper-models/` | Model files mounted by the default speech services. Keep them available for the services that use them. |
| `platform-bridge/console_dist/` | Tracked console bundle served by the bridge. `xiaozhi-console/dist/` is the local fallback build. |
| `firmware/*/sdkconfig`, `firmware/*/build*/`, `firmware/*/managed_components/` | Local ESP-IDF configuration, build artifacts, and downloaded dependencies. Keep selected configurations, flash and provisioning images, and any local dependency edits. |
| `thingsboard/`, `xiaozhi-server/` | Local upstream trees ignored by the main repo. Preserve local source changes and outputs still referenced by a launcher or container. Separate Git metadata for local upstream trees lives in `.git/upstreams/` in this workspace. |
| `node_modules/`, Maven `target/`, frontend caches, `.git/build-cache/`, `__pycache__/` | Build and dependency locations. Check mounts, launchers, and local modifications before clearing them. The build cache under `.git/` is separate from Git's object database. |
| `.agents/`, `openspec/`, `.archify/`, local audio recordings | Local tooling, specs, generated diagrams, and recordings. Review these as individual work products before removing them. |

Put new code beside the component that owns it. Use `scripts/` for setup and orchestration, `tools/` for operator and simulator tooling, `tests/` for cross-component tests, and `docs/` for shared guides and images. Keep generated output in the owning tool's build directory and put persistent deployment state in the configured data mounts. Update this index when a workflow gains an entry point or a top-level directory.

---

## 🚀 Setup on another machine

The supported deployment targets Linux x86-64 with Docker Engine and Docker Compose (with an optional CPU-only override when no NVIDIA GPU is available). First-time installation, `.env` configuration, model downloads, native ThingsBoard dashboard setup, YOLO UNO firmware OTA fallback notes, and data backup/migration live in the canonical guide:

- [Reproduce the local deployment](docs/reproduce-deployment.md) — full step-by-step installation, verification, and backup instructions.
- [Multi-user console and device setup](docs/multi-user-auth.md) — console account creation, password resets, and ESP32 re-enrollment.
- [Documentation archive](docs/README.md#archived-deployment-guides) — earlier standalone gateway and Windows instructions kept for historical reference.

---

## ⚡ Benchmarks (Ryzen 7 8845HS + RTX 3050)

| Module | Hardware | Model | Latency | Throughput / Notes |
| :--- | :--- | :--- | :--- | :--- |
| **LLM (Ollama)** | GPU RTX 3050 (100% VRAM) | `qwen2.5:3b-instruct` | **0.40s** | **~71 tokens/s** |
| **TTS (Piper)** | CPU Ryzen (4 threads) | `vi_VN-vais1000-medium` | **0.15s** (for 3.8s audio) | RTF: **0.041x** *(24x faster than real time)* |
| **STT (Faster-Whisper)** | CPU Ryzen (AVX-512, int8) | `small` | **1.9 - 2.2s** | Accurate Vietnamese transcription |
| **AI Gateway (legacy standalone)** | CPU Async | Reverse Proxy + Auth | **0.01s** | Near zero-latency |

---

## 📚 Additional Documentation

- [Documentation index](docs/README.md)

---

## 📄 License

No repository-wide top-level `LICENSE` file has been adopted yet for the custom platform integration code in this repository (`platform-bridge/`, `xiaozhi-console/`, `thingsboard-mcp/`, `services/`, `gateway/`, `tools/`, `scripts/`). Any repository-wide license selection must be chosen explicitly because checked-in third-party components carry mixed licenses:

- **GPL-3.0**: [`Tasmota/LICENSE.txt`](Tasmota/LICENSE.txt) (with bundled library licenses under `Tasmota/lib/`).
- **MIT**: [`deploy/xiaozhi-runtime/LICENSE`](deploy/xiaozhi-runtime/LICENSE), [`deploy/xiaozhi-runtime/models/snakers4_silero-vad/LICENSE`](deploy/xiaozhi-runtime/models/snakers4_silero-vad/LICENSE), [`faster-whisper/LICENSE`](faster-whisper/LICENSE), [`firmware/xiaozhi/LICENSE`](firmware/xiaozhi/LICENSE), and [`piper/LICENSE.md`](piper/LICENSE.md).
