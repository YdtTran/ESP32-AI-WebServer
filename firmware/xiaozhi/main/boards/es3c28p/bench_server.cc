#include "bench_server.h"
#include "application.h"

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_now.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

constexpr const char* TAG = "BenchServer";
httpd_handle_t g_httpd = nullptr;
bool g_espnow_ok = false;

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
    cJSON_AddBoolToObject(root, "espnow_ok", g_espnow_ok);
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

}  // namespace

BenchServer& BenchServer::GetInstance() {
    static BenchServer instance;
    return instance;
}

void BenchServer::Start() {
    if (started_) {
        return;
    }
    started_ = true;

    esp_err_t now_err = esp_now_init();
    g_espnow_ok = (now_err == ESP_OK || now_err == ESP_ERR_ESPNOW_EXIST);
    if (!g_espnow_ok) {
        ESP_LOGW(TAG, "esp_now_init failed: %s", esp_err_to_name(now_err));
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;
    config.stack_size = 6144;
    config.task_priority = 2;

    if (httpd_start(&g_httpd, &config) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        return;
    }

    httpd_uri_t bench_uri = {.uri = "/api/bench", .method = HTTP_GET, .handler = HandleBench, .user_ctx = nullptr};
    httpd_register_uri_handler(g_httpd, &bench_uri);
    ESP_LOGI(TAG, "BenchServer ready on port 80 (/api/bench), espnow=%d", g_espnow_ok);
}
