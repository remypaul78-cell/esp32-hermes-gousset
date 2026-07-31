/*
 * SPDX-License-Identifier: CC0-1.0
 *
 * BookReader — lecteur de livre pour ESP32 gousset (Waveshare AMOLED 1.75")
 *
 * Récupère la liste des livres + chapitres + texte depuis le serveur relay
 * Hermes (49.13.237.85:18791) via HTTP POST /control, puis joue le TTS
 * correspondant via I2S (réutilise bsp_get_i2s_tx_chan et le pattern de
 * téléchargement binaire de HermesVoice). Affiche le texte qui défile
 * pendant la lecture.
 *
 * États (book_state_t) :
 *   OFF          : non démarré
 *   BOOK_LIST    : affiche la liste des livres
 *   CHAPTER_LIST : affiche la liste des chapitres
 *   READY        : texte du chapitre chargé, attente d'appui pour lancer
 *   READING      : TTS en cours
 *   PAUSED       : TTS en pause
 *
 * Bouton GPIO0 (géré dans hermes_voice_app/boot_btn_task) :
 *   - press (BOOK_LIST)           : livre suivant
 *   - press (CHAPTER_LIST)        : chapitre suivant
 *   - press (READY)               : lance TTS
 *   - press (READING)             : pause
 *   - press (PAUSED)              : reprise
 *   - press long (n'importe où)   : retour arrière d'un cran
 *   - double (n'importe où)       : avance rapide d'un cran
 *                                  (BOOK_LIST -> ouvre la liste chapitres,
 *                                   CHAPTER_LIST -> ouvre le 1er chapitre,
 *                                   READING/PAUSED -> toggle mode)
 *
 * Protocole serveur (HTTP, identique à la voice app) :
 *   POST /control  body={"type":"book_list","session":"..."}
 *     -> réponse synchrone : {"type":"book_list","books":[{id,title,author,chapters},...]}
 *   POST /control  body={"type":"book_chapter","book":"id","chapter":N,...}
 *     -> réponse synchrone : {"type":"book_chapter","title":"...","text":"..."}
 *   POST /control  body={"type":"book_tts","book":"id","chapter":N,...}
 *     -> ack ; le serveur enverra "tts_start" via /poll, puis le binaire via
 *        GET /tts?session=...
 *
 * Réutilise :
 *   - http_post_control()        (exposé par hermes_voice_app)
 *   - bsp_get_i2s_tx_chan()      (BSP)
 *   - LV_FONT_DECLARE fonts      (déjà déclarées par le comp. parent)
 *   - driver/i2s_std.h           (I2S TX)
 *   - lv_async_call              (LVGL)
 */

#include "lvgl.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "bsp/esp-bsp.h"
#include "cJSON.h"
#include "esp_brookesia_app_book_reader.hpp"

LV_FONT_DECLARE(lv_font_dejavu_14_fr);
LV_FONT_DECLARE(lv_font_dejavu_20_fr);
LV_FONT_DECLARE(lv_font_dejavu_28_fr);

#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "BS:BookReader"
#include "esp_lib_utils.h"

#define APP_NAME "BookReader"
LV_IMG_DECLARE(esp_brookesia_image_middle_app_launcher_default_112_112);

#define BR_HTTP_HOST       "49.13.237.85"
#define BR_HTTP_PORT       18792
#define BR_SESSION         "esp32-gousset"

// --------- extern depuis hermes_voice_app -------------------------------
extern "C" esp_err_t http_post_control(const char *json);

// ===================  State machine  ====================================
typedef enum {
    BOOK_STATE_OFF = 0,
    BOOK_STATE_BOOK_LIST,
    BOOK_STATE_CHAPTER_LIST,
    BOOK_STATE_READY,
    BOOK_STATE_READING,
    BOOK_STATE_PAUSED,
} book_state_t;

typedef enum {
    BOOK_MODE_AUDIO = 0,
    BOOK_MODE_AUDIO_TEXT = 1
} book_mode_t;

static const char *TAG = "BookReader";

// ===================  Data structures  =================================
struct BookEntry {
    std::string id;
    std::string title;
    std::string author;
    int         chapters = 0;
};

static std::vector<BookEntry>   s_books;
static int                      s_cur_book    = 0;
static int                      s_cur_chapter = 0;
static std::string              s_chapter_title;
static std::string              s_chapter_text;
static std::string              s_current_book_id;
static int                      s_current_chapter = 0;

static book_state_t s_state = BOOK_STATE_OFF;
static book_mode_t  s_mode  = BOOK_MODE_AUDIO_TEXT;
static volatile bool s_button_active = false;
static volatile bool s_app_running   = false;
static volatile bool s_tts_playing   = false;
static volatile bool s_pause_requested = false;
static volatile bool s_stop_requested  = false;
static volatile bool s_abort_tts      = false;
static volatile int  s_total_pages = 0;
static volatile bool s_poll_started = false;
static volatile bool s_tts_task_running = false;

// ===================  LVGL objects  =====================================
static lv_obj_t *br_title_label    = nullptr;
static lv_obj_t *br_status_label   = nullptr;
static lv_obj_t *br_content_label  = nullptr;
static lv_obj_t *br_list_label     = nullptr;
static lv_obj_t *br_mode_label     = nullptr;

// ===================  Forward decl  =====================================
static void request_book_list(void);
static void request_chapter_text(int book_idx, int chapter);
static void request_chapter_tts(int book_idx, int chapter);
static void tts_play_task(void *arg);
static void book_reader_poll_task(void *arg);
static void show_book_list(void);
static void show_chapter_list(void);
static void show_ready(void);
static void show_reading(void);
static void show_paused(void);
static void show_off(void);
static void update_status(const char *txt);
static void update_title(const char *txt);
static void update_mode_label(void);
static void render_page_text(int page_index);
static int  compute_total_pages(const char *txt);
static void book_reader_toggle_mode(void);
static void book_reader_stop_tts(void);
static void launch_tts(int book_idx, int chapter);
static void ensure_poll_task(void);

// ===================  App class  ========================================
namespace esp_brookesia::apps {

BookReader *BookReader::_instance = nullptr;

BookReader *BookReader::requestInstance(bool use_status_bar, bool use_navigation_bar)
{
    if (_instance == nullptr) {
        _instance = new BookReader(use_status_bar, use_navigation_bar);
    }
    return _instance;
}

BookReader::BookReader(bool use_status_bar, bool use_navigation_bar):
    App(APP_NAME, &esp_brookesia_image_middle_app_launcher_default_112_112, true, use_status_bar, use_navigation_bar)
{
}

BookReader::~BookReader()
{
}

void BookReader::requestClose(void)
{
    // Wrapper so the free C API can trigger the app close sequence
    // (notifyCoreClosed is protected in the base class, and `back()` is
    // overridden as protected on this class). This method is public and
    // must be called from the LVGL thread (use lv_async_call otherwise).
    notifyCoreClosed();
}

bool BookReader::init(void)
{
    ESP_UTILS_LOGD("Init");
    return true;
}

bool BookReader::deinit(void)
{
    ESP_UTILS_LOGD("Deinit");
    return true;
}

bool BookReader::close(void)
{
    ESP_UTILS_LOGD("Close");
    book_reader_stop_tts();
    s_app_running = false;
    s_button_active = false;
    s_state = BOOK_STATE_OFF;
    // Le core va supprimer les objets LVGL (recordResource).
    br_title_label = nullptr;
    br_status_label = nullptr;
    br_content_label = nullptr;
    br_list_label = nullptr;
    br_mode_label = nullptr;
    return true;
}

bool BookReader::run(void)
{
    ESP_UTILS_LOGD("Run");
    startRecordResource();

    // Reset
    book_reader_stop_tts();
    s_app_running = true;
    s_pause_requested = false;
    s_abort_tts = false;
    s_stop_requested = false;
    s_state = BOOK_STATE_OFF;

    // Fond noir
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    // Titre (en haut)
    br_title_label = lv_label_create(scr);
    lv_label_set_text(br_title_label, "BookReader");
    lv_obj_set_style_text_font(br_title_label, &lv_font_dejavu_20_fr, 0);
    lv_obj_set_style_text_color(br_title_label, lv_color_white(), 0);
    lv_obj_align(br_title_label, LV_ALIGN_TOP_MID, 0, 5);

    // Status (sous le titre)
    br_status_label = lv_label_create(scr);
    lv_label_set_text(br_status_label, "");
    lv_obj_set_style_text_font(br_status_label, &lv_font_dejavu_14_fr, 0);
    lv_obj_set_style_text_color(br_status_label, lv_color_make(180, 180, 180), 0);
    lv_obj_align(br_status_label, LV_ALIGN_TOP_MID, 0, 28);

    // Pastille mode — coin haut-droit
    br_mode_label = lv_label_create(scr);
    lv_label_set_text(br_mode_label, s_mode == BOOK_MODE_AUDIO_TEXT ? "[A+T]" : "[A]");
    lv_obj_set_style_text_font(br_mode_label, &lv_font_dejavu_14_fr, 0);
    lv_obj_set_style_text_color(br_mode_label, lv_color_make(100, 200, 255), 0);
    lv_obj_align(br_mode_label, LV_ALIGN_TOP_RIGHT, -10, 8);

    // Label scrollable pour le texte (READY/READING/PAUSED)
    br_content_label = lv_label_create(scr);
    lv_label_set_text(br_content_label, "");
    lv_obj_set_style_text_font(br_content_label, &lv_font_dejavu_14_fr, 0);
    lv_obj_set_style_text_color(br_content_label, lv_color_white(), 0);
    lv_label_set_long_mode(br_content_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(br_content_label, 400);
    lv_obj_set_style_text_align(br_content_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_align(br_content_label, LV_ALIGN_CENTER, 0, 20);
    lv_obj_set_scrollbar_mode(br_content_label, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(br_content_label, LV_OBJ_FLAG_HIDDEN);

    // Label pour BOOK_LIST / CHAPTER_LIST
    br_list_label = lv_label_create(scr);
    lv_label_set_text(br_list_label, "");
    lv_obj_set_style_text_font(br_list_label, &lv_font_dejavu_20_fr, 0);
    lv_obj_set_style_text_color(br_list_label, lv_color_white(), 0);
    lv_label_set_long_mode(br_list_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(br_list_label, 400);
    lv_obj_set_style_text_align(br_list_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(br_list_label, LV_ALIGN_CENTER, 0, 0);

    // Prend la main sur le bouton
    book_reader_set_active(true);

    // Lance le poll task (une seule fois pour toute la durée de vie)
    ensure_poll_task();

    // Charge la liste des livres
    request_book_list();

    return true;
}

bool BookReader::back(void)
{
    ESP_UTILS_LOGD("Back");
    // En lecture / pause, retour à la liste des chapitres.
    if (s_state == BOOK_STATE_READING || s_state == BOOK_STATE_PAUSED) {
        book_reader_stop_tts();
        s_state = BOOK_STATE_CHAPTER_LIST;
        show_chapter_list();
        return true;
    }
    // En liste chapitre, retour à la liste des livres.
    if (s_state == BOOK_STATE_CHAPTER_LIST) {
        s_state = BOOK_STATE_BOOK_LIST;
        show_book_list();
        return true;
    }
    // Sinon : ferme l'app
    book_reader_stop_tts();
    book_reader_set_active(false);
    s_app_running = false;
    ESP_UTILS_CHECK_FALSE_RETURN(notifyCoreClosed(), false, "Notify core closed failed");
    return true;
}

} // namespace esp_brookesia::apps

// ===================  Auto-registration (inside namespace)  ============
namespace esp_brookesia::apps {
ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, BookReader, APP_NAME, []()
{
    return std::shared_ptr<BookReader>(BookReader::requestInstance(), [](BookReader *p) {});
})
} // namespace esp_brookesia::apps

// ===================  HTTP helpers  =====================================

// Envoie une commande JSON au serveur via POST /control.
// Si out_body != nullptr, lit le body de la réponse (synchrone).
// Retourne ESP_OK si HTTP 200 reçu.
static esp_err_t br_post_control(const char *json, char **out_body)
{
    if (out_body) *out_body = nullptr;
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%d/control", BR_HTTP_HOST, BR_HTTP_PORT);
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 30000;  // book_chapter peut être long
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return ESP_FAIL;
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_header(c, "X-Session", BR_SESSION);
    esp_http_client_set_post_field(c, json, strlen(json));
    esp_err_t err = esp_http_client_perform(c);
    if (err == ESP_OK && out_body) {
        int status = esp_http_client_get_status_code(c);
        int len = esp_http_client_get_content_length(c);
        ESP_LOGD(TAG, "POST %s -> status=%d len=%d", url, status, len);
        if (len > 0 && len < (256 * 1024)) {
            char *body = (char *)malloc(len + 1);
            if (body) {
                // Read response body via content_length or until EOF
                int total = 0;
                while (total < len) {
                    int r = esp_http_client_read(c, body + total, len - total);
                    if (r <= 0) break;
                    total += r;
                }
                if (total > 0) {
                    body[total] = 0;
                    *out_body = body;
                } else {
                    free(body);
                }
            }
        }
    }
    esp_http_client_cleanup(c);
    return err;
}

// ===================  Poll task  ========================================
// Reçoit les events serveur (tts_start, tts_end) pour le BookReader.
// Boucle tant que l'app est active.
static void book_reader_poll_task(void *arg)
{
    ESP_LOGI(TAG, "book poll task started");
    while (s_app_running) {
        char url[256];
        snprintf(url, sizeof(url), "http://%s:%d/poll?session=%s", BR_HTTP_HOST, BR_HTTP_PORT, BR_SESSION);
        esp_http_client_config_t cfg = {};
        cfg.url = url;
        cfg.method = HTTP_METHOD_GET;
        cfg.timeout_ms = 3000;
        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (c) {
            if (esp_http_client_open(c, 0) == ESP_OK) {
                esp_http_client_fetch_headers(c);
                char *buf = (char *)malloc(4096);
                if (buf) {
                    int tot = 0, rl;
                    while (tot < 4095) {
                        rl = esp_http_client_read(c, buf + tot, 4095 - tot);
                        if (rl <= 0) break;
                        tot += rl;
                    }
                    buf[tot] = 0;
                    if (tot > 0) {
                        // Filtre : on ne s'intéresse qu'aux events book_*
                        // et tts_*. Le voice app filtre déjà ailleurs.
                        if (strstr(buf, "\"tts_start\"")) {
                            ESP_LOGI(TAG, "poll: tts_start");
                            s_tts_playing = true;
                            s_abort_tts = false;
                        }
                        if (strstr(buf, "\"tts_end\"")) {
                            ESP_LOGI(TAG, "poll: tts_end");
                            s_tts_playing = false;
                        }
                    }
                    free(buf);
                }
                esp_http_client_close(c);
            }
            esp_http_client_cleanup(c);
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    ESP_LOGI(TAG, "book poll task exiting");
    vTaskDelete(nullptr);
}

static void ensure_poll_task(void)
{
    if (s_poll_started) return;
    s_poll_started = true;
    xTaskCreate(book_reader_poll_task, "br_poll", 4096, nullptr, 4, nullptr);
}

// ===================  Data fetching  ====================================

static void request_book_list(void)
{
    update_title("BookReader");
    update_status("Chargement livres...");
    if (br_list_label) {
        lv_async_call([](void *p) {
            if (br_list_label) {
                lv_obj_clear_flag(br_list_label, LV_OBJ_FLAG_HIDDEN);
                lv_label_set_text(br_list_label, "Chargement...");
            }
            if (br_content_label) lv_obj_add_flag(br_content_label, LV_OBJ_FLAG_HIDDEN);
        }, nullptr);
    }

    char *body = nullptr;
    esp_err_t err = br_post_control("{\"type\":\"book_list\",\"session\":\"" BR_SESSION "\"}", &body);
    if (err != ESP_OK || !body) {
        ESP_LOGE(TAG, "book_list failed: %s", esp_err_to_name(err));
        update_status("Erreur reseau");
        if (br_list_label) {
            lv_async_call([](void *p) {
                if (br_list_label) lv_label_set_text(br_list_label, "Erreur reseau");
            }, nullptr);
        }
        if (body) free(body);
        return;
    }
    ESP_LOGI(TAG, "book_list reply: %s", body);

    s_books.clear();
    cJSON *root = cJSON_Parse(body);
    if (root) {
        cJSON *arr = cJSON_GetObjectItem(root, "books");
        if (cJSON_IsArray(arr)) {
            cJSON *item;
            cJSON_ArrayForEach(item, arr) {
                BookEntry b;
                cJSON *t = cJSON_GetObjectItem(item, "id");
                if (cJSON_IsString(t)) b.id = t->valuestring;
                t = cJSON_GetObjectItem(item, "title");
                if (cJSON_IsString(t)) b.title = t->valuestring;
                t = cJSON_GetObjectItem(item, "author");
                if (cJSON_IsString(t)) b.author = t->valuestring;
                cJSON *c = cJSON_GetObjectItem(item, "chapters");
                if (cJSON_IsNumber(c)) b.chapters = c->valueint;
                if (!b.id.empty()) s_books.push_back(b);
            }
        }
        cJSON_Delete(root);
    }
    free(body);

    if (s_books.empty()) {
        update_status("Aucun livre");
        if (br_list_label) {
            lv_async_call([](void *p) {
                if (br_list_label) lv_label_set_text(br_list_label, "Aucun livre");
            }, nullptr);
        }
        return;
    }
    s_cur_book = 0;
    s_state = BOOK_STATE_BOOK_LIST;
    show_book_list();
}

static void request_chapter_text(int book_idx, int chapter)
{
    if (book_idx < 0 || book_idx >= (int)s_books.size()) return;
    const BookEntry &b = s_books[book_idx];

    char msg[256];
    snprintf(msg, sizeof(msg),
        "{\"type\":\"book_chapter\",\"session\":\"" BR_SESSION "\",\"book\":\"%s\",\"chapter\":%d}",
        b.id.c_str(), chapter);

    update_status("Chargement chapitre...");
    if (br_list_label) {
        lv_async_call([](void *p) {
            if (br_list_label) {
                lv_obj_clear_flag(br_list_label, LV_OBJ_FLAG_HIDDEN);
                lv_label_set_text(br_list_label, "Chargement...");
            }
            if (br_content_label) lv_obj_add_flag(br_content_label, LV_OBJ_FLAG_HIDDEN);
        }, nullptr);
    }

    char *body = nullptr;
    esp_err_t err = br_post_control(msg, &body);
    if (err != ESP_OK || !body) {
        ESP_LOGE(TAG, "book_chapter failed: %s", esp_err_to_name(err));
        update_status("Erreur reseau");
        if (br_list_label) {
            lv_async_call([](void *p) {
                if (br_list_label) lv_label_set_text(br_list_label, "Erreur reseau");
            }, nullptr);
        }
        if (body) free(body);
        return;
    }
    ESP_LOGI(TAG, "book_chapter reply: %zu bytes", body ? strlen(body) : 0);

    s_chapter_text.clear();
    s_chapter_title.clear();
    cJSON *root = cJSON_Parse(body);
    if (root) {
        cJSON *t = cJSON_GetObjectItem(root, "title");
        if (cJSON_IsString(t)) s_chapter_title = t->valuestring;
        t = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(t)) s_chapter_text = t->valuestring;
        cJSON_Delete(root);
    }
    free(body);

    if (s_chapter_text.empty()) {
        update_status("Chapitre vide");
        if (br_list_label) {
            lv_async_call([](void *p) {
                if (br_list_label) lv_label_set_text(br_list_label, "Chapitre vide");
            }, nullptr);
        }
        return;
    }

    s_current_book_id = b.id;
    s_current_chapter = chapter;
    s_state = BOOK_STATE_READY;
    show_ready();
}

static void request_chapter_tts(int book_idx, int chapter)
{
    if (book_idx < 0 || book_idx >= (int)s_books.size()) return;
    const BookEntry &b = s_books[book_idx];

    char msg[256];
    snprintf(msg, sizeof(msg),
        "{\"type\":\"book_tts\",\"session\":\"" BR_SESSION "\",\"book\":\"%s\",\"chapter\":%d}",
        b.id.c_str(), chapter);

    // ACK — on ne lit pas la réponse, le TTS arrive via poll.
    esp_err_t err = br_post_control(msg, nullptr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "book_tts post failed: %s", esp_err_to_name(err));
        update_status("Erreur TTS");
    }
}

// ===================  TTS playback  =====================================

// Lance la tâche de lecture TTS (une seule instance à la fois).
static void launch_tts(int book_idx, int chapter)
{
    if (s_tts_task_running) return;
    s_tts_task_running = true;
    struct args { int b; int c; };
    args *a = new args{book_idx, chapter};
    xTaskCreate([](void *p) {
        args *a = (args *)p;
        tts_play_task(nullptr);
        delete a;
        s_tts_task_running = false;
        vTaskDelete(nullptr);
    }, "br_tts", 8192, a, 5, nullptr);
}

// Attend tts_start, télécharge le binaire, le joue sur I2S, en respectant
// pause / abort.
static void tts_play_task(void *arg)
{
    ESP_LOGI(TAG, "TTS play task started");
    s_abort_tts = false;
    s_pause_requested = false;
    s_stop_requested = false;

    // Attendre que le poll ait reçu tts_start (max 90 s pour Piper)
    int waited_ms = 0;
    while (!s_tts_playing && !s_abort_tts && waited_ms < 90000) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waited_ms += 100;
    }
    if (s_abort_tts || !s_tts_playing) {
        ESP_LOGW(TAG, "TTS timeout or aborted before start (%d ms)", waited_ms);
        return;
    }

    ESP_LOGI(TAG, "Downloading TTS audio...");
    char url[256];
    snprintf(url, sizeof(url), "http://%s:%d/tts?session=%s", BR_HTTP_HOST, BR_HTTP_PORT, BR_SESSION);
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = 60000;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        s_tts_playing = false;
        return;
    }
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TTS open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(c);
        s_tts_playing = false;
        return;
    }
    int content_length = esp_http_client_fetch_headers(c);
    if (content_length <= 0) content_length = 500000; // 500KB fallback

    uint8_t *buf = (uint8_t *)malloc(content_length + 4096);
    if (!buf) {
        ESP_LOGE(TAG, "TTS alloc failed (%d)", content_length);
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        s_tts_playing = false;
        return;
    }
    int total = 0, r;
    while (total < content_length + 4096) {
        r = esp_http_client_read(c, (char *)(buf + total), 4096);
        if (r <= 0) break;
        total += r;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    ESP_LOGI(TAG, "TTS downloaded: %d bytes", total);

    if (total <= 0) {
        free(buf);
        s_tts_playing = false;
        return;
    }

    // Lecture I2S — chunk-by-chunk, support pause/abort
    i2s_chan_handle_t tx = bsp_get_i2s_tx_chan();
    if (!tx) {
        ESP_LOGE(TAG, "no I2S tx channel");
        free(buf);
        s_tts_playing = false;
        return;
    }
    esp_err_t en_ret = i2s_channel_enable(tx);
    if (en_ret != ESP_OK && en_ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "i2s_channel_enable: %s", esp_err_to_name(en_ret));
    }

    const int CHUNK = 1024;
    int16_t *stereo = (int16_t *)malloc(CHUNK * 4);
    int16_t *mono = (int16_t *)buf;
    int n_samples = total / 2;
    int off = 0;
    int progress_samples = 0;
    const int total_samples = n_samples;
    int last_page_shown = -1;
    int total_pages_local = s_total_pages;

    while (off < n_samples) {
        if (s_abort_tts || s_stop_requested) {
            ESP_LOGI(TAG, "TTS abort requested at %d/%d samples", off, n_samples);
            break;
        }
        if (s_pause_requested) {
            // Pause : on dort 50 ms et on boucle.
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        int n = n_samples - off;
        if (n > CHUNK) n = CHUNK;
        for (int i = 0; i < n; i++) {
            stereo[i*2]   = mono[off + i];
            stereo[i*2+1] = mono[off + i];
        }
        size_t bw = 0;
        esp_err_t wr = i2s_channel_write(tx, stereo, n * 4, &bw, pdMS_TO_TICKS(200));
        if (wr != ESP_OK) {
            ESP_LOGE(TAG, "i2s write fail: %s", esp_err_to_name(wr));
            break;
        }
        off += n;
        progress_samples = off;

        // Si mode audio+texte : on calcule la page courante proportionnellement
        if (s_mode == BOOK_MODE_AUDIO_TEXT && total_pages_local > 0 && total_samples > 0) {
            int page = (int)(((int64_t)progress_samples * total_pages_local) / total_samples);
            if (page < 0) page = 0;
            if (page >= total_pages_local) page = total_pages_local - 1;
            if (page != last_page_shown) {
                last_page_shown = page;
                // Planifie le rendu de la page (sur le thread LVGL)
                int pg = page;
                lv_async_call([](void *p) {
                    int idx = (int)(intptr_t)p;
                    render_page_text(idx);
                }, (void *)(intptr_t)pg);
            }
        }
    }
    if (stereo) free(stereo);
    free(buf);
    s_tts_playing = false;
    ESP_LOGI(TAG, "TTS play task done");
}

// ===================  UI updates  =======================================

static void update_status(const char *txt)
{
    if (!br_status_label) return;
    char *copy = strdup(txt ? txt : "");
    lv_async_call([](void *p) {
        char *s = (char *)p;
        if (br_status_label) lv_label_set_text(br_status_label, s);
        free(s);
    }, copy);
}

static void update_title(const char *txt)
{
    if (!br_title_label) return;
    char *copy = strdup(txt ? txt : "");
    lv_async_call([](void *p) {
        char *s = (char *)p;
        if (br_title_label) lv_label_set_text(br_title_label, s);
        free(s);
    }, copy);
}

static void update_mode_label(void)
{
    if (!br_mode_label) return;
    lv_async_call([](void *p) {
        if (br_mode_label) {
            lv_label_set_text(br_mode_label, s_mode == BOOK_MODE_AUDIO_TEXT ? "[A+T]" : "[A]");
        }
    }, nullptr);
}

static void show_off(void)
{
    update_status("Appui double pour ouvrir");
    if (br_list_label) {
        lv_async_call([](void *p) {
            if (br_list_label) {
                lv_obj_clear_flag(br_list_label, LV_OBJ_FLAG_HIDDEN);
                lv_label_set_text(br_list_label, "BookReader\n\nAppui double (BP)\npour ouvrir");
            }
            if (br_content_label) lv_obj_add_flag(br_content_label, LV_OBJ_FLAG_HIDDEN);
        }, nullptr);
    }
}

static void show_book_list(void)
{
    if (s_books.empty()) {
        show_off();
        return;
    }
    std::string out = "Livres\n\n";
    char line[160];
    for (int i = 0; i < (int)s_books.size(); i++) {
        const char *marker = (i == s_cur_book) ? "> " : "  ";
        const char *auth = s_books[i].author.empty() ? "?" : s_books[i].author.c_str();
        snprintf(line, sizeof(line), "%s%s\n  %s, %d chap.\n",
                 marker, s_books[i].title.c_str(), auth, s_books[i].chapters);
        out += line;
    }
    out += "\nBP = livre suiv.\nLong = fermer\nDouble = chapitres";
    char *copy = strdup(out.c_str());
    lv_async_call([](void *p) {
        char *s = (char *)p;
        if (br_list_label) {
            lv_obj_clear_flag(br_list_label, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(br_list_label, s);
        }
        if (br_content_label) lv_obj_add_flag(br_content_label, LV_OBJ_FLAG_HIDDEN);
        free(s);
    }, copy);
    snprintf(line, sizeof(line), "Livre %d/%d", s_cur_book + 1, (int)s_books.size());
    update_status(line);
}

static void show_chapter_list(void)
{
    if (s_cur_book < 0 || s_cur_book >= (int)s_books.size()) return;
    const BookEntry &b = s_books[s_cur_book];
    std::string out;
    char line[160];
    snprintf(line, sizeof(line), "%s\n\n", b.title.c_str());
    out += line;
    int max_show = b.chapters;
    if (max_show > 16) max_show = 16;  // limite d'affichage
    for (int i = 0; i < max_show; i++) {
        const char *marker = (i == s_cur_chapter) ? "> " : "  ";
        snprintf(line, sizeof(line), "%sChapitre %d\n", marker, i + 1);
        out += line;
    }
    if (b.chapters > max_show) {
        char tmp[64];
        snprintf(tmp, sizeof(tmp), "... +%d autres\n", b.chapters - max_show);
        out += tmp;
    }
    out += "\nBP = chapitre suiv.\nLong = retour livres\nDouble = ouvrir chapitre";
    char *copy = strdup(out.c_str());
    lv_async_call([](void *p) {
        char *s = (char *)p;
        if (br_list_label) {
            lv_obj_clear_flag(br_list_label, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(br_list_label, s);
        }
        if (br_content_label) lv_obj_add_flag(br_content_label, LV_OBJ_FLAG_HIDDEN);
        free(s);
    }, copy);
    snprintf(line, sizeof(line), "%s — %d/%d", b.title.c_str(), s_cur_chapter + 1, b.chapters);
    update_status(line);
}

// 466x466, font 14, largeur utile ~400px.
// ~26 chars / ligne, ~22 lignes / page -> ~570 chars / page (on vise 600).
static int compute_total_pages(const char *txt)
{
    if (!txt) return 0;
    const int PAGE = 600;
    int len = (int)strlen(txt);
    return (len + PAGE - 1) / PAGE;
}

// Args passed to the lv_async_call lambda in render_page_text().
// Must be a file-scope type because C++ does not allow declaring a
// struct in a new-type-id (e.g. `new struct Foo{...}` is ill-formed).
struct render_page_args_t {
    char *s;
    int  idx;
    int  total;
};

static void render_page_text(int page_index)
{
    if (s_chapter_text.empty() || !br_content_label) return;
    int total = (int)s_chapter_text.size();
    const int PAGE = 600;
    int start = page_index * PAGE;
    if (start >= total) return;
    int len = total - start;
    if (len > PAGE) len = PAGE;
    std::string page = s_chapter_text.substr(start, len);
    char *copy = strdup(page.c_str());
    int pi = page_index;
    int tp = s_total_pages;
    auto *args = new render_page_args_t{copy, pi, tp};
    lv_async_call([](void *p) {
        auto *a = static_cast<render_page_args_t *>(p);
        if (br_content_label) {
            lv_label_set_text(br_content_label, a->s);
            lv_obj_scroll_to_y(br_content_label, 0, LV_ANIM_OFF);
        }
        char stat[64];
        snprintf(stat, sizeof(stat), "Page %d/%d", a->idx + 1, a->total);
        update_status(stat);
        free(a->s);
        delete a;
    }, args);
}

static void show_ready(void)
{
    char buf[160];
    if (!s_chapter_title.empty()) {
        snprintf(buf, sizeof(buf), "Pret: %s", s_chapter_title.c_str());
    } else {
        snprintf(buf, sizeof(buf), "Pret");
    }
    update_title(buf);
    snprintf(buf, sizeof(buf), "%d chars — BP = lecture", (int)s_chapter_text.size());
    update_status(buf);

    // En mode audio+texte : on affiche la 1ère page
    if (s_mode == BOOK_MODE_AUDIO_TEXT) {
        s_total_pages = compute_total_pages(s_chapter_text.c_str());
        lv_async_call([](void *p) {
            if (br_list_label) lv_obj_add_flag(br_list_label, LV_OBJ_FLAG_HIDDEN);
            if (br_content_label) {
                lv_obj_clear_flag(br_content_label, LV_OBJ_FLAG_HIDDEN);
                lv_label_set_text(br_content_label, "");
                lv_obj_scroll_to_y(br_content_label, 0, LV_ANIM_OFF);
            }
        }, nullptr);
        render_page_text(0);
    } else {
        // Mode audio seul : message d'attente
        lv_async_call([](void *p) {
            if (br_content_label) lv_obj_add_flag(br_content_label, LV_OBJ_FLAG_HIDDEN);
            if (br_list_label) {
                lv_obj_clear_flag(br_list_label, LV_OBJ_FLAG_HIDDEN);
                lv_label_set_text(br_list_label, "Pret\n\nBP = lecture\nDouble = mode\nLong = retour");
            }
        }, nullptr);
    }
}

static void show_reading(void)
{
    char buf[160];
    if (!s_chapter_title.empty()) {
        snprintf(buf, sizeof(buf), "Lecture: %s", s_chapter_title.c_str());
    } else {
        snprintf(buf, sizeof(buf), "Lecture");
    }
    update_title(buf);
    update_status("Lecture en cours...");
}

static void show_paused(void)
{
    update_title("Pause");
    update_status("BP = reprise");
}

// ===================  Global C API  =====================================

void book_reader_set_active(bool active)
{
    s_button_active = active;
    if (active) {
        s_pause_requested = false;
    }
    ESP_LOGI(TAG, "active=%d", (int)active);
}

bool book_reader_is_active(void)
{
    return s_button_active && s_app_running;
}

// Pour le moment, le main.cpp n'a pas besoin d'appeler cette fonction —
// le brookesia core lance l'app via sendAppEvent avec l'app_id.
// Cette fonction reste pour une éventuelle ouverture directe (debug, …).
void book_reader_open_from_button(void)
{
    if (!s_app_running) return;
    if (s_state == BOOK_STATE_OFF) {
        s_state = BOOK_STATE_BOOK_LIST;
        show_book_list();
    }
}

void book_reader_button_press(void)
{
    if (!book_reader_is_active()) return;
    ESP_LOGI(TAG, "press in state %d", (int)s_state);
    switch (s_state) {
    case BOOK_STATE_OFF:
        // Devrait pas arriver — le button task n'est pas censé router
        // vers nous si on est OFF. Au cas où, on ne fait rien.
        break;
    case BOOK_STATE_BOOK_LIST:
        s_cur_book++;
        if (s_cur_book >= (int)s_books.size()) {
            // Au-delà du dernier livre : wrap au 1er.
            s_cur_book = 0;
        }
        show_book_list();
        break;
    case BOOK_STATE_CHAPTER_LIST: {
        if (s_cur_book < 0 || s_cur_book >= (int)s_books.size()) return;
        const BookEntry &b = s_books[s_cur_book];
        s_cur_chapter++;
        if (s_cur_chapter >= b.chapters) {
            s_cur_chapter = 0;  // wrap
        }
        show_chapter_list();
        break;
    }
    case BOOK_STATE_READY:
        // Lance la lecture
        s_state = BOOK_STATE_READING;
        show_reading();
        s_pause_requested = false;
        s_abort_tts = false;
        request_chapter_tts(s_cur_book, s_cur_chapter);
        launch_tts(s_cur_book, s_cur_chapter);
        break;
    case BOOK_STATE_READING:
        s_pause_requested = true;
        s_state = BOOK_STATE_PAUSED;
        show_paused();
        break;
    case BOOK_STATE_PAUSED:
        s_pause_requested = false;
        s_state = BOOK_STATE_READING;
        show_reading();
        break;
    default:
        break;
    }
}

void book_reader_button_cancel(void)
{
    if (!book_reader_is_active()) return;
    ESP_LOGI(TAG, "cancel in state %d", (int)s_state);
    switch (s_state) {
    case BOOK_STATE_READING:
    case BOOK_STATE_PAUSED:
        book_reader_stop_tts();
        s_state = BOOK_STATE_CHAPTER_LIST;
        show_chapter_list();
        break;
    case BOOK_STATE_READY:
        book_reader_stop_tts();
        s_state = BOOK_STATE_CHAPTER_LIST;
        show_chapter_list();
        break;
    case BOOK_STATE_CHAPTER_LIST:
        s_state = BOOK_STATE_BOOK_LIST;
        show_book_list();
        break;
    case BOOK_STATE_BOOK_LIST:
    case BOOK_STATE_OFF:
    default:
        // Ferme l'app
        book_reader_stop_tts();
        book_reader_set_active(false);
        s_app_running = false;
        s_state = BOOK_STATE_OFF;
        // Le core va gérer la fermeture (notifyCoreClosed sur task LVGL).
        // `notifyCoreClosed()` est `protected` dans la base class, et
        // `back()` est `protected` sur BookReader : on passe par le wrapper
        // public `requestClose()` qui appelle `notifyCoreClosed()` en interne.
        lv_async_call([](void *p) {
            using esp_brookesia::apps::BookReader;
            BookReader *br = BookReader::requestInstance();
            if (br) br->requestClose();
        }, nullptr);
        break;
    }
}

void book_reader_button_double(void)
{
    if (!book_reader_is_active()) return;
    ESP_LOGI(TAG, "double in state %d", (int)s_state);
    switch (s_state) {
    case BOOK_STATE_BOOK_LIST:
        // Ouvre la sélection de chapitres pour le livre en cours
        s_cur_chapter = 0;
        s_state = BOOK_STATE_CHAPTER_LIST;
        show_chapter_list();
        break;
    case BOOK_STATE_CHAPTER_LIST:
        // Ouvre directement le 1er chapitre
        s_cur_chapter = 0;
        request_chapter_text(s_cur_book, s_cur_chapter);
        break;
    case BOOK_STATE_READY:
    case BOOK_STATE_READING:
    case BOOK_STATE_PAUSED:
        book_reader_toggle_mode();
        break;
    case BOOK_STATE_OFF:
    default:
        break;
    }
}

static void book_reader_toggle_mode(void)
{
    if (s_mode == BOOK_MODE_AUDIO_TEXT) {
        s_mode = BOOK_MODE_AUDIO;
    } else {
        s_mode = BOOK_MODE_AUDIO_TEXT;
    }
    update_mode_label();
    ESP_LOGI(TAG, "mode -> %s", s_mode == BOOK_MODE_AUDIO_TEXT ? "AUDIO_TEXT" : "AUDIO");

    if (s_state == BOOK_STATE_READY || s_state == BOOK_STATE_PAUSED) {
        if (s_mode == BOOK_MODE_AUDIO_TEXT) {
            s_total_pages = compute_total_pages(s_chapter_text.c_str());
            lv_async_call([](void *p) {
                if (br_list_label) lv_obj_add_flag(br_list_label, LV_OBJ_FLAG_HIDDEN);
                if (br_content_label) lv_obj_clear_flag(br_content_label, LV_OBJ_FLAG_HIDDEN);
            }, nullptr);
            render_page_text(0);
        } else {
            lv_async_call([](void *p) {
                if (br_content_label) lv_obj_add_flag(br_content_label, LV_OBJ_FLAG_HIDDEN);
                if (br_list_label) lv_obj_clear_flag(br_list_label, LV_OBJ_FLAG_HIDDEN);
            }, nullptr);
            show_ready();  // va re-afficher le bon variant
        }
    }
}

static void book_reader_stop_tts(void)
{
    s_stop_requested = true;
    s_pause_requested = false;
    s_abort_tts = true;
    s_tts_playing = false;
    // Le flush DMA n'est pas strictement nécessaire : l'abort coupe la
    // boucle d'écriture immédiatement. On pourrait écrire un court silence
    // pour vider le buffer, mais ça ajoute de la latence.
    ESP_LOGI(TAG, "TTS stop requested");
}

// ===================  (Auto-registration moved to namespace block above)  ================
