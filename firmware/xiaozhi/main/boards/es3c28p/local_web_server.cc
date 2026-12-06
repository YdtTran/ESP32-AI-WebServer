#include "local_web_server.h"
#include "application.h"
#include "espnow_coordinator.h"
#include "house_state.h"

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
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
    int64_t now_ms = esp_timer_get_time() / 1000LL;
    HouseStateSnapshot snap = HouseState::GetInstance().GetSnapshot(now_ms);
    EspNowStats stats = EspNowCoordinator::GetInstance().GetStats();

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }

    cJSON_AddNumberToObject(root, "uptime_s", static_cast<double>(now_ms / 1000LL));

    cJSON* espnow = cJSON_AddObjectToObject(root, "espnow");
    cJSON_AddBoolToObject(espnow, "ready", stats.ready);
    cJSON_AddNumberToObject(espnow, "rx", static_cast<double>(stats.rx_count));
    cJSON_AddNumberToObject(espnow, "tx_ok", static_cast<double>(stats.tx_ok));
    cJSON_AddNumberToObject(espnow, "tx_fail", static_cast<double>(stats.tx_fail));
    cJSON_AddNumberToObject(espnow, "dropped", static_cast<double>(stats.dropped));

    cJSON* floors = cJSON_AddArrayToObject(root, "floors");
    for (int i = 0; i < HouseState::kFloorCount; ++i) {
        const FloorState& f = snap.floors[i];
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "floor", i + 1);
        cJSON_AddStringToObject(obj, "name", i == 0 ? "floor1" : "floor2");
        cJSON_AddBoolToObject(obj, "online", f.online);
        if (std::isnan(f.temperature)) {
            cJSON_AddNullToObject(obj, "temperature");
        } else {
            cJSON_AddNumberToObject(obj, "temperature", std::round(f.temperature * 10.0) / 10.0);
        }
        if (std::isnan(f.humidity)) {
            cJSON_AddNullToObject(obj, "humidity");
        } else {
            cJSON_AddNumberToObject(obj, "humidity", std::round(f.humidity * 10.0) / 10.0);
        }
        cJSON_AddNumberToObject(obj, "rssi", f.rssi);
        cJSON_AddNumberToObject(obj, "last_seen_ms", static_cast<double>(f.last_seen_ms));

        cJSON* acts = cJSON_AddArrayToObject(obj, "actuators");
        for (int a = 0; a < HouseState::kActuatorCount; ++a) {
            cJSON_AddItemToArray(acts, cJSON_CreateBool(f.actuators[a]));
        }
        cJSON_AddItemToArray(floors, obj);
    }

    return SendJsonResponse(req, root);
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

    const cJSON* floor_item = cJSON_GetObjectItemCaseSensitive(req_json, "floor");
    const cJSON* act_item = cJSON_GetObjectItemCaseSensitive(req_json, "actuator");
    const cJSON* state_item = cJSON_GetObjectItemCaseSensitive(req_json, "state");

    bool valid = cJSON_IsNumber(floor_item) && cJSON_IsNumber(act_item) &&
                 (cJSON_IsBool(state_item) || cJSON_IsNumber(state_item));
    int floor = valid ? floor_item->valueint : 0;
    int actuator = valid ? act_item->valueint : 0;
    bool state = false;
    if (valid) {
        state = cJSON_IsBool(state_item) ? cJSON_IsTrue(state_item) : (state_item->valuedouble != 0.0);
    }
    cJSON_Delete(req_json);

    if (!valid || floor < 1 || floor > HouseState::kFloorCount ||
        actuator < 1 || actuator > HouseState::kActuatorCount) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "floor 1..2, actuator 1..3, state bool required");
        return ESP_FAIL;
    }

    bool sent = EspNowCoordinator::GetInstance().SetActuator(floor - 1, actuator - 1, state);

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "sent", sent);
    cJSON_AddNumberToObject(root, "floor", floor);
    cJSON_AddNumberToObject(root, "actuator", actuator);
    cJSON_AddBoolToObject(root, "state", state);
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
    cJSON_AddBoolToObject(root, "espnow_ok", EspNowCoordinator::GetInstance().IsReady());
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
    config.max_open_sockets = 4;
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

    httpd_register_uri_handler(g_httpd, &root_uri);
    httpd_register_uri_handler(g_httpd, &state_uri);
    httpd_register_uri_handler(g_httpd, &control_uri);
    httpd_register_uri_handler(g_httpd, &bench_uri);

    ESP_LOGI(TAG, "LocalWebServer ready on port 80 (/, /api/state, /api/control, /api/bench)");
}
