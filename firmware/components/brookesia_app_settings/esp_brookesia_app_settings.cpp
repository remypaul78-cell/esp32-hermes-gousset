/*
 * SPDX-FileCopyrightText: 2025
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Settings app for the Waveshare ESP32-S3-Touch-AMOLED-1.75C board.
 *
 * Implements a tabbed LVGL UI on top of lv_scr_act() with five sections:
 *   - WiFi      (SSID, status, IP, button to join Livebox-3FFA)
 *   - Luminosite (backlight slider 0..100)
 *   - Volume    (speaker codec volume slider 0..100)
 *   - Batterie  (level, voltage, charging state from AXP2101)
 *   - A propos  (firmware version, board model, ESP-IDF, free RAM/PSRAM)
 *
 * A timer running at 1 Hz keeps the dynamic pages up to date, and the
 * `back()` callback simply calls `notifyCoreClosed()` so the phone core
 * tears the app down.
 */
#include <cstdio>
#include <cstring>
#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_system.h"
#include "esp_idf_version.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_chip_info.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "esp_lv_adapter.h"
#include "esp_codec_dev.h"
#include "bsp/esp-bsp.h"
#include "XPowersLib.h"

#include "lvgl.h"
#include "esp_brookesia.hpp"
#include "esp_brookesia_app_settings.hpp"

#include "enseigne2_power.h"   // AXP2101 helpers from main/

#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:Settings"
#include "esp_lib_utils.h"

#define APP_NAME                  "Settings"
#define APP_DEFAULT_SSID          "Livebox-3FFA"
#define APP_DEFAULT_PASS          "paulpoleon"
#define APP_VAN_SSID              "wifivan"
#define APP_VAN_PASS              "paulpoleon"
#define APP_REFRESH_TIMER_MS      1000
#define APP_CONTENT_W             400              // inner content width
#define APP_COLOR_BG              lv_color_hex(0x121212)
#define APP_COLOR_PANEL           lv_color_hex(0x1E1E1E)
#define APP_COLOR_ACCENT          lv_color_hex(0x4FC3F7)
#define APP_COLOR_TEXT            lv_color_hex(0xFFFFFF)
#define APP_COLOR_DIM             lv_color_hex(0x9CDCFE)
#define APP_COLOR_OK              lv_color_hex(0x66BB6A)
#define APP_COLOR_WARN            lv_color_hex(0xFFB74D)
#define APP_COLOR_ERR             lv_color_hex(0xEF5350)

using namespace esp_brookesia::systems;

namespace esp_brookesia::apps {

// ---------------------------------------------------------------------------
// Static UI handles — kept at file scope so the event callbacks can find them
// without having to look up the singleton every time.
// ---------------------------------------------------------------------------
static const char *TAG = "Settings";

static lv_obj_t *s_root            = nullptr;
static lv_obj_t *s_tabs            = nullptr;
static lv_obj_t *s_title_label     = nullptr;

// WiFi page
static lv_obj_t *s_wifi_ssid_lbl   = nullptr;
static lv_obj_t *s_wifi_status_lbl = nullptr;
static lv_obj_t *s_wifi_ip_lbl     = nullptr;
static lv_obj_t *s_wifi_rssi_lbl   = nullptr;
static lv_obj_t *s_wifi_btn        = nullptr;
static lv_obj_t *s_wifi_btn_lbl    = nullptr;
static lv_obj_t *s_wifi_van_btn    = nullptr;

// Brightness page
static lv_obj_t *s_bright_slider   = nullptr;
static lv_obj_t *s_bright_value_lbl = nullptr;

// Volume page
static lv_obj_t *s_vol_slider      = nullptr;
static lv_obj_t *s_vol_value_lbl   = nullptr;

// Battery page
static lv_obj_t *s_batt_pct_lbl    = nullptr;
static lv_obj_t *s_batt_bar        = nullptr;
static lv_obj_t *s_batt_volt_lbl   = nullptr;
static lv_obj_t *s_batt_state_lbl  = nullptr;
static lv_obj_t *s_batt_usb_lbl    = nullptr;

// About page
static lv_obj_t *s_about_model_lbl = nullptr;
static lv_obj_t *s_about_fw_lbl    = nullptr;
static lv_obj_t *s_about_idf_lbl   = nullptr;
static lv_obj_t *s_about_chip_lbl  = nullptr;
static lv_obj_t *s_about_ram_lbl   = nullptr;
static lv_obj_t *s_about_psram_lbl = nullptr;

// Cached codec handle for volume changes. Lazily opened.
static esp_codec_dev_handle_t s_speaker = nullptr;
static bool s_wifi_connecting = false;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static void update_wifi_btn_text(const char *txt)
{
    if (s_wifi_btn_lbl) {
        lv_label_set_text(s_wifi_btn_lbl, txt);
    }
}

// --- NVS persistence for volume & brightness ---
static void nvs_save_int(const char *key, int val)
{
    nvs_handle_t h;
    if (nvs_open("settings", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, key, val);
        nvs_commit(h);
        nvs_close(h);
    }
}

static int nvs_load_int(const char *key, int default_val)
{
    nvs_handle_t h;
    int val = default_val;
    if (nvs_open("settings", NVS_READONLY, &h) == ESP_OK) {
        int32_t stored = default_val;
        if (nvs_get_i32(h, key, &stored) == ESP_OK) {
            val = stored;
        }
        nvs_close(h);
    }
    return val;
}

static void apply_volume(int vol)
{
    if (vol < 0)   vol = 0;
    if (vol > 100) vol = 100;

    if (s_speaker == nullptr) {
        s_speaker = bsp_audio_codec_speaker_init();
    }
    if (s_speaker) {
        esp_codec_dev_set_out_vol(s_speaker, vol);
    }
}

static void apply_brightness(int pct)
{
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    bsp_display_brightness_set(pct);
}

// ---------------------------------------------------------------------------
// Event callbacks
// ---------------------------------------------------------------------------
static void brightness_slider_cb(lv_event_t *e)
{
    lv_obj_t *slider = (lv_obj_t *)lv_event_get_target(e);
    int v = lv_slider_get_value(slider);
    Settings *self = Settings::requestInstance();
    if (self) {
        self->set_brightness(v);
    }
    if (s_bright_value_lbl) {
        lv_label_set_text_fmt(s_bright_value_lbl, "%d %%", v);
    }
    apply_brightness(v);
    nvs_save_int("brightness", v);
}

static void volume_slider_cb(lv_event_t *e)
{
    lv_obj_t *slider = (lv_obj_t *)lv_event_get_target(e);
    int v = lv_slider_get_value(slider);
    Settings *self = Settings::requestInstance();
    if (self) {
        self->set_volume(v);
    }
    if (s_vol_value_lbl) {
        lv_label_set_text_fmt(s_vol_value_lbl, "%d %%", v);
    }
    apply_volume(v);
    nvs_save_int("volume", v);
}

static void wifi_connect_to(const char *ssid, const char *pass)
{
    if (s_wifi_connecting) {
        return;
    }
    // Initialise the WiFi stack if it is not already running.
    bool needs_full_init = false;
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) != ESP_OK) {
        needs_full_init = true;
    }

    if (needs_full_init) {
        esp_err_t err = nvs_flash_init();
        if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            nvs_flash_erase();
            nvs_flash_init();
        }

        esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta_netif == nullptr) {
            sta_netif = esp_netif_create_default_wifi_sta();
        }

        esp_event_loop_create_default();

        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        esp_wifi_init(&cfg);

        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_start();
    }

    wifi_config_t wifi_config = {};
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, pass, sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi_config.sta.scan_method = WIFI_FAST_SCAN;

    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_err_t err = esp_wifi_connect();

    s_wifi_connecting = (err == ESP_OK);
    update_wifi_btn_text(s_wifi_connecting ? "Connexion..." : "Echec");
    if (s_wifi_status_lbl) {
        lv_label_set_text(s_wifi_status_lbl, "Connexion en cours...");
        lv_obj_set_style_text_color(s_wifi_status_lbl, APP_COLOR_WARN, 0);
    }
    ESP_LOGI(TAG, "Connect to %s requested (err=%d)", ssid, (int)err);
}

static void wifi_connect_btn_cb(lv_event_t *e)
{
    (void)e;
    wifi_connect_to(APP_DEFAULT_SSID, APP_DEFAULT_PASS);
}

static void wifi_connect_van_btn_cb(lv_event_t *e)
{
    (void)e;
    wifi_connect_to(APP_VAN_SSID, APP_VAN_PASS);
}

static void periodic_refresh_cb(lv_timer_t *t)
{
    (void)t;
    Settings *self = Settings::requestInstance();
    if (self) {
        // The refresh_* methods are private, so we go through public wrappers
        // that the Settings class exposes. This keeps the API narrow while
        // still letting the static callback drive them.
        self->ui_refresh();
    }
}

// ---------------------------------------------------------------------------
// UI building blocks
// ---------------------------------------------------------------------------
void Settings::build_tabs(lv_obj_t *parent)
{
    s_tabs = lv_tabview_create(parent);
    lv_tabview_set_tab_bar_position(s_tabs, LV_DIR_TOP);
    lv_tabview_set_tab_bar_size(s_tabs, 40);
    lv_obj_set_style_bg_color(s_tabs, APP_COLOR_BG, 0);
    lv_obj_set_size(s_tabs, LV_PCT(100), LV_PCT(100));

    // Tab buttons style
    lv_obj_t *tab_btns = lv_tabview_get_tab_btns(s_tabs);
    lv_obj_set_style_bg_color(tab_btns, APP_COLOR_PANEL, 0);
    lv_obj_set_style_text_color(tab_btns, APP_COLOR_TEXT, 0);
    lv_obj_set_style_border_side(tab_btns, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(tab_btns, APP_COLOR_ACCENT, 0);
    lv_obj_set_style_border_width(tab_btns, 1, 0);
    lv_obj_set_style_pad_top(tab_btns, 4, 0);
    lv_obj_set_style_pad_bottom(tab_btns, 4, 0);
    lv_obj_set_style_text_font(tab_btns, &lv_font_montserrat_12, 0);

    lv_obj_t *wifi_tab      = lv_tabview_add_tab(s_tabs, "WiFi");
    lv_obj_t *bright_tab    = lv_tabview_add_tab(s_tabs, "Lumi");
    lv_obj_t *vol_tab       = lv_tabview_add_tab(s_tabs, "Vol");
    lv_obj_t *batt_tab      = lv_tabview_add_tab(s_tabs, "Batt");
    lv_obj_t *about_tab     = lv_tabview_add_tab(s_tabs, "Info");

    // Make each tab content area use a black background.
    for (lv_obj_t *tab : {wifi_tab, bright_tab, vol_tab, batt_tab, about_tab}) {
        lv_obj_set_style_bg_color(tab, APP_COLOR_BG, 0);
        lv_obj_set_style_pad_all(tab, 8, 0);
    }

    build_wifi_page(wifi_tab);
    build_brightness_page(bright_tab);
    build_volume_page(vol_tab);
    build_battery_page(batt_tab);
    build_about_page(about_tab);
}

void Settings::build_wifi_page(lv_obj_t *parent)
{
    // SSID
    lv_obj_t *ssid_title = lv_label_create(parent);
    lv_obj_set_style_text_font(ssid_title, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(ssid_title, APP_COLOR_DIM, 0);
    lv_label_set_text(ssid_title, "Reseau connecte");
    lv_obj_align(ssid_title, LV_ALIGN_TOP_LEFT, 8, 8);

    s_wifi_ssid_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_wifi_ssid_lbl, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(s_wifi_ssid_lbl, APP_COLOR_TEXT, 0);
    lv_label_set_text(s_wifi_ssid_lbl, "--");
    lv_obj_set_width(s_wifi_ssid_lbl, APP_CONTENT_W);
    lv_label_set_long_mode(s_wifi_ssid_lbl, LV_LABEL_LONG_DOT);
    lv_obj_align(s_wifi_ssid_lbl, LV_ALIGN_TOP_LEFT, 8, 32);

    // Status
    lv_obj_t *status_title = lv_label_create(parent);
    lv_obj_set_style_text_font(status_title, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(status_title, APP_COLOR_DIM, 0);
    lv_label_set_text(status_title, "Statut");
    lv_obj_align(status_title, LV_ALIGN_TOP_LEFT, 8, 70);

    s_wifi_status_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_wifi_status_lbl, &lv_font_montserrat_18, 0);
    lv_obj_set_style_text_color(s_wifi_status_lbl, APP_COLOR_ERR, 0);
    lv_label_set_text(s_wifi_status_lbl, "Deconnecte");
    lv_obj_align(s_wifi_status_lbl, LV_ALIGN_TOP_LEFT, 8, 94);

    // IP
    lv_obj_t *ip_title = lv_label_create(parent);
    lv_obj_set_style_text_font(ip_title, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(ip_title, APP_COLOR_DIM, 0);
    lv_label_set_text(ip_title, "Adresse IP");
    lv_obj_align(ip_title, LV_ALIGN_TOP_LEFT, 8, 132);

    s_wifi_ip_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_wifi_ip_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_wifi_ip_lbl, APP_COLOR_TEXT, 0);
    lv_label_set_text(s_wifi_ip_lbl, "0.0.0.0");
    lv_obj_align(s_wifi_ip_lbl, LV_ALIGN_TOP_LEFT, 8, 156);

    // RSSI
    s_wifi_rssi_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_wifi_rssi_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_wifi_rssi_lbl, APP_COLOR_DIM, 0);
    lv_label_set_text(s_wifi_rssi_lbl, "RSSI: -- dBm");
    lv_obj_align(s_wifi_rssi_lbl, LV_ALIGN_TOP_LEFT, 8, 186);

    // Connect button — Livebox (centered, upper position)
    s_wifi_btn = lv_btn_create(parent);
    lv_obj_set_size(s_wifi_btn, 220, 44);
    lv_obj_align(s_wifi_btn, LV_ALIGN_TOP_MID, 0, 220);
    lv_obj_set_style_bg_color(s_wifi_btn, APP_COLOR_ACCENT, 0);
    lv_obj_add_event_cb(s_wifi_btn, wifi_connect_btn_cb, LV_EVENT_CLICKED, nullptr);
    s_wifi_btn_lbl = lv_label_create(s_wifi_btn);
    lv_obj_set_style_text_font(s_wifi_btn_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_wifi_btn_lbl, lv_color_hex(0x000000), 0);
    lv_label_set_text_fmt(s_wifi_btn_lbl, "Livebox");
    lv_obj_center(s_wifi_btn_lbl);

    // Connect button — wifivan hotspot (below Livebox button)
    s_wifi_van_btn = lv_btn_create(parent);
    lv_obj_set_size(s_wifi_van_btn, 220, 44);
    lv_obj_align(s_wifi_van_btn, LV_ALIGN_TOP_MID, 0, 272);
    lv_obj_set_style_bg_color(s_wifi_van_btn, lv_color_hex(0x2A9D8F), 0);
    lv_obj_add_event_cb(s_wifi_van_btn, wifi_connect_van_btn_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *van_lbl = lv_label_create(s_wifi_van_btn);
    lv_obj_set_style_text_font(van_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(van_lbl, lv_color_hex(0x000000), 0);
    lv_label_set_text_fmt(van_lbl, "wifivan");
    lv_obj_center(van_lbl);
}

void Settings::build_brightness_page(lv_obj_t *parent)
{
    lv_obj_t *title = lv_label_create(parent);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(title, APP_COLOR_TEXT, 0);
    lv_label_set_text(title, "Luminosite du retroeclairage");
    lv_obj_set_width(title, APP_CONTENT_W);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);

    s_bright_slider = lv_slider_create(parent);
    lv_obj_set_size(s_bright_slider, APP_CONTENT_W, 18);
    lv_obj_align(s_bright_slider, LV_ALIGN_TOP_MID, 0, 90);
    lv_slider_set_range(s_bright_slider, 0, 100);
    lv_slider_set_value(s_bright_slider, _brightness, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bright_slider, APP_COLOR_PANEL, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bright_slider, APP_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_bright_slider, APP_COLOR_ACCENT, LV_PART_KNOB);
    lv_obj_add_event_cb(s_bright_slider, brightness_slider_cb, LV_EVENT_VALUE_CHANGED, nullptr);

    s_bright_value_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_bright_value_lbl, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(s_bright_value_lbl, APP_COLOR_ACCENT, 0);
    lv_label_set_text_fmt(s_bright_value_lbl, "%d %%", _brightness);
    lv_obj_align(s_bright_value_lbl, LV_ALIGN_TOP_MID, 0, 140);

    lv_obj_t *hint = lv_label_create(parent);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hint, APP_COLOR_DIM, 0);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(hint, "Modifie l'eclat de l'ecran AMOLED\n0 % = eteint, 100 % = maximum");
    lv_obj_set_width(hint, APP_CONTENT_W);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 200);
}

void Settings::build_volume_page(lv_obj_t *parent)
{
    lv_obj_t *title = lv_label_create(parent);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(title, APP_COLOR_TEXT, 0);
    lv_label_set_text(title, "Volume du haut-parleur");
    lv_obj_set_width(title, APP_CONTENT_W);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);

    s_vol_slider = lv_slider_create(parent);
    lv_obj_set_size(s_vol_slider, APP_CONTENT_W, 18);
    lv_obj_align(s_vol_slider, LV_ALIGN_TOP_MID, 0, 90);
    lv_slider_set_range(s_vol_slider, 0, 100);
    lv_slider_set_value(s_vol_slider, _volume, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_vol_slider, APP_COLOR_PANEL, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_vol_slider, APP_COLOR_OK, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_vol_slider, APP_COLOR_OK, LV_PART_KNOB);
    lv_obj_add_event_cb(s_vol_slider, volume_slider_cb, LV_EVENT_VALUE_CHANGED, nullptr);

    s_vol_value_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_vol_value_lbl, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(s_vol_value_lbl, APP_COLOR_OK, 0);
    lv_label_set_text_fmt(s_vol_value_lbl, "%d %%", _volume);
    lv_obj_align(s_vol_value_lbl, LV_ALIGN_TOP_MID, 0, 140);

    lv_obj_t *hint = lv_label_create(parent);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hint, APP_COLOR_DIM, 0);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(hint, "Reglage du volume via le codec ES8311\n0 % = muet, 100 % = maximum");
    lv_obj_set_width(hint, APP_CONTENT_W);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 200);
}

void Settings::build_battery_page(lv_obj_t *parent)
{
    lv_obj_t *title = lv_label_create(parent);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(title, APP_COLOR_TEXT, 0);
    lv_label_set_text(title, "Batterie (AXP2101)");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 16);

    s_batt_pct_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_batt_pct_lbl, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_batt_pct_lbl, APP_COLOR_OK, 0);
    lv_label_set_text(s_batt_pct_lbl, "-- %");
    lv_obj_align(s_batt_pct_lbl, LV_ALIGN_TOP_MID, 0, 50);

    s_batt_bar = lv_bar_create(parent);
    lv_obj_set_size(s_batt_bar, APP_CONTENT_W, 20);
    lv_obj_align(s_batt_bar, LV_ALIGN_TOP_MID, 0, 130);
    lv_bar_set_range(s_batt_bar, 0, 100);
    lv_bar_set_value(s_batt_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_batt_bar, APP_COLOR_PANEL, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_batt_bar, APP_COLOR_OK, LV_PART_INDICATOR);

    s_batt_volt_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_batt_volt_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_batt_volt_lbl, APP_COLOR_TEXT, 0);
    lv_label_set_text(s_batt_volt_lbl, "Tension: -- mV");
    lv_obj_align(s_batt_volt_lbl, LV_ALIGN_TOP_MID, 0, 170);

    s_batt_state_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_batt_state_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_batt_state_lbl, APP_COLOR_DIM, 0);
    lv_label_set_text(s_batt_state_lbl, "Etat: inconnu");
    lv_obj_align(s_batt_state_lbl, LV_ALIGN_TOP_MID, 0, 200);

    s_batt_usb_lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(s_batt_usb_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_batt_usb_lbl, APP_COLOR_DIM, 0);
    lv_label_set_text(s_batt_usb_lbl, "USB: --");
    lv_obj_align(s_batt_usb_lbl, LV_ALIGN_TOP_MID, 0, 230);
}

void Settings::build_about_page(lv_obj_t *parent)
{
    auto make_kv = [&](const char *key, lv_obj_t **out_lbl, int y) {
        lv_obj_t *k = lv_label_create(parent);
        lv_obj_set_style_text_font(k, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(k, APP_COLOR_DIM, 0);
        lv_label_set_text(k, key);
        lv_obj_align(k, LV_ALIGN_TOP_LEFT, 8, y);

        *out_lbl = lv_label_create(parent);
        lv_obj_set_style_text_font(*out_lbl, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(*out_lbl, APP_COLOR_TEXT, 0);
        lv_label_set_text(*out_lbl, "--");
        lv_obj_set_width(*out_lbl, APP_CONTENT_W - 110);
        lv_label_set_long_mode(*out_lbl, LV_LABEL_LONG_DOT);
        lv_obj_align(*out_lbl, LV_ALIGN_TOP_LEFT, 110, y);
    };

    make_kv("Carte",     &s_about_model_lbl,  16);
    make_kv("Firmware",  &s_about_fw_lbl,     42);
    make_kv("ESP-IDF",   &s_about_idf_lbl,    68);
    make_kv("Puce",      &s_about_chip_lbl,   94);
    make_kv("RAM libre", &s_about_ram_lbl,    140);
    make_kv("PSRAM",     &s_about_psram_lbl,  166);

    lv_obj_t *sep = lv_obj_create(parent);
    lv_obj_set_size(sep, APP_CONTENT_W, 1);
    lv_obj_align(sep, LV_ALIGN_TOP_MID, 0, 120);
    lv_obj_set_style_bg_color(sep, APP_COLOR_DIM, 0);
    lv_obj_set_style_border_width(sep, 0, 0);
}

// ---------------------------------------------------------------------------
// Periodic refresh
// ---------------------------------------------------------------------------
void Settings::refresh_wifi(void)
{
    if (!s_wifi_ssid_lbl) {
        return;
    }

    // Check if WiFi is initialized before calling WiFi APIs
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) != ESP_OK) {
        // WiFi not initialized yet
        lv_label_set_text(s_wifi_ssid_lbl, "--");
        lv_label_set_text(s_wifi_ip_lbl, "0.0.0.0");
        lv_label_set_text(s_wifi_rssi_lbl, "RSSI: -- dBm");
        lv_obj_set_style_text_color(s_wifi_status_lbl, APP_COLOR_DIM, 0);
        lv_label_set_text(s_wifi_status_lbl, "WiFi: inactif");
        return;
    }

    wifi_ap_record_t ap_info;
    bool connected = (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK);

    if (connected) {
        lv_label_set_text(s_wifi_ssid_lbl, (const char *)ap_info.ssid);
        lv_label_set_text_fmt(s_wifi_rssi_lbl, "RSSI: %d dBm", ap_info.rssi);

        esp_netif_ip_info_t ip_info;
        esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (!sta) {
            sta = esp_netif_get_default_netif();
        }
        if (sta && esp_netif_get_ip_info(sta, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
            lv_label_set_text_fmt(s_wifi_ip_lbl, IPSTR, IP2STR(&ip_info.ip));
        } else {
            lv_label_set_text(s_wifi_ip_lbl, "Obtention IP...");
        }
        lv_obj_set_style_text_color(s_wifi_status_lbl, APP_COLOR_OK, 0);
        lv_label_set_text(s_wifi_status_lbl, "Connecte");
        s_wifi_connecting = false;
        update_wifi_btn_text("Reconnecter");
    } else {
        lv_label_set_text(s_wifi_ssid_lbl, "--");
        lv_label_set_text(s_wifi_ip_lbl, "0.0.0.0");
        lv_label_set_text(s_wifi_rssi_lbl, "RSSI: -- dBm");
        if (s_wifi_connecting) {
            lv_obj_set_style_text_color(s_wifi_status_lbl, APP_COLOR_WARN, 0);
            lv_label_set_text(s_wifi_status_lbl, "Connexion en cours...");
        } else {
            lv_obj_set_style_text_color(s_wifi_status_lbl, APP_COLOR_ERR, 0);
            lv_label_set_text(s_wifi_status_lbl, "Deconnecte");
            update_wifi_btn_text("Se connecter");
        }
    }
}

void Settings::refresh_battery(void)
{
    if (!s_batt_pct_lbl) {
        return;
    }

    int pct = enseigne2_power_get_battery_pct();
    if (pct < 0) {
        lv_label_set_text(s_batt_pct_lbl, "N/D");
        lv_label_set_text(s_batt_volt_lbl, "Tension: -- mV");
        lv_label_set_text(s_batt_state_lbl, "Etat: PMU non dispo");
        lv_label_set_text(s_batt_usb_lbl, "USB: --");
        return;
    }

    if (pct > 100) pct = 100;
    lv_label_set_text_fmt(s_batt_pct_lbl, "%d %%", pct);
    lv_bar_set_value(s_batt_bar, pct, LV_ANIM_OFF);

    // The PMU object is a static inside enseigne2_power.cpp; instead of
    // poking it directly we infer the voltage from the helpers we have.
    // Charging / full / discharging labels are derived from the boolean
    // getters in the public API.
    bool charging  = enseigne2_power_is_charging();
    bool usb_in    = enseigne2_power_is_usb_connected();

    if (charging) {
        lv_label_set_text(s_batt_state_lbl, "Etat: En charge");
        lv_obj_set_style_text_color(s_batt_pct_lbl, APP_COLOR_ACCENT, 0);
    } else if (usb_in) {
        lv_label_set_text(s_batt_state_lbl, "Etat: Charge complete");
        lv_obj_set_style_text_color(s_batt_pct_lbl, APP_COLOR_OK, 0);
    } else {
        lv_label_set_text(s_batt_state_lbl, "Etat: Decharge");
        if (pct < 20) {
            lv_obj_set_style_text_color(s_batt_pct_lbl, APP_COLOR_ERR, 0);
        } else if (pct < 50) {
            lv_obj_set_style_text_color(s_batt_pct_lbl, APP_COLOR_WARN, 0);
        } else {
            lv_obj_set_style_text_color(s_batt_pct_lbl, APP_COLOR_OK, 0);
        }
    }

    lv_label_set_text(s_batt_usb_lbl, usb_in ? "USB: Connecte" : "USB: Deconnecte");
    // Voltage detail is logged by the PMU poll task, so we just keep a
    // generic placeholder; if we need exact mV we can extend
    // enseigne2_power_get_batt_mv() later.
    lv_label_set_text(s_batt_volt_lbl, "Tension: voir logs PMU");
}

void Settings::refresh_about(void)
{
    if (!s_about_ram_lbl) {
        return;
    }

    size_t ram_free  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t ram_min   = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t psram_min  = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);

    lv_label_set_text_fmt(s_about_ram_lbl,
                          "%u Ko (min %u Ko)",
                          (unsigned)(ram_free / 1024),
                          (unsigned)(ram_min / 1024));
    lv_label_set_text_fmt(s_about_psram_lbl,
                          "%u Ko (min %u Ko)",
                          (unsigned)(psram_free / 1024),
                          (unsigned)(psram_min / 1024));
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
void Settings::build_ui(void)
{
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, APP_COLOR_BG, 0);

    // Back button (top-left, always visible)
    lv_obj_t *back_btn = lv_btn_create(scr);
    lv_obj_set_size(back_btn, 50, 36);
    lv_obj_align(back_btn, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(back_btn, APP_COLOR_PANEL, 0);
    lv_obj_add_event_cb(back_btn, [](lv_event_t *e) {
        Settings *self = Settings::requestInstance();
        if (self) self->back();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *back_lbl = lv_label_create(back_btn);
    lv_label_set_text(back_lbl, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(back_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(back_lbl, APP_COLOR_TEXT, 0);
    lv_obj_center(back_lbl);

    s_root = lv_obj_create(scr);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s_root, APP_COLOR_BG, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);

    // Header title bar
    lv_obj_t *header = lv_obj_create(s_root);
    lv_obj_set_size(header, LV_PCT(100), 36);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(header, APP_COLOR_PANEL, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_set_scrollbar_mode(header, LV_SCROLLBAR_MODE_OFF);

    // Title label
    s_title_label = lv_label_create(header);
    lv_obj_set_style_text_font(s_title_label, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_title_label, APP_COLOR_TEXT, 0);
    lv_label_set_text(s_title_label, "Parametres");
    lv_obj_align(s_title_label, LV_ALIGN_LEFT_MID, 8, 0);

    // Tabview filling the rest
    lv_obj_t *tab_host = lv_obj_create(s_root);
    lv_obj_set_size(tab_host, LV_PCT(100), LV_PCT(100));
    lv_obj_align(tab_host, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_set_style_bg_color(tab_host, APP_COLOR_BG, 0);
    lv_obj_set_style_border_width(tab_host, 0, 0);
    lv_obj_set_style_pad_all(tab_host, 0, 0);

    build_tabs(tab_host);

    // Load persisted values from NVS (default 70 if never saved)
    _brightness = nvs_load_int("brightness", 70);
    _volume     = nvs_load_int("volume", 100);

    // Apply initial values to the BSP / codec
    apply_brightness(_brightness);
    apply_volume(_volume);

    // Periodic refresh timer
    lv_timer_create(periodic_refresh_cb, APP_REFRESH_TIMER_MS, nullptr);

    // Run a first refresh so labels are populated immediately.
    refresh_wifi();
    refresh_battery();
    refresh_about();

    // Static labels that don't change every tick
    if (s_about_model_lbl) {
        lv_label_set_text(s_about_model_lbl, "Waveshare ESP32-S3 Touch AMOLED 1.75C");
    }
    if (s_about_fw_lbl) {
        lv_label_set_text(s_about_fw_lbl, APP_NAME " v" "0.1.0");
    }
    if (s_about_idf_lbl) {
        lv_label_set_text(s_about_idf_lbl, esp_get_idf_version());
    }
    if (s_about_chip_lbl) {
        esp_chip_info_t chip = {};
        esp_chip_info(&chip);
        lv_label_set_text_fmt(s_about_chip_lbl,
                              "ESP32-S3 r%u cores=%u rev=%u",
                              (unsigned)chip.revision,
                              (unsigned)chip.cores,
                              (unsigned)chip.model);
    }
}

// ---------------------------------------------------------------------------
// Settings class implementation
// ---------------------------------------------------------------------------
Settings *Settings::_instance = nullptr;

Settings *Settings::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new Settings(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

Settings::Settings(bool use_status_bar, bool use_navigation_bar):
    App(APP_NAME,
        &esp_brookesia_image_middle_app_launcher_default_112_112,
        true,
        use_status_bar,
        false)
{
}

Settings::~Settings()
{
}

bool Settings::run(void)
{
    ESP_UTILS_LOGD("Run");

    bsp_display_lock(0);
    build_ui();
    bsp_display_unlock();

    return true;
}

bool Settings::back(void)
{
    ESP_UTILS_LOGD("Back");
    ESP_UTILS_CHECK_FALSE_RETURN(notifyCoreClosed(), false, "Notify core closed failed");
    return true;
}

bool Settings::close(void)
{
    ESP_UTILS_LOGD("Close");

    // Drop the cached codec handle so a future open (e.g. by MusicPlayer)
    // gets a fresh device.
    s_speaker = nullptr;
    s_wifi_connecting = false;

    return true;
}

// ---------------------------------------------------------------------------
// Plugin registration — picked up automatically by the phone core at
// `initAppFromRegistry()` time.
// ---------------------------------------------------------------------------
ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, Settings, APP_NAME, []()
{
    return std::shared_ptr<Settings>(Settings::requestInstance(), [](Settings *p) {});
})

} // namespace esp_brookesia::apps
