// pigeon_page.h — Page Pigeon Defender pour le gousset HermesVoice
// v10: AUTONOME. Ne touche PAS au .cpp. Cache les objets HermesVoice
//      en les cherchant comme enfants de lv_scr_act(). Télécommande simple.
//      COPIE EXACTE du Pigeon (tailles, positions, couleurs, textes).
// Capitaine GLM pour Amiral Rémy — 21/07/2026

#pragma once

#include "lvgl.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *PIGEON_TAG = "PigeonPage";

#define TOTH_HOST  "192.168.1.57"
#define TOTH_PORT  8080

// ─── Couleurs (identiques au Pigeon) ────────────────────────────────
#define COL_EPERVIER_OFF  lv_color_hex(0xe94560)
#define COL_PIE_OFF       lv_color_hex(0x555555)
#define COL_AIGLE_OFF     lv_color_hex(0xf39c12)
#define COL_ULTRASON_OFF  lv_color_hex(0xe74c3c)
#define COL_ECOUTE_OFF    lv_color_hex(0xe74c3c)
#define COL_MODE_ON       lv_color_hex(0x2ecc71)
#define COL_MODE_SEQ      lv_color_hex(0xe67e22)
#define COL_STOP          lv_color_hex(0xc0392b)
#define COL_GREEN         lv_color_hex(0x2ecc71)
#define COL_BG            lv_color_hex(0x1a1a2e)

// ─── Variables Pigeon ────────────────────────────────────────────────
static lv_obj_t *pigeon_icon_btn = nullptr;
static bool pigeon_page_active = false;
static bool pigeon_sequence_mode = false;
static lv_timer_t *pigeon_sync_timer = nullptr;
static bool pigeon_poll_started = false;

// Sauvegarder les enfants HermesVoice pour les cacher/remontrer
static lv_obj_t *hermes_children[20];
static int hermes_child_count = 0;

static lv_obj_t *pg_title = nullptr;
static lv_obj_t *pg_back_btn = nullptr;
static lv_obj_t *btn_epervier = nullptr;
static lv_obj_t *btn_pie = nullptr;
static lv_obj_t *btn_aigle = nullptr;
static lv_obj_t *btn_ultrason = nullptr;
static lv_obj_t *btn_ecoute = nullptr;
static lv_obj_t *btn_mode = nullptr;
static lv_obj_t *btn_stop = nullptr;

static volatile bool s_toth_looping = false;
static char s_toth_bird[16] = {0};

// Forward
static void pigeon_icon_click_cb(lv_event_t *e);
static void pigeon_create_page(void);
static void pigeon_destroy_page(void);
static void gousset_sync_buttons(void);
static void gousset_status_poll_task(void *arg);

// ─── Cacher / montrer les objets HermesVoice ─────────────────────────
// On parcours les enfants de lv_scr_act() et on les cache tous
// SAUF notre icône PIGEON (qu'on cache aussi)
static void hermes_hide_all(void) {
    lv_obj_t *scr = lv_scr_act();
    hermes_child_count = 0;
    uint32_t cnt = lv_obj_get_child_cnt(scr);
    for (uint32_t i = 0; i < cnt && i < 20; i++) {
        lv_obj_t *child = lv_obj_get_child(scr, i);
        if (child != pigeon_icon_btn) {
            hermes_children[hermes_child_count++] = child;
            lv_obj_add_flag(child, LV_OBJ_FLAG_HIDDEN);
        }
    }
    // Cacher aussi l'icône PIGEON
    if (pigeon_icon_btn) lv_obj_add_flag(pigeon_icon_btn, LV_OBJ_FLAG_HIDDEN);
}

static void hermes_show_all(void) {
    for (int i = 0; i < hermes_child_count; i++) {
        if (hermes_children[i]) lv_obj_clear_flag(hermes_children[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (pigeon_icon_btn) lv_obj_clear_flag(pigeon_icon_btn, LV_OBJ_FLAG_HIDDEN);
    hermes_child_count = 0;
}

// ─── HTTP GET ────────────────────────────────────────────────────────
static void pigeon_http_task(void *arg) {
    char *path = (char *)arg;
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%d%s", TOTH_HOST, TOTH_PORT, path);
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 3000;
    cfg.method = HTTP_METHOD_GET;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c) {
        esp_err_t err = esp_http_client_perform(c);
        if (err == ESP_OK)
            ESP_LOGI(PIGEON_TAG, "GET %s -> %d", url, esp_http_client_get_status_code(c));
        else
            ESP_LOGW(PIGEON_TAG, "GET %s failed: %s", url, esp_err_to_name(err));
        esp_http_client_cleanup(c);
    }
    free(path);
    vTaskDelete(NULL);
}

static void pigeon_send_http(const char *path) {
    char *path_copy = strdup(path);
    xTaskCreate(pigeon_http_task, "pigeon_http", 4096, path_copy, 2, NULL);
}

// ─── Polling Toth /status (4s) ────────────────────────────────────────
static void gousset_status_poll_task(void *arg) {
    (void)arg;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(4000));
        if (!pigeon_page_active) continue;
        char url[128];
        snprintf(url, sizeof(url), "http://%s:%d/status", TOTH_HOST, TOTH_PORT);
        esp_http_client_config_t cfg = {};
        cfg.url = url;
        cfg.timeout_ms = 2000;
        cfg.method = HTTP_METHOD_GET;
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (!c) continue;
        if (esp_http_client_open(c, 0) != ESP_OK) { esp_http_client_cleanup(c); continue; }
        char buf[512];
        int total = 0;
        while (true) {
            int n = esp_http_client_read(c, buf + total, sizeof(buf) - total - 1);
            if (n <= 0) break;
            total += n;
            if (total >= (int)sizeof(buf) - 1) break;
        }
        buf[total] = '\0';
        int code = esp_http_client_get_status_code(c);
        esp_http_client_cleanup(c);
        if (code < 200 || code >= 300) continue;
        s_toth_looping = (strstr(buf, "\"loop_active\": true") != NULL);
        s_toth_bird[0] = '\0';
        char *bp = strstr(buf, "\"current_bird\"");
        if (bp) {
            bp = strchr(bp + 14, ':');
            if (bp) {
                bp++;
                while (*bp == ' ' || *bp == '"') bp++;
                int i = 0;
                while (bp[i] && bp[i] != '"' && bp[i] != ',' && bp[i] != '}' && i < 15) {
                    s_toth_bird[i] = bp[i]; i++;
                }
                s_toth_bird[i] = '\0';
            }
        }
        ESP_LOGI(PIGEON_TAG, "Poll: looping=%d bird=%s", s_toth_looping, s_toth_bird);
    }
    vTaskDelete(NULL);
}

// ─── Sync boutons ────────────────────────────────────────────────────
static void gousset_sync_buttons(void) {
    if (!pigeon_page_active) return;
    if (!s_toth_looping) {
        if (btn_epervier)  lv_obj_set_style_bg_color(btn_epervier, COL_EPERVIER_OFF, 0);
        if (btn_pie)       lv_obj_set_style_bg_color(btn_pie, COL_PIE_OFF, 0);
        if (btn_aigle)     lv_obj_set_style_bg_color(btn_aigle, COL_AIGLE_OFF, 0);
        if (btn_ultrason)  lv_obj_set_style_bg_color(btn_ultrason, COL_ULTRASON_OFF, 0);
        if (btn_ecoute)    lv_obj_set_style_bg_color(btn_ecoute, COL_ECOUTE_OFF, 0);
        return;
    }
    if (btn_ultrason)
        lv_obj_set_style_bg_color(btn_ultrason,
            (strcmp(s_toth_bird, "ultrason") == 0) ? COL_GREEN : COL_ULTRASON_OFF, 0);
    if (btn_epervier)
        lv_obj_set_style_bg_color(btn_epervier,
            (strcmp(s_toth_bird, "epervier") == 0) ? COL_GREEN : COL_EPERVIER_OFF, 0);
    if (btn_pie)
        lv_obj_set_style_bg_color(btn_pie,
            (strcmp(s_toth_bird, "pie") == 0) ? COL_GREEN : COL_PIE_OFF, 0);
    if (btn_aigle)
        lv_obj_set_style_bg_color(btn_aigle,
            (strcmp(s_toth_bird, "aigle") == 0) ? COL_GREEN : COL_AIGLE_OFF, 0);
    if (btn_ecoute)
        lv_obj_set_style_bg_color(btn_ecoute,
            (strcmp(s_toth_bird, "ecoute") == 0) ? COL_GREEN : COL_ECOUTE_OFF, 0);
}

// ─── Callbacks boutons ───────────────────────────────────────────────
static void pigeon_btn_epervier_cb(lv_event_t *e) {
    pigeon_send_http(pigeon_sequence_mode ? "/sequence?bird=epervier" : "/loop?bird=epervier");
}
static void pigeon_btn_pie_cb(lv_event_t *e) {
    pigeon_send_http(pigeon_sequence_mode ? "/sequence?bird=pie" : "/loop?bird=pie");
}
static void pigeon_btn_aigle_cb(lv_event_t *e) {
    pigeon_send_http(pigeon_sequence_mode ? "/sequence?bird=aigle" : "/loop?bird=aigle");
}
static void pigeon_btn_ultrason_cb(lv_event_t *e) {
    pigeon_send_http("/loop?bird=ultrason");
}
static void pigeon_btn_ecoute_cb(lv_event_t *e) {
    pigeon_send_http("/loop?bird=ecoute");
}
static void pigeon_btn_mode_cb(lv_event_t *e) {
    pigeon_sequence_mode = !pigeon_sequence_mode;
    lv_obj_t *label = lv_obj_get_child(btn_mode, 0);
    if (label) lv_label_set_text(label, pigeon_sequence_mode ? "SEQ" : "BOUCLE");
    lv_obj_set_style_bg_color(btn_mode, pigeon_sequence_mode ? COL_MODE_SEQ : COL_MODE_ON, 0);
}
static void pigeon_btn_stop_cb(lv_event_t *e) {
    pigeon_send_http("/stop");
}
static void pigeon_back_btn_cb(lv_event_t *e) {
    pigeon_destroy_page();
}

// ─── Créer un bouton léger ──────────────────────────────────────────
static lv_obj_t* pigeon_make_btn(lv_obj_t *parent, const char *text,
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
    lv_obj_center(label);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

// ─── Détruire la page Pigeon ────────────────────────────────────────
static void pigeon_destroy_page(void) {
    // Supprimer les boutons Pigeon
    if (pg_title)     { lv_obj_del(pg_title);     pg_title = nullptr; }
    if (pg_back_btn)  { lv_obj_del(pg_back_btn);  pg_back_btn = nullptr; }
    if (btn_epervier) { lv_obj_del(btn_epervier); btn_epervier = nullptr; }
    if (btn_pie)      { lv_obj_del(btn_pie);      btn_pie = nullptr; }
    if (btn_aigle)    { lv_obj_del(btn_aigle);    btn_aigle = nullptr; }
    if (btn_ultrason) { lv_obj_del(btn_ultrason); btn_ultrason = nullptr; }
    if (btn_ecoute)   { lv_obj_del(btn_ecoute);   btn_ecoute = nullptr; }
    if (btn_mode)     { lv_obj_del(btn_mode);     btn_mode = nullptr; }
    if (btn_stop)     { lv_obj_del(btn_stop);     btn_stop = nullptr; }
    if (pigeon_sync_timer) {
        lv_timer_del(pigeon_sync_timer);
        pigeon_sync_timer = nullptr;
    }
    pigeon_page_active = false;
    // Remontrer HermesVoice
    hermes_show_all();
    ESP_LOGI(PIGEON_TAG, "Page Pigeon fermée, retour HermesVoice");
}

// ─── Créer la page Pigeon ────────────────────────────────────────────
static void pigeon_create_page(void) {
    if (pigeon_page_active) return;

    lv_obj_t *scr = lv_scr_act();

    // 1. Cacher tous les objets HermesVoice (parcours des enfants de scr)
    hermes_hide_all();

    // Fond
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    // Titre
    pg_title = lv_label_create(scr);
    lv_label_set_text(pg_title, "PIGEON");
    lv_obj_set_style_text_color(pg_title, lv_color_white(), 0);
    lv_obj_align(pg_title, LV_ALIGN_TOP_MID, 0, 5);

    // Bouton retour X
    pg_back_btn = lv_obj_create(scr);
    lv_obj_set_size(pg_back_btn, 40, 30);
    lv_obj_set_style_bg_color(pg_back_btn, lv_color_hex(0x555555), 0);
    lv_obj_set_style_bg_opa(pg_back_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad_dir(pg_back_btn, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_border_width(pg_back_btn, 0, 0);
    lv_obj_set_style_shadow_width(pg_back_btn, 0, 0);
    lv_obj_set_style_radius(pg_back_btn, 8, 0);
    lv_obj_set_style_pad_all(pg_back_btn, 0, 0);
    lv_obj_clear_flag(pg_back_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(pg_back_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(pg_back_btn, LV_ALIGN_TOP_LEFT, 5, 5);
    lv_obj_t *back_label = lv_label_create(pg_back_btn);
    lv_label_set_text(back_label, "X");
    lv_obj_center(back_label);
    lv_obj_add_event_cb(pg_back_btn, pigeon_back_btn_cb, LV_EVENT_CLICKED, NULL);

    // ─── Layout EXACT du Pigeon ───
    btn_epervier = pigeon_make_btn(scr, "EPERVIER", 40, 80, COL_EPERVIER_OFF, pigeon_btn_epervier_cb, false);
    btn_pie = pigeon_make_btn(scr, "PIE", -40, 80, COL_PIE_OFF, pigeon_btn_pie_cb, true);
    btn_aigle = pigeon_make_btn(scr, "AIGLE", 40, 130, COL_AIGLE_OFF, pigeon_btn_aigle_cb, false);
    btn_ultrason = pigeon_make_btn(scr, "ULTRASON", -40, 130, COL_ULTRASON_OFF, pigeon_btn_ultrason_cb, true);
    btn_ecoute = pigeon_make_btn(scr, "ECOUTE", 40, 180, COL_ECOUTE_OFF, pigeon_btn_ecoute_cb, false);
    btn_mode = pigeon_make_btn(scr, "BOUCLE", -40, 180, COL_MODE_ON, pigeon_btn_mode_cb, true);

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
    lv_obj_align(btn_stop, LV_ALIGN_TOP_MID, 0, 235);
    lv_obj_t *stop_label = lv_label_create(btn_stop);
    lv_label_set_text(stop_label, "STOP");
    lv_obj_set_style_text_color(stop_label, lv_color_white(), 0);
    lv_obj_center(stop_label);
    lv_obj_add_event_cb(btn_stop, pigeon_btn_stop_cb, LV_EVENT_CLICKED, NULL);

    pigeon_page_active = true;

    // Polling Toth + sync
    if (!pigeon_poll_started) {
        xTaskCreate(gousset_status_poll_task, "gousset_poll", 6144, NULL, 2, NULL);
        pigeon_poll_started = true;
    }
    if (!pigeon_sync_timer) {
        pigeon_sync_timer = lv_timer_create([](lv_timer_t *t) { gousset_sync_buttons(); }, 500, nullptr);
    }
    ESP_LOGI(PIGEON_TAG, "Page Pigeon créée (HermesVoice caché)");
}

// ─── Icône PIGEON ───────────────────────────────────────────────────
static void pigeon_icon_click_cb(lv_event_t *e) {
    if (pigeon_page_active) pigeon_destroy_page();
    else pigeon_create_page();
}

// ─── Init (icône seulement au boot) ──────────────────────────────────
static void pigeon_init(lv_obj_t *scr) {
    pigeon_icon_btn = lv_obj_create(scr);
    lv_obj_set_size(pigeon_icon_btn, 80, 40);
    lv_obj_set_style_bg_color(pigeon_icon_btn, lv_color_hex(0x2c3e50), 0);
    lv_obj_set_style_bg_opa(pigeon_icon_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad_dir(pigeon_icon_btn, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_border_width(pigeon_icon_btn, 0, 0);
    lv_obj_set_style_shadow_width(pigeon_icon_btn, 0, 0);
    lv_obj_set_style_radius(pigeon_icon_btn, 10, 0);
    lv_obj_set_style_pad_all(pigeon_icon_btn, 0, 0);
    lv_obj_clear_flag(pigeon_icon_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(pigeon_icon_btn, LV_OBJ_FLAG_CLICKABLE);
    // Position: en bas, mais PAS trop bas pour ne pas bloquer la barre ESP-Brookesia
    lv_obj_align(pigeon_icon_btn, LV_ALIGN_BOTTOM_MID, 0, -60);
    lv_obj_t *label = lv_label_create(pigeon_icon_btn);
    lv_label_set_text(label, "PIGEON");
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_center(label);
    lv_obj_add_event_cb(pigeon_icon_btn, pigeon_icon_click_cb, LV_EVENT_CLICKED, NULL);
    ESP_LOGI(PIGEON_TAG, "Pigeon icon ready");
}