/*
  xdrv_100_espnow_link.ino - ESP-NOW link for Tasmota (ESP32): gateway forwarding + node mode

  Place in: tasmota/tasmota_xdrv_driver/
  Enable with build flag: -DUSE_ESPNOW_LINK

  Boards exchange short messages (<= 250 bytes) directly over ESP-NOW, with or without a router.

  Node mode (EspNowNode <mac|*>):
    every TelePeriod the node sends its sensor readings as   @<Topic> {<SENSOR JSON without Time>}
    e.g.  @sensor2 {"AHT2X":{"Temperature":27.9,"Humidity":65.2,"DewPoint":20.8},"TempUnit":"C"}

  Gateway forwarding (EspNowForward 1, default):
    a received "@<name> {json}" message is published to MQTT as the node's own SENSOR message:
      <FullTopic with %prefix%=tele, %topic%=name>SENSOR   e.g. tbch_8x4k/tele/sensor2/SENSOR
    with "EspNow":{"Rssi":..,"Mac":".."} added. Names: A-Z a-z 0-9 _ - (max 32), never the gateway's own Topic.

  Every received message is also passed to Rules/Berry as
    {"EspNow":{"From":"AABBCCDDEEFF","Rssi":-52,"Len":42,"Data":<json or "text">}}

  Commands
    EspNow                          Status: MAC, channel, role, counters
    EspNowSend <mac|*> <payload>    Send payload (1..250 bytes); '*' = broadcast
    EspNowNode <mac|*>              Node mode: send sensor data every TelePeriod to this target (saved)
    EspNowNode 0                    Node mode off (saved)
    EspNowForward 0|1               Gateway forwarding to MQTT off/on (saved, default on)
    EspNowChannel                   Show current Wi-Fi channel
    EspNowChannel <1..13>           Router-less mode on this channel (saved, re-applied 10 s after boot)
    EspNowChannel 0                 Router-less mode off (saved, restarts)

  Settings are stored in /espnow.cfg on the file system.

  Notes
    - All boards must use the same Wi-Fi channel. Boards on a router use the router's channel.
    - Messages are not encrypted and not acknowledged (send-and-forget).
    - Router-less mode stops Tasmota's Wi-Fi (no web page). Recover via serial: EspNowChannel 0
*/

#ifdef USE_ESPNOW_LINK
#ifdef ESP32

#define XDRV_100              100

#include <esp_now.h>
#include <esp_wifi.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#define ESPNOW_LINK_MAX_LEN   250       // ESP-NOW v1 payload limit
#define ESPNOW_LINK_QUEUE     8         // received messages buffered between callback and loop
#define ESPNOW_LINK_CFG_FILE  "/espnow.cfg"
#define ESPNOW_LINK_CFG_MAGIC 0x454E5731 // "ENW1"

typedef struct {
  uint8_t mac[6];
  int8_t  rssi;
  uint8_t len;
  uint8_t data[ESPNOW_LINK_MAX_LEN];
} espnow_link_msg_t;

typedef struct {
  uint32_t magic;
  uint8_t  node_mac[6];                 // node mode target (FF.. = broadcast)
  uint8_t  node_on;                     // 1 = node mode
  uint8_t  channel;                     // 0 = use router, 1..13 = router-less
  uint8_t  forward;                     // 1 = gateway forwarding to MQTT
  uint8_t  spare[3];
} espnow_link_cfg_t;

struct {
  QueueHandle_t queue = nullptr;
  bool     ready = false;
  uint8_t  fixed_channel = 0;           // != 0 while in router-less mode
  uint32_t node_timer = 0;
  uint32_t rx = 0;
  uint32_t tx = 0;
  uint32_t tx_fail = 0;
  uint32_t dropped = 0;
  uint32_t forwarded = 0;
  espnow_link_cfg_t cfg;
} EspNowLink;

// Explicit prototypes: stops the .ino converter from emitting them above the includes
void EspNowLinkRecvCb(const esp_now_recv_info_t *info, const uint8_t *data, int len);
void EspNowLinkHandle(const espnow_link_msg_t *msg);

/*********************************************************************************************\
 * Settings file
\*********************************************************************************************/

void EspNowLinkLoadConfig(void) {
  memset(&EspNowLink.cfg, 0, sizeof(EspNowLink.cfg));
  EspNowLink.cfg.forward = 1;
#ifdef USE_UFILESYS
  espnow_link_cfg_t c;
  if (TfsLoadFile(ESPNOW_LINK_CFG_FILE, (uint8_t*)&c, sizeof(c)) && (ESPNOW_LINK_CFG_MAGIC == c.magic)) {
    EspNowLink.cfg = c;
  }
#endif  // USE_UFILESYS
  EspNowLink.cfg.magic = ESPNOW_LINK_CFG_MAGIC;
}

void EspNowLinkSaveConfig(void) {
#ifdef USE_UFILESYS
  EspNowLink.cfg.magic = ESPNOW_LINK_CFG_MAGIC;
  TfsSaveFile(ESPNOW_LINK_CFG_FILE, (const uint8_t*)&EspNowLink.cfg, sizeof(EspNowLink.cfg));
#endif  // USE_UFILESYS
}

/*********************************************************************************************\
 * Radio helpers
\*********************************************************************************************/

// Runs in the Wi-Fi task: copy and hand over to the main loop, nothing else
void EspNowLinkRecvCb(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (!EspNowLink.queue || (len <= 0)) { return; }
  espnow_link_msg_t msg;
  memcpy(msg.mac, info->src_addr, 6);
  msg.rssi = (info->rx_ctrl) ? info->rx_ctrl->rssi : 0;
  msg.len = (len > ESPNOW_LINK_MAX_LEN) ? ESPNOW_LINK_MAX_LEN : len;
  memcpy(msg.data, data, msg.len);
  if (xQueueSend(EspNowLink.queue, &msg, 0) != pdTRUE) {
    EspNowLink.dropped++;
  }
}

uint8_t EspNowLinkChannel(void) {
  uint8_t ch = 0;
  wifi_second_chan_t sc;
  if (esp_wifi_get_channel(&ch, &sc) != ESP_OK) { return 0; }
  return ch;
}

bool EspNowLinkParseMac(const char *s, uint8_t *mac) {
  if (!strcmp(s, "*")) {
    memset(mac, 0xFF, 6);
    return true;
  }
  uint32_t n = 0;
  uint8_t hi = 0;
  bool have_hi = false;
  for (const char *p = s; *p; p++) {
    char c = *p;
    if ((c == ':') || (c == '-')) { continue; }
    uint8_t v;
    if ((c >= '0') && (c <= '9')) { v = c - '0'; }
    else if ((c >= 'a') && (c <= 'f')) { v = c - 'a' + 10; }
    else if ((c >= 'A') && (c <= 'F')) { v = c - 'A' + 10; }
    else { return false; }
    if (!have_hi) { hi = v; have_hi = true; continue; }
    if (n >= 6) { return false; }
    mac[n++] = (hi << 4) | v;
    have_hi = false;
  }
  return (6 == n) && !have_hi;
}

void EspNowLinkMacText(const uint8_t *mac, char *out, size_t outsz) {
  snprintf_P(out, outsz, PSTR("%02X%02X%02X%02X%02X%02X"), mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool EspNowLinkEnsurePeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac)) { return true; }
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = 0;                     // 0 = follow the current radio channel
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;
  return (esp_now_add_peer(&peer) == ESP_OK);
}

bool EspNowLinkSendRaw(const uint8_t *mac, const uint8_t *data, size_t len) {
  if (!EspNowLink.ready || (0 == len) || (len > ESPNOW_LINK_MAX_LEN) || !EspNowLinkEnsurePeer(mac)) {
    EspNowLink.tx_fail++;
    return false;
  }
  esp_err_t err = esp_now_send(mac, data, len);
  if (ESP_OK == err) {
    EspNowLink.tx++;
    return true;
  }
  EspNowLink.tx_fail++;
  AddLog(LOG_LEVEL_DEBUG, PSTR("ENW: Send error %d"), err);
  return false;
}

void EspNowLinkStop(void) {
  if (!EspNowLink.ready) { return; }
  esp_now_unregister_recv_cb();
  esp_now_deinit();
  EspNowLink.ready = false;
  AddLog(LOG_LEVEL_INFO, PSTR("ENW: Stopped"));
}

bool EspNowLinkStart(void) {
  if (EspNowLink.ready) { return true; }
  wifi_mode_t mode;
  if ((esp_wifi_get_mode(&mode) != ESP_OK) || (WIFI_MODE_NULL == mode)) { return false; }  // radio not running yet
  if (!EspNowLink.queue) {
    EspNowLink.queue = xQueueCreate(ESPNOW_LINK_QUEUE, sizeof(espnow_link_msg_t));
    if (!EspNowLink.queue) { return false; }
  }
  if (esp_now_init() != ESP_OK) { return false; }
  esp_now_register_recv_cb(EspNowLinkRecvCb);
  EspNowLink.ready = true;
  AddLog(LOG_LEVEL_INFO, PSTR("ENW: Started, MAC %s, channel %u"), WiFi.macAddress().c_str(), EspNowLinkChannel());
  return true;
}

// Stop Tasmota's own Wi-Fi management but keep the radio running on a fixed channel (TasMesh approach)
void EspNowLinkRouterLess(uint8_t channel) {
  EspNowLink.fixed_channel = channel;
  Settings->flag4.network_wifi = 0;     // forced back to 1 by Tasmota at the next boot
  TasmotaGlobal.global_state.wifi_down = 1;
  EspNowLinkStop();
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);
  EspNowLinkStart();
  AddLog(LOG_LEVEL_INFO, PSTR("ENW: Router-less mode on channel %u"), EspNowLinkChannel());
}

/*********************************************************************************************\
 * Gateway: forward "@<name> {json}" to MQTT
\*********************************************************************************************/

bool EspNowLinkNameOk(const char *n, size_t len) {
  if ((0 == len) || (len > 32)) { return false; }
  for (size_t i = 0; i < len; i++) {
    char c = n[i];
    if (!(isalnum((unsigned char)c) || (c == '_') || (c == '-'))) { return false; }
  }
  return true;
}

void EspNowLinkForward(const char *text, const char *from, int8_t rssi) {
  if (!EspNowLink.cfg.forward || ('@' != text[0])) { return; }
  const char *sp = strchr(text, ' ');
  if (!sp) { return; }
  size_t nlen = sp - (text + 1);
  char name[33];
  if (!EspNowLinkNameOk(text + 1, nlen)) { return; }
  memcpy(name, text + 1, nlen);
  name[nlen] = '\0';
  if (!strcmp(name, TasmotaGlobal.mqtt_topic)) { return; }   // never overwrite the gateway itself

  const char *json = sp + 1;
  while (' ' == *json) { json++; }
  size_t jlen = strlen(json);
  while (jlen && (json[jlen - 1] == ' ' || json[jlen - 1] == '\n' || json[jlen - 1] == '\r')) { jlen--; }
  if ((jlen < 2) || ('{' != json[0]) || ('}' != json[jlen - 1])) { return; }

  char tmp[ESPNOW_LINK_MAX_LEN + 1];
  memcpy(tmp, json, jlen);
  tmp[jlen] = '\0';
  JsonParser parser(tmp);                      // validate (parser modifies its buffer)
  if (!parser.getRootObject()) { return; }

  // payload = json without its closing brace + ,"EspNow":{...}}
  char payload[ESPNOW_LINK_MAX_LEN + 80];
  bool empty = (2 == jlen);              // "{}"
  snprintf_P(payload, sizeof(payload), PSTR("%.*s%s\"EspNow\":{\"Rssi\":%d,\"Mac\":\"%s\"}}"),
    (int)(jlen - 1), json, empty ? "" : ",", rssi, from);

  if (!MqttIsConnected()) { return; }
  char stopic[TOPSZ];
  GetTopic_P(stopic, TELE, name, PSTR("SENSOR"));
  MqttPublishPayload(stopic, payload);
  EspNowLink.forwarded++;
}

/*********************************************************************************************\
 * Node: send own sensor JSON every TelePeriod
\*********************************************************************************************/

void EspNowLinkNodeSend(void) {
  ResponseClear();
  if (!MqttShowSensor(false)) { ResponseClear(); return; }   // no sensor data
  const char *js = ResponseData();
  const char *rest = js + 1;                                   // after '{'
  if (!strncmp_P(js, PSTR("{\"Time\":\""), 9)) {              // drop "Time":"...",
    const char *q = strchr(js + 9, '"');
    rest = (q && (',' == q[1])) ? q + 2 : nullptr;
  }
  if (!rest || !*rest || ('}' == *rest)) { ResponseClear(); return; }

  char msg[ESPNOW_LINK_MAX_LEN + 2];
  int n = snprintf_P(msg, sizeof(msg), PSTR("@%s {%s"), TasmotaGlobal.mqtt_topic, rest);
  ResponseClear();
  if ((n <= 0) || (n > ESPNOW_LINK_MAX_LEN)) {
    AddLog(LOG_LEVEL_INFO, PSTR("ENW: Node message too long (%d > 250 bytes), not sent"), n);
    return;
  }
  bool ok = EspNowLinkSendRaw(EspNowLink.cfg.node_mac, (const uint8_t*)msg, n);
  AddLog(LOG_LEVEL_DEBUG, PSTR("ENW: Node %s %s"), ok ? "sent" : "send failed", msg);
}

/*********************************************************************************************\
 * Receive path
\*********************************************************************************************/

void EspNowLinkHandle(const espnow_link_msg_t *msg) {
  EspNowLink.rx++;
  char from[13];
  EspNowLinkMacText(msg->mac, from, sizeof(from));

  char text[ESPNOW_LINK_MAX_LEN + 1];
  memcpy(text, msg->data, msg->len);
  text[msg->len] = '\0';
  bool binary = (strlen(text) != msg->len);   // embedded NUL -> treat as binary

  if (!binary) {
    EspNowLinkForward(text, from, msg->rssi);
  }

  bool is_json = false;
  if (!binary && ('{' == text[0])) {
    char tmp[ESPNOW_LINK_MAX_LEN + 1];
    strlcpy(tmp, text, sizeof(tmp));
    JsonParser parser(tmp);
    is_json = (bool)parser.getRootObject();
  }

  Response_P(PSTR("{\"EspNow\":{\"From\":\"%s\",\"Rssi\":%d,\"Len\":%u,\"Data\":"), from, msg->rssi, msg->len);
  if (is_json) {
    ResponseAppend_P(PSTR("%s"), text);
  } else if (binary) {
    char hex[ESPNOW_LINK_MAX_LEN * 2 + 1];
    ToHex_P(msg->data, msg->len, hex, sizeof(hex));
    ResponseAppend_P(PSTR("\"%s\",\"Hex\":1"), hex);
  } else {
    ResponseAppend_P(PSTR("\"%s\""), EscapeJSONString(text).c_str());
  }
  ResponseAppend_P(PSTR("}}"));
  AddLog(LOG_LEVEL_DEBUG, PSTR("ENW: %s"), ResponseData());
  XdrvRulesProcess(0);                         // -> Rules / Berry tasmota.add_rule("EspNow", ...)
}

void EspNowLinkLoop(void) {
  if (!EspNowLink.queue) { return; }
  espnow_link_msg_t msg;
  uint32_t n = 0;
  while ((n++ < ESPNOW_LINK_QUEUE) && (xQueueReceive(EspNowLink.queue, &msg, 0) == pdTRUE)) {
    EspNowLinkHandle(&msg);
  }
}

void EspNowLinkEverySecond(void) {
  // Re-apply saved router-less mode shortly after boot
  if (EspNowLink.cfg.channel && !EspNowLink.fixed_channel && (TasmotaGlobal.uptime >= 10)) {
    EspNowLinkRouterLess(EspNowLink.cfg.channel);
  }
  // Keep ESP-NOW alive across Tasmota Wi-Fi restarts
  if (EspNowLink.ready) {
    wifi_mode_t mode;
    if ((esp_wifi_get_mode(&mode) != ESP_OK) || (WIFI_MODE_NULL == mode)) {
      EspNowLinkStop();
    }
  } else {
    EspNowLinkStart();
  }
  // Node mode: own timer (TelePeriod does not run without a network)
  if (EspNowLink.cfg.node_on && EspNowLink.ready) {
    uint32_t period = (Settings->tele_period >= 10) ? Settings->tele_period : 10;
    if (++EspNowLink.node_timer >= period) {
      EspNowLink.node_timer = 0;
      EspNowLinkNodeSend();
    }
  }
}

/*********************************************************************************************\
 * Commands
\*********************************************************************************************/

const char kEspNowLinkCommands[] PROGMEM = "EspNow|"  // Prefix
  "|Send|Node|Forward|Channel";

void (* const EspNowLinkCommand[])(void) PROGMEM = {
  &CmndEspNowLink, &CmndEspNowLinkSend, &CmndEspNowLinkNode, &CmndEspNowLinkForward, &CmndEspNowLinkChannel };

void CmndEspNowLink(void) {
  char node[13];
  EspNowLinkMacText(EspNowLink.cfg.node_mac, node, sizeof(node));
  Response_P(PSTR("{\"EspNow\":{\"Ready\":%d,\"Mac\":\"%s\",\"Channel\":%u,\"RouterLess\":%d,"
                  "\"Node\":\"%s\",\"Forward\":%d,"
                  "\"Rx\":%u,\"Tx\":%u,\"TxFail\":%u,\"Dropped\":%u,\"Forwarded\":%u}}"),
    EspNowLink.ready, WiFi.macAddress().c_str(), EspNowLinkChannel(), (EspNowLink.fixed_channel != 0),
    EspNowLink.cfg.node_on ? node : "", EspNowLink.cfg.forward,
    EspNowLink.rx, EspNowLink.tx, EspNowLink.tx_fail, EspNowLink.dropped, EspNowLink.forwarded);
}

// EspNowSend <mac|*> <payload>
void CmndEspNowLinkSend(void) {
  if (!EspNowLink.ready) { ResponseCmndChar_P(PSTR("Not ready")); return; }
  if (XdrvMailbox.data_len < 3) { ResponseCmndChar_P(PSTR("Usage: EspNowSend <mac|*> <payload>")); return; }

  char *payload = strchr(XdrvMailbox.data, ' ');
  if (!payload) { ResponseCmndChar_P(PSTR("No payload")); return; }
  *payload++ = '\0';
  while (' ' == *payload) { payload++; }

  uint8_t mac[6];
  if (!EspNowLinkParseMac(XdrvMailbox.data, mac)) { ResponseCmndChar_P(PSTR("Bad MAC")); return; }
  size_t len = strlen(payload);
  if ((0 == len) || (len > ESPNOW_LINK_MAX_LEN)) { ResponseCmndChar_P(PSTR("Payload must be 1..250 bytes")); return; }
  if (EspNowLinkSendRaw(mac, (const uint8_t*)payload, len)) {
    ResponseCmndDone();
  } else {
    ResponseCmndChar_P(PSTR("Send failed"));
  }
}

// EspNowNode <mac|*>   EspNowNode 0
void CmndEspNowLinkNode(void) {
  if (XdrvMailbox.data_len > 0) {
    if (!strcmp(XdrvMailbox.data, "0")) {
      EspNowLink.cfg.node_on = 0;
    } else {
      uint8_t mac[6];
      if (!EspNowLinkParseMac(XdrvMailbox.data, mac)) { ResponseCmndChar_P(PSTR("Bad MAC")); return; }
      memcpy(EspNowLink.cfg.node_mac, mac, 6);
      EspNowLink.cfg.node_on = 1;
      EspNowLink.node_timer = 0;
    }
    EspNowLinkSaveConfig();
  }
  char node[13];
  EspNowLinkMacText(EspNowLink.cfg.node_mac, node, sizeof(node));
  ResponseCmndChar(EspNowLink.cfg.node_on ? node : "Off");
}

// EspNowForward 0|1
void CmndEspNowLinkForward(void) {
  if ((XdrvMailbox.payload == 0) || (XdrvMailbox.payload == 1)) {
    EspNowLink.cfg.forward = XdrvMailbox.payload;
    EspNowLinkSaveConfig();
  }
  ResponseCmndStateText(EspNowLink.cfg.forward);
}

// EspNowChannel            show channel
// EspNowChannel 1..13      router-less mode on this channel (saved)
// EspNowChannel 0          leave router-less mode (saved, restart)
void CmndEspNowLinkChannel(void) {
  if (XdrvMailbox.data_len > 0) {
    if (0 == XdrvMailbox.payload) {
      EspNowLink.cfg.channel = 0;
      EspNowLinkSaveConfig();
      EspNowLink.fixed_channel = 0;
      Settings->flag4.network_wifi = 1;
      TasmotaGlobal.restart_flag = 2;          // back to normal Wi-Fi via a clean restart
    } else if ((XdrvMailbox.payload >= 1) && (XdrvMailbox.payload <= 13)) {
      EspNowLink.cfg.channel = XdrvMailbox.payload;
      EspNowLinkSaveConfig();
      EspNowLinkRouterLess(EspNowLink.cfg.channel);
    }
  }
  ResponseCmndNumber(EspNowLinkChannel());
}

/*********************************************************************************************\
 * Interface
\*********************************************************************************************/

bool Xdrv100(uint32_t function) {
  bool result = false;

  switch (function) {
    case FUNC_EVERY_50_MSECOND:
      EspNowLinkLoop();
      break;
    case FUNC_EVERY_SECOND:
      EspNowLinkEverySecond();
      break;
    case FUNC_NETWORK_DOWN:
      if (!EspNowLink.fixed_channel) { EspNowLinkStop(); }   // Wi-Fi is being torn down
      break;
    case FUNC_INIT:
      EspNowLinkLoadConfig();
      break;
    case FUNC_COMMAND:
      result = DecodeCommand(kEspNowLinkCommands, EspNowLinkCommand);
      break;
    case FUNC_ACTIVE:
      result = true;
      break;
  }
  return result;
}

#endif  // ESP32
#endif  // USE_ESPNOW_LINK
