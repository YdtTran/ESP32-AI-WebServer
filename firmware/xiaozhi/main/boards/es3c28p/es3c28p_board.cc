#include "wifi_board.h"
#include "codecs/es8311_audio_codec.h"
#include "display/lcd_display.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "espnow_coordinator.h"
#include "house_state.h"
#include "led/single_led.h"
#include "local_web_server.h"
#include "mcp_server.h"
#include "touch_ui.h"

#include <cJSON.h>
#include <wifi_station.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <driver/i2c_master.h>
#include <driver/spi_master.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_ili9341.h>
#include <esp_lcd_touch_ft5x06.h>
#include <esp_lvgl_port.h>

#include <cmath>

#define TAG "Es3c28pBoard"

LV_FONT_DECLARE(font_puhui_20_4);
LV_FONT_DECLARE(font_awesome_20_4);

class Es3c28pBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t codec_i2c_bus_;
    Button boot_button_;
    Display* display_;

    void InitializeCodecI2c() {
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &codec_i2c_bus_));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_SPI_MOSI_PIN;
        buscfg.miso_io_num = DISPLAY_SPI_MISO_PIN;
        buscfg.sclk_io_num = DISPLAY_SPI_SCLK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeLcdDisplay() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_SPI_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_SPI_DC_PIN;
        io_config.spi_mode = DISPLAY_SPI_MODE;
        io_config.pclk_hz = DISPLAY_SPI_SCLK_HZ;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_SPI_RESET_PIN;
        panel_config.rgb_ele_order = DISPLAY_RGB_ORDER;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel));

        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR));
        ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y));
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));

        display_ = new SpiLcdDisplay(panel_io, panel,
                                     DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                     DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
                                     DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY,
                                     {
                                         .text_font = &font_puhui_20_4,
                                         .icon_font = &font_awesome_20_4,
                                         .emoji_font = font_emoji_64_init(),
                                     });
    }

    void InitializeTouch() {
        esp_lcd_touch_handle_t tp = nullptr;
        esp_lcd_touch_config_t tp_cfg = {
            .x_max = DISPLAY_WIDTH,
            .y_max = DISPLAY_HEIGHT,
            .rst_gpio_num = TOUCH_RST_PIN,
            .int_gpio_num = TOUCH_INT_PIN,
            .levels = {
                .reset = 0,
                .interrupt = 0,
            },
            .flags = {
                .swap_xy = DISPLAY_SWAP_XY,
                // FT6336 native X axis already matches the mirrored ILI9341 panel.
                .mirror_x = false,
                .mirror_y = DISPLAY_MIRROR_Y,
            },
        };

        esp_lcd_panel_io_handle_t tp_io_handle = nullptr;
        esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
        tp_io_config.dev_addr = TOUCH_I2C_ADDR;
        tp_io_config.scl_speed_hz = 400000;

        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(codec_i2c_bus_, &tp_io_config, &tp_io_handle));
        ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_ft5x06(tp_io_handle, &tp_cfg, &tp));

        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = lv_display_get_default(),
            .handle = tp,
        };
        lv_indev_t* indev = lvgl_port_add_touch(&touch_cfg);
        if (indev != nullptr) {
            lv_indev_add_event_cb(indev, [](lv_event_t* e) {
                lv_indev_t* dev = static_cast<lv_indev_t*>(lv_event_get_target(e));
                lv_point_t pt = {};
                lv_indev_get_point(dev, &pt);
                ESP_LOGI(TAG, "Touch pressed: x=%d y=%d", static_cast<int>(pt.x), static_cast<int>(pt.y));
            }, LV_EVENT_PRESSED, nullptr);
        }
    }

    void InitializeTools() {
        auto& mcp = McpServer::GetInstance();

        mcp.AddTool(
            "smart_home.get_state",
            "Get current temperature, humidity, online status, and light/fan states for Floor 1 and Floor 2.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                int64_t now_ms = esp_timer_get_time() / 1000LL;
                HouseStateSnapshot snap = HouseState::GetInstance().GetSnapshot(now_ms);
                cJSON* root = cJSON_CreateObject();
                cJSON* floors = cJSON_AddArrayToObject(root, "floors");
                for (int i = 0; i < HouseState::kFloorCount; ++i) {
                    const FloorState& f = snap.floors[i];
                    cJSON* obj = cJSON_CreateObject();
                    cJSON_AddNumberToObject(obj, "floor", i + 1);
                    cJSON_AddBoolToObject(obj, "online", f.online);
                    if (!std::isnan(f.temperature)) {
                        cJSON_AddNumberToObject(obj, "temperature", std::round(f.temperature * 10.0) / 10.0);
                    }
                    if (!std::isnan(f.humidity)) {
                        cJSON_AddNumberToObject(obj, "humidity", std::round(f.humidity * 10.0) / 10.0);
                    }
                    cJSON_AddBoolToObject(obj, "power1", f.actuators[0]);
                    cJSON_AddBoolToObject(obj, "power2", f.actuators[1]);
                    cJSON_AddBoolToObject(obj, "power3", f.actuators[2]);
                    cJSON_AddItemToArray(floors, obj);
                }
                char* raw = cJSON_PrintUnformatted(root);
                cJSON_Delete(root);
                std::string out = raw ? raw : "{}";
                if (raw) {
                    cJSON_free(raw);
                }
                return out;
            });

        mcp.AddTool(
            "smart_home.set_device",
            "Control a smart home device over ESP-NOW. "
            "floor: 1 (Floor 1: 1=porch light, 2=living room lamp, 3=living room fan) or "
            "2 (Floor 2: 1=master light, 2=bedroom 2 light, 3=bedroom 2 fan); device: 1..3; state: true/false.",
            PropertyList({
                Property("floor", kPropertyTypeInteger, 1, 2),
                Property("device", kPropertyTypeInteger, 1, 3),
                Property("state", kPropertyTypeBoolean),
            }),
            [](const PropertyList& props) -> ReturnValue {
                int floor = props["floor"].value<int>();
                int device = props["device"].value<int>();
                bool state = props["state"].value<bool>();
                bool sent = EspNowCoordinator::GetInstance().SetActuator(floor - 1, device - 1, state);

                cJSON* root = cJSON_CreateObject();
                cJSON_AddBoolToObject(root, "ok", true);
                cJSON_AddBoolToObject(root, "sent", sent);
                cJSON_AddNumberToObject(root, "floor", floor);
                cJSON_AddNumberToObject(root, "device", device);
                cJSON_AddBoolToObject(root, "state", state);
                char* raw = cJSON_PrintUnformatted(root);
                cJSON_Delete(root);
                std::string out = raw ? raw : "{\"ok\":true}";
                if (raw) {
                    cJSON_free(raw);
                }
                return out;
            });
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting && !WifiStation::GetInstance().IsConnected()) {
                ResetWifiConfiguration();
            }
            app.ToggleChatState();
        });
    }

public:
    Es3c28pBoard() : boot_button_(BOOT_BUTTON_GPIO) {
        InitializeCodecI2c();
        InitializeSpi();
        InitializeLcdDisplay();
        InitializeTouch();
        TouchUi::GetInstance().Init([this]() { ResetWifiConfiguration(); });
        InitializeTools();
        InitializeButtons();
        GetBacklight()->RestoreBrightness();
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    virtual AudioCodec* GetAudioCodec() override {
        // FM8002E audio amplifier enable (GPIO 1) on ES3C28P is active-low.
        static Es8311AudioCodec audio_codec(
            codec_i2c_bus_, I2C_NUM_0, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR, true, true);
        static bool gain_set = false;
        if (!gain_set) {
            audio_codec.SetInputGain(42.0f);
            gain_set = true;
        }
        return &audio_codec;
    }

    void SetPowerSaveMode(bool enabled) override {
        // Keep WIFI_PS_NONE so ESP-NOW RX and port-80 HTTP never sleep between beacons.
        (void)enabled;
        WifiBoard::SetPowerSaveMode(false);
    }

    void StartNetwork() override {
        WifiBoard::StartNetwork();
        if (!wifi_config_mode_) {
            WifiBoard::SetPowerSaveMode(false);
            EspNowCoordinator::GetInstance().Start();
            LocalWebServer::GetInstance().Start();
        }
    }
};

DECLARE_BOARD(Es3c28pBoard);
