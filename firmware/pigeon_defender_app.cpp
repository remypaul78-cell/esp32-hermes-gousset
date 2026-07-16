/*
 * Pigeon icon app (Gousset) — ESP32-S3-Touch-AMOLED-1.75C
 * Juste une icône sur l'écran d'accueil. Tap = HTTP GET vers Toth:8080/trigger.
 */
#include "pigeon_defender_app.hpp"
#include "esp_log.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "systems/phone/assets/esp_brookesia_phone_assets.h"

static const char *TAG = "PIGEON";

#define PI_HOST "100.126.115.87"
#define PI_PORT 8080
#define PI_PATH "/trigger"
#define APP_NAME "Pigeon"

namespace esp_brookesia::apps {

static PigeonDefender *_instance = nullptr;

PigeonDefender *PigeonDefender::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new PigeonDefender(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

PigeonDefender::PigeonDefender(bool use_status_bar, bool use_navigation_bar)
    : systems::phone::App(APP_NAME, &esp_brookesia_image_middle_app_launcher_default_112_112, true, use_status_bar, use_navigation_bar)
    , _label_title(nullptr)
    , _label_status(nullptr)
    , _btn_trigger(nullptr)
    , _label_count(nullptr)
    , _trigger_count(0)
{
}

PigeonDefender::~PigeonDefender()
{
    if (_instance == this) _instance = nullptr;
}

void PigeonDefender::_init_ui(void)
{
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    _label_title = lv_label_create(scr);
    lv_label_set_text(_label_title, "PIGEON");
    lv_obj_set_style_text_color(_label_title, lv_color_hex(0xFF6600), 0);
    lv_obj_set_style_text_font(_label_title, &lv_font_montserrat_28, 0);
    lv_obj_align(_label_title, LV_ALIGN_TOP_MID, 0, 40);

    _label_count = lv_label_create(scr);
    char count_str[32];
    snprintf(count_str, sizeof(count_str), "Triggers: %d", _trigger_count);
    lv_label_set_text(_label_count, count_str);
    lv_obj_set_style_text_color(_label_count, lv_color_hex(0x888888), 0);
    lv_obj_align(_label_count, LV_ALIGN_TOP_MID, 0, 80);

    _btn_trigger = lv_btn_create(scr);
    lv_obj_set_size(_btn_trigger, 200, 80);
    lv_obj_align(_btn_trigger, LV_ALIGN_CENTER, 0, 20);
    lv_obj_set_style_bg_color(_btn_trigger, lv_color_hex(0xFF6600), 0);
    lv_obj_set_style_radius(_btn_trigger, 15, 0);
    lv_obj_add_event_cb(_btn_trigger, _btn_trigger_cb, LV_EVENT_CLICKED, this);

    lv_obj_t *btn_label = lv_label_create(_btn_trigger);
    lv_label_set_text(btn_label, "DECLENCHER");
    lv_obj_set_style_text_color(btn_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(btn_label, &lv_font_montserrat_16, 0);
    lv_obj_center(btn_label);

    _label_status = lv_label_create(scr);
    lv_label_set_text(_label_status, "Pret");
    lv_obj_set_style_text_color(_label_status, lv_color_hex(0x00FF00), 0);
    lv_obj_align(_label_status, LV_ALIGN_BOTTOM_MID, 0, -30);
}

void PigeonDefender::_btn_trigger_cb(lv_event_t *e)
{
    PigeonDefender *app = (PigeonDefender *)lv_event_get_user_data(e);
    if (!app) return;
    lv_label_set_text(app->_label_status, "Declenchement...");
    lv_obj_set_style_text_color(app->_label_status, lv_color_hex(0xFFAA00), 0);
    xTaskCreate(_trigger_task, "pigeon_trig", 4096, app, 5, NULL);
}

void PigeonDefender::_trigger_task(void *arg)
{
    PigeonDefender *app = (PigeonDefender *)arg;
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%d%s", PI_HOST, PI_PORT, PI_PATH);

    esp_http_client_config_t config = {};
    config.url = url;
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = 10000;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    esp_err_t err = esp_http_client_perform(client);

    if (err == ESP_OK && esp_http_client_get_status_code(client) == 200) {
        char buf[512] = {0};
        int len = esp_http_client_read(client, buf, sizeof(buf) - 1);
        if (len > 0) ESP_LOGI(TAG, "Trigger OK: %s", buf);
        app->_trigger_count++;
        char count_str[32];
        snprintf(count_str, sizeof(count_str), "Triggers: %d", app->_trigger_count);
        lv_label_set_text(app->_label_count, count_str);
        lv_label_set_text(app->_label_status, "Declenche!");
        lv_obj_set_style_text_color(app->_label_status, lv_color_hex(0x00FF00), 0);
    } else {
        ESP_LOGE(TAG, "HTTP error: %s", esp_err_to_name(err));
        lv_label_set_text(app->_label_status, "Erreur");
        lv_obj_set_style_text_color(app->_label_status, lv_color_hex(0xFF0000), 0);
    }
    esp_http_client_cleanup(client);
    vTaskDelete(NULL);
}

bool PigeonDefender::run(void)
{
    ESP_LOGI(TAG, "Pigeon app started");
    _init_ui();
    return true;
}

bool PigeonDefender::back(void) { return true; }
bool PigeonDefender::pause(void) { return true; }
bool PigeonDefender::resume(void) { return true; }
bool PigeonDefender::close(void)
{
    _label_title = nullptr;
    _label_status = nullptr;
    _btn_trigger = nullptr;
    _label_count = nullptr;
    return true;
}

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, PigeonDefender, APP_NAME, []()
{
    return std::shared_ptr<PigeonDefender>(PigeonDefender::requestInstance(), [](PigeonDefender *p) {});
})

} // namespace esp_brookesia::apps