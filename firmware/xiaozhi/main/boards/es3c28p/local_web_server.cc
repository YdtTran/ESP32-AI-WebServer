#include "local_web_server.h"
#include "application.h"
#include "audio_codec.h"
#include "backlight.h"
#include "board.h"
#include "gateway_client.h"

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <wifi_station.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern const char _binary_web_ui_html_start[] asm("_binary_web_ui_html_start");
extern const char _binary_web_ui_html_end[] asm("_binary_web_ui_html_end");

namespace {

constexpr const char* TAG = "LocalWebServer";
httpd_handle_t g_httpd = nullptr;

const char* DeviceStateToStr(DeviceState state) {
    switch (state) {
        case kDeviceStateUnknown: return "unknown";
        case kDeviceStateStarting: return "starting";
        case kDeviceStateWifiConfiguring: return "configuring";
        case kDeviceStateIdle: return "idle";
        case kDeviceStateConnecting: return "connecting";
        case kDeviceStateListening: return "listening";
        case kDeviceStateSpeaking: return "speaking";
        case kDeviceStateUpgrading: return "upgrading";
        case kDeviceStateActivating: return "activating";
        case kDeviceStateAudioTesting: return "audio_testing";
        case kDeviceStateFatalError: return "fatal_error";
        default: return "other";
    }
}

struct TaskSample {
    char name[configMAX_TASK_NAME_LEN + 1];
    double cpu_pct;
    uint32_t stack_hwm;
};

esp_err_t SendJsonResponse(httpd_req_t* req, cJSON* root) {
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

esp_err_t HandleRoot(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    size_t len = std::strlen(_binary_web_ui_html_start);
    return httpd_resp_send(req, _binary_web_ui_html_start, static_cast<ssize_t>(len));
}

esp_err_t HandleState(httpd_req_t* req) {
    auto& board = Board::GetInstance();
    int volume = 0;
    if (auto* codec = board.GetAudioCodec()) {
        volume = codec->output_volume();
    }
    int brightness = 0;
    if (auto* bl = board.GetBacklight()) {
        brightness = bl->brightness();
    }

    uint8_t channel = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    esp_wifi_get_channel(&channel, &second);

    int rssi = 0;
    char ssid[33] = {};
    wifi_ap_record_t ap_info = {};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
        std::memcpy(ssid, ap_info.ssid, 32);
        ssid[32] = '\0';
    }

    uint8_t mac_bytes[6] = {};
    esp_read_mac(mac_bytes, ESP_MAC_WIFI_STA);
    char mac_str[18];
    std::snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                  mac_bytes[0], mac_bytes[1], mac_bytes[2], mac_bytes[3], mac_bytes[4], mac_bytes[5]);

    std::string ip = WifiStation::GetInstance().GetIpAddress();
    if (ip.empty()) {
        ip = "0.0.0.0";
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }

    cJSON_AddStringToObject(root, "state", DeviceStateToStr(Application::GetInstance().GetDeviceState()));
    cJSON_AddNumberToObject(root, "uptime_s", static_cast<double>(esp_timer_get_time() / 1000000LL));
    cJSON_AddStringToObject(root, "ip", ip.c_str());
    cJSON_AddStringToObject(root, "mac", mac_str);
    cJSON_AddStringToObject(root, "ssid", ssid);
    cJSON_AddNumberToObject(root, "rssi", rssi);
    cJSON_AddNumberToObject(root, "channel", channel);
    cJSON_AddNumberToObject(root, "volume", volume);
    cJSON_AddNumberToObject(root, "brightness", brightness);
    cJSON_AddNumberToObject(root, "sram_free_kb", static_cast<double>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    cJSON_AddNumberToObject(root, "sram_total_kb", static_cast<double>(heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024));
    cJSON_AddNumberToObject(root, "sram_min_kb", static_cast<double>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024));
    cJSON_AddNumberToObject(root, "psram_free_kb", static_cast<double>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    cJSON_AddNumberToObject(root, "psram_total_kb", static_cast<double>(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024));

    return SendJsonResponse(req, root);
}

void AddRoomJson(cJSON* parent, const char* key, const HomeRoomState& r) {
    cJSON* obj = cJSON_AddObjectToObject(parent, key);
    cJSON_AddBoolToObject(obj, "online", r.online);
    if (r.has_temp) cJSON_AddNumberToObject(obj, "temperature", std::round(r.temperature * 10.0) / 10.0);
    if (r.has_hum) cJSON_AddNumberToObject(obj, "humidity", std::round(r.humidity * 10.0) / 10.0);
    if (r.has_lux) cJSON_AddNumberToObject(obj, "illuminance", std::round(r.illuminance * 10.0) / 10.0);
    cJSON_AddBoolToObject(obj, "light_on", r.light_on);
    cJSON_AddBoolToObject(obj, "fan_on", r.fan_on);
}

esp_err_t SendHomeSnapshot(httpd_req_t* req, const HomeSnapshot& snap, bool ok = true) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }
    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddBoolToObject(root, "gateway_online", snap.gateway_online);
    cJSON_AddBoolToObject(root, "mosquitto_connected", snap.mosquitto_connected);
    cJSON_AddBoolToObject(root, "coreiot_connected", snap.coreiot_connected);
    AddRoomJson(root, "floor1", snap.floor1);
    AddRoomJson(root, "floor2", snap.floor2);
    return SendJsonResponse(req, root);
}

esp_err_t HandleHome(httpd_req_t* req) {
    return SendHomeSnapshot(req, GatewayClient::GetInstance().GetSnapshot());
}

esp_err_t HandleHomeControl(httpd_req_t* req) {
    if (req->content_len <= 0 || req->content_len > 256) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid content length");
        return ESP_FAIL;
    }
    char body[257] = {};
    int received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, body + received, req->content_len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "read failed");
            return ESP_FAIL;
        }
        received += r;
    }
    body[received] = '\0';

    cJSON* req_json = cJSON_Parse(body);
    if (req_json == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_FAIL;
    }
    const cJSON* topic_item = cJSON_GetObjectItemCaseSensitive(req_json, "topic");
    const cJSON* relay_item = cJSON_GetObjectItemCaseSensitive(req_json, "relay");
    const cJSON* state_item = cJSON_GetObjectItemCaseSensitive(req_json, "state");
    if (!cJSON_IsString(topic_item) || topic_item->valuestring == nullptr || !cJSON_IsNumber(relay_item) || !cJSON_IsBool(state_item)) {
        cJSON_Delete(req_json);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "specify topic, relay, state");
        return ESP_FAIL;
    }
    std::string topic = topic_item->valuestring;
    int relay = relay_item->valueint;
    bool state = cJSON_IsTrue(state_item);
    cJSON_Delete(req_json);

    bool ok = GatewayClient::GetInstance().ControlRelay(topic.c_str(), relay, state);
    return SendHomeSnapshot(req, GatewayClient::GetInstance().GetSnapshot(), ok);
}

esp_err_t HandleControl(httpd_req_t* req) {
    if (req->content_len <= 0 || req->content_len > 256) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid content length");
        return ESP_FAIL;
    }

    char body[257] = {};
    int received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, body + received, req->content_len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "read failed");
            return ESP_FAIL;
        }
        received += r;
    }
    body[received] = '\0';

    cJSON* req_json = cJSON_Parse(body);
    if (req_json == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_FAIL;
    }

    auto& board = Board::GetInstance();
    bool applied = false;

    const cJSON* vol_item = cJSON_GetObjectItemCaseSensitive(req_json, "volume");
    if (cJSON_IsNumber(vol_item)) {
        int vol = std::clamp(vol_item->valueint, 0, 100);
        if (auto* codec = board.GetAudioCodec()) {
            codec->SetOutputVolume(vol);
            applied = true;
        }
    }

    const cJSON* bri_item = cJSON_GetObjectItemCaseSensitive(req_json, "brightness");
    if (cJSON_IsNumber(bri_item)) {
        int bri = std::clamp(bri_item->valueint, 5, 100);
        if (auto* bl = board.GetBacklight()) {
            bl->SetBrightness(static_cast<uint8_t>(bri), true);
            applied = true;
        }
    }

    const cJSON* act_item = cJSON_GetObjectItemCaseSensitive(req_json, "action");
    if (cJSON_IsString(act_item) && act_item->valuestring != nullptr) {
        if (std::strcmp(act_item->valuestring, "toggle_chat") == 0) {
            Application::GetInstance().Schedule([]() {
                Application::GetInstance().ToggleChatState();
            });
            applied = true;
        } else if (std::strcmp(act_item->valuestring, "reboot") == 0) {
            esp_timer_create_args_t t_args = {};
            t_args.callback = [](void*) { esp_restart(); };
            t_args.name = "web_reboot";
            esp_timer_handle_t timer = nullptr;
            if (esp_timer_create(&t_args, &timer) == ESP_OK) {
                esp_timer_start_once(timer, 300000);
            }
            applied = true;
        }
    }

    cJSON_Delete(req_json);
    if (!applied) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "specify volume, brightness, or action");
        return ESP_FAIL;
    }

    int volume = 0;
    if (auto* codec = board.GetAudioCodec()) {
        volume = codec->output_volume();
    }
    int brightness = 0;
    if (auto* bl = board.GetBacklight()) {
        brightness = bl->brightness();
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "volume", volume);
    cJSON_AddNumberToObject(root, "brightness", brightness);
    cJSON_AddStringToObject(root, "state", DeviceStateToStr(Application::GetInstance().GetDeviceState()));
    return SendJsonResponse(req, root);
}

esp_err_t HandleBench(httpd_req_t* req) {
    constexpr UBaseType_t kOffset = 6;
    UBaseType_t start_cap = uxTaskGetNumberOfTasks() + kOffset;
    std::vector<TaskStatus_t> start_arr(start_cap);
    configRUN_TIME_COUNTER_TYPE start_time = 0;
    UBaseType_t start_len = uxTaskGetSystemState(start_arr.data(), start_cap, &start_time);

    vTaskDelay(pdMS_TO_TICKS(500));

    UBaseType_t end_cap = uxTaskGetNumberOfTasks() + kOffset;
    std::vector<TaskStatus_t> end_arr(end_cap);
    configRUN_TIME_COUNTER_TYPE end_time = 0;
    UBaseType_t end_len = uxTaskGetSystemState(end_arr.data(), end_cap, &end_time);

    double idle0_pct = 0.0;
    double idle1_pct = 0.0;
    std::vector<TaskSample> tasks;

    uint32_t total_elapsed = static_cast<uint32_t>(end_time - start_time);
    double denom = static_cast<double>(total_elapsed) * static_cast<double>(CONFIG_FREERTOS_NUMBER_OF_CORES);

    if (start_len > 0 && end_len > 0 && denom > 0.0) {
        for (UBaseType_t i = 0; i < start_len; ++i) {
            for (UBaseType_t j = 0; j < end_len; ++j) {
                if (end_arr[j].xHandle != nullptr && start_arr[i].xHandle == end_arr[j].xHandle) {
                    uint32_t task_elapsed = static_cast<uint32_t>(end_arr[j].ulRunTimeCounter - start_arr[i].ulRunTimeCounter);
                    double pct = (static_cast<double>(task_elapsed) * 100.0) / denom;
                    if (std::strcmp(end_arr[j].pcTaskName, "IDLE0") == 0) {
                        idle0_pct = pct;
                    } else if (std::strcmp(end_arr[j].pcTaskName, "IDLE1") == 0) {
                        idle1_pct = pct;
                    } else {
                        TaskSample item = {};
                        std::strncpy(item.name, end_arr[j].pcTaskName, configMAX_TASK_NAME_LEN);
                        item.cpu_pct = std::round(pct * 100.0) / 100.0;
                        item.stack_hwm = static_cast<uint32_t>(end_arr[j].usStackHighWaterMark * sizeof(StackType_t));
                        tasks.push_back(item);
                    }
                    end_arr[j].xHandle = nullptr;
                    break;
                }
            }
        }
    }

    std::sort(tasks.begin(), tasks.end(), [](const TaskSample& a, const TaskSample& b) {
        return a.cpu_pct > b.cpu_pct;
    });

    double busy_pct = std::clamp(100.0 - idle0_pct - idle1_pct, 0.0, 100.0);

    uint8_t channel = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    esp_wifi_get_channel(&channel, &second);

    int rssi = 0;
    wifi_ap_record_t ap_info = {};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }

    cJSON_AddStringToObject(root, "state", DeviceStateToStr(Application::GetInstance().GetDeviceState()));
    cJSON_AddNumberToObject(root, "uptime_s", static_cast<double>(esp_timer_get_time() / 1000000LL));
    cJSON_AddNumberToObject(root, "rssi", rssi);
    cJSON_AddNumberToObject(root, "channel", channel);
    cJSON_AddNumberToObject(root, "cpu_busy_pct", std::round(busy_pct * 100.0) / 100.0);
    cJSON_AddNumberToObject(root, "idle0_pct", std::round(idle0_pct * 100.0) / 100.0);
    cJSON_AddNumberToObject(root, "idle1_pct", std::round(idle1_pct * 100.0) / 100.0);
    cJSON_AddNumberToObject(root, "internal_free", static_cast<double>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    cJSON_AddNumberToObject(root, "internal_min", static_cast<double>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)));
    cJSON_AddNumberToObject(root, "internal_largest", static_cast<double>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    cJSON_AddNumberToObject(root, "psram_free", static_cast<double>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    cJSON_AddNumberToObject(root, "psram_min", static_cast<double>(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM)));
    cJSON_AddNumberToObject(root, "psram_largest", static_cast<double>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));

    cJSON* task_arr = cJSON_AddArrayToObject(root, "tasks");
    size_t limit = std::min<size_t>(tasks.size(), 16);
    for (size_t i = 0; i < limit; ++i) {
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "name", tasks[i].name);
        cJSON_AddNumberToObject(obj, "cpu_pct", tasks[i].cpu_pct);
        cJSON_AddNumberToObject(obj, "stack_hwm", static_cast<double>(tasks[i].stack_hwm));
        cJSON_AddItemToArray(task_arr, obj);
    }

    return SendJsonResponse(req, root);
}

}  // namespace

LocalWebServer& LocalWebServer::GetInstance() {
    static LocalWebServer instance;
    return instance;
}

void LocalWebServer::Start() {
    if (started_) {
        return;
    }
    started_ = true;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_open_sockets = 6;
    config.lru_purge_enable = true;
    config.stack_size = 6144;
    config.task_priority = 2;

    if (httpd_start(&g_httpd, &config) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        return;
    }

    httpd_uri_t root_uri = {.uri = "/", .method = HTTP_GET, .handler = HandleRoot, .user_ctx = nullptr};
    httpd_uri_t state_uri = {.uri = "/api/state", .method = HTTP_GET, .handler = HandleState, .user_ctx = nullptr};
    httpd_uri_t control_uri = {.uri = "/api/control", .method = HTTP_POST, .handler = HandleControl, .user_ctx = nullptr};
    httpd_uri_t bench_uri = {.uri = "/api/bench", .method = HTTP_GET, .handler = HandleBench, .user_ctx = nullptr};
    httpd_uri_t home_uri = {.uri = "/api/home", .method = HTTP_GET, .handler = HandleHome, .user_ctx = nullptr};
    httpd_uri_t home_ctrl_uri = {.uri = "/api/home/control", .method = HTTP_POST, .handler = HandleHomeControl, .user_ctx = nullptr};

    httpd_register_uri_handler(g_httpd, &root_uri);
    httpd_register_uri_handler(g_httpd, &state_uri);
    httpd_register_uri_handler(g_httpd, &control_uri);
    httpd_register_uri_handler(g_httpd, &bench_uri);
    httpd_register_uri_handler(g_httpd, &home_uri);
    httpd_register_uri_handler(g_httpd, &home_ctrl_uri);

    ESP_LOGI(TAG, "LocalWebServer ready on port 80 (/, /api/state, /api/control, /api/bench, /api/home)");
}
