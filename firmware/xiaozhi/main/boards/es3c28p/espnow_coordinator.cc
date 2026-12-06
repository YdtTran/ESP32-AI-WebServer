#include "espnow_coordinator.h"
#include "house_state.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

constexpr const char* TAG = "EspNowCoord";

constexpr uint8_t kFloorMacs[EspNowCoordinator::kFloorCount][6] = {
    {0x30, 0xED, 0xA0, 0x29, 0x54, 0x4C},  // floor1
    {0x80, 0xB5, 0x4E, 0xDE, 0xED, 0x00},  // floor2
};

bool ParsePowerValue(const cJSON* item, bool* out) {
    if (item == nullptr || out == nullptr) {
        return false;
    }
    if (cJSON_IsBool(item)) {
        *out = cJSON_IsTrue(item);
        return true;
    }
    if (cJSON_IsNumber(item)) {
        *out = (item->valuedouble != 0.0);
        return true;
    }
    if (cJSON_IsString(item) && item->valuestring != nullptr) {
        if (strcasecmp(item->valuestring, "ON") == 0 || std::strcmp(item->valuestring, "1") == 0 ||
            strcasecmp(item->valuestring, "true") == 0) {
            *out = true;
            return true;
        }
        if (strcasecmp(item->valuestring, "OFF") == 0 || std::strcmp(item->valuestring, "0") == 0 ||
            strcasecmp(item->valuestring, "false") == 0) {
            *out = false;
            return true;
        }
    }
    return false;
}

}  // namespace

EspNowCoordinator& EspNowCoordinator::GetInstance() {
    static EspNowCoordinator instance;
    return instance;
}

void EspNowCoordinator::Start() {
    if (started_.exchange(true)) {
        return;
    }

    rx_queue_ = xQueueCreate(kRxQueueLen, sizeof(RxFrame));
    tx_mutex_ = xSemaphoreCreateMutex();
    tx_done_sem_ = xSemaphoreCreateBinary();
    if (rx_queue_ == nullptr || tx_mutex_ == nullptr || tx_done_sem_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate FreeRTOS primitives");
        return;
    }

    esp_err_t err = esp_now_init();
    if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
        ESP_LOGE(TAG, "esp_now_init failed: %s", esp_err_to_name(err));
        return;
    }

    err = esp_now_register_recv_cb(&EspNowCoordinator::OnRecvStatic);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_register_recv_cb failed: %s", esp_err_to_name(err));
        return;
    }

    err = esp_now_register_send_cb(&EspNowCoordinator::OnSendStatic);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_register_send_cb failed: %s", esp_err_to_name(err));
        return;
    }

    for (int i = 0; i < kFloorCount; ++i) {
        esp_now_peer_info_t peer = {};
        std::memcpy(peer.peer_addr, kFloorMacs[i], 6);
        peer.channel = 0;
        peer.ifidx = WIFI_IF_STA;
        peer.encrypt = false;
        err = esp_now_add_peer(&peer);
        if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
            ESP_LOGW(TAG, "esp_now_add_peer floor %d failed: %s", i + 1, esp_err_to_name(err));
        }
    }

    if (xTaskCreate(&EspNowCoordinator::RxTaskStatic, "espnow_rx", 4096, this, 3, &rx_task_) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create espnow_rx task");
        return;
    }

    ready_.store(true);
    ESP_LOGI(TAG, "EspNowCoordinator started");
}

void EspNowCoordinator::OnRecvStatic(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    auto& self = GetInstance();
    if (self.rx_queue_ == nullptr || info == nullptr || data == nullptr || len <= 0) {
        return;
    }

    RxFrame frame = {};
    if (info->src_addr != nullptr) {
        std::memcpy(frame.mac, info->src_addr, 6);
    }
    frame.rssi = (info->rx_ctrl != nullptr) ? static_cast<int8_t>(info->rx_ctrl->rssi) : 0;
    int copy_len = std::min(len, kMaxPayloadLen);
    frame.len = static_cast<uint8_t>(copy_len);
    std::memcpy(frame.data, data, static_cast<size_t>(copy_len));
    frame.data[copy_len] = '\0';

    if (xQueueSend(self.rx_queue_, &frame, 0) != pdTRUE) {
        self.dropped_.fetch_add(1);
    }
}

void EspNowCoordinator::OnSendStatic(const uint8_t* mac_addr, esp_now_send_status_t status) {
    (void)mac_addr;
    auto& self = GetInstance();
    self.last_tx_status_.store(static_cast<int>(status));
    if (self.tx_done_sem_ != nullptr) {
        xSemaphoreGive(self.tx_done_sem_);
    }
}

void EspNowCoordinator::RxTaskStatic(void* arg) {
    auto* self = static_cast<EspNowCoordinator*>(arg);
    RxFrame frame;
    while (true) {
        if (xQueueReceive(self->rx_queue_, &frame, portMAX_DELAY) == pdTRUE) {
            self->HandleRxFrame(frame);
        }
    }
}

int EspNowCoordinator::MatchFloorByMac(const uint8_t* mac) {
    for (int i = 0; i < kFloorCount; ++i) {
        if (std::memcmp(mac, kFloorMacs[i], 6) == 0) {
            return i;
        }
    }
    return -1;
}

void EspNowCoordinator::HandleRxFrame(const RxFrame& frame) {
    rx_count_.fetch_add(1);

    int floor = -1;
    if (std::strncmp(frame.data, "@floor1 ", 8) == 0) {
        floor = 0;
    } else if (std::strncmp(frame.data, "@floor2 ", 8) == 0) {
        floor = 1;
    } else {
        floor = MatchFloorByMac(frame.mac);
    }

    if (floor < 0) {
        ESP_LOGD(TAG, "Ignoring frame from unknown source");
        return;
    }

    const char* json_start = std::strchr(frame.data, '{');
    if (json_start == nullptr) {
        return;
    }

    cJSON* root = cJSON_Parse(json_start);
    if (root == nullptr) {
        ESP_LOGW(TAG, "Failed to parse JSON from floor%d", floor + 1);
        return;
    }

    int64_t now_ms = esp_timer_get_time() / 1000LL;
    auto& house = HouseState::GetInstance();
    house.TouchSeen(floor, frame.rssi, now_ms);

    const cJSON* aht = cJSON_GetObjectItemCaseSensitive(root, "AHT2X");
    if (cJSON_IsObject(aht)) {
        const cJSON* temp_item = cJSON_GetObjectItemCaseSensitive(aht, "Temperature");
        const cJSON* hum_item = cJSON_GetObjectItemCaseSensitive(aht, "Humidity");
        float temp = cJSON_IsNumber(temp_item) ? static_cast<float>(temp_item->valuedouble) : NAN;
        float hum = cJSON_IsNumber(hum_item) ? static_cast<float>(hum_item->valuedouble) : NAN;
        house.UpdateTelemetry(floor, temp, hum, frame.rssi, now_ms);
    }

    const char* power_keys[HouseState::kActuatorCount] = {"Power1", "Power2", "Power3"};
    for (int i = 0; i < HouseState::kActuatorCount; ++i) {
        const cJSON* p_item = cJSON_GetObjectItemCaseSensitive(root, power_keys[i]);
        bool on = false;
        if (ParsePowerValue(p_item, &on)) {
            house.UpdateActuator(floor, i, on, frame.rssi, now_ms);
        }
    }

    cJSON_Delete(root);
}

bool EspNowCoordinator::SetActuator(int floor, int idx, bool on) {
    if (floor < 0 || floor >= kFloorCount || idx < 0 || idx >= HouseState::kActuatorCount) {
        return false;
    }

    HouseState::GetInstance().SetActuatorLocal(floor, idx, on);

    char cmd[24];
    std::snprintf(cmd, sizeof(cmd), "Power%d %d", idx + 1, on ? 1 : 0);
    return SendCommand(floor, cmd);
}

bool EspNowCoordinator::SendCommand(int floor, const char* cmd) {
    if (!ready_.load() || floor < 0 || floor >= kFloorCount || cmd == nullptr || cmd[0] == '\0') {
        return false;
    }

    size_t len = std::strlen(cmd);
    if (len > kMaxPayloadLen) {
        ESP_LOGW(TAG, "Command too long (%u bytes)", static_cast<unsigned>(len));
        return false;
    }

    if (xSemaphoreTake(tx_mutex_, pdMS_TO_TICKS(500)) != pdTRUE) {
        tx_fail_.fetch_add(1);
        return false;
    }

    bool sent = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        xSemaphoreTake(tx_done_sem_, 0);
        last_tx_status_.store(ESP_NOW_SEND_FAIL);

        esp_err_t err = esp_now_send(kFloorMacs[floor], reinterpret_cast<const uint8_t*>(cmd), len);
        if (err == ESP_OK) {
            if (xSemaphoreTake(tx_done_sem_, pdMS_TO_TICKS(150)) == pdTRUE &&
                last_tx_status_.load() == ESP_NOW_SEND_SUCCESS) {
                sent = true;
                break;
            }
        } else {
            ESP_LOGW(TAG, "esp_now_send floor%d attempt %d failed: %s", floor + 1, attempt + 1, esp_err_to_name(err));
        }

        if (attempt < 2) {
            vTaskDelay(pdMS_TO_TICKS(30));
        }
    }

    xSemaphoreGive(tx_mutex_);

    if (sent) {
        tx_ok_.fetch_add(1);
    } else {
        tx_fail_.fetch_add(1);
        ESP_LOGW(TAG, "Failed to send '%s' to floor%d after 3 attempts", cmd, floor + 1);
    }
    return sent;
}

EspNowStats EspNowCoordinator::GetStats() const {
    EspNowStats stats;
    stats.ready = ready_.load();
    stats.rx_count = rx_count_.load();
    stats.tx_ok = tx_ok_.load();
    stats.tx_fail = tx_fail_.load();
    stats.dropped = dropped_.load();
    return stats;
}
