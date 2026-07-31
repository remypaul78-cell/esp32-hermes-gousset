// esp_brookesia_app_pigeon.cpp — App Pigeon Defender pour le gousset
// TÉLÉCOMMANDE: 7 boutons — sons via Cubain:8081, écoute/ultrason/seuil via Pigeon:80
// Boutons identiques au Pigeon (tailles, positions, couleurs, textes)
// Sync boutons via polling Pigeon /status (listening/ultrason)
// Toth retiré de l'équation — Cubain uniquement
// Capitaine GLM pour Amiral Rémy — 22/07/2026

#include "esp_brookesia_app_pigeon.hpp"
#include "esp_lib_utils.h"
#include "lvgl.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "nvs.h"

// Functions exportées par HermesVoice pour libérer/récupérer la RAM SPI
extern "C" void hermes_voice_force_sleep(void);
extern "C" void hermes_voice_force_wake(void);
extern "C" void hermes_voice_deep_sleep(void);   // coupe WiFi + écran 1%
extern "C" void hermes_voice_wake_up(void);       // relance WiFi + écran 100%

// Forward declarations (ordres de définition croisés)
static void create_main_screen(void);
static void btn_settings_cb(lv_event_t *e);

#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:PigeonApp"

#define APP_NAME "Pigeon"
LV_IMG_DECLARE(esp_brookesia_image_middle_app_launcher_default_112_112);

static const char *TAG = "PigeonApp";

#define CUBAIN_HOST "192.168.1.54"
#define CUBAIN_PORT 8081
#define PIGEON_HOST "192.168.1.64"
#define PIGEON_PORT 80

// Police DejaVu avec support UTF-8/accents
LV_FONT_DECLARE(lv_font_dejavu_14_fr);
LV_FONT_DECLARE(lv_font_dejavu_20_fr);

// ─── Couleurs (identiques au Pigeon) ────────────────────────────────
#define COL_EPERVIER_OFF  lv_color_hex(0xe94560)
#define COL_PIE_OFF       lv_color_hex(0x555555)
#define COL_AIGLE_OFF     lv_color_hex(0xf39c12)
#define COL_ULTRASON_OFF  lv_color_hex(0xe74c3c)
#define COL_ECOUTE_OFF    lv_color_hex(0xe74c3c)
#define COL_MODE_ON       lv_color_hex(0x2ecc71)  // vert = BOUCLE (comme le pigeon)
#define COL_MODE_SEQ      lv_color_hex(0xe67e22)  // orange = SÉQUENCE (comme le pigeon)
#define COL_STOP          lv_color_hex(0xc0392b)
#define COL_GREEN         lv_color_hex(0x2ecc71)
#define COL_BG            lv_color_hex(0x1a1a2e)
#define COL_STATUS_BG     lv_color_hex(0x16213e)

// ─── Variables ────────────────────────────────────────────────────────
static lv_obj_t *btn_epervier = nullptr;
static lv_obj_t *btn_pie = nullptr;
static lv_obj_t *btn_aigle = nullptr;
static lv_obj_t *btn_ultrason = nullptr;
static lv_obj_t *btn_ecoute = nullptr;
static lv_obj_t *btn_mode = nullptr;
static lv_obj_t *btn_stop = nullptr;
static lv_obj_t *btn_settings = nullptr;
static lv_obj_t *status_label = nullptr;

// Settings: écran plein (plus de panel superposé)
static lv_obj_t *label_threshold_cur = nullptr;
static lv_obj_t *slider_volume = nullptr;
static lv_obj_t *slider_cooldown = nullptr;
static lv_obj_t *label_cooldown_val = nullptr;
static bool settings_visible = false;
static int current_threshold = 50;  // seuil par défaut (chargé depuis NVS au run)
static int current_volume = 100;    // volume par défaut
static int current_cooldown = 30;   // cooldown par défaut (s)

// ─── NVS: sauvegarder/charger le seuil ────────────────────────────────
static void threshold_save_nvs(int val) {
    nvs_handle_t h;
    if (nvs_open("pigeon", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "threshold", val);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "Seuil %d sauvegardé en NVS", val);
    }
}

static int threshold_load_nvs(void) {
    nvs_handle_t h;
    int val = 50;  // défaut
    if (nvs_open("pigeon", NVS_READONLY, &h) == ESP_OK) {
        int32_t stored = 50;
        if (nvs_get_i32(h, "threshold", &stored) == ESP_OK) {
            val = stored;
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Seuil chargé depuis NVS: %d", val);
    return val;
}

static bool s_sequence_mode = true;  // SÉQUENCE par défaut (comme le pigeon)

// Déclaration anticipée (update_threshold_label est définie plus bas)
static void update_threshold_label(void);
static bool s_app_running = false;
static uint32_t s_app_start_tick = 0;
static lv_timer_t *s_sync_timer = nullptr;
static bool s_poll_started = false;

// ─── Veille auto sur l'app Pigeon (2 min inactivité → deep sleep) ──────
#define PIGEON_SLEEP_TIMEOUT_MS  120000  // 2 minutes
static lv_timer_t *s_pigeon_sleep_timer = nullptr;
static volatile bool s_pigeon_sleeping = false;  // true quand le gousset est en veille profonde sur l'app Pigeon

// Toth retiré — plus de loop Toth, plus de s_toth_looping
static volatile bool s_pg_ultrason = false;
static volatile bool s_pg_listening = false;
static volatile int s_pigeon_threshold = -1;  // seuil réel du pigeon (mis à jour par poll)
static volatile bool s_threshold_pending = false;  // true quand l'utilisateur a changé le seuil mais pas encore envoyé

// ─── HTTP GET ────────────────────────────────────────────────────────
static void pigeon_http_task(void *arg) {
    char *path = (char *)arg;
    char url[128];
    // /ecoute/, /ultrason/, /seuil go to the pigeon device directly
    // Everything else (sounds: /loop, /sequence, /stop, /trigger) goes to Cubain
    const char *host;
    int port;
    if (strncmp(path, "/ecoute/", 8) == 0 || strncmp(path, "/ultrason/", 10) == 0 || strncmp(path, "/seuil", 6) == 0 || strncmp(path, "/mode", 5) == 0 || strncmp(path, "/trigger", 8) == 0 || strncmp(path, "/stopall", 8) == 0 || strncmp(path, "/volume", 7) == 0 || strncmp(path, "/cooldown", 9) == 0) {
        host = PIGEON_HOST;
        port = PIGEON_PORT;
    } else {
        host = CUBAIN_HOST;
        port = CUBAIN_PORT;
    }
    snprintf(url, sizeof(url), "http://%s:%d%s", host, port, path);
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 1000;
    cfg.method = HTTP_METHOD_GET;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c) {
        esp_err_t err = esp_http_client_perform(c);
        if (err == ESP_OK)
            ESP_LOGI(TAG, "GET %s -> %d", url, esp_http_client_get_status_code(c));
        else
            ESP_LOGW(TAG, "GET %s failed: %s", url, esp_err_to_name(err));
        esp_http_client_cleanup(c);
    }
    free(path);
    vTaskDelete(NULL);
}

static void pigeon_send_http(const char *path) {
    char *path_copy = strdup(path);
    if (!path_copy) {
        ESP_LOGE(TAG, "strdup failed for path %s", path);
        return;
    }
    BaseType_t ret = xTaskCreate(pigeon_http_task, "pg_http", 4096, path_copy, 2, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreate failed for path %s (ret=%d)", path, (int)ret);
        free(path_copy);
    } else {
        ESP_LOGI(TAG, "HTTP send: %s", path);
    }
}

// ─── Helpers feedback visuel ─────────────────────────────────────────
static void pigeon_reset_bird_buttons(void) {
    if (btn_epervier)  lv_obj_set_style_bg_color(btn_epervier, COL_EPERVIER_OFF, 0);
    if (btn_pie)       lv_obj_set_style_bg_color(btn_pie, COL_PIE_OFF, 0);
    if (btn_aigle)     lv_obj_set_style_bg_color(btn_aigle, COL_AIGLE_OFF, 0);
    if (btn_ultrason)  lv_obj_set_style_bg_color(btn_ultrason, COL_ULTRASON_OFF, 0);
    if (btn_ecoute)    lv_obj_set_style_bg_color(btn_ecoute, COL_ECOUTE_OFF, 0);
}

static void pigeon_set_active(const char *bird, const char *mode_text) {
    pigeon_reset_bird_buttons();
    // Allumer le bouton correspondant
    lv_color_t green = COL_GREEN;
    if (strcmp(bird, "epervier") == 0 && btn_epervier)
        lv_obj_set_style_bg_color(btn_epervier, green, 0);
    else if (strcmp(bird, "pie") == 0 && btn_pie)
        lv_obj_set_style_bg_color(btn_pie, green, 0);
    else if (strcmp(bird, "aigle") == 0 && btn_aigle)
        lv_obj_set_style_bg_color(btn_aigle, green, 0);
    else if (strcmp(bird, "ultrason") == 0 && btn_ultrason)
        lv_obj_set_style_bg_color(btn_ultrason, green, 0);
    else if (strcmp(bird, "ecoute") == 0 && btn_ecoute)
        lv_obj_set_style_bg_color(btn_ecoute, green, 0);
    // Mettre à jour le statut
    if (status_label) {
        char txt[40];
        const char *display = bird;
        // Noms d'affichage en majuscules
        if (strcmp(bird, "epervier") == 0) display = "ÉPERVIER";
        else if (strcmp(bird, "pie") == 0) display = "PIE";
        else if (strcmp(bird, "aigle") == 0) display = "AIGLE";
        else if (strcmp(bird, "ultrason") == 0) display = "ULTRASON";
        else if (strcmp(bird, "ecoute") == 0) display = "ÉCOUTE";
        snprintf(txt, sizeof(txt), "%s %s", display, mode_text);
        lv_label_set_text(status_label, txt);
    }
}

// PAS DE DEBOUNCE — chaque appui est traité immédiatement
static uint32_t s_last_press_time = 0;
static uint32_t s_sync_grace_until = 0;

static bool pigeon_debounce(void) {
    uint32_t now = lv_tick_get();
    // Si le gousset était en veille profonde, le réveiller d'abord
    if (s_pigeon_sleeping) {
        ESP_LOGI(TAG, "Wake from pigeon deep sleep (touch detected)");
        s_pigeon_sleeping = false;
        hermes_voice_wake_up();
        // Ne pas traiter ce premier appui — juste réveiller
        s_last_press_time = now;
        return false;
    }
    if (now - s_last_press_time < 200) {
        return false;
    }
    s_last_press_time = now;
    s_sync_grace_until = now + 3000;
    return true;
}

// ─── Polling Pigeon /status (4s) — listening + ultrason ─────────────
// Event handler pour lire le body (esp_http_client_read() échoue avec erreur 32774)
static char s_poll_buf[512];
static int s_poll_len = 0;
static esp_err_t poll_event_handler(esp_http_client_event_t *evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        int copy = evt->data_len;
        if (s_poll_len + copy > (int)sizeof(s_poll_buf) - 1)
            copy = (int)sizeof(s_poll_buf) - 1 - s_poll_len;
        if (copy > 0) {
            memcpy(s_poll_buf + s_poll_len, evt->data, copy);
            s_poll_len += copy;
        }
    }
    return ESP_OK;
}

static void pigeon_poll_task(void *arg) {
    (void)arg;
    // Toth retiré — poll uniquement le pigeon
    while (s_app_running) {
        vTaskDelay(pdMS_TO_TICKS(4000));
        if (!s_app_running) continue;
        if (s_pigeon_sleeping) continue;  // WiFi coupé en veille → skip poll

        // Poll PIGEON directly for listening + ultrason status
        char url[128];
        snprintf(url, sizeof(url), "http://%s:%d/status", PIGEON_HOST, PIGEON_PORT);
        esp_http_client_config_t cfg = {};
        cfg.url = url;
        cfg.timeout_ms = 3000;
        cfg.method = HTTP_METHOD_GET;
        cfg.event_handler = poll_event_handler;
        s_poll_len = 0;
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (!c) continue;
        esp_err_t err = esp_http_client_perform(c);
        if (err == ESP_OK) {
            int code = esp_http_client_get_status_code(c);
            if (code >= 200 && code < 300 && s_poll_len > 0) {
                s_poll_buf[s_poll_len] = '\0';
                s_pg_listening = (strstr(s_poll_buf, "\"listening\":true") != NULL);
                s_pg_ultrason = (strstr(s_poll_buf, "\"ultrason\":true") != NULL);
                // Lire le mode: 1=SÉQUENCE, 0=BOUCLE
                char *mode_ptr = strstr(s_poll_buf, "\"mode\":");
                if (mode_ptr) {
                    int mode_val = atoi(mode_ptr + 7);
                    s_sequence_mode = (mode_val == 1);
                }
                // Lire le seuil réel du pigeon (sauf si l'utilisateur vient d'appuyer)
                char *th_ptr = strstr(s_poll_buf, "\"threshold\":");
                if (th_ptr) {
                    int th_val = atoi(th_ptr + 12);
                    if (th_val >= 50 && th_val <= 500) {
                        s_pigeon_threshold = th_val;
                        // Mettre à jour l'affichage seulement si pas en pending
                        if (!s_threshold_pending) {
                            update_threshold_label();
                        }
                    }
                }
                ESP_LOGI(TAG, "Pigeon poll: listen=%d us=%d mode=%d th=%d", s_pg_listening, s_pg_ultrason, s_sequence_mode, s_pigeon_threshold);
            }
        } else {
            ESP_LOGW(TAG, "Pigeon poll failed: %s", esp_err_to_name(err));
        }
        esp_http_client_cleanup(c);
    }
    vTaskDelete(NULL);
}

// ─── Sync boutons (couleurs selon l'état réel du pigeon) ────────────
static void pigeon_sync_buttons(void) {
    if (!s_app_running) return;
    // Pendant la grace period (5s après un appui), on ne touche pas au statut
    if (lv_tick_get() < s_sync_grace_until) return;

    // D'abord tout remettre en OFF (rouge)
    if (btn_epervier)  lv_obj_set_style_bg_color(btn_epervier, COL_EPERVIER_OFF, 0);
    if (btn_pie)       lv_obj_set_style_bg_color(btn_pie, COL_PIE_OFF, 0);
    if (btn_aigle)     lv_obj_set_style_bg_color(btn_aigle, COL_AIGLE_OFF, 0);
    if (btn_ultrason)  lv_obj_set_style_bg_color(btn_ultrason, COL_ULTRASON_OFF, 0);
    if (btn_ecoute)    lv_obj_set_style_bg_color(btn_ecoute, COL_ECOUTE_OFF, 0);

    // Bouton ULTRASON — suit l'état du pigeon
    if (btn_ultrason) {
        if (s_pg_ultrason) {
            lv_obj_set_style_bg_color(btn_ultrason, COL_GREEN, 0);
        }
    }

    // Bouton ÉCOUTE — suit l'état du pigeon
    if (btn_ecoute) {
        if (s_pg_listening) {
            lv_obj_set_style_bg_color(btn_ecoute, COL_GREEN, 0);
        }
    }

    // Bouton MODE — suit l'état du pigeon (SÉQUENCE=vert, BOUCLE=orange)
    if (btn_mode) {
        lv_obj_set_style_bg_color(btn_mode, s_sequence_mode ? COL_MODE_SEQ : COL_MODE_ON, 0);
        lv_obj_t *lbl = lv_obj_get_child(btn_mode, 0);
        if (lbl) lv_label_set_text(lbl, s_sequence_mode ? "SEQ" : "BOUCLE");
    }

    // Statut selon pigeon uniquement (Toth retiré)
    if (status_label) {
        if (s_pg_ultrason && s_pg_listening)
            lv_label_set_text(status_label, "ULTRASON + ÉCOUTE");
        else if (s_pg_ultrason)
            lv_label_set_text(status_label, "ULTRASON ON");
        else if (s_pg_listening)
            lv_label_set_text(status_label, "ÉCOUTE ON");
        else
            lv_label_set_text(status_label, "PRÊT");
    }
}

// ─── Callbacks boutons ───────────────────────────────────────────────
static void btn_epervier_cb(lv_event_t *e) {
    if (!pigeon_debounce()) return;

    // UI d'abord
    pigeon_reset_bird_buttons();
    if (btn_epervier) lv_obj_set_style_bg_color(btn_epervier, COL_GREEN, 0);
    if (status_label) lv_label_set_text(status_label, "ÉPERVIER");
    // Envoyer après
    pigeon_send_http("/trigger?bird=epervier");
}
static void btn_pie_cb(lv_event_t *e) {
    if (!pigeon_debounce()) return;

    // UI d'abord
    pigeon_reset_bird_buttons();
    if (btn_pie) lv_obj_set_style_bg_color(btn_pie, COL_GREEN, 0);
    if (status_label) lv_label_set_text(status_label, "PIE");
    // Envoyer après
    pigeon_send_http("/trigger?bird=pie");
}
static void btn_aigle_cb(lv_event_t *e) {
    if (!pigeon_debounce()) return;

    // UI d'abord
    pigeon_reset_bird_buttons();
    if (btn_aigle) lv_obj_set_style_bg_color(btn_aigle, COL_GREEN, 0);
    if (status_label) lv_label_set_text(status_label, "AIGLE");
    // Envoyer après
    pigeon_send_http("/trigger?bird=aigle");
}
static void btn_ultrason_cb(lv_event_t *e) {
    if (!pigeon_debounce()) return;

    // Toggle: si ultrason actif → off, sinon → on
    if (s_pg_ultrason) {
        s_pg_ultrason = false;
        if (btn_ultrason) lv_obj_set_style_bg_color(btn_ultrason, COL_ULTRASON_OFF, 0);
        if (status_label) lv_label_set_text(status_label, "ULTRASON OFF");
        pigeon_send_http("/ultrason/off");
    } else {
        s_pg_ultrason = true;
        if (btn_ultrason) lv_obj_set_style_bg_color(btn_ultrason, COL_GREEN, 0);
        if (status_label) lv_label_set_text(status_label, "ULTRASON ON");
        pigeon_send_http("/ultrason/on");
    }
    s_sync_grace_until = lv_tick_get() + 3000;
}
static void btn_ecoute_cb(lv_event_t *e) {
    if (!pigeon_debounce()) return;

    // Toggle: si écoute active → off, sinon → on
    if (s_pg_listening) {
        s_pg_listening = false;
        if (btn_ecoute) lv_obj_set_style_bg_color(btn_ecoute, COL_ECOUTE_OFF, 0);
        if (status_label) lv_label_set_text(status_label, "ÉCOUTE OFF");
        pigeon_send_http("/ecoute/off");
    } else {
        s_pg_listening = true;
        if (btn_ecoute) lv_obj_set_style_bg_color(btn_ecoute, COL_GREEN, 0);
        if (status_label) lv_label_set_text(status_label, "ÉCOUTE ON");
        pigeon_send_http("/ecoute/on");
    }
    s_sync_grace_until = lv_tick_get() + 3000;
}
static void btn_mode_cb(lv_event_t *e) {
    if (!pigeon_debounce()) return;

    // Toggle local immédiat
    s_sequence_mode = !s_sequence_mode;
    lv_obj_t *label = lv_obj_get_child(btn_mode, 0);
    if (label) lv_label_set_text(label, s_sequence_mode ? "SEQ" : "BOUCLE");
    lv_obj_set_style_bg_color(btn_mode, s_sequence_mode ? COL_MODE_SEQ : COL_MODE_ON, 0);
    if (status_label) lv_label_set_text(status_label, s_sequence_mode ? "MODE SÉQUENCE" : "MODE BOUCLE");
    // Envoyer après
    pigeon_send_http("/mode");
    s_sync_grace_until = lv_tick_get() + 3000;
}
static void btn_stop_cb(lv_event_t *e) {
    if (!pigeon_debounce()) return;

    // UI d'abord
    pigeon_reset_bird_buttons();
    s_pg_listening = false;
    s_pg_ultrason = false;
    if (btn_ecoute) lv_obj_set_style_bg_color(btn_ecoute, COL_ECOUTE_OFF, 0);
    if (btn_ultrason) lv_obj_set_style_bg_color(btn_ultrason, COL_ULTRASON_OFF, 0);
    if (status_label) lv_label_set_text(status_label, "ARRÊT");
    // Envoyer après
    pigeon_send_http("/stopall");
    pigeon_send_http("/ultrason/off");
    s_sync_grace_until = lv_tick_get() + 3000;
}

// ─── Créer un bouton léger ──────────────────────────────────────────
static lv_obj_t* make_btn(lv_obj_t *parent, const char *text,
                           lv_coord_t x, lv_coord_t y,
                           lv_color_t bg_color, lv_event_cb_t cb,
                           bool align_right) {
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_set_size(btn, 120, 38);
    if (align_right)
        lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, x, y);
    else
        lv_obj_align(btn, LV_ALIGN_TOP_LEFT, x, y);
    lv_obj_set_style_bg_color(btn, bg_color, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad_dir(btn, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_text_font(label, &lv_font_dejavu_14_fr, 0);
    lv_obj_center(label);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

// ─── Détruire uniquement nos objets UI (pas les icônes launcher) ────
static void destroy_pigeon_ui(void) {
    // Détruire nos objets s'ils existent encore
    if (btn_epervier) { lv_obj_del(btn_epervier); btn_epervier = nullptr; }
    if (btn_pie) { lv_obj_del(btn_pie); btn_pie = nullptr; }
    if (btn_aigle) { lv_obj_del(btn_aigle); btn_aigle = nullptr; }
    if (btn_ultrason) { lv_obj_del(btn_ultrason); btn_ultrason = nullptr; }
    if (btn_ecoute) { lv_obj_del(btn_ecoute); btn_ecoute = nullptr; }
    if (btn_mode) { lv_obj_del(btn_mode); btn_mode = nullptr; }
    if (btn_stop) { lv_obj_del(btn_stop); btn_stop = nullptr; }
    if (btn_settings) { lv_obj_del(btn_settings); btn_settings = nullptr; }
    if (status_label) { lv_obj_del(status_label); status_label = nullptr; }
    if (label_threshold_cur) { lv_obj_del(label_threshold_cur); label_threshold_cur = nullptr; }
    if (slider_volume) { lv_obj_del(slider_volume); slider_volume = nullptr; }
    if (slider_cooldown) { lv_obj_del(slider_cooldown); slider_cooldown = nullptr; }
    if (label_cooldown_val) { lv_obj_del(label_cooldown_val); label_cooldown_val = nullptr; }
}

// ─── Settings panel (lazy, minimal: 2 boutons + et −) ──────────────
static void update_threshold_label(void) {
    if (label_threshold_cur) {
        // Si l'utilisateur vient d'appuyer, afficher la valeur locale (immédiat)
        // Sinon afficher la valeur réelle du pigeon (sync)
        int display_val = s_threshold_pending ? current_threshold
                        : (s_pigeon_threshold >= 50 && s_pigeon_threshold <= 500) ? s_pigeon_threshold
                        : current_threshold;
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", display_val);
        lv_label_set_text(label_threshold_cur, buf);
    }
}

static lv_timer_t *s_threshold_send_timer = nullptr;

static void send_threshold_to_pigeon(void);
static void send_volume_to_pigeon(void);
static void send_cooldown_to_pigeon(void);

static void threshold_send_timer_cb(lv_timer_t *t) {
    char path[32];
    snprintf(path, sizeof(path), "/seuil?val=%d", current_threshold);
    pigeon_send_http(path);
    ESP_LOGI(TAG, "Seuil réglé à %d (envoyé au pigeon)", current_threshold);
    // Auto-détruire le timer (one-shot)
    lv_timer_del(s_threshold_send_timer);
    s_threshold_send_timer = nullptr;
    s_threshold_pending = false;  // le pigeon a reçu, le poll peut reprendre
}

static lv_timer_t *s_volume_send_timer = nullptr;
static lv_timer_t *s_cooldown_send_timer = nullptr;

static void volume_send_timer_cb(lv_timer_t *t) {
    char path[32];
    snprintf(path, sizeof(path), "/volume?val=%d", current_volume);
    pigeon_send_http(path);
    ESP_LOGI(TAG, "Volume réglé à %d (envoyé au pigeon)", current_volume);
    lv_timer_del(s_volume_send_timer);
    s_volume_send_timer = nullptr;
}

static void cooldown_send_timer_cb(lv_timer_t *t) {
    char path[32];
    snprintf(path, sizeof(path), "/cooldown?val=%d", current_cooldown);
    pigeon_send_http(path);
    ESP_LOGI(TAG, "Cooldown réglé à %ds (envoyé au pigeon)", current_cooldown);
    lv_timer_del(s_cooldown_send_timer);
    s_cooldown_send_timer = nullptr;
}

static void send_threshold_to_pigeon(void) {
    // Sauvegarder en NVS immédiatement (rapide)
    threshold_save_nvs(current_threshold);
    // Marquer comme pending pour que l'affichage montre la nouvelle valeur
    s_threshold_pending = true;
    update_threshold_label();  // afficher immédiatement
    // Différer l'envoi HTTP de 300ms (anti-empilement si appuis rapides)
    if (s_threshold_send_timer) {
        lv_timer_del(s_threshold_send_timer);
    }
    s_threshold_send_timer = lv_timer_create(threshold_send_timer_cb, 300, nullptr);
    lv_timer_set_repeat_count(s_threshold_send_timer, 1);
}

static void send_volume_to_pigeon(void) {
    if (s_volume_send_timer) {
        lv_timer_del(s_volume_send_timer);
    }
    s_volume_send_timer = lv_timer_create(volume_send_timer_cb, 1000, nullptr);
    lv_timer_set_repeat_count(s_volume_send_timer, 1);
}

static void send_cooldown_to_pigeon(void) {
    if (s_cooldown_send_timer) {
        lv_timer_del(s_cooldown_send_timer);
    }
    s_cooldown_send_timer = lv_timer_create(cooldown_send_timer_cb, 1000, nullptr);
    lv_timer_set_repeat_count(s_cooldown_send_timer, 1);
}

// ─── Fetch seuil pigeon depuis /debug (task dédiée) ──────────────────
static volatile int s_fetched_threshold = -1;  // -1 = pas fetché, -2 = fetch échoué
// ─── Cacher / montrer les objets du launcher (Hermes, Settings, etc.) ─
// On parcours les enfants de lv_scr_act() et on les cache tous
static lv_obj_t *launcher_children[20];
static int launcher_child_count = 0;

static void launcher_hide_all(void) {
    lv_obj_t *scr = lv_scr_act();
    launcher_child_count = 0;
    uint32_t cnt = lv_obj_get_child_cnt(scr);
    for (uint32_t i = 0; i < cnt && i < 20; i++) {
        lv_obj_t *child = lv_obj_get_child(scr, i);
        launcher_children[launcher_child_count++] = child;
        lv_obj_add_flag(child, LV_OBJ_FLAG_HIDDEN);
    }
}

static void launcher_show_all(void) {
    for (int i = 0; i < launcher_child_count; i++) {
        if (launcher_children[i]) lv_obj_clear_flag(launcher_children[i], LV_OBJ_FLAG_HIDDEN);
    }
    launcher_child_count = 0;
}

// ─── Nullifier tous les pointeurs après lv_obj_clean() ───────────────
// lv_obj_clean() détruit les objets mais ne nullifie pas nos pointeurs.
// Si le sync timer (500ms) accède à un pointeur dangling → use-after-free → crash.
static void null_all_pointers(void) {
    btn_epervier = nullptr;
    btn_pie = nullptr;
    btn_aigle = nullptr;
    btn_ultrason = nullptr;
    btn_ecoute = nullptr;
    btn_mode = nullptr;
    btn_stop = nullptr;
    btn_settings = nullptr;
    status_label = nullptr;
    label_threshold_cur = nullptr;
    slider_volume = nullptr;
    slider_cooldown = nullptr;
    label_cooldown_val = nullptr;
}

static lv_obj_t *settings_overlay = nullptr;

static void init_settings_screen(void) {
    lv_obj_t *scr = lv_scr_act();
    // Créer un overlay plein écran PAR-DESSUS les boutons (pas de lv_obj_clean
    // qui détruit les objets Brookesia: nav bar, icônes launcher)
    if (settings_overlay) { lv_obj_del(settings_overlay); settings_overlay = nullptr; }
    settings_overlay = lv_obj_create(scr);
    lv_obj_set_size(settings_overlay, 466, 466);
    lv_obj_center(settings_overlay);
    lv_obj_clear_flag(settings_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(settings_overlay, lv_color_hex(0x0a0a1a), 0);
    lv_obj_set_style_bg_opa(settings_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(settings_overlay, 0, 0);
    lv_obj_set_style_radius(settings_overlay, 0, 0);
    lv_obj_clear_flag(settings_overlay, LV_OBJ_FLAG_SCROLLABLE);

    // Titre
    lv_obj_t *lbl = lv_label_create(settings_overlay);
    lv_label_set_text(lbl, "SEUIL");
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xe94560), 0);
    lv_obj_set_style_text_font(lbl, &lv_font_dejavu_20_fr, 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 80);

    // Valeur au centre
    label_threshold_cur = lv_label_create(settings_overlay);
    lv_obj_set_style_text_color(label_threshold_cur, lv_color_white(), 0);
    lv_obj_set_style_text_font(label_threshold_cur, &lv_font_dejavu_20_fr, 0);
    lv_obj_align(label_threshold_cur, LV_ALIGN_TOP_MID, 0, 110);

    // Bouton −
    lv_obj_t *btn_m = lv_btn_create(settings_overlay);
    lv_obj_set_size(btn_m, 80, 60);
    lv_obj_align(btn_m, LV_ALIGN_BOTTOM_LEFT, 30, -60);
    lv_obj_set_style_bg_color(btn_m, lv_color_hex(0xe74c3c), 0);
    lv_obj_set_style_border_width(btn_m, 0, 0);
    lv_obj_set_style_radius(btn_m, 12, 0);
    lv_obj_set_style_pad_all(btn_m, 0, 0);
    lv_obj_set_style_shadow_width(btn_m, 0, 0);
    lv_obj_t *lm = lv_label_create(btn_m);
    lv_label_set_text(lm, "-");
    lv_obj_set_style_text_color(lm, lv_color_white(), 0);
    lv_obj_set_style_text_font(lm, &lv_font_dejavu_20_fr, 0);
    lv_obj_center(lm);
    lv_obj_add_event_cb(btn_m, [](lv_event_t *e) {
        if (current_threshold > 50) {
            current_threshold -= 50;
            update_threshold_label();
            send_threshold_to_pigeon();
        }
    }, LV_EVENT_CLICKED, NULL);

    // Bouton +
    lv_obj_t *btn_p = lv_btn_create(settings_overlay);
    lv_obj_set_size(btn_p, 80, 60);
    lv_obj_align(btn_p, LV_ALIGN_BOTTOM_RIGHT, -30, -60);
    lv_obj_set_style_bg_color(btn_p, lv_color_hex(0x27ae60), 0);
    lv_obj_set_style_border_width(btn_p, 0, 0);
    lv_obj_set_style_radius(btn_p, 12, 0);
    lv_obj_set_style_pad_all(btn_p, 0, 0);
    lv_obj_set_style_shadow_width(btn_p, 0, 0);
    lv_obj_t *lp = lv_label_create(btn_p);
    lv_label_set_text(lp, "+");
    lv_obj_set_style_text_color(lp, lv_color_white(), 0);
    lv_obj_set_style_text_font(lp, &lv_font_dejavu_20_fr, 0);
    lv_obj_center(lp);
    lv_obj_add_event_cb(btn_p, [](lv_event_t *e) {
        if (current_threshold < 500) {
            current_threshold += 50;
            update_threshold_label();
            send_threshold_to_pigeon();
        }
    }, LV_EVENT_CLICKED, NULL);

    // ─── Slider VOLUME ────────────────────────────────────────────────
    lv_obj_t *lbl_v = lv_label_create(settings_overlay);
    lv_label_set_text(lbl_v, "VOLUME");
    lv_obj_set_style_text_color(lbl_v, lv_color_hex(0xe94560), 0);
    lv_obj_set_style_text_font(lbl_v, &lv_font_dejavu_14_fr, 0);
    lv_obj_align(lbl_v, LV_ALIGN_TOP_LEFT, 30, 185);

    slider_volume = lv_slider_create(settings_overlay);
    lv_slider_set_range(slider_volume, 0, 100);
    lv_slider_set_value(slider_volume, current_volume, LV_ANIM_OFF);
    lv_obj_set_size(slider_volume, 200, 12);
    lv_obj_align(slider_volume, LV_ALIGN_TOP_LEFT, 100, 190);
    lv_obj_set_style_bg_color(slider_volume, lv_color_hex(0x34495e), LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider_volume, lv_color_hex(0xe94560), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider_volume, lv_color_white(), LV_PART_KNOB);
    lv_obj_add_event_cb(slider_volume, [](lv_event_t *e) {
        current_volume = lv_slider_get_value(slider_volume);
        send_volume_to_pigeon();
    }, LV_EVENT_VALUE_CHANGED, NULL);

    // ─── Slider COOLDOWN ───────────────────────────────────────────────
    lv_obj_t *lbl_c = lv_label_create(settings_overlay);
    lv_label_set_text(lbl_c, "COOLDOWN");
    lv_obj_set_style_text_color(lbl_c, lv_color_hex(0xe94560), 0);
    lv_obj_set_style_text_font(lbl_c, &lv_font_dejavu_14_fr, 0);
    lv_obj_align(lbl_c, LV_ALIGN_TOP_LEFT, 20, 220);

    slider_cooldown = lv_slider_create(settings_overlay);
    lv_slider_set_range(slider_cooldown, 0, 180);
    lv_slider_set_value(slider_cooldown, current_cooldown, LV_ANIM_OFF);
    lv_obj_set_size(slider_cooldown, 200, 12);
    lv_obj_align(slider_cooldown, LV_ALIGN_TOP_LEFT, 100, 225);
    lv_obj_set_style_bg_color(slider_cooldown, lv_color_hex(0x34495e), LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider_cooldown, lv_color_hex(0xe94560), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider_cooldown, lv_color_white(), LV_PART_KNOB);
    lv_obj_add_event_cb(slider_cooldown, [](lv_event_t *e) {
        current_cooldown = lv_slider_get_value(slider_cooldown);
        if (label_cooldown_val) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%ds", current_cooldown);
            lv_label_set_text(label_cooldown_val, buf);
        }
        send_cooldown_to_pigeon();
    }, LV_EVENT_VALUE_CHANGED, NULL);

    label_cooldown_val = lv_label_create(settings_overlay);
    lv_label_set_text_fmt(label_cooldown_val, "%ds", current_cooldown);
    lv_obj_set_style_text_color(label_cooldown_val, lv_color_white(), 0);
    lv_obj_set_style_text_font(label_cooldown_val, &lv_font_dejavu_14_fr, 0);
    lv_obj_align(label_cooldown_val, LV_ALIGN_TOP_LEFT, 310, 220);

    // Bouton RETOUR — remonté au-dessus de la barre de navigation
    lv_obj_t *btn_b = lv_btn_create(settings_overlay);
    lv_obj_set_size(btn_b, 120, 40);
    lv_obj_align(btn_b, LV_ALIGN_BOTTOM_MID, 0, -110);
    lv_obj_set_style_bg_color(btn_b, lv_color_hex(0x34495e), 0);
    lv_obj_set_style_border_width(btn_b, 0, 0);
    lv_obj_set_style_radius(btn_b, 8, 0);
    lv_obj_set_style_pad_all(btn_b, 0, 0);
    lv_obj_set_style_shadow_width(btn_b, 0, 0);
    lv_obj_t *lb = lv_label_create(btn_b);
    lv_label_set_text(lb, "RETOUR");
    lv_obj_set_style_text_color(lb, lv_color_white(), 0);
    lv_obj_set_style_text_font(lb, &lv_font_dejavu_14_fr, 0);
    lv_obj_center(lb);
    lv_obj_add_event_cb(btn_b, [](lv_event_t *e) {
        // Retour aux boutons principaux — détruire l'overlay
        settings_visible = false;
        // Annuler les timers d'envoi différé s'ils sont en cours
        if (s_threshold_send_timer) { lv_timer_del(s_threshold_send_timer); s_threshold_send_timer = nullptr; }
        if (s_volume_send_timer) { lv_timer_del(s_volume_send_timer); s_volume_send_timer = nullptr; }
        if (s_cooldown_send_timer) { lv_timer_del(s_cooldown_send_timer); s_cooldown_send_timer = nullptr; }
        lv_timer_t *t = lv_timer_create([](lv_timer_t *t) {
            // Détruire l'overlay — les boutons principaux sont intactes en-dessous
            if (settings_overlay) { lv_obj_del(settings_overlay); settings_overlay = nullptr; }
            null_all_pointers();
            // Relancer le sync timer
            if (!s_sync_timer && s_app_running) {
                s_sync_timer = lv_timer_create([](lv_timer_t *t) { pigeon_sync_buttons(); update_threshold_label(); }, 4000, nullptr);
            }
            lv_timer_del(t);
        }, 10, nullptr);
        lv_timer_set_repeat_count(t, 1);
    }, LV_EVENT_CLICKED, NULL);

    update_threshold_label();
    ESP_LOGI(TAG, "Settings: overlay créé (boutons principaux préservés en-dessous)");
}

// ===================  Création écran principal  ========================
static void create_main_screen(void) {
    lv_obj_t *scr = lv_scr_act();
    // Nettoyer TOUT l'écran (détruit aussi les objets non pointés: titre SEUIL, boutons +/-, RETOUR)
    lv_obj_clean(scr);
    null_all_pointers();

    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // ─── Layout EXACT du Pigeon ───
    btn_epervier = make_btn(scr, "EPERVIER", 40, 80, COL_EPERVIER_OFF, btn_epervier_cb, false);
    btn_pie = make_btn(scr, "PIE", -40, 80, COL_PIE_OFF, btn_pie_cb, true);
    btn_aigle = make_btn(scr, "AIGLE", 40, 130, COL_AIGLE_OFF, btn_aigle_cb, false);
    btn_ultrason = make_btn(scr, "ULTRASON", -40, 130, COL_ULTRASON_OFF, btn_ultrason_cb, true);
    btn_ecoute = make_btn(scr, "ECOUTE", 40, 180, COL_ECOUTE_OFF, btn_ecoute_cb, false);
    btn_mode = make_btn(scr, s_sequence_mode ? "SEQ" : "BOUCLE", -40, 180, s_sequence_mode ? COL_MODE_SEQ : COL_MODE_ON, btn_mode_cb, true);

    // ─── Label de statut (EN HAUT, au-dessus des boutons) ───
    status_label = lv_label_create(scr);
    lv_label_set_text(status_label, "PRÊT");
    lv_obj_set_style_text_color(status_label, lv_color_white(), 0);
    lv_obj_set_style_text_font(status_label, &lv_font_dejavu_20_fr, 0);
    lv_obj_set_style_bg_color(status_label, COL_STATUS_BG, 0);
    lv_obj_set_style_bg_opa(status_label, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(status_label, 12, 0);
    lv_obj_set_style_pad_ver(status_label, 2, 0);
    lv_obj_set_style_radius(status_label, 6, 0);
    lv_obj_set_style_border_width(status_label, 0, 0);
    lv_obj_set_style_shadow_width(status_label, 0, 0);
    lv_obj_set_style_outline_width(status_label, 0, 0);
    lv_obj_clear_flag(status_label, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 30);

    // STOP 100×100
    btn_stop = lv_obj_create(scr);
    lv_obj_set_size(btn_stop, 100, 100);
    lv_obj_set_style_bg_color(btn_stop, COL_STOP, 0);
    lv_obj_set_style_bg_opa(btn_stop, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad_dir(btn_stop, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_border_color(btn_stop, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_border_width(btn_stop, 3, 0);
    lv_obj_set_style_radius(btn_stop, 12, 0);
    lv_obj_set_style_shadow_width(btn_stop, 0, 0);
    lv_obj_set_style_pad_all(btn_stop, 0, 0);
    lv_obj_clear_flag(btn_stop, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(btn_stop, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(btn_stop, LV_ALIGN_TOP_MID, 0, 245);
    lv_obj_t *stop_label = lv_label_create(btn_stop);
    lv_label_set_text(stop_label, "STOP");
    lv_obj_set_style_text_color(stop_label, lv_color_white(), 0);
    lv_obj_set_style_text_font(stop_label, &lv_font_dejavu_20_fr, 0);
    lv_obj_center(stop_label);
    lv_obj_add_event_cb(btn_stop, btn_stop_cb, LV_EVENT_CLICKED, NULL);

    // RÉGLAGES — créé après 3s pour éviter les faux touch au boot
    lv_timer_t *t = lv_timer_create([](lv_timer_t *t) {
        lv_obj_t *scr = lv_scr_act();
        btn_settings = make_btn(scr, "REGL", 40, 340, lv_color_hex(0x34495e), btn_settings_cb, false);
        lv_timer_del(t);
    }, 3000, nullptr);
    lv_timer_set_repeat_count(t, 1);

    // Polling + sync
    if (!s_poll_started) {
        xTaskCreate(pigeon_poll_task, "pg_poll", 6144, NULL, 2, NULL);
        s_poll_started = true;
    }
    if (!s_sync_timer) {
        s_sync_timer = lv_timer_create([](lv_timer_t *t) { pigeon_sync_buttons(); }, 500, nullptr);
    }

    ESP_LOGI(TAG, "Main screen created (7 boutons, statut, polling Pigeon)");
}

static void btn_settings_cb(lv_event_t *e) {
    if (!pigeon_debounce()) return;

    if (!settings_visible) {
        settings_visible = true;
        // Arrêter le sync timer pour éviter qu'il touche aux pointeurs
        // pendant la transition vers l'écran réglages
        if (s_sync_timer) { lv_timer_del(s_sync_timer); s_sync_timer = nullptr; }
        // Utiliser le seuil réel du pigeon (mis à jour par le poll task toutes les 4s)
        if (s_pigeon_threshold >= 50 && s_pigeon_threshold <= 500) {
            current_threshold = s_pigeon_threshold;
            threshold_save_nvs(current_threshold);
            ESP_LOGI(TAG, "Seuil sync depuis pigeon (poll): %d", current_threshold);
        }
        // Afficher les réglages immédiatement
        lv_timer_t *t = lv_timer_create([](lv_timer_t *t) {
            init_settings_screen();
            lv_timer_del(t);
        }, 10, nullptr);
        lv_timer_set_repeat_count(t, 1);
    }
}

// ===================  App class  ========================================
namespace esp_brookesia::apps {

PigeonApp *PigeonApp::_instance = nullptr;

PigeonApp *PigeonApp::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new PigeonApp(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

PigeonApp::PigeonApp(bool use_status_bar, bool use_navigation_bar):
    App(APP_NAME, &esp_brookesia_image_middle_app_launcher_default_112_112, true, use_status_bar, use_navigation_bar)
{
}

PigeonApp::~PigeonApp()
{
}

void PigeonApp::requestClose(void)
{
    notifyCoreClosed();
}

bool PigeonApp::init(void)
{
    ESP_UTILS_LOGD("Init");
    return true;
}

bool PigeonApp::deinit(void)
{
    ESP_UTILS_LOGD("Deinit");
    return true;
}

bool PigeonApp::close(void)
{
    ESP_UTILS_LOGD("Close");
    s_app_running = false;
    if (s_sync_timer) { lv_timer_del(s_sync_timer); s_sync_timer = nullptr; }
    if (s_pigeon_sleep_timer) { lv_timer_del(s_pigeon_sleep_timer); s_pigeon_sleep_timer = nullptr; }
    // Si on était en veille profonde, réveiller avant de quitter
    if (s_pigeon_sleeping) {
        s_pigeon_sleeping = false;
        hermes_voice_wake_up();
    }
    if (s_threshold_send_timer) { lv_timer_del(s_threshold_send_timer); s_threshold_send_timer = nullptr; }
    if (s_volume_send_timer) { lv_timer_del(s_volume_send_timer); s_volume_send_timer = nullptr; }
    if (s_cooldown_send_timer) { lv_timer_del(s_cooldown_send_timer); s_cooldown_send_timer = nullptr; }
    destroy_pigeon_ui();  // détruire nos boutons
    s_poll_started = false;
    // Remontrer les icônes du launcher
    launcher_show_all();
    // Réveiller Hermes (remet codecs + WiFi)
    hermes_voice_force_wake();
    return true;
}

bool PigeonApp::run(void)
{
    ESP_UTILS_LOGD("Run");
    // Forcer Hermes en veille → ferme codecs I2S → libère RAM SPI
    hermes_voice_force_sleep();
    vTaskDelay(pdMS_TO_TICKS(200));  // laisser les tasks se terminer

    // Cacher les icônes du launcher (au lieu de les détruire — elles reviennent sinon)
    launcher_hide_all();

    s_app_running = true;
    s_sequence_mode = true;   // SÉQUENCE par défaut (mode d'utilisation principal)
    s_last_press_time = lv_tick_get();  // initialiser pour le timer de veille
    s_pigeon_sleeping = false;
    s_app_start_tick = lv_tick_get();
    settings_visible = false;  // reset au démarrage

    // Démarrer le timer de veille auto (vérifie toutes les 30s)
    if (s_pigeon_sleep_timer) { lv_timer_del(s_pigeon_sleep_timer); s_pigeon_sleep_timer = nullptr; }
    s_pigeon_sleep_timer = lv_timer_create([](lv_timer_t *t) {
        if (!s_app_running || s_pigeon_sleeping) return;
        uint32_t now = lv_tick_get();
        if (now - s_last_press_time >= PIGEON_SLEEP_TIMEOUT_MS) {
            ESP_LOGI(TAG, "Pigeon app: 2min inactivité → deep sleep (WiFi OFF, écran 1%%)");
            s_pigeon_sleeping = true;
            hermes_voice_deep_sleep();
        }
    }, 30000, nullptr);  // check toutes les 30s

    // Charger le seuil depuis NVS (survit aux reboots)
    current_threshold = threshold_load_nvs();

    create_main_screen();
    ESP_LOGI(TAG, "PigeonApp running");
    return true;
}

bool PigeonApp::back(void)
{
    if (settings_visible) {
        // Retour depuis les réglages → différé (ne pas détruire pendant le callback)
        settings_visible = false;
        // Annuler les timers d'envoi différé s'ils sont en cours
        if (s_threshold_send_timer) { lv_timer_del(s_threshold_send_timer); s_threshold_send_timer = nullptr; }
        if (s_volume_send_timer) { lv_timer_del(s_volume_send_timer); s_volume_send_timer = nullptr; }
        if (s_cooldown_send_timer) { lv_timer_del(s_cooldown_send_timer); s_cooldown_send_timer = nullptr; }
        // NE PAS supprimer s_sync_timer ici — on le recrée dans create_main_screen()
        // mais d'abord l'annuler pour éviter qu'il accède aux vieux pointeurs pendant
        // le create_main_screen() différé (10ms)
        if (s_sync_timer) { lv_timer_del(s_sync_timer); s_sync_timer = nullptr; }
        // NE PAS toucher à s_poll_started — le poll task existe déjà et tourne
        lv_timer_t *t = lv_timer_create([](lv_timer_t *t) {
            create_main_screen();
            lv_timer_del(t);
        }, 10, nullptr);
        lv_timer_set_repeat_count(t, 1);
        return true;
    }
    ESP_UTILS_LOGD("Back");
    s_app_running = false;
    if (s_sync_timer) { lv_timer_del(s_sync_timer); s_sync_timer = nullptr; }
    ESP_UTILS_CHECK_FALSE_RETURN(notifyCoreClosed(), false, "Notify core closed failed");
    return true;
}

} // namespace esp_brookesia::apps

// ===================  Auto-registration  ================================
namespace esp_brookesia::apps {
ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, PigeonApp, APP_NAME, []()
{
    return std::shared_ptr<PigeonApp>(PigeonApp::requestInstance(), [](PigeonApp *p) {});
})
} // namespace esp_brookesia::apps
// Force le linker à garder PigeonApp
extern "C" void pigeon_app_force_link(void) {
    // Cette fonction ne fait rien mais empêche --gc-sections de supprimer PigeonApp
    volatile auto p = &esp_brookesia::apps::PigeonApp::requestInstance;
    (void)p;
}