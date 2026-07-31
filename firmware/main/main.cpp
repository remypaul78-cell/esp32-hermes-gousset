/*
 * SPDX-FileCopyrightText: 2023-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include "bsp/esp-bsp.h"
#include "esp_brookesia.hpp"
#include "boost/thread.hpp"
#include "enseigne2_power.h"
#include "ota_update.h"
#include "rom/ets_sys.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "esp_brookesia_app_pigeon.hpp"

#define WIFI_SSID     "Livebox-3FFA"
#define WIFI_PASS     "paulpoleon"

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
    }
}

static void wifi_boot_init(void)
{
    nvs_flash_init();
    esp_event_loop_create_default();
    esp_netif_init();  // CRITICAL: starts the lwIP TCP/IP thread (required for sockets/WebSocket)
    
    // Create default STA netif (handles DHCP automatically)
    esp_netif_create_default_wifi_sta();
    
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);
    esp_event_handler_instance_t inst;
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, nullptr, &inst);
    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_config_t wifi_config = {};
    strcpy((char *)wifi_config.sta.ssid, WIFI_SSID);
    strcpy((char *)wifi_config.sta.password, WIFI_PASS);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_wifi_start();
    ets_printf("=== WiFi boot init done ===\n");
}
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "Main"
#include "esp_lib_utils.h"

using namespace esp_brookesia;
using namespace esp_brookesia::gui;
using namespace esp_brookesia::systems::phone;

constexpr bool EXAMPLE_SHOW_MEM_INFO = false;

// Pre-declare codec init function from hermes_voice_app component
extern "C" void hermes_voice_ensure_init(void);

// Setter for the voice app
extern "C" void hermes_voice_set_phone(void *phone);
extern "C" void hermes_voice_set_app_id(int id);

extern "C" void app_main(void)
{
    ESP_UTILS_LOGI("Display ESP-Brookesia phone demo");
    ESP_UTILS_CHECK_NULL_EXIT(bsp_display_start(), "Start display failed");
    ESP_UTILS_CHECK_ERROR_EXIT(bsp_display_backlight_on(), "Turn on display backlight failed");

    /* Initialize power management (AXP2101 PMU) */
    ets_printf("\n=== PMU init START ===\n");
    esp_err_t pmu_ret = enseigne2_power_init();
    ets_printf("=== PMU init DONE: ret=%d (0=OK) ===\n", pmu_ret);
    if (pmu_ret != ESP_OK) {
        ets_printf("=== PMU FAILED - HALTING ===\n");
        while(1) { ets_delay_us(1000000); }
    }

    /* Initialize WiFi at boot so apps don't need to */
    ets_printf("\n=== WiFi boot init START ===\n");
    wifi_boot_init();
    ets_printf("=== WiFi boot init DONE ===\n");

    /* Wait for WiFi to connect before starting apps */
    ets_printf("=== Waiting for WiFi ===\n");
    int wifi_wait = 0;
    while (wifi_wait < 100) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            ets_printf("=== WiFi connected! ===\n");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        wifi_wait++;
    }
    if (wifi_wait >= 100) {
        ets_printf("=== WiFi connect timeout, continuing anyway ===\n");
    } else {
        ota_set_wifi_connected(true);
    }

    /* Start OTA updater (checks for firmware updates every 5 min) */
    ets_printf("=== Starting OTA updater ===\n");
    ota_start();

    /* Initialize physical BOOT button (GPIO0) for global voice toggle */
    ets_printf("=== GPIO0 BOOT button init START ===\n");
    extern void hermes_voice_button_init(void);
    hermes_voice_button_init();

    // Pre-initialize codecs at boot so 1st button press can listen immediately
    // (I2S TDM DMA buffers must be allocated before SPI display eats all DMA RAM)
    {
        static auto do_preinit = [](void *arg) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            hermes_voice_ensure_init();
            ets_printf("=== Codecs pre-initialized at boot ===\n");
            vTaskDelete(nullptr);
        };
        xTaskCreate(do_preinit, "preinit", 12288, nullptr, 5, nullptr);
    }

    // Auto-launch Hermes app at boot (production — no auto-test, just open the app)
    static Phone *s_phone = nullptr;
    ets_printf("=== GPIO0 BOOT button init DONE ===\n");

    /* Configure GUI lock */
    LvLock::registerCallbacks([](int timeout_ms) {
        esp_err_t ret = bsp_display_lock(timeout_ms);
        ESP_UTILS_CHECK_FALSE_RETURN(ret == ESP_OK, false, "Lock failed (timeout_ms: %d)", timeout_ms);

        return true;
    }, []() {
        bsp_display_unlock();
        return true;
    });

    /* Create a phone object */
    Phone *phone = new (std::nothrow) Phone();
    ESP_UTILS_CHECK_NULL_EXIT(phone, "Create phone failed");

    // Production build — launch Hermes app automatically
    s_phone = phone;

    {
        // When operating on non-GUI tasks, should acquire a lock before operating on LVGL
        LvLockGuard gui_guard;

        /* Begin the phone */
        ESP_UTILS_CHECK_FALSE_EXIT(phone->begin(), "Begin failed");
        // assert(phone->getDisplay().showContainerBorder() && "Show container border failed");

        /* Init and install apps from registry */
        std::vector<systems::base::Manager::RegistryAppInfo> inited_apps;
        ESP_UTILS_CHECK_FALSE_EXIT(phone->initAppFromRegistry(inited_apps), "Init app registry failed");
        ESP_UTILS_CHECK_FALSE_EXIT(phone->installAppFromRegistry(inited_apps), "Install app registry failed");

        // Force PigeonApp to be linked (prevents --gc-sections from removing it)
        pigeon_app_force_link();

        // AUTO-LAUNCH Hermes au boot (PAS Pigeon — l'utilisateur choisit)
        int hermes_app_id = -1;
        for (auto &[name, app] : inited_apps) {
            if (name == "Hermes" && app) {
                hermes_app_id = app->getId();
                ESP_LOGI("Main", "AUTO-LAUNCH: Found Hermes app id=%d", hermes_app_id);
                hermes_voice_set_app_id(app->getId());
            } else if (name == "Pigeon" && app) {
                ESP_LOGI("Main", "Found Pigeon app id=%d (no auto-launch)", app->getId());
            }
        }

        // Register the Phone pointer with the voice app
        hermes_voice_set_phone(phone);

        // Auto-launch HERMES app après install — deferred via lv_timer
        if (hermes_app_id >= 0) {
            struct AutoLaunchData { Phone *phone; int id; };
            static AutoLaunchData launch_data;
            launch_data.phone = phone;
            launch_data.id = hermes_app_id;
            lv_timer_create([](lv_timer_t *t) {
                AutoLaunchData *d = (AutoLaunchData *)t->user_data;
                systems::base::Context::AppEventData app_event = {
                    .id = d->id,
                    .type = systems::base::Context::AppEventType::START,
                    .data = nullptr
                };
                ESP_LOGI("Main", "Auto-launching Hermes app now (id=%d)", d->id);
                d->phone->sendAppEvent(&app_event);
                lv_timer_del(t);
            }, 3000, &launch_data);
        }

        /* Create a timer to update the clock */
        lv_timer_create([](lv_timer_t *t) {
            time_t now;
            struct tm timeinfo;
            Phone *phone = (Phone *)t->user_data;

            ESP_UTILS_CHECK_NULL_EXIT(phone, "Invalid phone");

            time(&now);
            localtime_r(&now, &timeinfo);

            ESP_UTILS_CHECK_FALSE_EXIT(
                phone->getDisplay().getStatusBar()->setClock(timeinfo.tm_hour, timeinfo.tm_min),
                "Refresh status bar failed"
            );
        }, 1000, phone);
    }

    if constexpr (EXAMPLE_SHOW_MEM_INFO) {
        esp_utils::thread_config_guard thread_config({
            .name = "mem_info",
            .stack_size = 4096,
        });
        boost::thread([ = ]() {
            char buffer[128];    /* Make sure buffer is enough for `sprintf` */
            size_t internal_free = 0;
            size_t internal_total = 0;
            size_t external_free = 0;
            size_t external_total = 0;

            while (1) {
                internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                internal_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
                external_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
                external_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
                sprintf(buffer,
                        "\t           Biggest /     Free /    Total\n"
                        "\t  SRAM : [%8d / %8d / %8d]\n"
                        "\t PSRAM : [%8d / %8d / %8d]",
                        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), internal_free, internal_total,
                        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM), external_free, external_total);
                ESP_UTILS_LOGI("\n%s", buffer);

                {
                    LvLockGuard gui_guard;
                    ESP_UTILS_CHECK_FALSE_EXIT(
                        phone->getDisplay().getRecentsScreen()->setMemoryLabel(
                            internal_free / 1024, internal_total / 1024, external_free / 1024, external_total / 1024
                        ), "Set memory label failed"
                    );
                }

                boost::this_thread::sleep_for(boost::chrono::seconds(5));
            }
        }).detach();
    }
}