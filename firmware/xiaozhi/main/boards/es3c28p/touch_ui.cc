#include "touch_ui.h"
#include "application.h"
#include "audio_codec.h"
#include "backlight.h"
#include "board.h"
#include "config.h"
#include "espnow_coordinator.h"
#include "house_state.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <wifi_station.h>

#include <cmath>
#include <cstdio>
#include <string>

namespace {

constexpr const char* TAG = "TouchUi";
constexpr int kTabBarHeight = 36;
constexpr int kVoiceBarHeight = 44;
constexpr int64_t kConfirmArmWindowMs = 4000;

const char* const kFloorActuatorNames[2][3] = {
    {"LED 1 (Porch)", "LED 2 (Living)", "Fan (Living)"},
    {"LED 1 (Master)", "LED 2 (Bed 2)", "Fan (Bed 2)"},
};

const char* const kTabLabels[4] = {"Voice", "T1", "T2", LV_SYMBOL_SETTINGS};

}  // namespace

TouchUi& TouchUi::GetInstance() {
    static TouchUi instance;
    return instance;
}

void TouchUi::Init(std::function<void()> on_reset_wifi) {
    on_reset_wifi_ = std::move(on_reset_wifi);

    if (!lvgl_port_lock(0)) {
        ESP_LOGE(TAG, "Failed to lock LVGL port");
        return;
    }

    screen_ = lv_screen_active();
    voice_container_ = lv_obj_get_child(screen_, 0);
    if (voice_container_ != nullptr) {
        lv_obj_set_pos(voice_container_, 0, kTabBarHeight);
        lv_obj_set_size(voice_container_, DISPLAY_WIDTH, DISPLAY_HEIGHT - kTabBarHeight - kVoiceBarHeight);
    }

    BuildTabBar(screen_);
    BuildVoiceBar(screen_);
    BuildFloorPanel(screen_);
    UpdateTabButtonStyles();
    RefreshVoiceBar();

    refresh_timer_ = lv_timer_create(&TouchUi::OnRefreshTimerStatic, 500, this);
    lvgl_port_unlock();

    ESP_LOGI(TAG, "TouchUi initialized");
}

void TouchUi::BuildTabBar(lv_obj_t* screen) {
    tab_bar_ = lv_obj_create(screen);
    lv_obj_set_pos(tab_bar_, 0, 0);
    lv_obj_set_size(tab_bar_, DISPLAY_WIDTH, kTabBarHeight);
    lv_obj_set_scrollbar_mode(tab_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_radius(tab_bar_, 0, 0);
    lv_obj_set_style_border_width(tab_bar_, 0, 0);
    lv_obj_set_style_pad_all(tab_bar_, 2, 0);
    lv_obj_set_style_pad_column(tab_bar_, 3, 0);
    lv_obj_set_style_bg_color(tab_bar_, lv_color_hex(0x141820), 0);
    lv_obj_set_flex_flow(tab_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tab_bar_, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    for (int i = 0; i < 4; ++i) {
        lv_obj_t* btn = lv_button_create(tab_bar_);
        lv_obj_set_height(btn, kTabBarHeight - 6);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_style_radius(btn, 6, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 0, 0);
        lv_obj_add_event_cb(btn, &TouchUi::OnTabClickStatic, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(i)));

        lv_obj_t* lbl = lv_label_create(btn);
        lv_label_set_text(lbl, kTabLabels[i]);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
        lv_obj_center(lbl);

        tab_btns_[i] = btn;
    }
}

void TouchUi::BuildVoiceBar(lv_obj_t* screen) {
    voice_bar_ = lv_obj_create(screen);
    lv_obj_set_pos(voice_bar_, 0, DISPLAY_HEIGHT - kVoiceBarHeight);
    lv_obj_set_size(voice_bar_, DISPLAY_WIDTH, kVoiceBarHeight);
    lv_obj_set_scrollbar_mode(voice_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_radius(voice_bar_, 0, 0);
    lv_obj_set_style_border_width(voice_bar_, 0, 0);
    lv_obj_set_style_pad_all(voice_bar_, 4, 0);
    lv_obj_set_style_pad_column(voice_bar_, 6, 0);
    lv_obj_set_style_bg_color(voice_bar_, lv_color_hex(0x141820), 0);
    lv_obj_set_flex_flow(voice_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(voice_bar_, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    auto_btn_ = lv_button_create(voice_bar_);
    lv_obj_set_height(auto_btn_, kVoiceBarHeight - 8);
    lv_obj_set_flex_grow(auto_btn_, 1);
    lv_obj_set_style_radius(auto_btn_, 8, 0);
    lv_obj_set_style_shadow_width(auto_btn_, 0, 0);
    lv_obj_set_style_bg_color(auto_btn_, lv_color_hex(0x2563EB), 0);
    lv_obj_add_event_cb(auto_btn_, &TouchUi::OnAutoVoiceClickStatic, LV_EVENT_CLICKED, nullptr);
    auto_btn_label_ = lv_label_create(auto_btn_);
    lv_label_set_text(auto_btn_label_, "Auto Talk");
    lv_obj_set_style_text_font(auto_btn_label_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(auto_btn_label_, lv_color_white(), 0);
    lv_obj_center(auto_btn_label_);

    ptt_btn_ = lv_button_create(voice_bar_);
    lv_obj_set_height(ptt_btn_, kVoiceBarHeight - 8);
    lv_obj_set_flex_grow(ptt_btn_, 1);
    lv_obj_set_style_radius(ptt_btn_, 8, 0);
    lv_obj_set_style_shadow_width(ptt_btn_, 0, 0);
    lv_obj_set_style_bg_color(ptt_btn_, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(ptt_btn_, &TouchUi::OnPttPressStatic, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(ptt_btn_, &TouchUi::OnPttReleaseStatic, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(ptt_btn_, &TouchUi::OnPttReleaseStatic, LV_EVENT_PRESS_LOST, nullptr);
    lv_obj_t* ptt_lbl = lv_label_create(ptt_btn_);
    lv_label_set_text(ptt_lbl, "Hold to Talk");
    lv_obj_set_style_text_font(ptt_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(ptt_lbl, lv_color_white(), 0);
    lv_obj_center(ptt_lbl);
}

void TouchUi::BuildFloorPanel(lv_obj_t* screen) {
    floor_panel_ = lv_obj_create(screen);
    lv_obj_set_pos(floor_panel_, 0, kTabBarHeight);
    lv_obj_set_size(floor_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT - kTabBarHeight);
    lv_obj_set_scrollbar_mode(floor_panel_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_radius(floor_panel_, 0, 0);
    lv_obj_set_style_border_width(floor_panel_, 0, 0);
    lv_obj_set_style_pad_all(floor_panel_, 10, 0);
    lv_obj_set_style_pad_row(floor_panel_, 10, 0);
    lv_obj_set_style_bg_color(floor_panel_, lv_color_hex(0x0F131A), 0);
    lv_obj_set_style_text_font(floor_panel_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(floor_panel_, lv_color_white(), 0);
    lv_obj_set_flex_flow(floor_panel_, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(floor_panel_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* header_card = lv_obj_create(floor_panel_);
    lv_obj_set_width(header_card, LV_PCT(100));
    lv_obj_set_height(header_card, LV_SIZE_CONTENT);
    lv_obj_set_scrollbar_mode(header_card, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_radius(header_card, 10, 0);
    lv_obj_set_style_border_width(header_card, 1, 0);
    lv_obj_set_style_border_color(header_card, lv_color_hex(0x283244), 0);
    lv_obj_set_style_bg_color(header_card, lv_color_hex(0x1A212E), 0);
    lv_obj_set_style_pad_all(header_card, 10, 0);
    lv_obj_set_style_pad_row(header_card, 6, 0);
    lv_obj_set_flex_flow(header_card, LV_FLEX_FLOW_COLUMN);

    lv_obj_t* top_row = lv_obj_create(header_card);
    lv_obj_set_width(top_row, LV_PCT(100));
    lv_obj_set_height(top_row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(top_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(top_row, 0, 0);
    lv_obj_set_style_pad_all(top_row, 0, 0);
    lv_obj_set_flex_flow(top_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    floor_title_label_ = lv_label_create(top_row);
    lv_label_set_text(floor_title_label_, "Floor 1");
    lv_obj_set_style_text_color(floor_title_label_, lv_color_white(), 0);

    floor_status_pill_ = lv_obj_create(top_row);
    lv_obj_set_size(floor_status_pill_, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(floor_status_pill_, 10, 0);
    lv_obj_set_style_border_width(floor_status_pill_, 0, 0);
    lv_obj_set_style_pad_left(floor_status_pill_, 8, 0);
    lv_obj_set_style_pad_right(floor_status_pill_, 8, 0);
    lv_obj_set_style_pad_top(floor_status_pill_, 2, 0);
    lv_obj_set_style_pad_bottom(floor_status_pill_, 2, 0);
    lv_obj_set_style_bg_color(floor_status_pill_, lv_color_hex(0x4B5563), 0);

    floor_status_label_ = lv_label_create(floor_status_pill_);
    lv_label_set_text(floor_status_label_, "Offline");
    lv_obj_set_style_text_color(floor_status_label_, lv_color_white(), 0);

    floor_telemetry_label_ = lv_label_create(header_card);
    lv_label_set_text(floor_telemetry_label_, "T: --.-C   H: --.-%");
    lv_obj_set_style_text_color(floor_telemetry_label_, lv_color_hex(0x93C5FD), 0);

    for (int i = 0; i < HouseState::kActuatorCount; ++i) {
        lv_obj_t* row = lv_obj_create(floor_panel_);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, 54);
        lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(0x283244), 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x1A212E), 0);
        lv_obj_set_style_pad_left(row, 12, 0);
        lv_obj_set_style_pad_right(row, 12, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        row_labels_[i] = lv_label_create(row);
        lv_label_set_text(row_labels_[i], kFloorActuatorNames[0][i]);
        lv_obj_set_style_text_color(row_labels_[i], lv_color_white(), 0);

        row_switches_[i] = lv_switch_create(row);
        lv_obj_set_size(row_switches_[i], 50, 28);
        lv_obj_add_event_cb(row_switches_[i], &TouchUi::OnSwitchChangedStatic, LV_EVENT_VALUE_CHANGED,
                            reinterpret_cast<void*>(static_cast<intptr_t>(i)));
    }
}

void TouchUi::CreateSettingsPanel() {
    if (settings_panel_ != nullptr) {
        return;
    }

    settings_panel_ = lv_obj_create(screen_);
    lv_obj_set_pos(settings_panel_, 0, kTabBarHeight);
    lv_obj_set_size(settings_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT - kTabBarHeight);
    lv_obj_set_scrollbar_mode(settings_panel_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_radius(settings_panel_, 0, 0);
    lv_obj_set_style_border_width(settings_panel_, 0, 0);
    lv_obj_set_style_pad_all(settings_panel_, 10, 0);
    lv_obj_set_style_pad_row(settings_panel_, 8, 0);
    lv_obj_set_style_bg_color(settings_panel_, lv_color_hex(0x0F131A), 0);
    lv_obj_set_style_text_font(settings_panel_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(settings_panel_, lv_color_white(), 0);
    lv_obj_set_flex_flow(settings_panel_, LV_FLEX_FLOW_COLUMN);

    auto& board = Board::GetInstance();
    int cur_vol = 70;
    if (auto* codec = board.GetAudioCodec()) {
        cur_vol = codec->output_volume();
    }
    int cur_bri = 80;
    if (auto* bl = board.GetBacklight()) {
        cur_bri = bl->brightness();
        if (cur_bri < 5) {
            cur_bri = 5;
        }
    }

    volume_value_label_ = lv_label_create(settings_panel_);
    lv_label_set_text_fmt(volume_value_label_, "Volume: %d%%", cur_vol);

    lv_obj_t* vol_slider = lv_slider_create(settings_panel_);
    lv_obj_set_width(vol_slider, LV_PCT(100));
    lv_slider_set_range(vol_slider, 0, 100);
    lv_slider_set_value(vol_slider, cur_vol, LV_ANIM_OFF);
    lv_obj_add_event_cb(vol_slider, &TouchUi::OnVolumeChangedStatic, LV_EVENT_VALUE_CHANGED, this);

    brightness_value_label_ = lv_label_create(settings_panel_);
    lv_label_set_text_fmt(brightness_value_label_, "Backlight: %d%%", cur_bri);

    lv_obj_t* bri_slider = lv_slider_create(settings_panel_);
    lv_obj_set_width(bri_slider, LV_PCT(100));
    lv_slider_set_range(bri_slider, 5, 100);
    lv_slider_set_value(bri_slider, cur_bri, LV_ANIM_OFF);
    lv_obj_add_event_cb(bri_slider, &TouchUi::OnBrightnessChangedStatic, LV_EVENT_VALUE_CHANGED, this);

    lv_obj_t* diag_card = lv_obj_create(settings_panel_);
    lv_obj_set_width(diag_card, LV_PCT(100));
    lv_obj_set_height(diag_card, LV_SIZE_CONTENT);
    lv_obj_set_scrollbar_mode(diag_card, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_radius(diag_card, 8, 0);
    lv_obj_set_style_border_width(diag_card, 1, 0);
    lv_obj_set_style_border_color(diag_card, lv_color_hex(0x283244), 0);
    lv_obj_set_style_bg_color(diag_card, lv_color_hex(0x1A212E), 0);
    lv_obj_set_style_pad_all(diag_card, 8, 0);

    diag_label_ = lv_label_create(diag_card);
    lv_obj_set_width(diag_label_, LV_PCT(100));
    lv_obj_set_style_text_color(diag_label_, lv_color_hex(0xCBD5E1), 0);

    lv_obj_t* btn_row = lv_obj_create(settings_panel_);
    lv_obj_set_width(btn_row, LV_PCT(100));
    lv_obj_set_height(btn_row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(btn_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn_row, 0, 0);
    lv_obj_set_style_pad_all(btn_row, 0, 0);
    lv_obj_set_style_pad_column(btn_row, 8, 0);
    lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);

    lv_obj_t* reset_btn = lv_button_create(btn_row);
    lv_obj_set_height(reset_btn, 38);
    lv_obj_set_flex_grow(reset_btn, 1);
    lv_obj_set_style_bg_color(reset_btn, lv_color_hex(0xB45309), 0);
    lv_obj_add_event_cb(reset_btn, &TouchUi::OnResetWifiClickStatic, LV_EVENT_CLICKED, this);
    reset_btn_label_ = lv_label_create(reset_btn);
    lv_label_set_text(reset_btn_label_, "Reset Wi-Fi");
    lv_obj_center(reset_btn_label_);

    lv_obj_t* reboot_btn = lv_button_create(btn_row);
    lv_obj_set_height(reboot_btn, 38);
    lv_obj_set_flex_grow(reboot_btn, 1);
    lv_obj_set_style_bg_color(reboot_btn, lv_color_hex(0x991B1B), 0);
    lv_obj_add_event_cb(reboot_btn, &TouchUi::OnRebootClickStatic, LV_EVENT_CLICKED, this);
    reboot_btn_label_ = lv_label_create(reboot_btn);
    lv_label_set_text(reboot_btn_label_, "Reboot");
    lv_obj_center(reboot_btn_label_);

    reset_arm_until_ms_ = 0;
    reboot_arm_until_ms_ = 0;
    RefreshSettingsPanel();
}

void TouchUi::DestroySettingsPanel() {
    if (settings_panel_ != nullptr) {
        lv_obj_delete(settings_panel_);
        settings_panel_ = nullptr;
        volume_value_label_ = nullptr;
        brightness_value_label_ = nullptr;
        diag_label_ = nullptr;
        reset_btn_label_ = nullptr;
        reboot_btn_label_ = nullptr;
    }
    reset_arm_until_ms_ = 0;
    reboot_arm_until_ms_ = 0;
}

void TouchUi::UpdateTabButtonStyles() {
    for (int i = 0; i < 4; ++i) {
        if (tab_btns_[i] == nullptr) {
            continue;
        }
        bool selected = (i == active_tab_);
        lv_obj_set_style_bg_color(tab_btns_[i],
                                  selected ? lv_color_hex(0x2563EB) : lv_color_hex(0x232B3A), 0);
        lv_obj_t* lbl = lv_obj_get_child(tab_btns_[i], 0);
        if (lbl != nullptr) {
            lv_obj_set_style_text_color(lbl, selected ? lv_color_white() : lv_color_hex(0x94A3B8), 0);
        }
    }
}

void TouchUi::SelectTab(int tab) {
    if (tab < 0 || tab > 3 || tab == active_tab_) {
        return;
    }

    if (active_tab_ == 3) {
        DestroySettingsPanel();
    }

    active_tab_ = tab;
    UpdateTabButtonStyles();

    if (voice_container_ != nullptr) {
        if (tab == 0) {
            lv_obj_clear_flag(voice_container_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(voice_container_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (voice_bar_ != nullptr) {
        if (tab == 0) {
            lv_obj_clear_flag(voice_bar_, LV_OBJ_FLAG_HIDDEN);
            RefreshVoiceBar();
        } else {
            lv_obj_add_flag(voice_bar_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (floor_panel_ != nullptr) {
        if (tab == 1 || tab == 2) {
            active_floor_ = tab - 1;
            lv_obj_clear_flag(floor_panel_, LV_OBJ_FLAG_HIDDEN);
            RefreshFloorPanel();
        } else {
            lv_obj_add_flag(floor_panel_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (tab == 3) {
        CreateSettingsPanel();
    }
}

void TouchUi::RefreshVoiceBar() {
    if (auto_btn_ == nullptr || auto_btn_label_ == nullptr || active_tab_ != 0) {
        return;
    }

    DeviceState state = Application::GetInstance().GetDeviceState();
    const char* text = "Auto Talk";
    uint32_t color = 0x2563EB;  // Blue
    switch (state) {
        case kDeviceStateConnecting:
            text = "Connect...";
            color = 0xD97706;  // Amber
            break;
        case kDeviceStateListening:
            text = "Stop";
            color = 0x15803D;  // Green
            break;
        case kDeviceStateSpeaking:
            text = "Interrupt";
            color = 0xB91C1C;  // Red
            break;
        default:
            break;
    }
    lv_label_set_text(auto_btn_label_, text);
    lv_obj_set_style_bg_color(auto_btn_, lv_color_hex(color), 0);
}

void TouchUi::RefreshFloorPanel() {
    if (floor_panel_ == nullptr || (active_tab_ != 1 && active_tab_ != 2)) {
        return;
    }

    int64_t now_ms = esp_timer_get_time() / 1000LL;
    HouseStateSnapshot snap = HouseState::GetInstance().GetSnapshot(now_ms);
    const FloorState& f = snap.floors[active_floor_];

    lv_label_set_text_fmt(floor_title_label_, "Floor %d", active_floor_ + 1);
    lv_label_set_text(floor_status_label_, f.online ? "Online" : "Offline");
    lv_obj_set_style_bg_color(floor_status_pill_,
                              f.online ? lv_color_hex(0x15803D) : lv_color_hex(0x4B5563), 0);

    char t_buf[16];
    char h_buf[16];
    if (std::isnan(f.temperature)) {
        std::snprintf(t_buf, sizeof(t_buf), "--.-");
    } else {
        std::snprintf(t_buf, sizeof(t_buf), "%.1f", f.temperature);
    }
    if (std::isnan(f.humidity)) {
        std::snprintf(h_buf, sizeof(h_buf), "--.-");
    } else {
        std::snprintf(h_buf, sizeof(h_buf), "%.1f", f.humidity);
    }
    lv_label_set_text_fmt(floor_telemetry_label_, "T: %s C   H: %s %%", t_buf, h_buf);

    updating_ui_ = true;
    for (int i = 0; i < HouseState::kActuatorCount; ++i) {
        lv_label_set_text(row_labels_[i], kFloorActuatorNames[active_floor_][i]);
        if (f.actuators[i]) {
            lv_obj_add_state(row_switches_[i], LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(row_switches_[i], LV_STATE_CHECKED);
        }
    }
    updating_ui_ = false;
}

void TouchUi::RefreshSettingsPanel() {
    if (settings_panel_ == nullptr || active_tab_ != 3) {
        return;
    }

    int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (reset_arm_until_ms_ > 0 && now_ms > reset_arm_until_ms_) {
        reset_arm_until_ms_ = 0;
        if (reset_btn_label_ != nullptr) {
            lv_label_set_text(reset_btn_label_, "Reset Wi-Fi");
        }
    }
    if (reboot_arm_until_ms_ > 0 && now_ms > reboot_arm_until_ms_) {
        reboot_arm_until_ms_ = 0;
        if (reboot_btn_label_ != nullptr) {
            lv_label_set_text(reboot_btn_label_, "Reboot");
        }
    }

    uint8_t ch = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    esp_wifi_get_channel(&ch, &second);

    std::string ip = WifiStation::GetInstance().GetIpAddress();
    if (ip.empty()) {
        ip = "0.0.0.0";
    }

    uint32_t sram_kb = static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    EspNowStats stats = EspNowCoordinator::GetInstance().GetStats();

    char buf[160];
    std::snprintf(buf, sizeof(buf),
                  "IP: %s  Ch: %u\nSRAM: %lu KB free\nESP-NOW: %s (RX:%lu TX:%lu)",
                  ip.c_str(), static_cast<unsigned>(ch),
                  static_cast<unsigned long>(sram_kb),
                  stats.ready ? "OK" : "OFF",
                  static_cast<unsigned long>(stats.rx_count),
                  static_cast<unsigned long>(stats.tx_ok));
    lv_label_set_text(diag_label_, buf);
}

void TouchUi::OnTabClickStatic(lv_event_t* e) {
    int tab = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    GetInstance().SelectTab(tab);
}

void TouchUi::OnAutoVoiceClickStatic(lv_event_t* e) {
    (void)e;
    Application::GetInstance().Schedule([]() {
        Application::GetInstance().ToggleChatState();
    });
}

void TouchUi::OnPttPressStatic(lv_event_t* e) {
    (void)e;
    if (auto* ptt = GetInstance().ptt_btn_) {
        lv_obj_set_style_bg_color(ptt, lv_color_hex(0x15803D), 0);
    }
    Application::GetInstance().Schedule([]() {
        Application::GetInstance().StartListening();
    });
}

void TouchUi::OnPttReleaseStatic(lv_event_t* e) {
    (void)e;
    if (auto* ptt = GetInstance().ptt_btn_) {
        lv_obj_set_style_bg_color(ptt, lv_color_hex(0x334155), 0);
    }
    Application::GetInstance().Schedule([]() {
        Application::GetInstance().StopListening();
    });
}

void TouchUi::OnSwitchChangedStatic(lv_event_t* e) {
    auto& self = GetInstance();
    if (self.updating_ui_) {
        return;
    }
    int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    lv_obj_t* sw = static_cast<lv_obj_t*>(lv_event_get_target(e));
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    int floor = self.active_floor_;

    HouseState::GetInstance().SetActuatorLocal(floor, idx, on);
    Application::GetInstance().Schedule([floor, idx, on]() {
        EspNowCoordinator::GetInstance().SetActuator(floor, idx, on);
    });
}

void TouchUi::OnVolumeChangedStatic(lv_event_t* e) {
    auto* self = static_cast<TouchUi*>(lv_event_get_user_data(e));
    lv_obj_t* slider = static_cast<lv_obj_t*>(lv_event_get_target(e));
    int vol = lv_slider_get_value(slider);
    if (self->volume_value_label_ != nullptr) {
        lv_label_set_text_fmt(self->volume_value_label_, "Volume: %d%%", vol);
    }
    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        codec->SetOutputVolume(vol);
    }
}

void TouchUi::OnBrightnessChangedStatic(lv_event_t* e) {
    auto* self = static_cast<TouchUi*>(lv_event_get_user_data(e));
    lv_obj_t* slider = static_cast<lv_obj_t*>(lv_event_get_target(e));
    int bri = lv_slider_get_value(slider);
    if (self->brightness_value_label_ != nullptr) {
        lv_label_set_text_fmt(self->brightness_value_label_, "Backlight: %d%%", bri);
    }
    if (auto* bl = Board::GetInstance().GetBacklight()) {
        bl->SetBrightness(static_cast<uint8_t>(bri), true);
    }
}

void TouchUi::OnResetWifiClickStatic(lv_event_t* e) {
    auto* self = static_cast<TouchUi*>(lv_event_get_user_data(e));
    int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (self->reset_arm_until_ms_ > now_ms) {
        self->reset_arm_until_ms_ = 0;
        if (self->on_reset_wifi_) {
            auto cb = self->on_reset_wifi_;
            Application::GetInstance().Schedule([cb]() { cb(); });
        }
        return;
    }
    self->reset_arm_until_ms_ = now_ms + kConfirmArmWindowMs;
    if (self->reset_btn_label_ != nullptr) {
        lv_label_set_text(self->reset_btn_label_, "Tap Again!");
    }
}

void TouchUi::OnRebootClickStatic(lv_event_t* e) {
    auto* self = static_cast<TouchUi*>(lv_event_get_user_data(e));
    int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (self->reboot_arm_until_ms_ > now_ms) {
        esp_restart();
        return;
    }
    self->reboot_arm_until_ms_ = now_ms + kConfirmArmWindowMs;
    if (self->reboot_btn_label_ != nullptr) {
        lv_label_set_text(self->reboot_btn_label_, "Tap Again!");
    }
}

void TouchUi::OnRefreshTimerStatic(lv_timer_t* timer) {
    auto* self = static_cast<TouchUi*>(lv_timer_get_user_data(timer));
    if (self == nullptr) {
        return;
    }
    if (self->active_tab_ == 0) {
        self->RefreshVoiceBar();
    } else if (self->active_tab_ == 1 || self->active_tab_ == 2) {
        self->RefreshFloorPanel();
    } else if (self->active_tab_ == 3) {
        self->RefreshSettingsPanel();
    }
}
