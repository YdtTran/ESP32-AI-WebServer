#include "gateway_client.h"

#include <cJSON.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <wifi_station.h>

#include <algorithm>
#include <cstring>
#include <string>

namespace {

constexpr const char* TAG = "GatewayClient";

SemaphoreHandle_t g_mutex = nullptr;
HomeSnapshot g_snapshot;
bool g_started = false;

struct HttpBuf {
    std::string data;
};

esp_err_t HttpEventHandler(esp_http_client_event_t* evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data != nullptr && evt->data_len > 0) {
        auto* buf = static_cast<HttpBuf*>(evt->user_data);
        if (buf->data.size() + evt->data_len <= 16384) {
            buf->data.append(static_cast<const char*>(evt->data), evt->data_len);
        }
    }
    return ESP_OK;
}

void ParseRoomNode(const cJSON* node, HomeRoomState& out) {
    const cJSON* online_item = cJSON_GetObjectItemCaseSensitive(node, "online");
    out.online = cJSON_IsTrue(online_item);

    const cJSON* sensors = cJSON_GetObjectItemCaseSensitive(node, "sensors");
    if (cJSON_IsObject(sensors)) {
        const cJSON* t = cJSON_GetObjectItemCaseSensitive(sensors, "temperature");
        if (cJSON_IsNumber(t)) {
            out.has_temp = true;
            out.temperature = static_cast<float>(t->valuedouble);
        }
        const cJSON* h = cJSON_GetObjectItemCaseSensitive(sensors, "humidity");
        if (cJSON_IsNumber(h)) {
            out.has_hum = true;
            out.humidity = static_cast<float>(h->valuedouble);
        }
        const cJSON* l = cJSON_GetObjectItemCaseSensitive(sensors, "illuminance");
        if (cJSON_IsNumber(l)) {
            out.has_lux = true;
            out.illuminance = static_cast<float>(l->valuedouble);
        }
    }

    const cJSON* relays = cJSON_GetObjectItemCaseSensitive(node, "relays");
    if (cJSON_IsObject(relays)) {
        const cJSON* r1 = cJSON_GetObjectItemCaseSensitive(relays, "1");
        const cJSON* r2 = cJSON_GetObjectItemCaseSensitive(relays, "2");
        out.light_on = cJSON_IsTrue(r1);
        out.fan_on = cJSON_IsTrue(r2);
    }
}

struct AsyncControlArgs {
    char topic[16];
    int relay;
    bool state;
};

void AsyncControlTask(void* arg) {
    auto* req = static_cast<AsyncControlArgs*>(arg);
    GatewayClient::GetInstance().ControlRelay(req->topic, req->relay, req->state);
    delete req;
    vTaskDelete(nullptr);
}

}  // namespace

GatewayClient& GatewayClient::GetInstance() {
    static GatewayClient instance;
    return instance;
}

std::string GatewayClient::ResolveBaseUrl() const {
    std::string host = "172.28.182.104";
#ifdef XIAOZHI_ENV_OTA_URL
    std::string ota_url = XIAOZHI_ENV_OTA_URL;
    size_t scheme = ota_url.find("://");
    size_t start = (scheme == std::string::npos) ? 0 : scheme + 3;
    size_t end = ota_url.find_first_of(":/", start);
    if (end != std::string::npos && end > start) {
        host = ota_url.substr(start, end - start);
    }
#endif
    return "http://" + host + ":8090";
}

void GatewayClient::Start() {
    if (g_mutex == nullptr) {
        g_mutex = xSemaphoreCreateMutex();
    }
    if (g_started) {
        return;
    }
    g_started = true;
    xTaskCreate(&GatewayClient::PollTaskStatic, "gw_poll", 4096, this, 2, nullptr);
    ESP_LOGI(TAG, "GatewayClient started -> %s", ResolveBaseUrl().c_str());
}

HomeSnapshot GatewayClient::GetSnapshot() const {
    HomeSnapshot copy;
    if (g_mutex != nullptr && xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        copy = g_snapshot;
        xSemaphoreGive(g_mutex);
    }
    return copy;
}

void GatewayClient::PollTaskStatic(void* arg) {
    auto* self = static_cast<GatewayClient*>(arg);
    vTaskDelay(pdMS_TO_TICKS(1500));
    while (true) {
        if (WifiStation::GetInstance().IsConnected()) {
            self->PollOnce();
        }
        vTaskDelay(pdMS_TO_TICKS(2500));
    }
}

void GatewayClient::PollOnce() {
    std::string url = ResolveBaseUrl() + "/api/state";
    HttpBuf body;

    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 2000;
    cfg.event_handler = HttpEventHandler;
    cfg.user_data = &body;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        return;
    }
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK || status != 200 || body.data.empty()) {
        if (g_mutex != nullptr && xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            g_snapshot.gateway_online = false;
            xSemaphoreGive(g_mutex);
        }
        return;
    }

    cJSON* root = cJSON_Parse(body.data.c_str());
    if (root == nullptr) {
        return;
    }

    HomeSnapshot next;
    next.gateway_online = true;
    next.updated_ms = esp_timer_get_time() / 1000LL;

    const cJSON* conns = cJSON_GetObjectItemCaseSensitive(root, "connections");
    if (cJSON_IsObject(conns)) {
        next.mosquitto_connected = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(conns, "mosquitto_connected"));
        next.coreiot_connected = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(conns, "coreiot_connected"));
    }

    const cJSON* nodes = cJSON_GetObjectItemCaseSensitive(root, "nodes");
    if (cJSON_IsArray(nodes)) {
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, nodes) {
            const cJSON* topic_item = cJSON_GetObjectItemCaseSensitive(item, "topic");
            if (!cJSON_IsString(topic_item) || topic_item->valuestring == nullptr) {
                continue;
            }
            if (std::strcmp(topic_item->valuestring, "floor1") == 0) {
                ParseRoomNode(item, next.floor1);
            } else if (std::strcmp(topic_item->valuestring, "floor2") == 0) {
                ParseRoomNode(item, next.floor2);
            }
        }
    }
    cJSON_Delete(root);

    if (g_mutex != nullptr && xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        g_snapshot = next;
        xSemaphoreGive(g_mutex);
    }
}

bool GatewayClient::ControlRelay(const char* topic, int relay, bool state) {
    if (topic == nullptr || (relay < 1 || relay > 4)) {
        return false;
    }

    // Optimistic local update for responsive LCD/UI feedback
    if (g_mutex != nullptr && xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        HomeRoomState* room = nullptr;
        if (std::strcmp(topic, "floor1") == 0) {
            room = &g_snapshot.floor1;
        } else if (std::strcmp(topic, "floor2") == 0) {
            room = &g_snapshot.floor2;
        }
        if (room != nullptr) {
            if (relay == 1) room->light_on = state;
            if (relay == 2) room->fan_on = state;
        }
        xSemaphoreGive(g_mutex);
    }

    char payload[96];
    std::snprintf(payload, sizeof(payload), "{\"topic\":\"%s\",\"relay\":%d,\"state\":%s}",
                  topic, relay, state ? "true" : "false");

    std::string url = ResolveBaseUrl() + "/api/control";
    HttpBuf resp_body;

    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 2500;
    cfg.event_handler = HttpEventHandler;
    cfg.user_data = &resp_body;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        return false;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, payload, static_cast<int>(std::strlen(payload)));

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    bool ok = (err == ESP_OK && status == 200);
    PollOnce();
    return ok;
}

void GatewayClient::ControlRelayAsync(const char* topic, int relay, bool state) {
    auto* args = new AsyncControlArgs{};
    std::strncpy(args->topic, topic, sizeof(args->topic) - 1);
    args->relay = relay;
    args->state = state;
    xTaskCreate(&AsyncControlTask, "gw_ctrl", 4096, args, 3, nullptr);
}
