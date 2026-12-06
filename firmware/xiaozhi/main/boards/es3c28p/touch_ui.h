#pragma once

#include <lvgl.h>

#include <cstdint>
#include <functional>

class TouchUi {
public:
    static TouchUi& GetInstance();

    void Init(std::function<void()> on_reset_wifi);

private:
    TouchUi() = default;
    ~TouchUi() = default;
    TouchUi(const TouchUi&) = delete;
    TouchUi& operator=(const TouchUi&) = delete;

    static constexpr int kTabCount = 2;

    void BuildTabBar(lv_obj_t* screen);
    void BuildVoiceBar(lv_obj_t* screen);
    void CreateSettingsPanel();
    void DestroySettingsPanel();

    void SelectTab(int tab);
    void RefreshVoiceBar();
    void RefreshSettingsPanel();
    void UpdateTabButtonStyles();

    static void OnTabClickStatic(lv_event_t* e);
    static void OnAutoVoiceClickStatic(lv_event_t* e);
    static void OnPttPressStatic(lv_event_t* e);
    static void OnPttReleaseStatic(lv_event_t* e);
    static void OnVolumeChangedStatic(lv_event_t* e);
    static void OnBrightnessChangedStatic(lv_event_t* e);
    static void OnResetWifiClickStatic(lv_event_t* e);
    static void OnRebootClickStatic(lv_event_t* e);
    static void OnRefreshTimerStatic(lv_timer_t* timer);

    std::function<void()> on_reset_wifi_;
    int active_tab_ = 0;  // 0: Voice, 1: Settings
    int64_t reset_arm_until_ms_ = 0;
    int64_t reboot_arm_until_ms_ = 0;

    lv_obj_t* screen_ = nullptr;
    lv_obj_t* voice_container_ = nullptr;
    lv_obj_t* voice_bar_ = nullptr;
    lv_obj_t* auto_btn_ = nullptr;
    lv_obj_t* auto_btn_label_ = nullptr;
    lv_obj_t* ptt_btn_ = nullptr;
    lv_obj_t* tab_bar_ = nullptr;
    lv_obj_t* tab_btns_[kTabCount] = {};

    lv_obj_t* settings_panel_ = nullptr;
    lv_obj_t* vol_slider_ = nullptr;
    lv_obj_t* bri_slider_ = nullptr;
    lv_obj_t* volume_value_label_ = nullptr;
    lv_obj_t* brightness_value_label_ = nullptr;
    lv_obj_t* diag_label_ = nullptr;
    lv_obj_t* reset_btn_label_ = nullptr;
    lv_obj_t* reboot_btn_label_ = nullptr;

    lv_timer_t* refresh_timer_ = nullptr;
};
