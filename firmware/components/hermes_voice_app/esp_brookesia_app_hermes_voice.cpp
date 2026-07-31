#include "lvgl.h"
#include "esp_brookesia.hpp"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "esp_http_client.h"
#include <math.h>
#include <algorithm>
#include "esp_codec_dev.h"
#include "esp_timer.h"
#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "driver/i2c_master.h"
#include "bsp/esp-bsp.h"
#include "esp_brookesia_app_hermes_voice.hpp"
#include "cJSON.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_models.h"
#include "model_path.h"

LV_FONT_DECLARE(lv_font_dejavu_28_fr);
LV_FONT_DECLARE(lv_font_dejavu_20_fr);
LV_FONT_DECLARE(lv_font_dejavu_14_fr);

// Wallpaper image (466x466 RGB565) — shown in IDLE and SLEEP, hidden when text is displayed
extern "C" const lv_img_dsc_t wallpaper_img;

#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:HermesVoice"
#include "esp_lib_utils.h"

#define APP_NAME "Hermes"

// Reuse the default launcher icon
LV_IMG_DECLARE(esp_brookesia_image_middle_app_launcher_default_112_112);

// WiFi config
#define WIFI_SSID     "Livebox-3FFA"
#define WIFI_PASS     "paulpoleon"
// VPS Hermes server (Hetzner public IP) — HTTP mode (no WebSocket)
#define HERMES_HTTP_HOST "49.13.237.85"
#define HERMES_HTTP_PORT 18791
#define HERMES_SESSION "esp32-gousset"

// GPIO0 BOOT button
#define BOOT_BTN_GPIO GPIO_NUM_0

static const char *TAG = "HermesVoice";

// ---- State machine ----
typedef enum {
    VOICE_STATE_SLEEP = -1,  // Screen off, WiFi off, mics off
    VOICE_STATE_IDLE = 0,    // Wallpaper visible, waiting for 1st press
    VOICE_STATE_READY,        // Wallpaper hidden, "Pret" shown, waiting for 2nd press to listen
    VOICE_STATE_LISTENING,
    VOICE_STATE_SENDING,
    VOICE_STATE_ERROR  // last question failed, press button to retry
} voice_state_t;

static volatile voice_state_t voice_state = VOICE_STATE_IDLE;

// Last transcript saved for retry on error
static char last_transcript[512] = {0};
static bool has_last_transcript = false;

// Pending question queue (Toth-style: simple variable + flag, no complex queue)
static char pending_question[512] = {0};
static bool has_pending_question = false;

// Low-level ESP-SR AFE (Audio Front End) — beamforming 4 mics + AEC + VAD + AGC
static esp_afe_sr_iface_t *afe_handle = nullptr;
static esp_afe_sr_data_t *afe_data = nullptr;
static volatile bool afe_feed_running = false;
static volatile bool afe_fetch_running = false;
static TaskHandle_t s_afe_feed_handle = nullptr;
static TaskHandle_t s_afe_fetch_handle = nullptr;
static TaskHandle_t s_audio_task_handle = nullptr;
static volatile bool s_afe_initialized = false;

namespace esp_brookesia::apps {

HermesVoice *HermesVoice::_instance = nullptr;

// --- Static state for HTTP + audio ---
static volatile bool http_ok = true;  // HTTP mode: supposé connecté par défaut
static volatile bool audio_task_running = false;
static volatile bool tts_playing = false;
static volatile bool poll_task_running = false;
static esp_codec_dev_handle_t mic_handle = nullptr;
static esp_codec_dev_handle_t spk_handle = nullptr;
static lv_obj_t *state_label = nullptr;      // pastille colorée (vert/rouge/bleu/orange) — GAUCHE du titre
static lv_obj_t *conn_label = nullptr;       // coche connexion VPS (✓ vert / ✗ rouge) — DROITE du titre
static lv_obj_t *content_cont = nullptr;     // scrollable container (full screen)
static lv_obj_t *content_label = nullptr;    // single label for question AND answer
static lv_obj_t *title_label = nullptr;      // "Hermes" title (hidden during answer)
static lv_obj_t *tap_btn = nullptr;
static lv_obj_t *wallpaper_obj = nullptr;    // wallpaper image shown in IDLE/SLEEP
static int32_t tts_total_size = 0;            // TTS audio size for scroll duration calc
static volatile bool scroll_anim_active = false;
static int32_t tts_scroll_target = 0;         // target scroll position for teleprompter effect
static volatile bool answer_displayed = false;  // true quand une réponse est à l'écran, gardée jusqu'au prochain appui
// ws_mutex removed (HTTP mode)

// ---- Sleep / wake ----
#define SLEEP_TIMEOUT_MS 120000  // 2 minutes d'inactivité
static int64_t last_activity_us = 0;
static volatile bool is_sleeping = false;
static volatile bool veille_enabled = true;  // can be toggled by voice command
static esp_timer_handle_t sleep_timer = nullptr;

static void enter_sleep(void);
static void wake_up(void);
static void reset_activity(void) { last_activity_us = esp_timer_get_time(); }
static void sleep_timer_callback(void *arg);

// WiFi event bits
static EventGroupHandle_t wifi_events = nullptr;
#define WIFI_CONNECTED_BIT BIT0

// --- ES7210 I2C direct access (bypass esp_codec_dev_open) ---
// We allocate a dedicated I2C device handle on the BSP's I2C bus so we
// can write ES7210 registers directly without going through the audio
// codec driver (which would reconfigure I2S and break the TDM capture).
#define ES7210_I2C_ADDR_7BIT 0x40   // 7-bit address (BSP_ES7210_CODEC_ADDR 0x80 >> 1)
static i2c_master_dev_handle_t es7210_dev_handle = NULL;

// --- Forward declarations ---
static void poll_task(void *arg);
static esp_err_t http_post_audio(const uint8_t *data, int len);
static esp_err_t http_post_control(const char *json_cmd);
static void handle_server_message(const char *text);
static void audio_capture_task(void *arg);
static void hermes_voice_toggle(void);
static void hermes_voice_stop_and_send(void);
extern "C" void hermes_voice_ensure_init(void);
static void update_ui_state(const char *status);

// ui_status_update_t (moved here from line 587 for early use in lambdas)
struct ui_status_update_t {
    const char *status;
    voice_state_t vstate;
    lv_obj_t *state_label;
    lv_obj_t *conn_label;
    lv_obj_t *tap_btn;
    lv_obj_t *content_label;
    lv_obj_t *wallpaper_obj;
    lv_obj_t *title_label;
};

// Write one ES7210 register via I2C. Returns ESP_OK on success.
static esp_err_t es7210_write_reg(uint8_t reg, uint8_t val)
{
    if (es7210_dev_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(es7210_dev_handle, buf, sizeof(buf), 50);
}

HermesVoice *HermesVoice::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        // Force use_navigation_bar=false — nav bar causes reboots (RAM DMA exhaustion
        // with SPI display + I2S TDM already competing for internal RAM).
        _instance = new HermesVoice(false, false);
    }
    return _instance;
}

HermesVoice::HermesVoice(bool use_status_bar, bool use_navigation_bar):
    App(APP_NAME, &esp_brookesia_image_middle_app_launcher_default_112_112, true, use_status_bar, use_navigation_bar)
{
}

HermesVoice::~HermesVoice()
{
}

bool HermesVoice::init(void)
{
    ESP_UTILS_LOGD("Init");
    // Nothing heavy here — WiFi is already initialized at boot in main.cpp.
    // Audio codecs and WebSocket are lazily initialised on first tap to avoid
    // conflicts with MusicPlayer's codec usage.
    return true;
}

bool HermesVoice::deinit(void)
{
    ESP_UTILS_LOGD("Deinit");
    // Stop listening if active
    if (voice_state == VOICE_STATE_LISTENING) {
        voice_state = VOICE_STATE_IDLE;
    }
    poll_task_running = false;

    // --- FULL RESOURCE CLEANUP for max_running_num=1 ---
    // When Brookesia closes Hermes to open Pigeon, we must free ALL resources
    // (AFE, audio tasks, sleep timer) so Pigeon has enough RAM.

    // Stop AFE feed/fetch tasks
    afe_feed_running = false;
    afe_fetch_running = false;
    audio_task_running = false;
    vTaskDelay(pdMS_TO_TICKS(200));  // let tasks exit cleanly

    // Kill task handles only if still alive (eTaskGetState returns eDeleted if task self-deleted)
    if (s_afe_feed_handle) {
        if (eTaskGetState(s_afe_feed_handle) != eDeleted) vTaskDelete(s_afe_feed_handle);
        s_afe_feed_handle = nullptr;
    }
    if (s_afe_fetch_handle) {
        if (eTaskGetState(s_afe_fetch_handle) != eDeleted) vTaskDelete(s_afe_fetch_handle);
        s_afe_fetch_handle = nullptr;
    }
    if (s_audio_task_handle) {
        if (eTaskGetState(s_audio_task_handle) != eDeleted) vTaskDelete(s_audio_task_handle);
        s_audio_task_handle = nullptr;
    }

    // Destroy AFE
    if (afe_handle && afe_data) {
        afe_handle->destroy(afe_data);
        afe_data = nullptr;
        afe_handle = nullptr;
    }
    s_afe_initialized = false;

    // Stop and delete sleep timer
    if (sleep_timer) {
        esp_timer_stop(sleep_timer);
        esp_timer_delete(sleep_timer);
        sleep_timer = nullptr;
    }

    ESP_LOGI(TAG, "HermesVoice deinit — all resources freed");
    return true;
}

bool HermesVoice::close(void)
{
    ESP_UTILS_LOGD("Close");
    if (voice_state == VOICE_STATE_LISTENING) {
        voice_state = VOICE_STATE_IDLE;
    }
    // Nullify UI pointers — the brookesia core calls cleanRecordResource()
    // which deletes the LVGL objects for us. We must not delete them here
    // or we double-free.
    state_label = nullptr;
    conn_label = nullptr;
    title_label = nullptr;
    content_cont = nullptr;
    content_label = nullptr;
    tap_btn = nullptr;
    wallpaper_obj = nullptr;
    scroll_anim_active = false;
    return true;
}

bool HermesVoice::run(void)
{
    ESP_UTILS_LOGD("Run");

    // Start resource recording so brookesia core cleans up UI on close().
    // This is required because we create LVGL objects (labels, button) below.
    startRecordResource();

    // WiFi is already initialized at boot in main.cpp — do NOT reinit.
    // Just create the event group for WiFi state tracking
    if (wifi_events == nullptr) {
        wifi_events = xEventGroupCreate();
    }

    // Check if WiFi is already connected (initialized at boot)
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        xEventGroupSetBits(wifi_events, WIFI_CONNECTED_BIT);
    }

    if (!poll_task_running) xTaskCreate(poll_task, "poll", 4096, nullptr, 5, nullptr);

    // Get active screen and force black background
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    // Wallpaper image (centered, full screen) — shown in IDLE, hidden when text appears
    wallpaper_obj = lv_img_create(scr);
    lv_img_set_src(wallpaper_obj, &wallpaper_img);
    lv_obj_align(wallpaper_obj, LV_ALIGN_CENTER, 0, 0);
    lv_obj_clear_flag(wallpaper_obj, LV_OBJ_FLAG_SCROLLABLE);

    // No back button — use the native brookesia swipe gesture (like Settings)
    // No on-screen "Parler" button — only the physical GPIO0 button is used

    // Title "Hermes" (hidden when answer is showing)
    title_label = lv_label_create(scr);
    lv_label_set_text(title_label, "Hermes");
    lv_obj_set_style_text_font(title_label, &lv_font_dejavu_20_fr, 0);
    lv_obj_set_style_text_color(title_label, lv_color_white(), 0);
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 33);

    // Pastille ronde colorée (GAUCHE du titre "Hermes")
    // Vert=IDLE, Rouge=écoute, Bleu=envoi, Orange=TTS
    state_label = lv_obj_create(scr);
    lv_obj_set_size(state_label, 12, 12);
    lv_obj_set_style_radius(state_label, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(state_label, lv_color_make(0, 200, 0), 0);
    lv_obj_set_style_bg_opa(state_label, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(state_label, 0, 0);
    lv_obj_clear_flag(state_label, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(state_label, LV_ALIGN_TOP_MID, -50, 38);

    // Coche connexion VPS (DROITE du titre "Hermes")
    // ✓ vert si connecté, ✗ rouge sinon
    conn_label = lv_label_create(scr);
    lv_label_set_text(conn_label, LV_SYMBOL_OK);
    lv_obj_set_style_text_color(conn_label, lv_color_make(0, 200, 0), 0);
    // NE PAS appliquer DejaVu sur conn_label: LV_SYMBOL_OK est un glyphe
    // de la police symboles par défaut de LVGL. DejaVu ne le contient pas → carré.
    lv_obj_align(conn_label, LV_ALIGN_TOP_MID, 50, 36);

    // Content label directly on screen — narrow width for round display
    // 380px to avoid clipping in the corners of the 466px round screen
    content_label = lv_label_create(scr);
    lv_label_set_text(content_label, "");
    lv_obj_set_style_text_font(content_label, &lv_font_dejavu_28_fr, 0);
    lv_obj_set_style_text_color(content_label, lv_color_white(), 0);
    lv_label_set_long_mode(content_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(content_label, 380);
    lv_obj_set_style_text_align(content_label, LV_TEXT_ALIGN_CENTER, 0);
    // Aligner le texte en haut-centre: le début du texte apparaît au centre de l'écran rond
    // Au fur et à mesure que le TTS joue, le texte défile vers le haut (téléprompter)
    // Padding top = moitié de l'écran (233px) pour que la 1ère ligne démarre au centre
    lv_obj_set_style_pad_top(content_label, 144, 0);
    lv_obj_align(content_label, LV_ALIGN_TOP_MID, 0, 0);
    // Enable scrolling on the label's parent (screen)
    lv_obj_set_scrollbar_mode(scr, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(scr, LV_DIR_VER);

    // content_cont not used — label is on screen directly, no container scroll
    content_cont = nullptr;

    // tap_btn is kept as nullptr — no on-screen button, only GPIO0
    tap_btn = nullptr;

    return true;
}

bool HermesVoice::back(void)
{
    ESP_UTILS_LOGD("Back");
    // Stop listening if active
    if (voice_state == VOICE_STATE_LISTENING) {
        hermes_voice_toggle();
    }
    ESP_UTILS_CHECK_FALSE_RETURN(notifyCoreClosed(), false, "Notify core closed failed");
    return true;
}

// --- WiFi init is done at boot in main.cpp, no longer needed here ---

// --- HTTP helpers (replace WebSocket — no disconnections possible) ---

static esp_err_t http_post_audio(const uint8_t *data, int len)
{
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%d/audio", HERMES_HTTP_HOST, HERMES_HTTP_PORT);
    esp_http_client_config_t cfg = {};
    cfg.url = url; cfg.method = HTTP_METHOD_POST; cfg.timeout_ms = 15000; cfg.transport_type = HTTP_TRANSPORT_OVER_TCP;
    cfg.buffer_size = 4096;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return ESP_FAIL;
    esp_http_client_set_header(c, "Content-Type", "application/octet-stream");
    esp_http_client_set_header(c, "X-Session", HERMES_SESSION);

    esp_err_t err = esp_http_client_open(c, len);
    if (err != ESP_OK) { esp_http_client_cleanup(c); return err; }
    int written = esp_http_client_write(c, (const char *)data, len);
    if (written < 0) { esp_http_client_close(c); esp_http_client_cleanup(c); return ESP_FAIL; }
    esp_http_client_fetch_headers(c);
    int cl = esp_http_client_get_content_length(c);
    if (cl > 2 && cl < 4096) {
        char *buf = (char *)malloc(cl + 1);
        if (buf) {
            int rd = esp_http_client_read(c, buf, cl);
            if (rd > 0) {
                buf[rd] = '\0';
                char *p = buf;
                while ((p = strstr(p, "{\"type\"")) != nullptr) {
                    char *end = strchr(p, '}');
                    if (!end) break;
                    int mlen = end - p + 1;
                    if (mlen < 512) { char msg[512]; memcpy(msg, p, mlen); msg[mlen] = '\0'; handle_server_message(msg); }
                    p = end + 1;
                }
            }
            free(buf);
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return ESP_OK;
}

static esp_err_t http_post_control(const char *json)
{
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%d/control", HERMES_HTTP_HOST, HERMES_HTTP_PORT);
    esp_http_client_config_t cfg = {};
    cfg.url = url; cfg.method = HTTP_METHOD_POST; cfg.timeout_ms = 15000; cfg.transport_type = HTTP_TRANSPORT_OVER_TCP;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return ESP_FAIL;
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_post_field(c, json, strlen(json));
    esp_err_t err = esp_http_client_perform(c);
    // NE PAS toucher à http_ok ici — seul le poll task gère l'état de connexion
    esp_http_client_cleanup(c);
    return err;
}

static void handle_server_message(const char *text)
{
    ESP_LOGI(TAG, "Server: %s", text);
    if (strstr(text, "\"tts_start\"")) {
        tts_playing = true;
        if (voice_state == VOICE_STATE_LISTENING) voice_state = VOICE_STATE_SENDING;
        // NE PAS écraser l'affichage — garder la réponse à l'écran pendant l'audio
        // Juste changer la pastille en orange (état TTS)
        {
            struct RT { lv_obj_t *s; };
            RT *r=(RT*)malloc(sizeof(RT));
            if(r){r->s=state_label;
            lv_async_call([](void*p){RT*r=(RT*)p; if(r->s)lv_obj_set_style_bg_color(r->s,lv_color_make(255,165,0),0); free(r);},r);}
        }
        char *sz = strstr(text, "\"size\""); if (sz) tts_total_size = atoi(sz+6);
        
        // Télécharger le TTS via GET /tts (un seul téléchargement binaire)
        esp_http_client_config_t tts_cfg = {};
        char tts_url[256];
        snprintf(tts_url, sizeof(tts_url), "http://%s:%d/tts?session=%s", HERMES_HTTP_HOST, HERMES_HTTP_PORT, HERMES_SESSION);
        tts_cfg.url = tts_url;
        tts_cfg.method = HTTP_METHOD_GET;
        tts_cfg.timeout_ms = 10000;
        esp_http_client_handle_t tts_client = esp_http_client_init(&tts_cfg);
        esp_err_t tts_err = esp_http_client_open(tts_client, 0);
        if (tts_err == ESP_OK) {
            int content_length = esp_http_client_fetch_headers(tts_client);
            if (content_length <= 0) content_length = 500000; // fallback max 500KB
            // Allouer un buffer pour tout le TTS — en PSRAM (8MB dispo, DRAM interne trop petite pour 380KB+)
            uint8_t *tts_buf = (uint8_t *)heap_caps_malloc(content_length + 4096, MALLOC_CAP_SPIRAM);
            if (!tts_buf) {
                // Fallback DRAM si PSRAM indisponible
                tts_buf = (uint8_t *)malloc(content_length + 4096);
            }
            if (tts_buf) {
                int total_read = 0, r;
                int max_read = content_length + 4096;
                while (total_read < max_read) {
                    r = esp_http_client_read(tts_client, (char*)(tts_buf + total_read), 4096);
                    if (r <= 0) break;
                    total_read += r;
                }
                esp_http_client_close(tts_client);
                esp_http_client_cleanup(tts_client);
                ESP_LOGI(TAG, "TTS downloaded: %d bytes", total_read);
                
                // Jouer le TTS via I2S (mono → stereo pour le codec)
                // Approche chunk-by-chunk : pas de malloc géant, juste un petit buffer
                if (total_read > 0) {
                    i2s_chan_handle_t tx = bsp_get_i2s_tx_chan();
                    if (tx) {
                        // Ensure TX channel is enabled
                        esp_err_t en_ret = i2s_channel_enable(tx);
                        if (en_ret != ESP_OK && en_ret != ESP_ERR_INVALID_STATE) {
                            ESP_LOGE(TAG, "TTS: i2s_channel_enable failed: %s", esp_err_to_name(en_ret));
                        }
                        // Petit buffer stereo (1024 samples = 4096 bytes stereo)
                        const int CHUNK_SAMPLES = 1024;
                        int16_t *stereo_chunk = (int16_t *)malloc(CHUNK_SAMPLES * 4);
                        int16_t *mono = (int16_t *)tts_buf;
                        int num_samples = total_read / 2;
                        int offset = 0;
                        int write_ok = 0, write_fail = 0;
                        if (stereo_chunk) {
                            while (offset < num_samples) {
                                int n = num_samples - offset;
                                if (n > CHUNK_SAMPLES) n = CHUNK_SAMPLES;
                                for (int i = 0; i < n; i++) {
                                    stereo_chunk[i*2] = mono[offset + i];
                                    stereo_chunk[i*2+1] = mono[offset + i];
                                }
                                size_t bw = 0;
                                esp_err_t wr = i2s_channel_write(tx, stereo_chunk, n * 4, &bw, pdMS_TO_TICKS(200));
                                if (wr == ESP_OK && bw > 0) { write_ok++; }
                                else { write_fail++; if (write_fail <= 3) ESP_LOGE(TAG, "TTS write fail: %s bw=%d", esp_err_to_name(wr), (int)bw); }
                                offset += n;
                                // Téléprompter: faire défiler le texte proportionnellement à l'audio joué
                                if (scroll_anim_active && tts_scroll_target > 0 && num_samples > 0) {
                                    int32_t cur_scroll = (int32_t)((int64_t)offset * tts_scroll_target / num_samples);
                                    lv_obj_scroll_to_y(lv_scr_act(), cur_scroll, LV_ANIM_OFF);
                                }
                            }
                            free(stereo_chunk);
                            ESP_LOGI(TAG, "TTS played: %d samples, writes ok=%d fail=%d", num_samples, write_ok, write_fail);
                        } else {
                            ESP_LOGE(TAG, "TTS: chunk buffer alloc failed");
                        }
                    } else {
                        ESP_LOGE(TAG, "TTS: tx channel is NULL!");
                    }
                }
                free(tts_buf);
            } else {
                ESP_LOGE(TAG, "Failed to alloc TTS buffer (%d bytes)", content_length);
                esp_http_client_close(tts_client);
                esp_http_client_cleanup(tts_client);
            }
        } else {
            ESP_LOGE(TAG, "TTS download failed: %s", esp_err_to_name(tts_err));
            esp_http_client_cleanup(tts_client);
        }
        // TTS fini de jouer — passer à IDLE mais GARDER l'affichage à l'écran
        // Le texte (question + réponse) reste visible jusqu'au prochain appui bouton
        tts_playing = false;
        answer_displayed = true;  // marquer qu'une réponse est affichée
        if (voice_state == VOICE_STATE_SENDING) {
            voice_state = VOICE_STATE_IDLE;
            has_last_transcript = false;
            scroll_anim_active = false;
            // Pastille verte = prêt, mais on n'efface PAS l'écran
            struct RT2 { lv_obj_t *s; };
            RT2 *r2=(RT2*)malloc(sizeof(RT2));
            if(r2){r2->s=state_label;
            lv_async_call([](void*p){RT2*r=(RT2*)p; if(r->s)lv_obj_set_style_bg_color(r->s,lv_color_make(0,200,0),0); free(r);},r2);}
            ESP_LOGI(TAG, "TTS finished — back to IDLE, screen kept (answer_displayed=true)");
        }
        // tts_end sera reçu via le poll suivant (ignoré car déjà IDLE)
        return;
    }
    if (strstr(text, "\"error\"")) {
        voice_state=VOICE_STATE_ERROR; tts_playing=false; scroll_anim_active=false;
        ui_status_update_t *u=(ui_status_update_t*)malloc(sizeof(*u));
        if(u){u->status="Erreur";u->vstate=VOICE_STATE_ERROR;u->state_label=state_label;u->conn_label=conn_label;u->tap_btn=tap_btn;
        lv_async_call([](void*p){ui_status_update_t*ud=(ui_status_update_t*)p; if(ud->state_label)lv_obj_set_style_bg_color(ud->state_label,lv_color_make(255,0,0),0); free(ud);},u);}
        return;
    }
    if (strstr(text, "\"queue_pending\"")) { lv_async_call([](void*){if(state_label)lv_obj_set_style_bg_color(state_label,lv_color_make(180,0,255),0);},nullptr); return; }
    if (strstr(text, "\"queue_clear\"")) {
        if(voice_state!=VOICE_STATE_LISTENING&&voice_state!=VOICE_STATE_SENDING){
            voice_state=VOICE_STATE_IDLE;
            // NE PAS effacer l'écran si une réponse est affichée
            if(!answer_displayed) update_ui_state("Pret");
            // Si réponse affichée: juste pastille verte, on garde le texte
            else {
                struct RT3 { lv_obj_t *s; };
                RT3 *r3=(RT3*)malloc(sizeof(RT3));
                if(r3){r3->s=state_label;
                lv_async_call([](void*p){RT3*r=(RT3*)p; if(r->s)lv_obj_set_style_bg_color(r->s,lv_color_make(0,200,0),0); free(r);},r3);}
            }
        }
        return;
    }
    if (strstr(text, "\"tts_end\"")) {
        // tts_end du serveur — ne pas effacer l'écran ici
        // c'est le code de lecture TTS qui gère la fin (tts_start handler)
        tts_playing = false;
        return;
    }
    if (strstr(text, "\"ping\"") || strstr(text, "\"status\"")) return;
    // Veille on/off command from relay (voice command "veille on/off")
    if (strstr(text, "\"veille\"")) {
        bool enable = strstr(text, "\"enabled\":true") || strstr(text, "\"enabled\": true");
        veille_enabled = enable;
        ESP_LOGI(TAG, "Veille %s via voice command", enable ? "ON" : "OFF");
        if (enable) {
            reset_activity();  // start the 2min countdown
        }
        return;
    }
    if (strstr(text, "\"transcript\"")) {
        cJSON *r2=cJSON_Parse(text);
        if(r2){cJSON*t2=cJSON_GetObjectItem(r2,"text"); if(t2&&cJSON_IsString(t2)){strncpy(last_transcript,t2->valuestring,sizeof(last_transcript)-1);last_transcript[sizeof(last_transcript)-1]='\\0';has_last_transcript=true;}cJSON_Delete(r2);}
    }
    // TTS chunk (base64)
    if (strstr(text, "\"tts_chunk\"")) {
        cJSON *root=cJSON_Parse(text);
        if(root){ cJSON*d=cJSON_GetObjectItem(root,"data");
        if(d&&cJSON_IsString(d)){
            // Decode base64 using mbedtls
            size_t out_len=0;
            uint8_t *dec=(uint8_t*)malloc(strlen(d->valuestring));
            if(dec){
                // Minimal base64 decode
                const char *b=d->valuestring; int o=0; int q[4]; int qi=0;
                auto b64d=[](char c)->int{ if(c>='A'&&c<='Z')return c-'A'; if(c>='a'&&c<='z')return c-'a'+26; if(c>='0'&&c<='9')return c-'0'+52; if(c=='+')return 62; if(c=='/')return 63; return -1; };
                for(int i=0;b[i];i++){ if(b[i]=='=')break; int v=b64d(b[i]); if(v<0)continue; q[qi++]=v; if(qi==4){dec[o++]=(q[0]<<2)|(q[1]>>4);dec[o++]=(q[1]<<4)|(q[2]>>2);dec[o++]=(q[2]<<6)|q[3];qi=0;} }
                if(qi>=2){dec[o++]=(q[0]<<2)|(q[1]>>4);} if(qi>=3){dec[o++]=(q[1]<<4)|(q[2]>>2);}
                // Play via I2S
                i2s_chan_handle_t tx=bsp_get_i2s_tx_chan();
                if(tx&&o>0){ int ms=o/2; int ss=ms*4; uint8_t*sb=(uint8_t*)malloc(ss);
                if(sb){ int16_t*s=(int16_t*)dec; int16_t*dd=(int16_t*)sb; for(int i=0;i<ms;i++){dd[i*2]=s[i];dd[i*2+1]=s[i];} size_t bw=0; i2s_channel_write(tx,sb,ss,&bw,pdMS_TO_TICKS(100)); free(sb);} }
                free(dec);
            }
        } cJSON_Delete(root); }
        return;
    }
    // Partial or answer
    bool is_ans = strstr(text,"\"answer\"") || strstr(text,"\"response\"");
    bool is_part = strstr(text,"\"partial\"");
    bool is_tr = strstr(text,"\"transcript\"");
    if (is_part || is_ans || is_tr) {
        cJSON *root=cJSON_Parse(text);
        if(root){ cJSON*to=cJSON_GetObjectItem(root,"text");
        if(to&&cJSON_IsString(to)){
            ESP_LOGI(TAG, "UI msg: part=%d ans=%d tr=%d text='%.60s' lbl=%p state=%d", is_part, is_ans, is_tr, to->valuestring, content_label, voice_state);
            struct TU{lv_obj_t*lbl;char*txt;bool ans;char*question;};
            TU*tu=(TU*)malloc(sizeof(TU));
            if(tu){tu->lbl=content_label;tu->txt=strdup(to->valuestring);tu->ans=is_ans;
            tu->question=(has_last_transcript&&strlen(last_transcript)>0)?strdup(last_transcript):nullptr;
            if(is_ans) answer_displayed = true;  // marquer qu'une réponse est affichée
            lv_async_call([](void*p){TU*t=(TU*)p; if(!t->lbl||!t->txt){free(t->txt);if(t->question)free(t->question);free(t);return;}
                lv_obj_t*scr=lv_scr_act();
                // Hide wallpaper when text appears
                if(wallpaper_obj) lv_obj_add_flag(wallpaper_obj, LV_OBJ_FLAG_HIDDEN);
                if(t->ans){
                    // Afficher question + réponse ensemble sur l'écran
                    if(t->question){
                        char combined[768];
                        snprintf(combined,sizeof(combined),"Vous: %s\n\n%s",t->question,t->txt);
                        lv_label_set_text(t->lbl,combined);
                    } else {
                        lv_label_set_text(t->lbl,t->txt);
                    }
                    lv_obj_set_style_text_color(t->lbl,lv_color_make(255,180,0),0);
                    if(title_label){lv_obj_add_flag(title_label,LV_OBJ_FLAG_HIDDEN);} if(tap_btn){lv_obj_add_flag(tap_btn,LV_OBJ_FLAG_HIDDEN);} if(state_label){lv_obj_add_flag(state_label,LV_OBJ_FLAG_HIDDEN);}
                    // Téléprompter: commencer au centre (scroll 0 = début du texte au centre)
                    lv_obj_update_layout(scr);
                    int32_t ch=lv_obj_get_height(t->lbl),sh=lv_obj_get_height(scr);
                    int32_t total_scroll = ch - sh; if(total_scroll<0) total_scroll=0;
                    tts_scroll_target = total_scroll;
                    // Démarrer au centre: scroll 0 = première ligne au centre de l'écran
                    lv_obj_scroll_to_y(scr, 0, LV_ANIM_OFF);
                    scroll_anim_active = true;
                    ESP_LOGI(TAG, "Teleprompter: text_h=%d screen_h=%d target_scroll=%d", ch, sh, total_scroll);
                } else { const char*txt=t->txt; size_t tl=strlen(txt); if(tl>600)txt=txt+(tl-600);
                    lv_label_set_text(t->lbl,txt);lv_obj_set_style_text_color(t->lbl,lv_color_white(),0);
                    lv_obj_update_layout(scr);lv_obj_scroll_to_y(scr,LV_COORD_MAX,LV_ANIM_ON);
                } free(t->txt);if(t->question)free(t->question);free(t);
            },tu);}
        } cJSON_Delete(root); }
    }
}

static void poll_task(void *arg)
{
    ESP_LOGI(TAG, "Poll task started (HTTP mode)");
    poll_task_running = true;
    while (poll_task_running) {
        // Pendant l'écoute: poll rapide pour afficher les partials
        // mais avec un délai court pour libérer les sockets entre chaque poll
        if (voice_state == VOICE_STATE_LISTENING) {
            // Poll court (2s timeout) au lieu de 30s — libère les sockets
            char url2[256];
            snprintf(url2, sizeof(url2), "http://%s:%d/poll?session=%s", HERMES_HTTP_HOST, HERMES_HTTP_PORT, HERMES_SESSION);
            esp_http_client_config_t cfg2 = {};
            cfg2.url = url2; cfg2.method = HTTP_METHOD_GET; cfg2.timeout_ms = 500;
            esp_http_client_handle_t c2 = esp_http_client_init(&cfg2);
            if (c2) {
                esp_err_t err2 = esp_http_client_open(c2, 0);
                if (err2 == ESP_OK) {
                    esp_http_client_fetch_headers(c2);
                    char *buf2 = (char*)malloc(4096);
                    if (buf2) { int t2=0,r2; while(t2<4095){r2=esp_http_client_read(c2,buf2+t2,4095-t2); if(r2<=0)break; t2+=r2;} buf2[t2]='\\0';
                        if(t2>0){http_ok=true;handle_server_message(buf2);} free(buf2); }
                    esp_http_client_close(c2);
                }
                esp_http_client_cleanup(c2);
            }
            vTaskDelay(pdMS_TO_TICKS(500));  // 500ms entre polls pour laisser les sockets libres pour POST audio
            continue;
        }
        char url[256];
        snprintf(url, sizeof(url), "http://%s:%d/poll?session=%s", HERMES_HTTP_HOST, HERMES_HTTP_PORT, HERMES_SESSION);
        esp_http_client_config_t cfg = {};
        cfg.url = url; cfg.method = HTTP_METHOD_GET; cfg.timeout_ms = 8000;
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (!c) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
        esp_err_t err = esp_http_client_open(c, 0);
        if (err == ESP_OK) {
            esp_http_client_fetch_headers(c);
            char *buf = (char*)malloc(4096);
            if (buf) { int tot=0,rl; while(tot<4095){rl=esp_http_client_read(c,buf+tot,4095-tot); if(rl<=0)break; tot+=rl;} buf[tot]='\\0';
                if(tot>0){http_ok=true;handle_server_message(buf);} free(buf); }
            esp_http_client_close(c);
        } else http_ok = false;
        esp_http_client_cleanup(c);
        if (!poll_task_running) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    poll_task_running = false;
    vTaskDelete(nullptr);
}

// --- UI update helper ---
// Use lv_async_call to schedule the LVGL update on the LVGL task. This avoids
// ever blocking a non-LVGL caller (hv_start, hv_stop, WS event handler) on
// bsp_display_lock(). The label pointer and text are stored in a small
// per-call struct; the LVGL task frees it after applying.
// (ui_status_update_t moved to line 103 for early visibility)
static void update_ui_state_async(void *user_data)
{
    ui_status_update_t *u = (ui_status_update_t *)user_data;
    if (!u->state_label && !u->conn_label) { free(u); return; }

    // --- Pastille ronde colorée (state_label, gauche) ---
    // Vert  = IDLE (prêt)
    // Rouge = LISTENING (écoute micro)
    // Bleu  = SENDING (envoi, attente réponse Hermes)
    // Orange= TTS en cours (réponse audio)
    if (u->state_label) {
        lv_color_t color;

        if (u->vstate == VOICE_STATE_LISTENING) {
            color = lv_color_make(255, 50, 50);     // rouge
        } else if (u->vstate == VOICE_STATE_SENDING) {
            if (tts_playing) {
                color = lv_color_make(255, 165, 0);  // orange
            } else {
                color = lv_color_make(50, 120, 255); // bleu
            }
        } else {
            if (strstr(u->status, "Deconnecte") || strstr(u->status, "Erreur")) {
                color = lv_color_make(255, 0, 0);    // rouge erreur
            } else {
                color = lv_color_make(0, 200, 0);   // vert = prêt
            }
        }
        lv_obj_set_style_bg_color(u->state_label, color, 0);
        lv_obj_clear_flag(u->state_label, LV_OBJ_FLAG_HIDDEN);
    }

    // --- Coche connexion VPS (conn_label, droite) ---
    // ✓ vert si connecté, ✗ rouge sinon — ne change PAS avec l'état du bouton
    if (u->conn_label) {
        if (http_ok) {
            lv_label_set_text(u->conn_label, LV_SYMBOL_OK);
            lv_obj_set_style_text_color(u->conn_label, lv_color_make(0, 200, 0), 0);
        } else {
            lv_label_set_text(u->conn_label, LV_SYMBOL_CLOSE);
            lv_obj_set_style_text_color(u->conn_label, lv_color_make(255, 0, 0), 0);
        }
    }

    // --- Wallpaper + content_label + title (tout dans la même mise à jour LVGL) ---
    // IDLE: wallpaper visible, content vide, title "Hermes" visible
    // LISTENING: wallpaper caché, content = status, title visible
    // SENDING/ans: wallpaper caché, content = status (si non vide), title caché si answer
    if (u->vstate == VOICE_STATE_LISTENING) {
        if (u->wallpaper_obj) lv_obj_add_flag(u->wallpaper_obj, LV_OBJ_FLAG_HIDDEN);
        if (u->content_label && u->status && u->status[0]) {
            lv_label_set_text(u->content_label, u->status);
            lv_obj_set_style_text_color(u->content_label, lv_color_white(), 0);
        }
        if (u->title_label) lv_obj_clear_flag(u->title_label, LV_OBJ_FLAG_HIDDEN);
    } else if (u->vstate == VOICE_STATE_IDLE) {
        if (answer_displayed) {
            // Une réponse est affichée — GARDER le texte à l'écran
            // Ne pas remettre le wallpaper, ne pas effacer le label
            // Juste s'assurer que la pastille est visible (déjà gérée plus haut)
        } else {
            if (u->wallpaper_obj) lv_obj_clear_flag(u->wallpaper_obj, LV_OBJ_FLAG_HIDDEN);
            if (u->content_label) lv_label_set_text(u->content_label, "");
            if (u->title_label) lv_obj_clear_flag(u->title_label, LV_OBJ_FLAG_HIDDEN);
            lv_obj_scroll_to_y(lv_scr_act(), 0, LV_ANIM_OFF);
        }
    }

    free(u);
}
static void update_ui_state(const char *status)
{
    ui_status_update_t *u = (ui_status_update_t *)malloc(sizeof(*u));
    if (!u) return;
    u->status = status;
    u->vstate = voice_state;
    u->state_label = state_label;
    u->conn_label = conn_label;
    u->tap_btn = tap_btn;
    u->content_label = content_label;
    u->wallpaper_obj = wallpaper_obj;
    u->title_label = title_label;
    lv_async_call(update_ui_state_async, u);
}

// --- Ensure init: open ES8311 (speaker) + ES7210 (mic) codecs ---
//
// MusicPlayer has been removed from the build, so nobody touches the I2S
// channels before us. The BSP initializes TX (STD stereo 24000 Hz) and RX
// (TDM 4-slot 24000 Hz) at boot. We just need to:
//   1. Init the codec handles (I2C registration)
//   2. Open the speaker (ES8311) — provides MCLK for the ES7210
//   3. Open the mic (ES7210) — starts the ADC, TDM mode
//   4. Read via esp_codec_dev_read (same as xiaozhi BoxAudioCodec::Read)
//   5. Write silence via esp_codec_dev_write to keep TX BCLK/WS alive
static bool codecs_opened = false;

// Close and reopen codecs to guarantee clean state before each listening session
// Prevents saturation/instability between 1st and 2nd message (TTS playback perturbs ES7210)
static void reopen_codecs(void) {
    if (codecs_opened && spk_handle) {
        esp_codec_dev_close(spk_handle);
        ESP_LOGI(TAG, "reopen_codecs: closed spk");
    }
    if (codecs_opened && mic_handle) {
        esp_codec_dev_close(mic_handle);
        ESP_LOGI(TAG, "reopen_codecs: closed mic");
    }
    codecs_opened = false;
    // Small delay to let I2S clocks settle
    vTaskDelay(pdMS_TO_TICKS(50));
    
    // Reopen speaker (ES8311) — provides MCLK for ES7210
    esp_codec_dev_sample_info_t spk_fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .channel_mask = 0,
        .sample_rate = 16000,
        .mclk_multiple = 0,
    };
    esp_err_t ret_spk = esp_codec_dev_open(spk_handle, &spk_fs);
    ESP_LOGI(TAG, "reopen_codecs: spk open=%s", esp_err_to_name(ret_spk));
    if (ret_spk == ESP_OK) {
        esp_codec_dev_set_out_vol(spk_handle, 100.0);
        ESP_LOGI(TAG, "reopen_codecs: spk volume set to 100%%");
    }
    
    // Reopen mic (ES7210) — 4ch TDM at 16kHz for AFE
    esp_codec_dev_sample_info_t mic_fs = {
        .bits_per_sample = 16,
        .channel = 4,
        .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0)
                       | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1)
                       | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2)
                       | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3),
        .sample_rate = 16000,
        .mclk_multiple = 0,
    };
    esp_err_t ret_mic = esp_codec_dev_open(mic_handle, &mic_fs);
    ESP_LOGI(TAG, "reopen_codecs: mic open=%s", esp_err_to_name(ret_mic));
    if (ret_mic == ESP_OK) {
        esp_codec_dev_set_in_channel_gain(mic_handle,
            ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0)
            | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1)
            | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2)
            | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3), 40.0);
        ESP_LOGI(TAG, "reopen_codecs: ES7210 gain reset to 40dB");
        // Désactiver l'automute ES7210 (register 0x13 = 0x00)
        es7210_write_reg(0x13, 0x00);
        ESP_LOGI(TAG, "reopen_codecs: ES7210 automute disabled");

        // CRITICAL: esp_codec_dev_open does NOT re-enable the I2S channels
        // after close(). We must manually enable RX (and TX) or read() returns 0.
        i2s_chan_handle_t rx = bsp_get_i2s_rx_chan();
        if (rx) {
            esp_err_t en = i2s_channel_enable(rx);
            ESP_LOGI(TAG, "reopen_codecs: I2S RX enable=%s", esp_err_to_name(en));
        }
        i2s_chan_handle_t tx = bsp_get_i2s_tx_chan();
        if (tx) {
            esp_err_t en = i2s_channel_enable(tx);
            ESP_LOGI(TAG, "reopen_codecs: I2S TX enable=%s", esp_err_to_name(en));
        }
    }
    codecs_opened = true;
}

// Phone pointer (set from main.cpp)
static void *s_phone_ptr = nullptr;
static int s_hermes_app_id = -1;

extern "C" void hermes_voice_set_phone(void *phone) { s_phone_ptr = phone; }
extern "C" void hermes_voice_set_app_id(int id) { s_hermes_app_id = id; }

// Force sleep — appelé par PigeonApp::run() pour libérer la RAM SPI
// Soft: coupe les codecs seulement, WiFi reste ON (le timer pigeon coupera le WiFi après 2 min)
extern "C" void hermes_voice_force_sleep(void) {
    if (!is_sleeping) {
        is_sleeping = true;
        audio_task_running = false;
        afe_feed_running = false;
        afe_fetch_running = false;
        tts_playing = false;
        vTaskDelay(pdMS_TO_TICKS(100));
        if (codecs_opened) {
            if (mic_handle) esp_codec_dev_close(mic_handle);
            if (spk_handle) esp_codec_dev_close(spk_handle);
            codecs_opened = false;
            ESP_LOGI(TAG, "Force sleep: codecs closed (WiFi still on)");
        }
    }
}

// Deep sleep — coupe TOUT (WiFi + écran 1% + codecs)
// Exporté pour que l'app Pigeon puisse l'appeler après 2 min d'inactivité
extern "C" void hermes_voice_deep_sleep(void) {
    enter_sleep();
}

// Wake from deep sleep — relance WiFi + écran 100%
// Exporté pour que l'app Pigeon puisse l'appeler au touch
extern "C" void hermes_voice_wake_up(void) {
    if (is_sleeping) {
        wake_up();
    }
}

// Wake up from sleep — appelé quand on revient à Hermes
// Rouvre les codecs fermés par force_sleep() sinon le micro est mort
extern "C" void hermes_voice_force_wake(void) {
    if (is_sleeping) {
        is_sleeping = false;
        // Rouvrir les codecs si ils ont été fermés par force_sleep
        if (!codecs_opened && mic_handle && spk_handle) {
            ESP_LOGI(TAG, "Force wake: reopening codecs");
            reopen_codecs();
        }
    }
}

extern "C" void hermes_voice_ensure_init(void)
{
    if (s_afe_initialized) return;

    // 0. Initialize I2S at 16kHz BEFORE codec init — BSP defaults to 24kHz
    // but AFE requires 16kHz. bsp_audio_init() returns early if already called,
    // so this 16kHz config sticks and bsp_audio_codec_speaker_init() won't
    // override it. Both TX (STD) and RX (TDM) will run at 16kHz.
    {
        i2s_std_config_t i2s_16k = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
            .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
                .mclk = BSP_I2S_MCLK,
                .bclk = BSP_I2S_SCLK,
                .ws   = BSP_I2S_LCLK,
                .dout = BSP_I2S_DOUT,
                .din  = BSP_I2S_DSIN,
                .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
            },
        };
        esp_err_t i2s_ret = bsp_audio_init(&i2s_16k);
        ESP_LOGI(TAG, "I2S init at 16kHz: %s", esp_err_to_name(i2s_ret));
    }

    // 1. Init codecs (ES8311 speaker + ES7210 mic) via BSP
    //    bsp_audio_init(NULL) inside these will return ESP_OK (already done above)
    if (!spk_handle) {
        spk_handle = bsp_audio_codec_speaker_init();
        ESP_LOGI(TAG, "Speaker codec init: %s", spk_handle ? "OK" : "FAIL");
    }
    if (!mic_handle) {
        mic_handle = bsp_audio_codec_microphone_init();
        ESP_LOGI(TAG, "Mic codec init: %s", mic_handle ? "OK" : "FAIL");
    }
    if (!spk_handle || !mic_handle) {
        ESP_LOGE(TAG, "Codec init failed — cannot start AFE");
        return;
    }

    // 2. Init I2C for ES7210 direct register access (gain, automute)
    if (es7210_dev_handle == NULL) {
        i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
        if (bus) {
            i2c_device_config_t dev_cfg = {
                .dev_addr_length = I2C_ADDR_BIT_LEN_7,
                .device_address = ES7210_I2C_ADDR_7BIT,
                .scl_speed_hz = 100000,
            };
            i2c_master_bus_add_device(bus, &dev_cfg, &es7210_dev_handle);
            ESP_LOGI(TAG, "ES7210 I2C device: %s", es7210_dev_handle ? "OK" : "FAIL");
        }
    }

    // 3. Open codecs at 16kHz — now safe because I2S is already at 16kHz.
    // esp_codec_dev_open configures the ES7210/ES8311 internal registers
    // (sample rate, TDM format, gain) which bsp_audio_codec_*_init() does NOT do.
    // Without this, the ES7210 stays in its default state and produces no audio.
    esp_codec_dev_sample_info_t spk_fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .channel_mask = 0,
        .sample_rate = 16000,
        .mclk_multiple = 0,
    };
    esp_err_t ret_spk = esp_codec_dev_open(spk_handle, &spk_fs);
    ESP_LOGI(TAG, "spk open at 16kHz: %s", esp_err_to_name(ret_spk));
    if (ret_spk == ESP_OK) {
        esp_codec_dev_set_out_vol(spk_handle, 100.0);
        ESP_LOGI(TAG, "spk volume set to 100%%");
    }

    esp_codec_dev_sample_info_t mic_fs = {
        .bits_per_sample = 16,
        .channel = 4,
        .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0)
                       | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1)
                       | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2)
                       | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3),
        .sample_rate = 16000,
        .mclk_multiple = 0,
    };
    esp_err_t ret_mic = esp_codec_dev_open(mic_handle, &mic_fs);
    ESP_LOGI(TAG, "mic open at 16kHz: %s", esp_err_to_name(ret_mic));
    if (ret_mic == ESP_OK) {
        esp_codec_dev_set_in_channel_gain(mic_handle,
            ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0)
            | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1)
            | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2)
            | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3), 40.0);
        ESP_LOGI(TAG, "ES7210 gain set to 40dB");
    }
    // Disable ES7210 automute via direct I2C
    if (es7210_dev_handle) {
        es7210_write_reg(0x13, 0x00);
        ESP_LOGI(TAG, "ES7210 automute disabled (direct I2C)");
    }
    codecs_opened = true;

    // 4. Create AFE instance (low-level ESP-SR API — no GMF needed)
    // Channel format: 4 TDM channels from ES7210 = all mics, no ref
    // AEC disabled: no playback reference available during listening,
    // and AEC with mic-as-ref kills the voice signal
    ESP_LOGI(TAG, "Creating AFE instance (beamforming + VAD, NO AEC)...");
    srmodel_list_t *models = esp_srmodel_init("model");
    const char *ch_format = "MMNN";  // 2 mics active — 4 mics (MMMM) causes OOM on display SPI

    afe_config_t *afe_cfg = afe_config_init(ch_format, models, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);
    if (!afe_cfg) {
        ESP_LOGE(TAG, "afe_config_init failed");
        return;
    }

    // Configure AFE: disable wakenet (button-triggered), disable AEC (no ref),
    // enable SE (beamforming 2 mics) + VAD + AGC
    afe_cfg->wakenet_init = false;       // No wake word — physical button
    afe_cfg->aec_init = false;           // NO AEC — no playback ref, kills voice otherwise
    afe_cfg->se_init = true;             // Speech Enhancement (beamforming 2 mics)
    afe_cfg->vad_init = true;            // Voice Activity Detection
    afe_cfg->vad_mode = VAD_MODE_4;       // stricter VAD — rejects ambient noise better
    afe_cfg->vad_min_speech_ms = 64;
    afe_cfg->vad_min_noise_ms = 500;       // faster end-of-speech detection
    afe_cfg->agc_init = true;            // Automatic Gain Control
    afe_cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    afe_cfg->pcm_config.total_ch_num = 4;
    afe_cfg->pcm_config.mic_num = 2;     // 2 mics — 4 causes OOM
    afe_cfg->pcm_config.ref_num = 0;
    afe_cfg->pcm_config.sample_rate = 16000;

    afe_handle = esp_afe_handle_from_config(afe_cfg);
    if (!afe_handle) {
        ESP_LOGE(TAG, "esp_afe_handle_from_config returned NULL");
        free(afe_cfg);
        return;
    }

    afe_data = afe_handle->create_from_config(afe_cfg);
    if (!afe_data) {
        ESP_LOGE(TAG, "AFE create_from_config failed");
        free(afe_cfg);
        return;
    }

    ESP_LOGI(TAG, "AFE created — pipeline:");
    afe_handle->print_pipeline(afe_data);

    // 5. Wait for WiFi (max 10s)
    if (wifi_events) {
        EventBits_t bits = xEventGroupGetBits(wifi_events);
        if (!(bits & WIFI_CONNECTED_BIT)) {
            update_ui_state("WiFi: Attente...");
            xEventGroupWaitBits(wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(10000));
        }
    }

    update_ui_state("Pret");
    s_afe_initialized = true;
    ESP_LOGI(TAG, "AFE initialized — beamforming active on 2 mics");

    // Start sleep timer (checks every 30s, sleeps after 2min of inactivity)
    last_activity_us = esp_timer_get_time();
    if (sleep_timer == nullptr) {
        const esp_timer_create_args_t timer_args = {
            .callback = sleep_timer_callback,
            .arg = nullptr,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "sleep_timer"
        };
        esp_timer_create(&timer_args, &sleep_timer);
        esp_timer_start_periodic(sleep_timer, 30000000);  // 30s periodic check
        ESP_LOGI(TAG, "Sleep timer started (2min timeout, veille=%s)", veille_enabled ? "ON" : "OFF");
    }
}
// --- Raw audio capture task: read I2S TDM, extract channel 0, POST to server ---
// Bypass AFE entirely — it was destroying the signal (AEC/SE killed everything).
// We read 4-channel TDM from ES7210, extract channel 0 (mono), and POST directly.
static void raw_capture_task(void *arg)
{
    const int chunk_samples = 512;   // 512 samples per channel per read
    const int num_channels = 4;       // TDM 4-slot
    const int read_size = chunk_samples * num_channels * sizeof(int16_t);  // 4096 bytes
    const int mono_size = chunk_samples * sizeof(int16_t);  // 1024 bytes

    int16_t *raw_buf = (int16_t *)malloc(read_size);
    int16_t *mono_buf = (int16_t *)malloc(mono_size);
    // Accumulate 5 chunks before POSTing (5 * 1024 = 5120 bytes = 320ms)
    const int accum_chunks = 5;
    const int accum_size = mono_size * accum_chunks;
    uint8_t *accum_buf = (uint8_t *)malloc(accum_size);
    int accum_pos = 0;
    if (!raw_buf || !mono_buf || !accum_buf) {
        ESP_LOGE(TAG, "raw_capture: buffer alloc failed");
        free(raw_buf); free(mono_buf); free(accum_buf);
        audio_task_running = false;
        vTaskDelete(nullptr);
        return;
    }

    // Use esp_codec_dev_read (same as AFE feed did) — handles I2S enable internally
    i2s_chan_handle_t rx = bsp_get_i2s_rx_chan();
    ESP_LOGI(TAG, "raw_capture: chunk=%d ch=%d read=%d mono=%d rx=%p",
             chunk_samples, num_channels, read_size, mono_size, rx);

    audio_task_running = true;
    int read_count = 0;
    int fail_count = 0;
    int post_count = 0;

    while (audio_task_running && voice_state == VOICE_STATE_LISTENING) {
        size_t bytes_read = 0;
        // Use esp_codec_dev_read first (handles I2S channel enable)
        int dev_read = 0;
        if (mic_handle) {
            dev_read = esp_codec_dev_read(mic_handle, raw_buf, read_size);
        }
        if (dev_read > 0) {
            bytes_read = dev_read;
        } else {
            // Fallback: raw I2S read
            esp_err_t ret = i2s_channel_read(rx, raw_buf, read_size, &bytes_read, pdMS_TO_TICKS(100));
            if (ret != ESP_OK || bytes_read != (size_t)read_size) {
                fail_count++;
                if (fail_count <= 5 || fail_count % 50 == 0) {
                    ESP_LOGW(TAG, "raw_read: dev=%d i2s=%s bytes=%d/%d fail=%d",
                        dev_read, esp_err_to_name(ret), (int)bytes_read, read_size, fail_count);
                }
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
        }
        read_count++;

        // Extract channel 0 from interleaved 4-channel TDM
        for (int i = 0; i < chunk_samples; i++) {
            mono_buf[i] = raw_buf[i * num_channels];  // channel 0
        }

        // Accumulate 3 chunks (3072 bytes = 192ms) before POSTing
        // to reduce HTTP socket pressure while keeping latency low
        memcpy(accum_buf + accum_pos, mono_buf, mono_size);
        accum_pos += mono_size;
        if (accum_pos >= accum_size) {
            esp_err_t post_ret = http_post_audio(accum_buf, accum_pos);
            if (post_ret == ESP_OK) {
                post_count++;
            }
            accum_pos = 0;
        }

        // Log every 100 reads
        if (read_count <= 3 || read_count % 100 == 0) {
            int16_t peak = 0;
            for (int i = 0; i < chunk_samples; i++) {
                int16_t v = mono_buf[i];
                if (v < 0) v = -v;
                if (v > peak) peak = v;
            }
            ESP_LOGI(TAG, "raw[%d]: peak=%d posts=%d fails=%d", read_count, peak, post_count, fail_count);
        }
        taskYIELD();
    }

    free(raw_buf);
    free(mono_buf);
    free(accum_buf);
    ESP_LOGI(TAG, "raw_capture exiting (reads=%d posts=%d fails=%d)", read_count, post_count, fail_count);
    audio_task_running = false;
    vTaskDelete(nullptr);
}
static void afe_feed_task(void *arg)
{
    int chunksize = afe_handle->get_feed_chunksize(afe_data);
    int channels = afe_handle->get_feed_channel_num(afe_data);
    int feed_buf_size = chunksize * channels * sizeof(int16_t);
    int16_t *feed_buf = (int16_t *)malloc(feed_buf_size);
    if (!feed_buf) {
        ESP_LOGE(TAG, "AFE feed buffer alloc failed (%d bytes)", feed_buf_size);
        afe_feed_running = false;
        vTaskDelete(nullptr);
        return;
    }

    // Use esp_codec_dev_read — now that codecs are opened at 16kHz via
    // esp_codec_dev_open, this should return real audio data.
    // Fallback: if codec_dev_read returns 0, try i2s_channel_read directly.
    i2s_chan_handle_t rx = bsp_get_i2s_rx_chan();
    ESP_LOGI(TAG, "AFE feed: chunk=%d ch=%d buf=%d bytes, rx=%p", chunksize, channels, feed_buf_size, rx);

    afe_feed_running = true;
    int read_count = 0;
    int fail_count = 0;

    while (afe_feed_running && voice_state == VOICE_STATE_LISTENING) {
        if (rx) {
            size_t bytes_read = 0;
            // Try esp_codec_dev_read first (uses configured codec)
            int dev_read = 0;
            if (mic_handle) {
                dev_read = esp_codec_dev_read(mic_handle, feed_buf, feed_buf_size);
            }
            if (dev_read > 0) {
                bytes_read = dev_read;
                // Log raw signal level for diagnostic (first 5 + every 100)
                if (read_count < 5 || read_count % 100 == 0) {
                    int16_t peak = 0; int32_t sum = 0;
                    int nsamples = bytes_read / sizeof(int16_t);
                    for (int i = 0; i < nsamples && i < 256; i++) {
                        int16_t v = feed_buf[i]; if (v < 0) v = -v;
                        if (v > peak) { peak = v; } sum += v;
                    }
                    ESP_LOGI(TAG, "AFE feed[%d]: %d bytes OK (codec_dev_read) raw peak=%d rms=%d",
                        read_count+1, bytes_read, peak, sum/256);
                }
                afe_handle->feed(afe_data, feed_buf);
                read_count++;
            } else {
                // Fallback: raw I2S read
                esp_err_t ret = i2s_channel_read(rx, feed_buf, feed_buf_size, &bytes_read, pdMS_TO_TICKS(100));
                if (ret == ESP_OK && bytes_read == (size_t)feed_buf_size) {
                    // Log raw signal level for diagnostic
                    if (read_count < 5 || read_count % 100 == 0) {
                        int16_t peak = 0; int32_t sum = 0;
                        int nsamples = bytes_read / sizeof(int16_t);
                        for (int i = 0; i < nsamples && i < 256; i++) {
                            int16_t v = feed_buf[i]; if (v < 0) v = -v;
                            if (v > peak) { peak = v; } sum += v;
                        }
                        ESP_LOGI(TAG, "AFE feed[%d]: %d bytes OK (i2s_read) raw peak=%d rms=%d",
                            read_count+1, bytes_read, peak, sum/256);
                    }
                    afe_handle->feed(afe_data, feed_buf);
                    read_count++;
                } else {
                    fail_count++;
                    if (fail_count <= 5 || fail_count % 50 == 0) {
                        ESP_LOGW(TAG, "read fail: dev=%d i2s=%s bytes=%d/%d fail=%d",
                            dev_read, esp_err_to_name(ret), (int)bytes_read, feed_buf_size, fail_count);
                    }
                    vTaskDelay(pdMS_TO_TICKS(5));
                }
            }
        } else {
            ESP_LOGE(TAG, "rx channel is NULL!");
            break;
        }
        taskYIELD();
    }

    free(feed_buf);
    afe_feed_running = false;
    ESP_LOGI(TAG, "AFE feed task exiting (reads=%d, fails=%d)", read_count, fail_count);
    vTaskDelete(nullptr);
}

// --- AFE fetch task: fetches cleaned mono from AFE and POSTs to server ---
// Accumulates 3 chunks (3*1024 = 3072 bytes) before each HTTP POST to reduce
// network overhead and avoid Ringbuffer overflow.
static void afe_fetch_task(void *arg)
{
    afe_fetch_running = true;
    int post_count = 0;
    int fetch_count = 0;
    // Heap-allocated accumulation buffer (stack is only 6144 — can't put 4KB on it)
    uint8_t *accum_buf = (uint8_t *)malloc(16384);
    if (!accum_buf) {
        ESP_LOGE(TAG, "AFE fetch: accum_buf malloc failed");
        afe_fetch_running = false;
        vTaskDelete(nullptr);
        return;
    }
    int accum_len = 0;
    const int ACCUM_TARGET = 4;  // POST every 4 chunks

    while (afe_fetch_running && voice_state == VOICE_STATE_LISTENING) {
        afe_fetch_result_t *res = afe_handle->fetch_with_delay(afe_data, pdMS_TO_TICKS(2000));
        if (!res || res->ret_value < 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        if (res->data_size > 0 && accum_len + res->data_size <= 16384) {
            memcpy(accum_buf + accum_len, res->data, res->data_size);
            accum_len += res->data_size;
            fetch_count++;
            if (fetch_count <= 3 || fetch_count % 50 == 0) {
                ESP_LOGI(TAG, "AFE fetch[%d]: %d bytes, vad=%d (accum=%d/%d)",
                    fetch_count, res->data_size, res->vad_state, accum_len, ACCUM_TARGET * 1024);
            }
            // POST every 4 chunks (8192 bytes = 512ms) — moins de requêtes = plus d'audio capturé
            if (fetch_count >= 4) {
                http_post_audio(accum_buf, accum_len);
                post_count++;
                accum_len = 0;
                fetch_count = 0;
            }
        }
        taskYIELD();
    }

    // Flush remaining buffered audio
    if (accum_len > 0) {
        http_post_audio(accum_buf, accum_len);
        post_count++;
    }

    free(accum_buf);
    afe_fetch_running = false;
    ESP_LOGI(TAG, "AFE fetch task exiting (posts=%d)", post_count);
    vTaskDelete(nullptr);
}

// --- Audio capture task: orchestrates AFE feed/fetch (beamforming + AEC + VAD + AGC) ---
static void audio_capture_task(void *arg)
{
    ESP_LOGI(TAG, "audio_capture_task: ENTERED (AFE mode)");
    audio_task_running = true;

    // CRITICAL: Close + reopen MIC codec before each listening session.
    // TTS playback perturbs the ES7210 — without reopen, 2nd listen returns stale audio.
    // Only close/reopen the MIC (not the speaker) to avoid crash.
    if (codecs_opened && mic_handle) {
        ESP_LOGI(TAG, "audio_capture: reopening mic codec...");
        esp_codec_dev_close(mic_handle);
        vTaskDelay(pdMS_TO_TICKS(50));
        
        esp_codec_dev_sample_info_t mic_fs = {
            .bits_per_sample = 16,
            .channel = 4,
            .channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0)
                           | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1)
                           | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2)
                           | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3),
            .sample_rate = 16000,
            .mclk_multiple = 0,
        };
        esp_err_t ret_mic = esp_codec_dev_open(mic_handle, &mic_fs);
        ESP_LOGI(TAG, "audio_capture: mic reopen=%s", esp_err_to_name(ret_mic));
        if (ret_mic == ESP_OK) {
            esp_codec_dev_set_in_channel_gain(mic_handle,
                ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0)
                | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1)
                | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2)
                | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3), 40.0);
            es7210_write_reg(0x13, 0x00);  // disable automute
            // Re-enable I2S RX
            i2s_chan_handle_t rx = bsp_get_i2s_rx_chan();
            if (rx) {
                esp_err_t en = i2s_channel_enable(rx);
                if (en != ESP_OK && en != ESP_ERR_INVALID_STATE) {
                    ESP_LOGW(TAG, "audio_capture: I2S RX enable=%s", esp_err_to_name(en));
                }
            }
            ESP_LOGI(TAG, "audio_capture: mic reopened (gain=40dB, automute off)");
        }
    }

    // Reset AFE buffer to clear stale data
    if (afe_handle && afe_data) {
        afe_handle->reset_buffer(afe_data);
    }

    // Start AFE feed + fetch tasks
    afe_feed_running = true;
    afe_fetch_running = true;

    TaskHandle_t feed_handle = nullptr;
    TaskHandle_t fetch_handle = nullptr;

    BaseType_t feed_ret = xTaskCreatePinnedToCore(afe_feed_task, "afe_feed", 4096, nullptr, 5, &feed_handle, 1);
    if (feed_ret != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreatePinnedToCore(afe_feed) FAILED: %d (free heap=%lu, internal=%lu)",
            (int)feed_ret, (unsigned long)esp_get_free_heap_size(), (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        audio_task_running = false;
        afe_feed_running = false;
        afe_fetch_running = false;
        vTaskDelete(nullptr);
        return;
    }
    s_afe_feed_handle = feed_handle;
    ESP_LOGI(TAG, "afe_feed task created (handle=%p)", feed_handle);

    BaseType_t fetch_ret = xTaskCreatePinnedToCore(afe_fetch_task, "afe_fetch", 4096, nullptr, 5, &fetch_handle, 0);
    if (fetch_ret != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreatePinnedToCore(afe_fetch) FAILED: %d (free heap=%lu, internal=%lu)",
            (int)fetch_ret, (unsigned long)esp_get_free_heap_size(), (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        audio_task_running = false;
        afe_feed_running = false;
        afe_fetch_running = false;
        vTaskDelete(nullptr);
        return;
    }
    s_afe_fetch_handle = fetch_handle;
    ESP_LOGI(TAG, "afe_fetch task created (handle=%p)", fetch_handle);

    // Wait until listening stops
    while (voice_state == VOICE_STATE_LISTENING && audio_task_running) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    // Stop AFE feed + fetch
    audio_task_running = false;
    afe_feed_running = false;
    afe_fetch_running = false;

    // Wait for tasks to finish
    for (int i = 0; i < 20; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGI(TAG, "audio_capture_task exiting");
    audio_task_running = false;
    vTaskDelete(nullptr);
}

// --- Toggle (1st press: start listening, 2nd press: stop and send) ---

// ---- Sleep / wake implementation ----
static void enter_sleep(void)
{
    ESP_LOGI(TAG, "Entering deep sleep mode (inactivity, WiFi OFF)");
    is_sleeping = true;
    voice_state = VOICE_STATE_SLEEP;

    // Stop audio tasks
    audio_task_running = false;
    afe_feed_running = false;
    afe_fetch_running = false;
    tts_playing = false;
    vTaskDelay(pdMS_TO_TICKS(100));  // let tasks exit

    // Close codecs (mic + speaker)
    if (codecs_opened) {
        if (mic_handle) esp_codec_dev_close(mic_handle);
        if (spk_handle) esp_codec_dev_close(spk_handle);
        codecs_opened = false;
        ESP_LOGI(TAG, "Sleep: codecs closed");
    }

    // Écran presque éteint (1% = panel actif pour le touch, 0 = touch MORT)
    bsp_display_brightness_set(1);
    ESP_LOGI(TAG, "Sleep: display at 1%% brightness (touch still active)");

    // Couper le WiFi pour économiser la batterie
    // Le bouton GPIO0 hardware reste actif sans WiFi → réveil possible
    esp_wifi_disconnect();
    esp_wifi_stop();
    ESP_LOGI(TAG, "Sleep: WiFi stopped (button GPIO0 still active for wake)");
}

static void wake_up(void)
{
    if (!is_sleeping) return;
    ESP_LOGI(TAG, "Waking up from sleep");
    is_sleeping = false;

    // Turn on display backlight to full brightness
    bsp_display_brightness_set(100);
    ESP_LOGI(TAG, "Wake: display at 100%% brightness");

    // Relancer le WiFi (toujours coupé en sleep, que ce soit timer ou Pigeon)
    esp_wifi_start();
    esp_wifi_connect();
    ESP_LOGI(TAG, "Wake: WiFi restarting...");

    // Attendre que le WiFi se reconnecte (max 10s)
    int wifi_wait = 0;
    while (wifi_wait < 100) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            ESP_LOGI(TAG, "Wake: WiFi reconnected!");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        wifi_wait++;
    }
    if (wifi_wait >= 100) {
        ESP_LOGW(TAG, "Wake: WiFi reconnect timeout, continuing anyway");
    }

    // Rouvrir les codecs fermés par enter_sleep() — sinon le micro ES7210
    // reste fermé et capte uniquement du bruit → Whisper hallucine
    if (!codecs_opened && mic_handle && spk_handle) {
        ESP_LOGI(TAG, "Wake: reopening codecs (mic was closed during sleep)");
        reopen_codecs();
    }

    // Reset http_ok — le poll task l'a mis à false pendant le sleep (WiFi coupé)
    http_ok = true;

    // Relancer le poll task s'il s'est arrêté pendant le sleep
    if (!poll_task_running) {
        ESP_LOGI(TAG, "Wake: restarting poll task");
        xTaskCreate(poll_task, "poll", 4096, nullptr, 5, nullptr);
    }

    // Reset state to IDLE — next button press starts listening
    voice_state = VOICE_STATE_IDLE;
    update_ui_state("Pret");
    reset_activity();

    // Clear screen
    if (content_label) {
        lv_async_call([](void *p) {
            lv_label_set_text((lv_obj_t *)p, "");
            lv_obj_scroll_to_y(lv_scr_act(), 0, LV_ANIM_OFF);
        }, content_label);
    }
    // Restore title
    if (title_label) {
        lv_async_call([](void *p) {
            lv_obj_clear_flag((lv_obj_t *)p, LV_OBJ_FLAG_HIDDEN);
        }, title_label);
    }
    if (tap_btn) {
        lv_async_call([](void *p) {
            lv_obj_clear_flag((lv_obj_t *)p, LV_OBJ_FLAG_HIDDEN);
        }, tap_btn);
    }
    if (state_label) {
        lv_async_call([](void *p) {
            lv_obj_clear_flag((lv_obj_t *)p, LV_OBJ_FLAG_HIDDEN);
        }, state_label);
    }

    ESP_LOGI(TAG, "Wake: ready (IDLE, waiting for next press to listen)");
}

static void sleep_timer_callback(void *arg)
{
    // Only sleep if IDLE, veille enabled, and not already sleeping
    if (voice_state == VOICE_STATE_IDLE && !is_sleeping && veille_enabled) {
        int64_t elapsed_ms = (esp_timer_get_time() - last_activity_us) / 1000;
        if (elapsed_ms >= SLEEP_TIMEOUT_MS) {
            enter_sleep();
        }
    }
    // Auto-return from READY to IDLE after 30s (restore wallpaper)
    if (voice_state == VOICE_STATE_READY) {
        int64_t elapsed_ms = (esp_timer_get_time() - last_activity_us) / 1000;
        if (elapsed_ms >= 30000) {
            ESP_LOGI(TAG, "READY -> IDLE (30s timeout, restoring wallpaper)");
            voice_state = VOICE_STATE_IDLE;
            update_ui_state("Pret");
            lv_async_call([](void*) {
                if(content_label) lv_label_set_text(content_label, "");
                if(wallpaper_obj) lv_obj_clear_flag(wallpaper_obj, LV_OBJ_FLAG_HIDDEN);
            }, nullptr);
            reset_activity();
        }
    }
}

static void hermes_voice_toggle(void)
{
    if (voice_state == VOICE_STATE_ERROR) {
        // ---- Retry last question ----
        if (has_last_transcript && strlen(last_transcript) > 2) {
            ESP_LOGI(TAG, "Retrying last question: %s", last_transcript);
            voice_state = VOICE_STATE_SENDING;
            update_ui_state("Reenvoi...");
            // Re-send start + stop with the saved transcript
            xTaskCreate([](void *arg) {
                hermes_voice_ensure_init();
                // HTTP mode: pas de check http_ok — on envoie direct
                const char *retry_msg = "{\"type\":\"retry\",\"session\":\"esp32-gousset\"}";
                http_post_control(retry_msg);
                update_ui_state("En attente...");
                // Watchdog: if no response in 180s, force back to ERROR
                for (int i = 0; i < 360; i++) {
                    if (voice_state != VOICE_STATE_SENDING || tts_playing) break;
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
                if (voice_state == VOICE_STATE_SENDING && !tts_playing) {
                    ESP_LOGW(TAG, "Retry watchdog: no response in 180s");
                    voice_state = VOICE_STATE_ERROR;
                    update_ui_state("Erreur reponse");
                }
                vTaskDelete(nullptr);
            }, "hv_retry", 12288, nullptr, 5, nullptr);
        } else {
            // No saved transcript, go back to normal listening
            voice_state = VOICE_STATE_IDLE;
            hermes_voice_toggle();
        }
    } else if (voice_state == VOICE_STATE_IDLE) {
        // ---- First press: check if Hermes app is open ----
        // If content_label is NULL, Pigeon app is open — launch Hermes first
        if (!content_label && s_phone_ptr && s_hermes_app_id >= 0) {
            ESP_LOGI(TAG, "IDLE -> launching Hermes app (was on Pigeon)");
            systems::base::Context::AppEventData app_event = {
                .id = s_hermes_app_id,
                .type = systems::base::Context::AppEventType::START,
                .data = nullptr
            };
            ((esp_brookesia::systems::phone::Phone *)s_phone_ptr)->sendAppEvent(&app_event);
            // Don't change state — next press will start listening
            return;
        }
        // ---- First press: hide wallpaper, go to READY state ----
        // Stop TTS playback if still going (prevents audio feedback saturation)
        if (tts_playing) {
            ESP_LOGI(TAG, "Stopping TTS before listening");
            tts_playing = false;
            i2s_chan_handle_t tx = bsp_get_i2s_tx_chan();
            if (tx) {
                size_t bw;
                uint8_t silence[1024] = {0};
                i2s_channel_write(tx, silence, sizeof(silence), &bw, pdMS_TO_TICKS(10));
            }
        }
        voice_state = VOICE_STATE_LISTENING;
        answer_displayed = false;  // nouvelle question = on efface la réponse précédente
        update_ui_state("Ecoute...");
        // Wallpaper hide + content_label text are now handled by update_ui_state_async
        reset_activity();
        ESP_LOGI(TAG, "IDLE -> LISTENING (direct, no READY phase)");

        // Run init + start in a separate task (outside LVGL thread)
        xTaskCreate([](void *arg) {
            hermes_voice_ensure_init();

            // ARRÊTER le poll task pendant l'écoute pour libérer RAM + sockets
            poll_task_running = false;
            vTaskDelay(pdMS_TO_TICKS(200));
            ESP_LOGI(TAG, "Poll task stopped for listening");

            // Send start_listening
            const char *start_msg = "{\"type\":\"start_listening\",\"session\":\"esp32-gousset\"}";
            http_post_control(start_msg);

            // Start audio capture
            audio_task_running = true;
            TaskHandle_t cap_handle = nullptr;
            BaseType_t cap_ret = xTaskCreatePinnedToCore(audio_capture_task, "audio_cap", 4096, nullptr, 5, &cap_handle, 0);
            if (cap_ret != pdPASS) {
                ESP_LOGE(TAG, "xTaskCreate audio_cap FAILED=%d free_heap=%lu internal=%lu",
                    (int)cap_ret, (unsigned long)esp_get_free_heap_size(), (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
                update_ui_state("Erreur RAM");
            } else {
                s_audio_task_handle = cap_handle;
                ESP_LOGI(TAG, "audio_cap task created (handle=%p, free heap=%lu, internal=%lu)", cap_handle, (unsigned long)esp_get_free_heap_size(), (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            }
            vTaskDelete(nullptr);
        }, "hv_listen", 8192, nullptr, 5, nullptr);
        return;
    } else if (voice_state == VOICE_STATE_READY) {
        // ---- Was READY, now treated as LISTENING (shouldn't happen with direct mode) ----
        voice_state = VOICE_STATE_LISTENING;
        update_ui_state("Init...");
        // Run init + start in a separate task (outside LVGL thread).
        // CRITICAL: do NOT block on anything in here after ensure_init returns.
        // The WS event handler is single-threaded and won't contend with us
static SemaphoreHandle_t ws_mutex = nullptr;

        xTaskCreate([](void *arg) {
            // Ensure codecs + AFE ready
            hermes_voice_ensure_init();

            // ARRÊTER le poll task pendant l'écoute pour libérer les sockets
            // Le poll task consomme la socket TCP en continu, empêchant les POST /audio
            // de se connecter au VPS (timeout 32774 = select() timeout)
            poll_task_running = false;
            vTaskDelay(pdMS_TO_TICKS(200));  // laisser le poll task se terminer
            ESP_LOGI(TAG, "Poll task stopped for listening — sockets freed");

            // HTTP mode: pas de vérification http_ok — les POST audio sont indépendants
            // Si le poll a réussi une fois, http_ok est true. Si pas encore, on écoute quand même.

            // Clear previous content — wait for LVGL to process before sending start
            {
                struct clear_labels_t { lv_obj_t *label; lv_obj_t *cont; };
                clear_labels_t *cl = (clear_labels_t *)malloc(sizeof(*cl));
                if (cl) {
                    cl->label = content_label;
                    cl->cont = nullptr;
                    lv_async_call([](void *p) {
                        clear_labels_t *c = (clear_labels_t *)p;
                        if (c->label) lv_label_set_text(c->label, "");
                        lv_obj_scroll_to_y(lv_scr_act(), 0, LV_ANIM_OFF);
                        free(c);
                    }, cl);
                }
            }
            // Wait 200ms for LVGL to clear the label before partials arrive
            vTaskDelay(pdMS_TO_TICKS(200));

            // Send start signal — no mutex; we're the only sender here.
            // Short timeout: if WS isn't ready, drop the message and start
            // capture anyway. The server can tolerate a missing start frame.
            // no reconnect buffer  // clear reconnect buffer on new listening session
            const char *start_msg = "{\"type\":\"start_listening\",\"session\":\"esp32-gousset\"}";
            if (true) {
                esp_err_t r = http_post_control(start_msg);
                if (r < ESP_OK) {
                    ESP_LOGW(TAG, "Failed to send start_listening");
                }
            }

            // Start audio capture (voice_state already LISTENING)
            audio_task_running = true;
            TaskHandle_t cap_handle = nullptr;
            // Pin to core 1 (AFE uses core 0 for its internal tasks)
            BaseType_t cap_ret = xTaskCreatePinnedToCore(audio_capture_task, "audio_cap", 4096, nullptr, 5, &cap_handle, 0);  // core 0 pour lwIP TCP
            if (cap_ret != pdPASS) {
                ESP_LOGE(TAG, "xTaskCreatePinnedToCore(audio_cap) FAILED: %d (free heap=%lu, internal=%lu)",
                    (int)cap_ret, (unsigned long)esp_get_free_heap_size(), (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
                audio_task_running = false;
            } else {
                s_audio_task_handle = cap_handle;
                ESP_LOGI(TAG, "audio_cap task created (handle=%p, free heap=%lu)", cap_handle, (unsigned long)esp_get_free_heap_size());
            }

            update_ui_state("ECOUTE...");
            // Hide wallpaper when listening starts
            lv_async_call([](void*) {
                if(wallpaper_obj) lv_obj_add_flag(wallpaper_obj, LV_OBJ_FLAG_HIDDEN);
            }, nullptr);
            ESP_LOGI(TAG, "Started listening");
            vTaskDelete(nullptr);
        }, "hv_start", 8192, nullptr, 5, nullptr);
    } else if (voice_state == VOICE_STATE_SENDING) {
        // ---- Press during SENDING/TTS: stop everything, go back to IDLE ----
        ESP_LOGI(TAG, "Press during SENDING — stopping TTS, back to IDLE");
        if (tts_playing) {
            tts_playing = false;
            i2s_chan_handle_t tx = bsp_get_i2s_tx_chan();
            if (tx) {
                size_t bw;
                uint8_t silence[1024] = {0};
                i2s_channel_write(tx, silence, sizeof(silence), &bw, pdMS_TO_TICKS(10));
            }
        }
        audio_task_running = false;
        afe_feed_running = false;    // Also stop AFE tasks
        afe_fetch_running = false;
        // AFE tasks self-terminate, no need to block or force-delete
        voice_state = VOICE_STATE_IDLE;
        update_ui_state("Pret");
        // RELANCER le poll task si pas déjà actif (pour récupérer responses en queue)
        if (!poll_task_running) {
            xTaskCreate(poll_task, "poll", 4096, nullptr, 5, nullptr);
            ESP_LOGI(TAG, "Poll task restarted after SENDING interrupt");
        }
        // Clear screen
        struct restore_t { lv_obj_t *title; lv_obj_t *label; lv_obj_t *btn; lv_obj_t *state; };
        restore_t *r = (restore_t *)malloc(sizeof(*r));
        if (r) {
            r->title = title_label; r->label = content_label; r->btn = tap_btn; r->state = state_label;
            lv_async_call([](void *p) {
                restore_t *rd = (restore_t *)p;
                if (rd->label) lv_label_set_text(rd->label, "");
                lv_obj_scroll_to_y(lv_scr_act(), 0, LV_ANIM_OFF);
                if (rd->title) lv_obj_clear_flag(rd->title, LV_OBJ_FLAG_HIDDEN);
                if (rd->btn) lv_obj_clear_flag(rd->btn, LV_OBJ_FLAG_HIDDEN);
                if (rd->state) lv_obj_clear_flag(rd->state, LV_OBJ_FLAG_HIDDEN);
                // Restore wallpaper when going back to IDLE
                if (wallpaper_obj) lv_obj_clear_flag(wallpaper_obj, LV_OBJ_FLAG_HIDDEN);
                free(rd);
            }, r);
        }
        return;
    } else if (voice_state == VOICE_STATE_LISTENING) {
        // ---- Second press: stop and send (auto-send to Hermes) ----
        // Safety: force audio_task_running=false immediately so no more partials
        audio_task_running = false;
        afe_feed_running = false;
        afe_fetch_running = false;
        // Don't block here — AFE tasks will exit on their own (they check running flags)
        // and call vTaskDelete(nullptr) themselves. No need to vTaskDelete them here.
        voice_state = VOICE_STATE_SENDING;
        update_ui_state("Envoi...");
        ESP_LOGI(TAG, "Stop listening, sending...");

        // Send stop_listening DIRECTLY here — no separate task.
        // We're on core 0 with priority 15, audio tasks are stopped.
        const char *end_msg = "{\"type\":\"stop_listening\",\"session\":\"esp32-gousset\"}";
        esp_err_t r = http_post_control(end_msg);
        ESP_LOGI(TAG, "stop_listening sent: %s", esp_err_to_name(r));
        if (r != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(300));
            r = http_post_control(end_msg);
            ESP_LOGI(TAG, "stop_listening retry: %s", esp_err_to_name(r));
        }

        // RELANCER le poll task pour récupérer la réponse (transcript + TTS)
        if (!poll_task_running) {
            xTaskCreate(poll_task, "poll", 4096, nullptr, 5, nullptr);
            ESP_LOGI(TAG, "Poll task restarted after listening");
        }

        // HARD TIMEOUT: si le state reste SENDING plus de 15s, forcer IDLE
        // (au cas où tts_end n'est pas reçu par le poll task)
        // Use esp_timer instead of a task to save RAM (only 10KB internal free)
        {
            static esp_timer_handle_t hard_timeout_timer = nullptr;
            if (!hard_timeout_timer) {
                const esp_timer_create_args_t timer_args = {
                    .callback = [](void*) {
                        if (voice_state == VOICE_STATE_SENDING && !tts_playing) {
                            ESP_LOGW(TAG, "HARD TIMEOUT: forcing IDLE after 15s SENDING");
                            voice_state = VOICE_STATE_IDLE;
                            update_ui_state("Pret");
                            if (!poll_task_running) {
                                xTaskCreate(poll_task, "poll", 4096, nullptr, 5, nullptr);
                                ESP_LOGI(TAG, "Poll task restarted after hard timeout");
                            }
                        }
                    },
                    .arg = nullptr,
                    .dispatch_method = ESP_TIMER_TASK,
                    .name = "hard_timeout"
                };
                esp_timer_create(&timer_args, &hard_timeout_timer);
            }
            esp_timer_stop(hard_timeout_timer);
            esp_timer_start_once(hard_timeout_timer, 15000000);  // 15s
        }
    } else {
        // ---- Unknown state fallback: force reset to IDLE ----
        ESP_LOGW(TAG, "Toggle in unexpected state %d, forcing IDLE", voice_state);
        audio_task_running = false;
        voice_state = VOICE_STATE_IDLE;
        tts_playing = false;
        update_ui_state("Pret");
        if (content_label) {
            lv_async_call([](void *p) {
                lv_label_set_text((lv_obj_t *)p, "");
                lv_obj_scroll_to_y(lv_scr_act(), 0, LV_ANIM_OFF);
            }, content_label);
        }
        if (title_label) {
            lv_async_call([](void *p) {
                lv_obj_clear_flag((lv_obj_t *)p, LV_OBJ_FLAG_HIDDEN);
            }, title_label);
        }
    }
}

// --- Stop listening and send stop signal (auto-send to Hermes) ---
static void hermes_voice_stop_and_send(void)
{
    if (voice_state != VOICE_STATE_LISTENING) {
        return;
    }
    voice_state = VOICE_STATE_SENDING;
    update_ui_state("Envoi...");
    ESP_LOGI(TAG, "Stop listening, sending...");

    // Run stop+send in a separate task to wait for audio task to drain.
static SemaphoreHandle_t ws_mutex = nullptr;

    // timeout, don't sit in a long wait loop for audio_task_running.
    xTaskCreatePinnedToCore([](void *arg) {
        // Envoyer stop_listening IMMÉDIATEMENT — ne pas attendre audio_task
        const char *end_msg = "{\"type\":\"stop_listening\",\"session\":\"esp32-gousset\"}";
        esp_err_t r = http_post_control(end_msg);
        ESP_LOGI(TAG, "stop_listening sent: %s", esp_err_to_name(r));
        if (r != ESP_OK) {
            // Retry après 200ms
            vTaskDelay(pdMS_TO_TICKS(200));
            r = http_post_control(end_msg);
            ESP_LOGI(TAG, "stop_listening retry: %s", esp_err_to_name(r));
        }
        if (r != ESP_OK) {
            ESP_LOGW(TAG, "Failed to send stop_listening after retry");
            voice_state = VOICE_STATE_ERROR;
            update_ui_state("Erreur envoi");
            vTaskDelete(nullptr);
            return;
        }

        // Keep VOICE_STATE_SENDING — the pastille stays BLUE until the server
        // sends the TTS audio (which sets tts_playing=true → orange).
        // voice_state will be reset to IDLE when TTS finishes (tts_end event).
        update_ui_state("En attente...");

        // Watchdog: if no response arrives within 30s, force back to IDLE
        for (int i = 0; i < 60; i++) {
            if (voice_state != VOICE_STATE_SENDING || tts_playing) break;
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        // Si TTS a joué et fini, forcer IDLE ici (ne pas dépendre du poll task)
        if (voice_state == VOICE_STATE_SENDING) {
            if (tts_playing) {
                // Attendre fin du TTS (max 15s de plus)
                for (int i = 0; i < 30; i++) {
                    if (!tts_playing) break;
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
            }
            ESP_LOGI(TAG, "Forcing IDLE after TTS (state=%d, tts=%d)", voice_state, tts_playing);
            voice_state = VOICE_STATE_IDLE;
            tts_playing = false;
            update_ui_state("Pret");
        }
        vTaskDelete(nullptr);
    }, "hv_stop", 8192, nullptr, 15, nullptr, 0);
}

// =====================================================================
//  Global C API for GPIO0 BOOT button (called from main.cpp / ISR)
// =====================================================================

// Queue for ISR → button task
static QueueHandle_t btn_event_queue = nullptr;

// BOOT button GPIO ISR
static void IRAM_ATTR boot_btn_isr(void *arg)
{
    uint32_t gpio_num = (uint32_t)arg;
    xQueueSendFromISR(btn_event_queue, &gpio_num, NULL);
}

// Debounced button handler task
static void boot_btn_task(void *arg)
{
    uint32_t io_num;
    bool last_pressed = false;
    int64_t press_time_us = 0;

    while (1) {
        if (xQueueReceive(btn_event_queue, &io_num, portMAX_DELAY)) {
            // Debounce: read level after 50ms
            vTaskDelay(pdMS_TO_TICKS(50));
            // Flush any queued bounces from this press
            xQueueReset(btn_event_queue);
            int level = gpio_get_level((gpio_num_t)io_num);
            if (level == 0) {
                // Pressed (GPIO0 is active-low on most ESP32 boards)
                if (!last_pressed) {
                    last_pressed = true;
                    press_time_us = esp_timer_get_time();
                    ESP_LOGI(TAG, "BOOT pressed");
                    hermes_voice_button_press();
                }
            } else {
                // Released
                if (last_pressed) {
                    last_pressed = false;
                    int64_t dur_ms = (esp_timer_get_time() - press_time_us) / 1000;
                    ESP_LOGI(TAG, "BOOT released (held %lld ms)", dur_ms);
                    if (dur_ms >= 1500) {
                        // Long press → cancel
                        hermes_voice_button_cancel();
                    } else {
                        hermes_voice_button_release();
                    }
                }
            }
        }
    }
}

// Public: initialize GPIO0 BOOT button with ISR
extern "C" void hermes_voice_button_init(void)
{
    if (btn_event_queue != nullptr) {
        return;  // already initialized
    }
    btn_event_queue = xQueueCreate(10, sizeof(uint32_t));

    // Configure GPIO0 as input with pull-up (active-low button)
    gpio_config_t io_conf = {};
    io_conf.intr_type = GPIO_INTR_ANYEDGE;   // both edges: press + release
    io_conf.pin_bit_mask = (1ULL << BOOT_BTN_GPIO);
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    esp_err_t cfg_ret = gpio_config(&io_conf);
    ESP_LOGI(TAG, "gpio_config(GPIO0): %s", esp_err_to_name(cfg_ret));

    // Install ISR service (ignore "already installed" error if someone else did it)
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(err));
        return;
    }

    // Add ISR handler — check return value!
    esp_err_t isr_ret = gpio_isr_handler_add(BOOT_BTN_GPIO, boot_btn_isr, (void *)BOOT_BTN_GPIO);
    if (isr_ret != ESP_OK) {
        ESP_LOGE(TAG, "gpio_isr_handler_add failed: %s", esp_err_to_name(isr_ret));
        // Fallback: poll GPIO0 in a task instead of ISR
        ESP_LOGW(TAG, "Falling back to polling mode for GPIO0");
        xTaskCreate([](void *arg) {
            bool last_level = true;  // GPIO0 is HIGH when not pressed (pull-up)
            while (1) {
                int level = gpio_get_level(BOOT_BTN_GPIO);
                if (level == 0 && last_level) {
                    // Pressed
                    vTaskDelay(pdMS_TO_TICKS(20));  // debounce
                    if (gpio_get_level(BOOT_BTN_GPIO) == 0) {
                        ESP_LOGI(TAG, "BOOT pressed (polling)");
                        hermes_voice_button_press();
                        last_level = false;
                    }
                } else if (level == 1 && !last_level) {
                    // Released
                    vTaskDelay(pdMS_TO_TICKS(20));  // debounce
                    if (gpio_get_level(BOOT_BTN_GPIO) == 1) {
                        ESP_LOGI(TAG, "BOOT released (polling)");
                        hermes_voice_button_release();
                        last_level = true;
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }, "btn_poll", 4096, nullptr, 10, nullptr);
        return;
    }

    // Enable interrupt
    gpio_intr_enable(BOOT_BTN_GPIO);

    // Spawn debounced handler — 8KB stack, pinned to core 0 (AFE tasks run on core 1)
    xTaskCreatePinnedToCore(boot_btn_task, "boot_btn", 8192, nullptr, 15, nullptr, 0);
    ESP_LOGI(TAG, "BOOT button (GPIO0) initialized (ISR mode, gpio_level=%d)", gpio_get_level(BOOT_BTN_GPIO));

        // WS watchdog removed (HTTP mode)

// --- AUTO-TEST: disabled for production ---
    // xTaskCreate([](void *arg) {
    //     vTaskDelay(pdMS_TO_TICKS(15000));
    //     ESP_LOGI(TAG, "AUTO-TEST: simulating button press (start listening)");
    //     hermes_voice_button_release();
    //     vTaskDelay(pdMS_TO_TICKS(15000));
    //     ESP_LOGI(TAG, "AUTO-TEST: simulating button press (stop & send)");
    //     hermes_voice_button_release();
    //     vTaskDelete(nullptr);
    // }, "auto_test", 4096, nullptr, 5, nullptr);
}

// Public: press handler — 1st press starts listening
extern "C" void hermes_voice_button_press(void)
{
    // Toggle mode: press does nothing, release handles the toggle
    // This allows short presses without accidental triggers
}

// Public: release handler — toggle: 1st press starts listening, 2nd press stops & sends
extern "C" void hermes_voice_button_release(void)
{
    // If sleeping, first press just wakes up — don't start listening
    if (is_sleeping) {
        wake_up();
        return;
    }
    hermes_voice_toggle();
}

// Public: confirm — alias of release
extern "C" void hermes_voice_button_confirm(void)
{
    hermes_voice_button_release();
}

// Public: cancel — long press: stop listening OR cancel pending response
extern "C" void hermes_voice_button_cancel(void)
{
    if (voice_state == VOICE_STATE_READY) {
        // Cancel from READY: go back to IDLE with wallpaper
        ESP_LOGI(TAG, "Cancelled from READY -> IDLE (restoring wallpaper)");
        voice_state = VOICE_STATE_IDLE;
        audio_task_running = false;
        scroll_anim_active = false;
        answer_displayed = false;
        lv_async_call([](void*) {
            if(content_label) lv_label_set_text(content_label, "");
            if(wallpaper_obj) lv_obj_clear_flag(wallpaper_obj, LV_OBJ_FLAG_HIDDEN);
        }, nullptr);
        update_ui_state("Pret");
        return;
    }
    if (voice_state == VOICE_STATE_LISTENING || voice_state == VOICE_STATE_SENDING || voice_state == VOICE_STATE_ERROR) {
        ESP_LOGI(TAG, "Cancelled by long press (state=%d)", voice_state);
        voice_state = VOICE_STATE_IDLE;
        audio_task_running = false;  // CRITICAL: stop audio capture immediately
        afe_feed_running = false;    // CRITICAL: stop AFE tasks too
        afe_fetch_running = false;
        tts_playing = false;
        scroll_anim_active = false;
        answer_displayed = false;
        has_last_transcript = false;
        has_pending_question = false;
        // Attendre que les tasks AFE se terminent vraiment (sinon la 2ème écoute coince)
        vTaskDelay(pdMS_TO_TICKS(500));
        // Forcer la suppression des tasks si encore vivantes
        if (s_afe_feed_handle) {
            if (eTaskGetState(s_afe_feed_handle) != eDeleted) vTaskDelete(s_afe_feed_handle);
            s_afe_feed_handle = nullptr;
        }
        if (s_afe_fetch_handle) {
            if (eTaskGetState(s_afe_fetch_handle) != eDeleted) vTaskDelete(s_afe_fetch_handle);
            s_afe_fetch_handle = nullptr;
        }
        if (s_audio_task_handle) {
            if (eTaskGetState(s_audio_task_handle) != eDeleted) vTaskDelete(s_audio_task_handle);
            s_audio_task_handle = nullptr;
        }
        ESP_LOGI(TAG, "Cancel: AFE tasks cleaned up");
        // Send cancel to server so it stops transcribing and discards audio
        if (true) {
            const char *cancel_msg = "{\"type\":\"cancel\",\"session\":\"esp32-gousset\"}";
            http_post_control(cancel_msg);
        }
        // Clear the content label and reset scroll
        if (content_label) {
            lv_async_call([](void *p) {
                lv_label_set_text((lv_obj_t *)p, "");
            }, content_label);
        }
        lv_async_call([](void *p) {
            lv_obj_scroll_to_y(lv_scr_act(), 0, LV_ANIM_OFF);
        }, nullptr);
        // Restore title
        if (title_label) {
            lv_async_call([](void *p) {
                lv_obj_clear_flag((lv_obj_t *)p, LV_OBJ_FLAG_HIDDEN);
            }, title_label);
        }
        update_ui_state("Pret");  // pastille verte = prêt
        // RELANCER le poll task après cancel (sinon il reste mort)
        if (!poll_task_running) {
            xTaskCreate(poll_task, "poll", 4096, nullptr, 5, nullptr);
            ESP_LOGI(TAG, "Poll task restarted after cancel");
        }
    }
}

// Public: get state (0=idle, 1=listening, 2=sending)
extern "C" int hermes_voice_get_state(void)
{
    return (int)voice_state;
}

    // Auto-register the app plugin
    ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, HermesVoice, APP_NAME, []()
    {
        return std::shared_ptr<HermesVoice>(HermesVoice::requestInstance(), [](HermesVoice *p) {});
    })
} // namespace esp_brookesia::apps
