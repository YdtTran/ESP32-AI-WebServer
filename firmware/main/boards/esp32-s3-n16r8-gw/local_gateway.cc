#include "local_gateway.h"
#include "application.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_now.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

constexpr const char* TAG = "LocalGw";
constexpr size_t kMaxEspNowPayload = 240;
constexpr size_t kMaxNodes = 8;
constexpr size_t kRxQueueDepth = 16;
constexpr int64_t kHeapLogIntervalUs = 15LL * 1000 * 1000;

struct EspNowRxPacket {
    uint8_t src_mac[6];
    uint8_t len;
    char data[kMaxEspNowPayload + 1];
};

struct SensorNodeInfo {
    uint8_t mac[6];
    char mac_str[18];
    char last_payload[kMaxEspNowPayload + 1];
    int64_t last_seen_ms = 0;
    uint32_t rx_count = 0;
};

QueueHandle_t g_rx_queue = nullptr;
httpd_handle_t g_http_server = nullptr;
std::mutex g_nodes_mutex;
std::vector<SensorNodeInfo> g_nodes;
std::atomic<uint32_t> g_rx_count{0};
std::atomic<uint32_t> g_tx_count{0};
std::atomic<int32_t> g_mic_min{0};
std::atomic<int32_t> g_mic_max{0};
std::atomic<int32_t> g_mic_rms{0};
std::atomic<int32_t> g_mic_raw_l{0};
std::atomic<int32_t> g_mic_raw_r{0};
std::atomic<uint32_t> g_mic_reads{0};

void FormatMac(const uint8_t* mac, char* out, size_t out_len) {
    snprintf(out, out_len, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool ParseMac(const std::string& mac_str, uint8_t* out_mac) {
    if (mac_str.empty()) {
        std::memset(out_mac, 0xFF, 6);
        return true;
    }
    unsigned int b[6] = {0};
    if (sscanf(mac_str.c_str(), "%x:%x:%x:%x:%x:%x",
               &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; ++i) {
        if (b[i] > 0xFF) {
            return false;
        }
        out_mac[i] = static_cast<uint8_t>(b[i]);
    }
    return true;
}

uint8_t GetCurrentWifiChannel() {
    uint8_t primary = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    if (esp_wifi_get_channel(&primary, &second) == ESP_OK) {
        return primary;
    }
    return 0;
}

bool EnsureEspNowPeer(const uint8_t* mac) {
    esp_now_peer_info_t peer = {};
    std::memcpy(peer.peer_addr, mac, 6);
    peer.ifidx = WIFI_IF_STA;
    peer.channel = GetCurrentWifiChannel();
    peer.encrypt = false;

    if (esp_now_is_peer_exist(mac)) {
        esp_err_t err = esp_now_mod_peer(&peer);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_now_mod_peer failed: %s", esp_err_to_name(err));
            return false;
        }
        return true;
    }

    esp_err_t err = esp_now_add_peer(&peer);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_now_add_peer failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

void EspNowRecvCb(const esp_now_recv_info_t* recv_info, const uint8_t* data, int len) {
    if (recv_info == nullptr || recv_info->src_addr == nullptr || data == nullptr || len <= 0 || g_rx_queue == nullptr) {
        return;
    }
    EspNowRxPacket pkt = {};
    std::memcpy(pkt.src_mac, recv_info->src_addr, 6);
    size_t copy_len = std::min(static_cast<size_t>(len), kMaxEspNowPayload);
    std::memcpy(pkt.data, data, copy_len);
    pkt.data[copy_len] = '\0';
    pkt.len = static_cast<uint8_t>(copy_len);
    xQueueSend(g_rx_queue, &pkt, 0);
}

void UpsertNode(const EspNowRxPacket& pkt) {
    int64_t now_ms = esp_timer_get_time() / 1000;
    std::lock_guard<std::mutex> lock(g_nodes_mutex);
    for (auto& node : g_nodes) {
        if (std::memcmp(node.mac, pkt.src_mac, 6) == 0) {
            std::memcpy(node.last_payload, pkt.data, pkt.len + 1);
            node.last_seen_ms = now_ms;
            node.rx_count++;
            return;
        }
    }

    if (g_nodes.size() >= kMaxNodes) {
        auto oldest = std::min_element(g_nodes.begin(), g_nodes.end(), [](const SensorNodeInfo& a, const SensorNodeInfo& b) {
            return a.last_seen_ms < b.last_seen_ms;
        });
        if (oldest != g_nodes.end()) {
            g_nodes.erase(oldest);
        }
    }

    SensorNodeInfo info = {};
    std::memcpy(info.mac, pkt.src_mac, 6);
    FormatMac(pkt.src_mac, info.mac_str, sizeof(info.mac_str));
    std::memcpy(info.last_payload, pkt.data, pkt.len + 1);
    info.last_seen_ms = now_ms;
    info.rx_count = 1;
    g_nodes.push_back(info);
}

void LogHeapTelemetry() {
    uint32_t internal_free = static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    uint32_t internal_min = static_cast<uint32_t>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    uint32_t internal_largest = static_cast<uint32_t>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    uint32_t psram_free = static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    ESP_LOGI(TAG, "HEAP internal_free=%lu min=%lu largest=%lu psram_free=%lu rx=%lu tx=%lu ch=%u",
             static_cast<unsigned long>(internal_free),
             static_cast<unsigned long>(internal_min),
             static_cast<unsigned long>(internal_largest),
             static_cast<unsigned long>(psram_free),
             static_cast<unsigned long>(g_rx_count.load()),
             static_cast<unsigned long>(g_tx_count.load()),
             GetCurrentWifiChannel());
}

void WorkerTask(void*) {
    int64_t last_heap_log_us = 0;
    EspNowRxPacket pkt;

    while (true) {
        if (xQueueReceive(g_rx_queue, &pkt, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (std::strcmp(pkt.data, "PING") == 0) {
                if (EnsureEspNowPeer(pkt.src_mac)) {
                    const char pong[] = "PONG";
                    if (esp_now_send(pkt.src_mac, reinterpret_cast<const uint8_t*>(pong), sizeof(pong) - 1) == ESP_OK) {
                        g_tx_count.fetch_add(1);
                    }
                }
            } else {
                g_rx_count.fetch_add(1);
                UpsertNode(pkt);
                char mac_str[18];
                FormatMac(pkt.src_mac, mac_str, sizeof(mac_str));
                ESP_LOGI(TAG, "ESP-NOW RX from %s (%uB): %s", mac_str, pkt.len, pkt.data);
            }
        }

        int64_t now_us = esp_timer_get_time();
        if (last_heap_log_us == 0 || (now_us - last_heap_log_us) >= kHeapLogIntervalUs) {
            last_heap_log_us = now_us;
            LogHeapTelemetry();
        }
    }
}

std::string GetStaIpString() {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == nullptr) {
        return "0.0.0.0";
    }
    esp_netif_ip_info_t ip_info = {};
    if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK) {
        return "0.0.0.0";
    }
    char buf[16];
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip_info.ip));
    return std::string(buf);
}

std::string GetStaMacString() {
    uint8_t mac[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) != ESP_OK) {
        return "00:00:00:00:00:00";
    }
    char buf[18];
    FormatMac(mac, buf, sizeof(buf));
    return std::string(buf);
}

constexpr const char kIndexHtml[] = R"HTML(<!DOCTYPE html>
<html lang="vi">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>XiaoZhi Local Gateway</title>
<style>
body{font-family:system-ui,sans-serif;max-width:760px;margin:20px auto;padding:0 12px;background:#0f172a;color:#e2e8f0}
h1{font-size:1.25rem;margin-bottom:10px;color:#38bdf8}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(160px,1fr));gap:10px;margin:12px 0}
.card{background:#1e293b;padding:10px 12px;border-radius:8px;border:1px solid #334155}
.k{font-size:.75rem;color:#94a3b8}.v{font-size:1.05rem;font-weight:600;margin-top:2px}
table{width:100%;border-collapse:collapse;background:#1e293b;border-radius:8px;overflow:hidden;margin:12px 0}
th,td{padding:8px 10px;border-bottom:1px solid #334155;text-align:left;font-size:.88rem}
th{background:#0b1220;color:#94a3b8}
.row{display:flex;gap:8px;flex-wrap:wrap;margin:10px 0}
input,button{padding:8px 10px;border-radius:6px;border:1px solid #475569;background:#0f172a;color:#f8fafc}
button{background:#0284c7;border-color:#0284c7;cursor:pointer;font-weight:600}
button.off{background:#dc2626;border-color:#dc2626}
</style>
</head>
<body>
<h1>XiaoZhi ESP32-S3 Local Gateway (T06 / T07)</h1>
<div class="grid" id="stats">Loading...</div>
<div class="card">
  <div class="k">Dieu khien ESP-NOW Local</div>
  <div class="row">
    <input id="mac" value="FF:FF:FF:FF:FF:FF" placeholder="MAC node" style="width:170px">
    <input id="cmd" value="LED_ON" placeholder="Lenh (vd LED_ON)" style="flex:1;min-width:140px">
    <button onclick="sendCmd()">Gui lenh</button>
    <button onclick="sendCmd('LED_ON')">LED ON</button>
    <button class="off" onclick="sendCmd('LED_OFF')">LED OFF</button>
    <button onclick="testAudio()">Test Loa + Mic</button>
  </div>
  <div id="msg" class="k"></div>
</div>
<table>
  <thead><tr><th>Node MAC</th><th>Du lieu moi nhat</th><th>RX</th><th>Tuoi (s)</th></tr></thead>
  <tbody id="nodes"><tr><td colspan="4">Chua co du lieu ESP-NOW</td></tr></tbody>
</table>
<script>
async function refresh(){
  try{
    const r=await fetch('/api/status');const d=await r.json();
    document.getElementById('stats').innerHTML=[
      ['IP / MAC',d.ip+'<br>'+d.mac],
      ['Wi-Fi Ch / Uptime','Ch '+d.channel+' / '+d.uptime_s+'s'],
      ['Internal SRAM',Math.round(d.internal_free/1024)+' KB<br>min '+Math.round(d.internal_min/1024)+' KB / maxblk '+Math.round(d.internal_largest/1024)+' KB'],
      ['PSRAM / ESP-NOW',Math.round(d.psram_free/1024)+' KB<br>RX '+d.espnow_rx+' / TX '+d.espnow_tx]
    ].map(x=>`<div class="card"><div class="k">${x[0]}</div><div class="v">${x[1]}</div></div>`).join('');
    const tb=document.getElementById('nodes');
    tb.innerHTML=d.nodes.length?d.nodes.map(n=>`<tr><td>${n.mac}</td><td>${n.payload}</td><td>${n.rx_count}</td><td>${n.age_s}s</td></tr>`).join(''):'<tr><td colspan="4">Chua co node ESP-NOW nao</td></tr>';
  }catch(e){}
}
async function sendCmd(preset){
  const mac=document.getElementById('mac').value.trim();
  const cmd=preset||document.getElementById('cmd').value.trim();
  const r=await fetch('/api/control',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({mac,cmd})});
  const d=await r.json();
  document.getElementById('msg').textContent=d.ok?('Da gui "'+cmd+'" toi '+mac):('Loi: '+(d.error||'failed'));
  refresh();
}
async function testAudio(){
  document.getElementById('msg').textContent='Dang phat am thanh & doc thong so mic...';
  const r=await fetch('/api/audio_test');const d=await r.json();
  document.getElementById('msg').textContent=d.ok?(`Vol=${d.volume} | Mic min=${d.mic_min} max=${d.mic_max} rms=${d.mic_rms} | L=${d.raw_l_hex} R=${d.raw_r_hex} (reads=${d.mic_reads})`):('Loi: '+(d.error||'failed'));
}
refresh();setInterval(refresh,3000);
</script>
</body>
</html>)HTML";

esp_err_t HandleIndex(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, kIndexHtml, HTTPD_RESP_USE_STRLEN);
}

esp_err_t HandleStatus(httpd_req_t* req) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }

    int64_t now_ms = esp_timer_get_time() / 1000;
    cJSON_AddStringToObject(root, "mac", GetStaMacString().c_str());
    cJSON_AddStringToObject(root, "ip", GetStaIpString().c_str());
    cJSON_AddNumberToObject(root, "channel", GetCurrentWifiChannel());
    cJSON_AddNumberToObject(root, "uptime_s", static_cast<double>(now_ms / 1000));
    cJSON_AddNumberToObject(root, "internal_free", static_cast<double>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    cJSON_AddNumberToObject(root, "internal_min", static_cast<double>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)));
    cJSON_AddNumberToObject(root, "internal_largest", static_cast<double>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    cJSON_AddNumberToObject(root, "psram_free", static_cast<double>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    cJSON_AddNumberToObject(root, "espnow_rx", static_cast<double>(g_rx_count.load()));
    cJSON_AddNumberToObject(root, "espnow_tx", static_cast<double>(g_tx_count.load()));

    cJSON* nodes_arr = cJSON_AddArrayToObject(root, "nodes");
    {
        std::lock_guard<std::mutex> lock(g_nodes_mutex);
        for (const auto& node : g_nodes) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "mac", node.mac_str);
            cJSON_AddStringToObject(item, "payload", node.last_payload);
            cJSON_AddNumberToObject(item, "rx_count", static_cast<double>(node.rx_count));
            cJSON_AddNumberToObject(item, "age_s", static_cast<double>(std::max<int64_t>(0, (now_ms - node.last_seen_ms) / 1000)));
            cJSON_AddItemToArray(nodes_arr, item);
        }
    }

    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    cJSON_free(json);
    return err;
}

esp_err_t HandleControl(httpd_req_t* req) {
    if (req->content_len <= 0 || req->content_len > 512) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"ok\":false,\"error\":\"invalid_length\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    std::array<char, 513> buf{};
    int received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, buf.data() + received, req->content_len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv");
            return ESP_FAIL;
        }
        received += r;
    }
    buf[received] = '\0';

    cJSON* root = cJSON_Parse(buf.data());
    if (root == nullptr) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"ok\":false,\"error\":\"invalid_json\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    const cJSON* mac_item = cJSON_GetObjectItemCaseSensitive(root, "mac");
    const cJSON* cmd_item = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    std::string mac_str = cJSON_IsString(mac_item) && mac_item->valuestring ? mac_item->valuestring : "FF:FF:FF:FF:FF:FF";
    std::string cmd_str = cJSON_IsString(cmd_item) && cmd_item->valuestring ? cmd_item->valuestring : "";
    cJSON_Delete(root);

    bool ok = !cmd_str.empty() && LocalGateway::GetInstance().SendEspNow(mac_str, cmd_str);
    httpd_resp_set_type(req, "application/json");
    if (ok) {
        httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send(req, "{\"ok\":false,\"error\":\"espnow_send_failed\"}", HTTPD_RESP_USE_STRLEN);
    }
    return ESP_OK;
}

esp_err_t HandleAudioTest(httpd_req_t* req) {
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    int volume = codec ? codec->output_volume() : 0;
    if (codec && volume < 60) {
        codec->SetOutputVolume(80);
        volume = 80;
    }

    Application::GetInstance().Schedule([]() {
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
    });

    MicDebugStats stats = LocalGateway::GetInstance().GetMicStats();
    char raw_l_hex[16];
    char raw_r_hex[16];
    snprintf(raw_l_hex, sizeof(raw_l_hex), "0x%08lX", static_cast<unsigned long>(static_cast<uint32_t>(stats.raw_l)));
    snprintf(raw_r_hex, sizeof(raw_r_hex), "0x%08lX", static_cast<unsigned long>(static_cast<uint32_t>(stats.raw_r)));

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", codec != nullptr);
    cJSON_AddNumberToObject(root, "volume", volume);
    cJSON_AddNumberToObject(root, "mic_min", stats.min_val);
    cJSON_AddNumberToObject(root, "mic_max", stats.max_val);
    cJSON_AddNumberToObject(root, "mic_rms", stats.rms);
    cJSON_AddStringToObject(root, "raw_l_hex", raw_l_hex);
    cJSON_AddStringToObject(root, "raw_r_hex", raw_r_hex);
    cJSON_AddNumberToObject(root, "mic_reads", static_cast<double>(stats.reads));

    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, json ? json : "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
    if (json) {
        cJSON_free(json);
    }
    return err;
}

void StartHttpServer() {
    if (g_http_server != nullptr) {
        return;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;
    config.stack_size = 6144;
    config.task_priority = 2;

    if (httpd_start(&g_http_server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return;
    }

    httpd_uri_t index_uri = {.uri = "/", .method = HTTP_GET, .handler = HandleIndex, .user_ctx = nullptr};
    httpd_uri_t status_uri = {.uri = "/api/status", .method = HTTP_GET, .handler = HandleStatus, .user_ctx = nullptr};
    httpd_uri_t control_uri = {.uri = "/api/control", .method = HTTP_POST, .handler = HandleControl, .user_ctx = nullptr};
    httpd_uri_t audio_uri = {.uri = "/api/audio_test", .method = HTTP_GET, .handler = HandleAudioTest, .user_ctx = nullptr};
    httpd_register_uri_handler(g_http_server, &index_uri);
    httpd_register_uri_handler(g_http_server, &status_uri);
    httpd_register_uri_handler(g_http_server, &control_uri);
    httpd_register_uri_handler(g_http_server, &audio_uri);

    ESP_LOGI(TAG, "HTTP Webserver started at http://%s/", GetStaIpString().c_str());
}

}  // namespace

LocalGateway& LocalGateway::GetInstance() {
    static LocalGateway instance;
    return instance;
}

void LocalGateway::Start() {
    if (started_) {
        return;
    }
    started_ = true;

    g_rx_queue = xQueueCreate(kRxQueueDepth, sizeof(EspNowRxPacket));
    if (g_rx_queue == nullptr) {
        ESP_LOGE(TAG, "Failed to create ESP-NOW RX queue");
        return;
    }

    esp_err_t err = esp_now_init();
    if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
        ESP_LOGE(TAG, "esp_now_init failed: %s", esp_err_to_name(err));
    } else {
        esp_now_register_recv_cb(EspNowRecvCb);
        uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        EnsureEspNowPeer(bcast);
        ESP_LOGI(TAG, "ESP-NOW ready: STA_MAC=%s IP=%s CH=%u",
                 GetStaMacString().c_str(), GetStaIpString().c_str(), GetCurrentWifiChannel());
    }

    StartHttpServer();
    xTaskCreate(WorkerTask, "local_gw", 4096, nullptr, 2, nullptr);
    LogHeapTelemetry();
}

bool LocalGateway::SendEspNow(const std::string& mac_str, const std::string& payload) {
    if (!started_ || payload.empty() || payload.size() > kMaxEspNowPayload) {
        return false;
    }
    uint8_t mac[6] = {0};
    if (!ParseMac(mac_str, mac)) {
        return false;
    }
    if (!EnsureEspNowPeer(mac)) {
        return false;
    }
    esp_err_t err = esp_now_send(mac, reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_now_send failed: %s", esp_err_to_name(err));
        return false;
    }
    g_tx_count.fetch_add(1);
    return true;
}

void LocalGateway::UpdateMicStats(int32_t min_val, int32_t max_val, int32_t rms, int32_t raw_l, int32_t raw_r) {
    g_mic_min.store(min_val, std::memory_order_relaxed);
    g_mic_max.store(max_val, std::memory_order_relaxed);
    g_mic_rms.store(rms, std::memory_order_relaxed);
    g_mic_raw_l.store(raw_l, std::memory_order_relaxed);
    g_mic_raw_r.store(raw_r, std::memory_order_relaxed);
    g_mic_reads.fetch_add(1, std::memory_order_relaxed);
}

MicDebugStats LocalGateway::GetMicStats() const {
    MicDebugStats stats;
    stats.min_val = g_mic_min.load(std::memory_order_relaxed);
    stats.max_val = g_mic_max.load(std::memory_order_relaxed);
    stats.rms = g_mic_rms.load(std::memory_order_relaxed);
    stats.raw_l = g_mic_raw_l.load(std::memory_order_relaxed);
    stats.raw_r = g_mic_raw_r.load(std::memory_order_relaxed);
    stats.reads = g_mic_reads.load(std::memory_order_relaxed);
    return stats;
}
