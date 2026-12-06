#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>

#include <cmath>
#include <cstdint>

struct FloorState {
    float temperature = NAN;
    float humidity = NAN;
    bool actuators[3] = {false, false, false};
    int64_t last_seen_ms = 0;
    int8_t rssi = 0;
    bool online = false;
    uint32_t seq = 0;
};

struct HouseStateSnapshot {
    FloorState floors[2];
};

class HouseState {
public:
    static constexpr int kFloorCount = 2;
    static constexpr int kActuatorCount = 3;
    static constexpr int64_t kOfflineTimeoutMs = 25000;

    static HouseState& GetInstance() {
        static HouseState instance;
        return instance;
    }

    HouseStateSnapshot GetSnapshot(int64_t now_ms) {
        HouseStateSnapshot snap;
        taskENTER_CRITICAL(&lock_);
        snap = state_;
        taskEXIT_CRITICAL(&lock_);
        for (int i = 0; i < kFloorCount; ++i) {
            snap.floors[i].online =
                (snap.floors[i].last_seen_ms > 0) &&
                ((now_ms - snap.floors[i].last_seen_ms) <= kOfflineTimeoutMs);
        }
        return snap;
    }

    void TouchSeen(int floor, int8_t rssi, int64_t now_ms) {
        if (floor < 0 || floor >= kFloorCount) {
            return;
        }
        taskENTER_CRITICAL(&lock_);
        auto& f = state_.floors[floor];
        f.rssi = rssi;
        f.last_seen_ms = now_ms;
        f.online = true;
        ++f.seq;
        taskEXIT_CRITICAL(&lock_);
    }

    void UpdateTelemetry(int floor, float temp, float hum, int8_t rssi, int64_t now_ms) {
        if (floor < 0 || floor >= kFloorCount) {
            return;
        }
        taskENTER_CRITICAL(&lock_);
        auto& f = state_.floors[floor];
        if (!std::isnan(temp)) {
            f.temperature = temp;
        }
        if (!std::isnan(hum)) {
            f.humidity = hum;
        }
        f.rssi = rssi;
        f.last_seen_ms = now_ms;
        f.online = true;
        ++f.seq;
        taskEXIT_CRITICAL(&lock_);
    }

    void UpdateActuator(int floor, int idx, bool on, int8_t rssi, int64_t now_ms) {
        if (floor < 0 || floor >= kFloorCount || idx < 0 || idx >= kActuatorCount) {
            return;
        }
        taskENTER_CRITICAL(&lock_);
        auto& f = state_.floors[floor];
        f.actuators[idx] = on;
        f.rssi = rssi;
        f.last_seen_ms = now_ms;
        f.online = true;
        ++f.seq;
        taskEXIT_CRITICAL(&lock_);
    }

    void SetActuatorLocal(int floor, int idx, bool on) {
        if (floor < 0 || floor >= kFloorCount || idx < 0 || idx >= kActuatorCount) {
            return;
        }
        taskENTER_CRITICAL(&lock_);
        auto& f = state_.floors[floor];
        f.actuators[idx] = on;
        ++f.seq;
        taskEXIT_CRITICAL(&lock_);
    }

private:
    HouseState() = default;
    HouseState(const HouseState&) = delete;
    HouseState& operator=(const HouseState&) = delete;

    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    HouseStateSnapshot state_{};
};
