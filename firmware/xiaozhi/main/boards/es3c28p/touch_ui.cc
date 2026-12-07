#include "touch_ui.h"
#include "application.h"
#include "audio_codec.h"
#include "backlight.h"
#include "board.h"
#include "config.h"
#include "gateway_client.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <wifi_station.h>

#include <cstdio>
#include <string>

namespace {

constexpr const char* TAG = "TouchUi";
constexpr int kTabBarHeight = 36;
constexpr int kVoiceBarHeight = 44;
constexpr int64_t kConfirmArmWindowMs = 4000;

const char* const kTabLabels[3] = {"Voice", LV_SYMBOL_HOME " Home", LV_SYMBOL_SETTINGS " Set"};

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
    UpdateTabButtonStyles();
    RefreshVoiceBar();

    refresh_timer_ = lv_timer_create(&TouchUi::OnRefreshTimerStatic, 500, this);
    lvgl_port_unlock();

    ESP_LOGI(TAG, "TouchUi initialized (3-tab standalone mode)");
}

void TouchUi::BuildTabBar(lv_obj_t* screen) {
    tab_bar_ = lv_obj_create(screen);
    lv_obj_set_pos(tab_bar_, 0, 0);
    lv_obj_set_size(tab_bar_, DISPLAY_WIDTH, kTabBarHeight);
    lv_obj_set_scrollbar_mode(tab_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_radius(tab_bar_, 0, 0);
    lv_obj_set_style_border_width(tab_bar_, 0, 0);
    lv_obj_set_style_pad_all(tab_bar_, 2, 0);
    lv_obj_set_style_pad_column(tab_bar_, 4, 0);
    lv_obj_set_style_bg_color(tab_bar_, lv_color_hex(0x141820), 0);
    lv_obj_set_flex_flow(tab_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(tab_bar_, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    for (int i = 0; i < kTabCount; ++i) {
        lv_obj_t* btn = lv_button_create(tab_bar_);
        lv_obj_set_height(btn, kTabBarHeight - 6);
        lv_obj_set_flex_grow(btn, 1);
        lv_obj_set_style_radius(btn, 6, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 0, 0);
        lv_obj_add_event_cb(btn, &TouchUi::OnTabClickStatic, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(static_cast<intptr_t>(i)));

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

void TouchUi::CreateHomePanel() {
    if (home_panel_ != nullptr) {
        return;
    }

    home_panel_ = lv_obj_create(screen_);
    lv_obj_set_pos(home_panel_, 0, kTabBarHeight);
    lv_obj_set_size(home_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT - kTabBarHeight);
    lv_obj_set_scrollbar_mode(home_panel_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_radius(home_panel_, 0, 0);
    lv_obj_set_style_border_width(home_panel_, 0, 0);
    lv_obj_set_style_pad_all(home_panel_, 6, 0);
    lv_obj_set_style_pad_row(home_panel_, 6, 0);
    lv_obj_set_style_bg_color(home_panel_, lv_color_hex(0x0F131A), 0);
    lv_obj_set_style_text_font(home_panel_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(home_panel_, lv_color_white(), 0);
    lv_obj_set_flex_flow(home_panel_, LV_FLEX_FLOW_COLUMN);

    // Top roof/header bar
    lv_obj_t* hdr = lv_obj_create(home_panel_);
    lv_obj_set_width(hdr, LV_PCT(100));
    lv_obj_set_height(hdr, 26);
    lv_obj_set_scrollbar_mode(hdr, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_pad_all(hdr, 0, 0);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t* title_lbl = lv_label_create(hdr);
    lv_label_set_text(title_lbl, "2D Smart Home");
    lv_obj_set_style_text_color(title_lbl, lv_color_hex(0xE2E8F0), 0);

    home_gw_badge_ = lv_label_create(hdr);
    lv_label_set_text(home_gw_badge_, "GW ...");
    lv_obj_set_style_bg_opa(home_gw_badge_, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(home_gw_badge_, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(home_gw_badge_, 4, 0);
    lv_obj_set_style_pad_hor(home_gw_badge_, 6, 0);
    lv_obj_set_style_pad_ver(home_gw_badge_, 2, 0);

    // Side-by-side 2D floorplan
    lv_obj_t* plan = lv_obj_create(home_panel_);
    lv_obj_set_width(plan, LV_PCT(100));
    lv_obj_set_flex_grow(plan, 1);
    lv_obj_set_scrollbar_mode(plan, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_opa(plan, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(plan, 0, 0);
    lv_obj_set_style_pad_all(plan, 0, 0);
    lv_obj_set_style_pad_column(plan, 6, 0);
    lv_obj_set_flex_flow(plan, LV_FLEX_FLOW_ROW);

    const char* room_names[2] = {"Living", "Bedroom"};
    for (int i = 0; i < 2; ++i) {
        RoomWidgets& rw = room_widgets_[i];
        rw.card = lv_obj_create(plan);
        lv_obj_set_height(rw.card, LV_PCT(100));
        lv_obj_set_flex_grow(rw.card, 1);
        lv_obj_set_scrollbar_mode(rw.card, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_radius(rw.card, 8, 0);
        lv_obj_set_style_border_width(rw.card, 2, 0);
        lv_obj_set_style_border_color(rw.card, lv_color_hex(0x283244), 0);
        lv_obj_set_style_bg_color(rw.card, lv_color_hex(0x161D29), 0);
        lv_obj_set_style_pad_all(rw.card, 6, 0);
        lv_obj_set_style_pad_row(rw.card, 6, 0);
        lv_obj_set_flex_flow(rw.card, LV_FLEX_FLOW_COLUMN);

        lv_obj_t* r_hdr = lv_obj_create(rw.card);
        lv_obj_set_width(r_hdr, LV_PCT(100));
        lv_obj_set_height(r_hdr, 20);
        lv_obj_set_scrollbar_mode(r_hdr, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_bg_opa(r_hdr, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(r_hdr, 0, 0);
        lv_obj_set_style_pad_all(r_hdr, 0, 0);
        lv_obj_set_flex_flow(r_hdr, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(r_hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        lv_obj_t* r_title = lv_label_create(r_hdr);
        lv_label_set_text(r_title, room_names[i]);
        lv_obj_set_style_text_color(r_title, lv_color_white(), 0);

        rw.online_dot = lv_obj_create(r_hdr);
        lv_obj_set_size(rw.online_dot, 8, 8);
        lv_obj_set_style_radius(rw.online_dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(rw.online_dot, 0, 0);
        lv_obj_set_style_bg_color(rw.online_dot, lv_color_hex(0x64748B), 0);

        lv_obj_t* sns_box = lv_obj_create(rw.card);
        lv_obj_set_width(sns_box, LV_PCT(100));
        lv_obj_set_height(sns_box, 52);
        lv_obj_set_scrollbar_mode(sns_box, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_radius(sns_box, 6, 0);
        lv_obj_set_style_border_width(sns_box, 1, 0);
        lv_obj_set_style_border_color(sns_box, lv_color_hex(0x283244), 0);
        lv_obj_set_style_bg_color(sns_box, lv_color_hex(0x0F1520), 0);
        lv_obj_set_style_pad_all(sns_box, 4, 0);

        rw.sensor_lbl = lv_label_create(sns_box);
        lv_obj_set_width(rw.sensor_lbl, LV_PCT(100));
        lv_label_set_text(rw.sensor_lbl, "--.-C\n--%");
        lv_obj_set_style_text_color(rw.sensor_lbl, lv_color_hex(0xCBD5E1), 0);

        // Encode (room_idx << 8) | relay_num in user_data: room 0 -> floor1, room 1 -> floor2
        intptr_t light_tag = (i << 8) | 1;
        rw.light_btn = lv_button_create(rw.card);
        lv_obj_set_width(rw.light_btn, LV_PCT(100));
        lv_obj_set_flex_grow(rw.light_btn, 1);
        lv_obj_set_style_radius(rw.light_btn, 8, 0);
        lv_obj_set_style_shadow_width(rw.light_btn, 0, 0);
        lv_obj_set_style_bg_color(rw.light_btn, lv_color_hex(0x232B3A), 0);
        lv_obj_add_event_cb(rw.light_btn, &TouchUi::OnRoomControlClickStatic, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(light_tag));
        rw.light_lbl = lv_label_create(rw.light_btn);
        lv_label_set_text(rw.light_lbl, LV_SYMBOL_CHARGE " Light\nOFF");
        lv_obj_set_style_text_align(rw.light_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(rw.light_lbl);

        intptr_t fan_tag = (i << 8) | 2;
        rw.fan_btn = lv_button_create(rw.card);
        lv_obj_set_width(rw.fan_btn, LV_PCT(100));
        lv_obj_set_flex_grow(rw.fan_btn, 1);
        lv_obj_set_style_radius(rw.fan_btn, 8, 0);
        lv_obj_set_style_shadow_width(rw.fan_btn, 0, 0);
        lv_obj_set_style_bg_color(rw.fan_btn, lv_color_hex(0x232B3A), 0);
        lv_obj_add_event_cb(rw.fan_btn, &TouchUi::OnRoomControlClickStatic, LV_EVENT_CLICKED,
                            reinterpret_cast<void*>(fan_tag));
        rw.fan_lbl = lv_label_create(rw.fan_btn);
        lv_label_set_text(rw.fan_lbl, LV_SYMBOL_REFRESH " Fan\nOFF");
        lv_obj_set_style_text_align(rw.fan_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(rw.fan_lbl);
    }

    home_status_lbl_ = lv_label_create(home_panel_);
    lv_obj_set_width(home_status_lbl_, LV_PCT(100));
    lv_label_set_text(home_status_lbl_, "Tap Light or Fan to control");
    lv_obj_set_style_text_color(home_status_lbl_, lv_color_hex(0x94A3B8), 0);

    RefreshHomePanel();
}

void TouchUi::DestroyHomePanel() {
    if (home_panel_ != nullptr) {
        lv_obj_delete(home_panel_);
        home_panel_ = nullptr;
        home_gw_badge_ = nullptr;
        home_status_lbl_ = nullptr;
        for (int i = 0; i < 2; ++i) {
            room_widgets_[i] = {};
        }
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

    vol_slider_ = lv_slider_create(settings_panel_);
    lv_obj_set_width(vol_slider_, LV_PCT(100));
    lv_slider_set_range(vol_slider_, 0, 100);
    lv_slider_set_value(vol_slider_, cur_vol, LV_ANIM_OFF);
    lv_obj_add_event_cb(vol_slider_, &TouchUi::OnVolumeChangedStatic, LV_EVENT_VALUE_CHANGED, this);

    brightness_value_label_ = lv_label_create(settings_panel_);
    lv_label_set_text_fmt(brightness_value_label_, "Backlight: %d%%", cur_bri);

    bri_slider_ = lv_slider_create(settings_panel_);
    lv_obj_set_width(bri_slider_, LV_PCT(100));
    lv_slider_set_range(bri_slider_, 5, 100);
    lv_slider_set_value(bri_slider_, cur_bri, LV_ANIM_OFF);
    lv_obj_add_event_cb(bri_slider_, &TouchUi::OnBrightnessChangedStatic, LV_EVENT_VALUE_CHANGED, this);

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
        vol_slider_ = nullptr;
        bri_slider_ = nullptr;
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
    for (int i = 0; i < kTabCount; ++i) {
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
    if (tab < 0 || tab >= kTabCount || tab == active_tab_) {
        return;
    }

    if (active_tab_ == 1) {
        DestroyHomePanel();
    } else if (active_tab_ == 2) {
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

    if (tab == 1) {
        CreateHomePanel();
    } else if (tab == 2) {
        CreateSettingsPanel();
    }
}

void TouchUi::RefreshVoiceBar() {
    if (auto_btn_ == nullptr || auto_btn_label_ == nullptr || active_tab_ != 0) {
        return;
    }

    DeviceState state = Application::GetInstance().GetDeviceState();
    const char* text = "Auto Talk";
    uint32_t color = 0x2563EB;
    switch (state) {
        case kDeviceStateConnecting:
            text = "Connect...";
            color = 0xD97706;
            break;
        case kDeviceStateListening:
            text = "Stop";
            color = 0x15803D;
            break;
        case kDeviceStateSpeaking:
            text = "Interrupt";
            color = 0xB91C1C;
            break;
        default:
            break;
    }
    lv_label_set_text(auto_btn_label_, text);
    lv_obj_set_style_bg_color(auto_btn_, lv_color_hex(color), 0);
}

void TouchUi::RefreshHomePanel() {
    if (home_panel_ == nullptr || active_tab_ != 1) {
        return;
    }

    HomeSnapshot snap = GatewayClient::GetInstance().GetSnapshot();
    if (home_gw_badge_ != nullptr) {
        lv_label_set_text(home_gw_badge_, snap.gateway_online ? "GW Online" : "GW Offline");
        lv_obj_set_style_bg_color(home_gw_badge_,
                                  lv_color_hex(snap.gateway_online ? 0x15803D : 0x991B1B), 0);
    }

    const HomeRoomState* rooms[2] = {&snap.floor1, &snap.floor2};
    for (int i = 0; i < 2; ++i) {
        const HomeRoomState& r = *rooms[i];
        RoomWidgets& rw = room_widgets_[i];
        if (rw.card == nullptr) {
            continue;
        }
        lv_obj_set_style_border_color(rw.card, lv_color_hex(r.light_on ? 0xF59E0B : 0x283244), 0);
        lv_obj_set_style_bg_color(rw.card, lv_color_hex(r.light_on ? 0x262112 : 0x161D29), 0);
        if (rw.online_dot != nullptr) {
            lv_obj_set_style_bg_color(rw.online_dot,
                                      lv_color_hex(r.online ? 0x22C55E : 0xEF4444), 0);
        }
        if (rw.sensor_lbl != nullptr) {
            char tbuf[16] = "--.-C";
            char hbuf[16] = "--%";
            char lbuf[20] = "";
            if (r.has_temp) {
                std::snprintf(tbuf, sizeof(tbuf), "%.1fC", r.temperature);
            }
            if (r.has_hum) {
                std::snprintf(hbuf, sizeof(hbuf), "%.0f%%", r.humidity);
            }
            if (r.has_lux) {
                std::snprintf(lbuf, sizeof(lbuf), "\n%.0f lx", r.illuminance);
            }
            char sbuf[64];
            std::snprintf(sbuf, sizeof(sbuf), "%s %s%s", tbuf, hbuf, lbuf);
            lv_label_set_text(rw.sensor_lbl, sbuf);
        }
        if (rw.light_btn != nullptr && rw.light_lbl != nullptr) {
            lv_obj_set_style_bg_color(rw.light_btn,
                                      lv_color_hex(r.light_on ? 0xD97706 : 0x232B3A), 0);
            lv_label_set_text(rw.light_lbl, r.light_on ? LV_SYMBOL_CHARGE " Light\nON" : LV_SYMBOL_CHARGE " Light\nOFF");
        }
        if (rw.fan_btn != nullptr && rw.fan_lbl != nullptr) {
            lv_obj_set_style_bg_color(rw.fan_btn,
                                      lv_color_hex(r.fan_on ? 0x0284C7 : 0x232B3A), 0);
            lv_label_set_text(rw.fan_lbl, r.fan_on ? LV_SYMBOL_REFRESH " Fan\nON" : LV_SYMBOL_REFRESH " Fan\nOFF");
        }
    }

    if (home_status_lbl_ != nullptr) {
        if (!snap.gateway_online) {
            lv_label_set_text(home_status_lbl_, "Waiting for Gateway :8090...");
        } else if (snap.coreiot_connected) {
            lv_label_set_text(home_status_lbl_, "CoreIOT synced | Tap to toggle");
        } else {
            lv_label_set_text(home_status_lbl_, "LAN mode | Tap to toggle");
        }
    }
}

void TouchUi::RefreshSettingsPanel() {
    if (settings_panel_ == nullptr || active_tab_ != 2) {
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

    auto& board = Board::GetInstance();
    if (vol_slider_ != nullptr && !lv_obj_has_state(vol_slider_, LV_STATE_PRESSED)) {
        if (auto* codec = board.GetAudioCodec()) {
            int cur_vol = codec->output_volume();
            if (lv_slider_get_value(vol_slider_) != cur_vol) {
                lv_slider_set_value(vol_slider_, cur_vol, LV_ANIM_OFF);
            }
            if (volume_value_label_ != nullptr) {
                lv_label_set_text_fmt(volume_value_label_, "Volume: %d%%", cur_vol);
            }
        }
    }
    if (bri_slider_ != nullptr && !lv_obj_has_state(bri_slider_, LV_STATE_PRESSED)) {
        if (auto* bl = board.GetBacklight()) {
            int cur_bri = bl->brightness();
            if (cur_bri < 5) {
                cur_bri = 5;
            }
            if (lv_slider_get_value(bri_slider_) != cur_bri) {
                lv_slider_set_value(bri_slider_, cur_bri, LV_ANIM_OFF);
            }
            if (brightness_value_label_ != nullptr) {
                lv_label_set_text_fmt(brightness_value_label_, "Backlight: %d%%", cur_bri);
            }
        }
    }

    uint8_t ch = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    esp_wifi_get_channel(&ch, &second);

    int rssi = 0;
    wifi_ap_record_t ap_info = {};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
    }

    std::string ip = WifiStation::GetInstance().GetIpAddress();
    if (ip.empty()) {
        ip = "0.0.0.0";
    }

    uint32_t sram_kb = static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    uint32_t psram_kb = static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    uint32_t uptime_s = static_cast<uint32_t>(now_ms / 1000LL);

    char buf[160];
    std::snprintf(buf, sizeof(buf),
                  "IP: %s\nWi-Fi: Ch %u (%d dBm)\nSRAM: %lu KB | PSRAM: %lu KB\nUptime: %lu s",
                  ip.c_str(), static_cast<unsigned>(ch), rssi,
                  static_cast<unsigned long>(sram_kb),
                  static_cast<unsigned long>(psram_kb),
                  static_cast<unsigned long>(uptime_s));
    lv_label_set_text(diag_label_, buf);
}

void TouchUi::OnTabClickStatic(lv_event_t* e) {
    int tab = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    GetInstance().SelectTab(tab);
}

void TouchUi::OnRoomControlClickStatic(lv_event_t* e) {
    intptr_t tag = reinterpret_cast<intptr_t>(lv_event_get_user_data(e));
    int room_idx = static_cast<int>((tag >> 8) & 0xFF);
    int relay = static_cast<int>(tag & 0xFF);
    const char* topic = (room_idx == 0) ? "floor1" : "floor2";

    HomeSnapshot snap = GatewayClient::GetInstance().GetSnapshot();
    const HomeRoomState& room = (room_idx == 0) ? snap.floor1 : snap.floor2;
    bool cur = (relay == 1) ? room.light_on : room.fan_on;

    GatewayClient::GetInstance().ControlRelayAsync(topic, relay, !cur);
    GetInstance().RefreshHomePanel();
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
    } else if (self->active_tab_ == 1) {
        self->RefreshHomePanel();
    } else if (self->active_tab_ == 2) {
        self->RefreshSettingsPanel();
    }
}
