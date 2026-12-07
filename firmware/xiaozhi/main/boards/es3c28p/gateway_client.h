#pragma once

#include <cstdint>
#include <string>

struct HomeRoomState {
    bool online = false;
    bool has_temp = false;
    float temperature = 0.0f;
    bool has_hum = false;
    float humidity = 0.0f;
    bool has_lux = false;
    float illuminance = 0.0f;
    bool light_on = false;
    bool fan_on = false;
};

struct HomeSnapshot {
    bool gateway_online = false;
    bool coreiot_connected = false;
    bool mosquitto_connected = false;
    HomeRoomState floor1;
    HomeRoomState floor2;
    int64_t updated_ms = 0;
};

class GatewayClient {
public:
    static GatewayClient& GetInstance();

    void Start();
    HomeSnapshot GetSnapshot() const;
    bool ControlRelay(const char* topic, int relay, bool state);
    void ControlRelayAsync(const char* topic, int relay, bool state);

private:
    GatewayClient() = default;
    ~GatewayClient() = default;
    GatewayClient(const GatewayClient&) = delete;
    GatewayClient& operator=(const GatewayClient&) = delete;

    static void PollTaskStatic(void* arg);
    void PollOnce();
    std::string ResolveBaseUrl() const;
};
