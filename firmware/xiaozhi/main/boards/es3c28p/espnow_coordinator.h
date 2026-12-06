#pragma once

#include <esp_now.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdint>

struct EspNowStats {
    bool ready = false;
    uint32_t rx_count = 0;
    uint32_t tx_ok = 0;
    uint32_t tx_fail = 0;
    uint32_t dropped = 0;
};

class EspNowCoordinator {
public:
    static constexpr int kFloorCount = 2;
    static constexpr int kMaxPayloadLen = 250;
    static constexpr int kRxQueueLen = 12;

    static EspNowCoordinator& GetInstance();

    void Start();
    bool IsReady() const { return ready_.load(); }
    bool SetActuator(int floor, int idx, bool on);
    bool SendCommand(int floor, const char* cmd);
    EspNowStats GetStats() const;

private:
    EspNowCoordinator() = default;
    ~EspNowCoordinator() = default;
    EspNowCoordinator(const EspNowCoordinator&) = delete;
    EspNowCoordinator& operator=(const EspNowCoordinator&) = delete;

    struct RxFrame {
        uint8_t mac[6];
        int8_t rssi;
        uint8_t len;
        char data[kMaxPayloadLen + 1];
    };

    static void OnRecvStatic(const esp_now_recv_info_t* info, const uint8_t* data, int len);
    static void OnSendStatic(const uint8_t* mac_addr, esp_now_send_status_t status);
    static void RxTaskStatic(void* arg);

    void HandleRxFrame(const RxFrame& frame);
    static int MatchFloorByMac(const uint8_t* mac);

    QueueHandle_t rx_queue_ = nullptr;
    SemaphoreHandle_t tx_mutex_ = nullptr;
    SemaphoreHandle_t tx_done_sem_ = nullptr;
    TaskHandle_t rx_task_ = nullptr;

    std::atomic<bool> started_{false};
    std::atomic<bool> ready_{false};
    std::atomic<int> last_tx_status_{ESP_NOW_SEND_FAIL};
    std::atomic<uint32_t> rx_count_{0};
    std::atomic<uint32_t> tx_ok_{0};
    std::atomic<uint32_t> tx_fail_{0};
    std::atomic<uint32_t> dropped_{0};
};
