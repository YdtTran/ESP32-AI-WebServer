/*
  xdrv_101_innolux_ble.ino - InnoLab BLE light sensor client for Tasmota (ESP32, NimBLE)

  Place in: tasmota/tasmota_xdrv_driver/
  Enable with build flag: -DUSE_INNOLUX_BLE   (do NOT combine with USE_MI_ESP32 / USE_BLE_ESP32)

  Without any script, the firmware:
    - scans for the sensor by name (default "inno-013-7985"),
    - connects, subscribes to the Nordic UART TX characteristic (notifications),
    - checks each 11-byte frame (AA 0D 00 | meta[2] | float32 LE | xor | BB, xor(b0..b9) == 0xFF),
    - adds  "InnoLux":{"Illuminance":<lux>}  to the SENSOR message (every TelePeriod) and the web page,
    - reconnects automatically after a disconnect or 60 s without data.

  Commands
    InnoLux                Status JSON
    InnoLuxName <name>     Advertised name to look for (saved in /innolux.cfg; "1" = default)
    InnoLuxName 0          No light sensor on this board: BLE stays off (saved; takes effect after restart)
    InnoLuxEnable 0|1      Stop/start the BLE client (not saved)
*/

#ifdef USE_INNOLUX_BLE
#ifdef ESP32
#ifdef CONFIG_BT_NIMBLE_ENABLED

#if defined(USE_MI_ESP32) || defined(USE_BLE_ESP32)
#error "USE_INNOLUX_BLE owns the BLE stack: build without USE_MI_ESP32 / USE_BLE_ESP32 (no FIRMWARE_BLUETOOTH)"
#endif

#define XDRV_101              101

#include <NimBLEDevice.h>

#ifndef INNOLUX_BLE_NAME
#define INNOLUX_BLE_NAME      "inno-013-7985"
#endif
#define INNOLUX_SVC_UUID      "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define INNOLUX_TX_UUID       "6e400003-b5a3-f393-e0a9-e50e24dcca9e"
#define INNOLUX_MAX_AGE_MS    120000    // older readings are not reported
#define INNOLUX_WATCHDOG_MS   60000     // connected but silent this long -> reconnect
#define INNOLUX_SCAN_MS       8000
#define INNOLUX_CFG_FILE      "/innolux.cfg"

enum { INNO_OFF = 0, INNO_SCANNING, INNO_CONNECTING, INNO_CONNECTED };
const char kInnoLuxStates[] PROGMEM = "Off|Scanning|Connecting|Connected";

static portMUX_TYPE innolux_mux = portMUX_INITIALIZER_UNLOCKED;

struct {
  TaskHandle_t task = nullptr;
  volatile uint8_t state = INNO_OFF;
  volatile bool enabled = true;
  volatile bool reconnect = false;      // request from main loop: drop link and rescan
  float lux = 0;                        // guarded by innolux_mux
  uint32_t lux_ms = 0;                  // guarded by innolux_mux
  volatile uint32_t frames = 0;
  volatile uint32_t bad = 0;
  volatile uint32_t connects = 0;
  char name[33];                        // guarded by innolux_mux
  char mac[18];                         // guarded by innolux_mux
  uint8_t logged_state = 0xFF;
} InnoLux;

// Explicit prototypes: stops the .ino converter from emitting them above the includes
void InnoLuxNotify(NimBLERemoteCharacteristic* chr, uint8_t* data, size_t len, bool is_notify);
void InnoLuxTask(void *arg);

/*********************************************************************************************\
 * BLE side (runs in the NimBLE host task / InnoLux task)
\*********************************************************************************************/

bool InnoLuxDecode(const uint8_t *f, size_t n, float *out) {
  if ((n != 11) || (f[0] != 0xAA) || (f[1] != 0x0D) || (f[2] != 0x00) || (f[10] != 0xBB)) { return false; }
  uint8_t x = 0;
  for (uint32_t i = 0; i < 10; i++) { x ^= f[i]; }
  if (x != 0xFF) { return false; }
  float v;
  memcpy(&v, &f[5], 4);                 // ESP32 is little-endian, as is the frame
  if (isnan(v) || !(v >= 0)) { return false; }
  *out = v;
  return true;
}

void InnoLuxNotify(NimBLERemoteCharacteristic* chr, uint8_t* data, size_t len, bool is_notify) {
  float v;
  if (InnoLuxDecode(data, len, &v)) {
    portENTER_CRITICAL(&innolux_mux);
    InnoLux.lux = v;
    InnoLux.lux_ms = millis();
    portEXIT_CRITICAL(&innolux_mux);
    InnoLux.frames++;
  } else {
    InnoLux.bad++;
  }
}

void InnoLuxTask(void *arg) {
  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);            // names usually arrive in the scan response
  scan->setInterval(100);
  scan->setWindow(60);
  scan->setDuplicateFilter(true);
  NimBLEClient *client = nullptr;
  uint32_t connected_ms = 0;

  for (;;) {
    if (!InnoLux.enabled) {
      if (client && client->isConnected()) { client->disconnect(); }
      InnoLux.state = INNO_OFF;
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }

    // ---- connected: watch the link ----
    if (client && client->isConnected()) {
      portENTER_CRITICAL(&innolux_mux);
      uint32_t last = InnoLux.lux_ms;
      portEXIT_CRITICAL(&innolux_mux);
      uint32_t ref = (last > connected_ms) ? last : connected_ms;
      if (InnoLux.reconnect || (millis() - ref > INNOLUX_WATCHDOG_MS)) {
        InnoLux.reconnect = false;
        client->disconnect();
        vTaskDelay(pdMS_TO_TICKS(1000));
      } else {
        vTaskDelay(pdMS_TO_TICKS(1000));
      }
      continue;
    }

    // ---- not connected: scan for the sensor ----
    InnoLux.state = INNO_SCANNING;
    InnoLux.reconnect = false;
    char name[33];
    portENTER_CRITICAL(&innolux_mux);
    strlcpy(name, InnoLux.name, sizeof(name));
    portEXIT_CRITICAL(&innolux_mux);

    NimBLEScanResults res = scan->getResults(INNOLUX_SCAN_MS, false);   // blocks
    bool found = false;
    NimBLEAddress addr;
    for (auto dev : res) {
      if (dev->haveName() && (dev->getName() == name)) {
        addr = dev->getAddress();
        found = true;
        break;
      }
    }
    scan->clearResults();
    if (!found) {
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }

    // ---- connect and subscribe ----
    InnoLux.state = INNO_CONNECTING;
    if (!client) {
      client = NimBLEDevice::createClient();
      client->setConnectTimeout(5000);
    }
    bool ok = client->connect(addr);
    NimBLERemoteCharacteristic *chr = nullptr;
    if (ok) {
      NimBLERemoteService *svc = client->getService(INNOLUX_SVC_UUID);
      chr = (svc) ? svc->getCharacteristic(INNOLUX_TX_UUID) : nullptr;
      ok = chr && chr->canNotify() && chr->subscribe(true, InnoLuxNotify);
    }
    if (!ok) {
      if (client->isConnected()) { client->disconnect(); }
      InnoLux.state = INNO_SCANNING;
      vTaskDelay(pdMS_TO_TICKS(5000));
      continue;
    }
    portENTER_CRITICAL(&innolux_mux);
    strlcpy(InnoLux.mac, addr.toString().c_str(), sizeof(InnoLux.mac));
    portEXIT_CRITICAL(&innolux_mux);
    InnoLux.connects++;
    connected_ms = millis();
    InnoLux.state = INNO_CONNECTED;
  }
}

/*********************************************************************************************\
 * Tasmota side (main loop)
\*********************************************************************************************/

void InnoLuxLoadConfig(void) {
  strlcpy(InnoLux.name, INNOLUX_BLE_NAME, sizeof(InnoLux.name));
#ifdef USE_UFILESYS
  char buf[33] = { 0 };
  if (TfsLoadFile(INNOLUX_CFG_FILE, (uint8_t*)buf, sizeof(buf) - 1)) {
    buf[sizeof(buf) - 1] = '\0';
    char *nl = strpbrk(buf, "\r\n");
    if (nl) { *nl = '\0'; }
    if (strlen(buf)) { strlcpy(InnoLux.name, buf, sizeof(InnoLux.name)); }
  }
#endif  // USE_UFILESYS
}

bool InnoLuxDisabled(void) {
  return !strcmp(InnoLux.name, "0");
}

void InnoLuxStart(void) {
  if (InnoLux.task || InnoLuxDisabled()) { return; }
  if (!TasmotaGlobal.global_state.wifi_down) {
    WiFi.setSleep(true);                // Wi-Fi must use modem sleep when BLE runs alongside it
  }
  if (!NimBLEDevice::isInitialized()) {
    NimBLEDevice::init(TasmotaGlobal.hostname);
  }
  xTaskCreatePinnedToCore(InnoLuxTask, "innolux", 6144, nullptr, 1, &InnoLux.task, 0);
  AddLog(LOG_LEVEL_INFO, PSTR("ILX: BLE client started, looking for '%s'"), InnoLux.name);
}

bool InnoLuxFresh(float *v) {
  portENTER_CRITICAL(&innolux_mux);
  uint32_t ms = InnoLux.lux_ms;
  *v = InnoLux.lux;
  portEXIT_CRITICAL(&innolux_mux);
  return (ms != 0) && (millis() - ms < INNOLUX_MAX_AGE_MS);
}

void InnoLuxEverySecond(void) {
  // Start once the network is up (Wi-Fi/BLE coexistence), or after 30 s without network
  if (InnoLuxDisabled()) { return; }
  if (!InnoLux.task && (!TasmotaGlobal.global_state.network_down || (TasmotaGlobal.uptime > 30))) {
    InnoLuxStart();
  }
  uint8_t st = InnoLux.state;
  if (st != InnoLux.logged_state) {
    char state[16];
    char mac[18];
    portENTER_CRITICAL(&innolux_mux);
    strlcpy(mac, InnoLux.mac, sizeof(mac));
    portEXIT_CRITICAL(&innolux_mux);
    AddLog(LOG_LEVEL_INFO, PSTR("ILX: %s%s%s"), GetTextIndexed(state, sizeof(state), st, kInnoLuxStates),
      (INNO_CONNECTED == st) ? " to " : "", (INNO_CONNECTED == st) ? mac : "");
    InnoLux.logged_state = st;
  }
}

void InnoLuxShow(bool json) {
  if (InnoLuxDisabled()) { return; }
  float v;
  bool fresh = InnoLuxFresh(&v);
  if (json) {
    if (fresh) {
      ResponseAppend_P(PSTR(",\"InnoLux\":{\"Illuminance\":%1_f}"), &v);
    }
#ifdef USE_WEBSERVER
  } else {
    if (fresh) {
      WSContentSend_PD(PSTR("{s}InnoLux Illuminance{m}%1_f lx{e}"), &v);
    } else {
      char state[16];
      WSContentSend_PD(PSTR("{s}InnoLux{m}%s{e}"), GetTextIndexed(state, sizeof(state), InnoLux.state, kInnoLuxStates));
    }
#endif  // USE_WEBSERVER
  }
}

/*********************************************************************************************\
 * Commands
\*********************************************************************************************/

const char kInnoLuxCommands[] PROGMEM = "InnoLux|"  // Prefix
  "|Name|Enable";

void (* const InnoLuxCommand[])(void) PROGMEM = {
  &CmndInnoLux, &CmndInnoLuxName, &CmndInnoLuxEnable };

void CmndInnoLux(void) {
  float v;
  bool fresh = InnoLuxFresh(&v);
  uint32_t ms;
  char name[33];
  char mac[18];
  char state[16];
  portENTER_CRITICAL(&innolux_mux);
  ms = InnoLux.lux_ms;
  strlcpy(name, InnoLux.name, sizeof(name));
  strlcpy(mac, InnoLux.mac, sizeof(mac));
  portEXIT_CRITICAL(&innolux_mux);
  Response_P(PSTR("{\"InnoLux\":{\"State\":\"%s\",\"Name\":\"%s\",\"Mac\":\"%s\""),
    GetTextIndexed(state, sizeof(state), InnoLux.state, kInnoLuxStates), name, mac);
  if (ms) {
    ResponseAppend_P(PSTR(",\"Illuminance\":%1_f,\"Age\":%u,\"Fresh\":%d"), &v, (millis() - ms) / 1000, fresh);
  }
  ResponseAppend_P(PSTR(",\"Frames\":%u,\"BadFrames\":%u,\"Connects\":%u}}"), InnoLux.frames, InnoLux.bad, InnoLux.connects);
}

void CmndInnoLuxName(void) {
  if ((XdrvMailbox.data_len > 0) && (XdrvMailbox.data_len < 33)) {
    const char *n = (SC_DEFAULT == Shortcut()) ? INNOLUX_BLE_NAME : XdrvMailbox.data;
    portENTER_CRITICAL(&innolux_mux);
    strlcpy(InnoLux.name, n, sizeof(InnoLux.name));
    portEXIT_CRITICAL(&innolux_mux);
#ifdef USE_UFILESYS
    TfsSaveFile(INNOLUX_CFG_FILE, (const uint8_t*)InnoLux.name, strlen(InnoLux.name));
#endif  // USE_UFILESYS
    InnoLux.reconnect = true;
  }
  ResponseCmndChar(InnoLux.name);
}

void CmndInnoLuxEnable(void) {
  if ((XdrvMailbox.payload == 0) || (XdrvMailbox.payload == 1)) {
    InnoLux.enabled = XdrvMailbox.payload;
  }
  ResponseCmndStateText(InnoLux.enabled);
}

/*********************************************************************************************\
 * Interface
\*********************************************************************************************/

bool Xdrv101(uint32_t function) {
  bool result = false;

  switch (function) {
    case FUNC_INIT:
      InnoLuxLoadConfig();
      break;
    case FUNC_EVERY_SECOND:
      InnoLuxEverySecond();
      break;
    case FUNC_JSON_APPEND:
      InnoLuxShow(true);
      break;
#ifdef USE_WEBSERVER
    case FUNC_WEB_SENSOR:
      InnoLuxShow(false);
      break;
#endif  // USE_WEBSERVER
    case FUNC_COMMAND:
      result = DecodeCommand(kInnoLuxCommands, InnoLuxCommand);
      break;
    case FUNC_ACTIVE:
      result = true;
      break;
  }
  return result;
}

#endif  // CONFIG_BT_NIMBLE_ENABLED
#endif  // ESP32
#endif  // USE_INNOLUX_BLE
