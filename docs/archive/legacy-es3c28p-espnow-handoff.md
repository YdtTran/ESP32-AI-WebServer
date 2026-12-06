# ES3C28P LCD gateway firmware handoff plan (Archived)

> **Archived historical record:** This document describes the retired ESP-NOW 3-kit coordinator architecture. For the active Wi-Fi MQTT + PC Local IoT Gateway + standalone `ES3C28P` design, see [Smart home system architecture](../smart-home-architecture.md).

This handoff plan guided the earlier custom ESP-IDF firmware for the `ES3C28P` 2.8-inch LCD gateway (`firmware/xiaozhi/main/boards/es3c28p/`).

## Current state and baseline

As of commit `5db9dbc` (PR `#5`), both floor nodes (`floor1`, `floor2`) run verified Tasmota (`tasmota32s3-gateway` with the `USE_UFILESYS` persistence fix in [xdrv_100_espnow_link.ino](../Tasmota/tasmota/tasmota_xdrv_driver/xdrv_100_espnow_link.ino)), while `ES3C28P` runs base XiaoZhi voice + diagnostic `bench_server`.

| Component | Identity / MAC | Current firmware state | Verified metrics / notes |
| --- | --- | --- | --- |
| Gateway (`ES3C28P`) | `1C:29:04:2F:15:F4` | [es3c28p_board.cc](../firmware/xiaozhi/main/boards/es3c28p/es3c28p_board.cc) + `bench_server` | `8.11%–12.80%` CPU, `121–123 KB` free internal SRAM (`62 KB` largest block), `7.43 MB` PSRAM under voice load; AP `P526` Ch `9` |
| Floor 1 Node (`floor1`) | `30:ED:A0:29:54:4C` | Tasmota `tasmota32s3-gateway` | `Rule1`, `EspNowChannel 9`, and P2P TX/RX verified (`TxFail:0`, `Dropped:0`) |
| Floor 2 Node (`floor2`) | `80:B5:4E:DE:ED:00` | Tasmota `tasmota32s3-gateway` | `Rule1`, `Rule2`, and `Power1..3` toggle via ESP-NOW verified (`TxFail:0`, `Dropped:0`) |

### Already configured in `es3c28p`

- **Display (ILI9341 240x320 Portrait):** `SPI3_HOST` at 40 MHz (`SCLK=12`, `MOSI=11`, `MISO=13`, `CS=10`, `DC=46`, `BL=45`, `DISPLAY_MIRROR_X=true`) in [config.h](../firmware/xiaozhi/main/boards/es3c28p/config.h).
- **Audio (ES8311 + FM8002E PA):** Shared `I2C_NUM_0` (`SDA=16`, `SCL=15`), I2S 24 kHz (`MCLK=4`, `BCLK=5`, `DIN=6`, `WS=7`, `DOUT=8`), active-low `PA=GPIO1`.
- **PSRAM & Flash:** 16 MB Flash (`partitions/v1/16m.csv`), 8 MB Octal PSRAM in [sdkconfig.defaults](../firmware/xiaozhi/main/boards/es3c28p/sdkconfig.defaults).

## Phased implementation plan

All new gateway code lives inside `firmware/xiaozhi/main/boards/es3c28p/` so upstream XiaoZhi core files stay untouched unless an explicit MCP hook is added.

### Phase 1: `HouseState` and ESP-NOW coordinator

1. Create `house_state.h` holding a single static C struct (~64 B in internal SRAM) for both floors: `temperature`, `humidity`, `bool actuators[3]` (`Power1..Power3`), `last_seen_ms`, `rssi`, and `online`. Protect cross-task writes (ESP-NOW RX, LVGL UI, HTTP) with a lightweight mutex or atomic snapshot helper.
2. Create `espnow_coordinator.{h,cc}` initialized once `WifiStation` starts (same Channel 9 as the STA interface):
   - Register peers `30:ED:A0:29:54:4C` (`floor1`) and `80:B5:4E:DE:ED:00` (`floor2`) with `channel = 0` (follow current STA radio channel).
   - Offload `esp_now_recv_cb` into a fixed FreeRTOS queue (8–16 slots, 250-byte payload). Parse Tasmota messages prefixed with `@floor1 ` / `@floor2 ` (`AHT2X` telemetry JSON and `Rule2` `{"PowerX":0|1}` updates).
   - Implement `SetActuator(floor, idx, on)` sending plain Tasmota commands (`Power1 1`, `Backlog Power1 1; Power2 0; Power3 1`) with up to 3 retries on TX failure, and mark a node offline if `now_ms - last_seen_ms > 25000`.

### Phase 2: FT6336 touch bring-up

1. Add FT6336 constants to [config.h](../firmware/xiaozhi/main/boards/es3c28p/config.h): address `0x38` (shared `codec_i2c_bus_`), `TOUCH_INT_PIN=GPIO_NUM_17`, `TOUCH_RST_PIN=GPIO_NUM_18`.
2. Initialize `esp_lcd_touch_new_i2c_ft5x06` (`espressif/esp_lcd_touch_ft5x06` is already in `idf_component.yml`) and bind it with `lvgl_port_add_touch(&touch_cfg)` inside `es3c28p_board.cc` (`mirror_x` matching `DISPLAY_MIRROR_X = true`). Use [lichuang_dev_board.cc](../firmware/xiaozhi/main/boards/lichuang-dev/lichuang_dev_board.cc#L180-L210) as the in-repo reference.
3. Add a brief diagnostic log of raw `(x, y)` touch coordinates on press to verify portrait orientation matches the ILI9341 corners before writing widgets.

### Phase 3: 4-tab LVGL Touch UI

1. Create `touch_ui.{h,cc}` keeping LVGL draw buffers in PSRAM (`buff_spiram = true`) and allocating minimal persistent UI objects in internal SRAM:
   - Top bar with 4 manual tabs: `Voice | T1 | T2 | ⚙` (240x320 Portrait; keep default XiaoZhi voice face/status in the `Voice` tab).
   - **Single reusable Floor panel (`T1` / `T2`):** Rebind the same 3 horizontal actuator toggle rows (`LED 1`, `LED 2`, `Quạt mini` mapped to `Power1..Power3`) and DHT20 `temperature`/`humidity` header whenever switching between `T1` and `T2`, refreshing from `HouseState` on a 500 ms LVGL timer or event notification.
   - **Lazy-created Settings tab (`⚙`):** Create controls only when entering `⚙` (Volume slider, Backlight brightness slider, Wi-Fi IP/Channel/SRAM/ESP-NOW status readout, 2-tap Wi-Fi Reset & Reboot) and delete child widgets on exit.

### Phase 4: Local Webserver (T07) and voice MCP integration

1. Replace `bench_server.{h,cc}` with `local_web_server.{h,cc}` on port 80 while retaining `/api/bench` for SRAM/CPU regression checks:
   - Embed the static control page (`web_ui.html`) into `.rodata` Flash via `EMBED_TXTFILES` in `firmware/xiaozhi/main/CMakeLists.txt` (zero heap/PSRAM copy).
   - Expose `GET /` (HTML UI), `GET /api/state` (JSON snapshot of `HouseState` + node online status), and `POST /api/control` (floor + actuator toggle routed through `EspNowCoordinator::SetActuator`).
2. Expose `EspNowCoordinator` tools to XiaoZhi `McpServer` (`mcp_server.cc`) so voice commands (`turn on living room fan`, etc.) toggle `HouseState` and sync both Touch UI and port-80 WebUI immediately.

## Build, flash, and cutover notes

- **ESP-IDF Docker environment:** Build and flash inside `espressif/idf:v5.4.2` (host `/usr/bin/esptool` lacks ESP32-S3 stub files):
  ```bash
  docker run --rm -v "$PWD/firmware/xiaozhi:/project" -w /project espressif/idf:v5.4.2 idf.py -DBOARD_TYPE=es3c28p build
  ```
- **Component manager & network quirks:** Never pass `IDF_COMPONENT_MANAGER=0` (it strips managed components and breaks compilation). If `git fetch` fails under VPN/WARP, configure `git config --global http.version HTTP/1.1` inside the container.
- **CMake GLOB trap:** After adding new `.cc` files in `boards/es3c28p/`, run `touch firmware/xiaozhi/main/CMakeLists.txt` so CMake re-scans sources.
- **Tasmota node cutover to gateway MAC:** Once `ES3C28P` (`1C:29:04:2F:15:F4`) is powered and joined to Wi-Fi AP `P526` (Channel 9), configure both Tasmota nodes via `Tasmota/tools/tasmota_serial.py` (with `stty -F /dev/ttyACM* -hupcl` first on Linux to prevent unintended USB-CDC resets):
  1. Configure Wi-Fi STA credentials (`Backlog SSId1 <ssid>; Password1 <pass>; EspNowChannel 0`) so nodes share Channel 9 while retaining WebUI/OTA.
  2. Set `EspNowNode 1C29042F15F4` and update `Rule2` destination MAC from the P2P bench test MAC to `1C29042F15F4`.

## Verification checklist

1. **Memory & CPU regression:** Trigger an active XiaoZhi voice session and hit `GET http://<es3c28p-ip>/api/bench`. Pass if free internal SRAM remains `>= 100 KB` (largest block `>= 40 KB`) and combined CPU stays under `25%`.
2. **Touch accuracy:** Tap all 4 tab headers (`Voice`, `T1`, `T2`, `⚙`) and every toggle row/slider; verify physical tap locations match hitboxes with no X/Y inversion.
3. **3-kit ESP-NOW bidirectional sync:** Toggle `Power1..Power3` from (a) `ES3C28P` Touch UI, (b) `http://<es3c28p-ip>/`, and (c) Tasmota WebUI (`Rule2`), confirming `HouseState` and hardware outputs stay synchronized across both floors.
4. **Telemetry & offline resilience:** Disconnect one floor node and confirm `HouseState` marks that floor offline after ~25 s without stalling `ES3C28P` voice audio, HTTP serving, or LVGL responsiveness.
