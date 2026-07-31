/*
 * SPDX-FileCopyrightText: 2025
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Settings app for the Waveshare ESP32-S3-Touch-AMOLED-1.75C board.
 * Provides a tabbed interface (WiFi, Brightness, Volume, Battery, About)
 * inside the ESP-Brookesia phone launcher, and self-registers via
 * ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR.
 */
#pragma once

#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace esp_brookesia::apps {

/**
 * @brief Phone app exposing the system settings (WiFi, brightness, volume,
 *        battery status, firmware info) through a tabbed LVGL UI.
 */
class Settings : public systems::phone::App {
public:
    /**
     * @brief Get the singleton instance of Settings.
     *
     * @param use_status_bar Flag to show the status bar
     * @param use_navigation_bar Flag to show the navigation bar
     * @return Pointer to the singleton instance
     */
    static Settings *requestInstance(bool use_status_bar = false, bool use_navigation_bar = true);

    /**
     * @brief Destructor
     */
    ~Settings();

    using systems::phone::App::startRecordResource;
    using systems::phone::App::endRecordResource;

    /**
     * @brief Public hook used by the static LVGL timer callback to trigger
     *        a full refresh of the dynamic pages (WiFi, battery, about).
     *        Wraps the private refresh_* helpers.
     */
    void ui_refresh(void)
    {
        refresh_wifi();
        refresh_battery();
        refresh_about();
    }

    // Setters used by the LVGL event callbacks (which are static and so
    // cannot access private members directly).
    void set_brightness(int v) { _brightness = v; }
    void set_volume(int v)     { _volume = v; }

protected:
    Settings(bool use_status_bar, bool use_navigation_bar);

    bool run(void) override;
    bool back(void) override;
    bool close(void) override;

private:
    static Settings *_instance;

    // ----- UI builders -----
    void build_ui(void);
    void build_tabs(lv_obj_t *parent);
    void build_wifi_page(lv_obj_t *parent);
    void build_brightness_page(lv_obj_t *parent);
    void build_volume_page(lv_obj_t *parent);
    void build_battery_page(lv_obj_t *parent);
    void build_about_page(lv_obj_t *parent);

    // ----- Refresh helpers (called periodically) -----
    void refresh_wifi(void);
    void refresh_battery(void);
    void refresh_about(void);

    // ----- Internal state -----
    int _brightness = 70;   // 0..100
    int _volume     = 70;   // 0..100
};

} // namespace esp_brookesia::apps
