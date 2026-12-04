#pragma once

#include <esp_err.h>
#include <cstdint>
#include <string>

struct MicDebugStats {
    int32_t min_val = 0;
    int32_t max_val = 0;
    int32_t rms = 0;
    int32_t raw_l = 0;
    int32_t raw_r = 0;
    uint32_t reads = 0;
};

class LocalGateway {
public:
    static LocalGateway& GetInstance();

    void Start();
    bool SendEspNow(const std::string& mac_str, const std::string& payload);
    void UpdateMicStats(int32_t min_val, int32_t max_val, int32_t rms, int32_t raw_l, int32_t raw_r);
    MicDebugStats GetMicStats() const;

private:
    LocalGateway() = default;
    ~LocalGateway() = default;
    LocalGateway(const LocalGateway&) = delete;
    LocalGateway& operator=(const LocalGateway&) = delete;

    bool started_ = false;
};
