// ota_update.c — OTA firmware update over WiFi for the Gousset (enseigne 2)
// ESP32 downloads new firmware from VPS server and flashes itself.
// Check on boot + every 5 minutes.
// Server: esp32-ws-relay-http.py port 18791 endpoints /firmware + /firmware/version

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_http_client.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "OTA_GOUSSET";

#define OTA_BUF_SIZE 4096
#define FW_VERSION   "1.0.1"
#define OTA_SERVER_HOST "49.13.237.85"
#define OTA_SERVER_PORT 18791
#define OTA_CHECK_INTERVAL_MS (5 * 60 * 1000)

static char s_partition_label[16] = {0};

// ── Get the partition we're running from ──
const char *ota_get_partition_label(void) {
    const esp_partition_t *part = esp_ota_get_running_partition();
    if (part) {
        size_t label_len = strlen(part->label);
        if (label_len >= sizeof(s_partition_label)) label_len = sizeof(s_partition_label) - 1;
        memcpy(s_partition_label, part->label, label_len);
        s_partition_label[label_len] = '\0';
    }
    return s_partition_label;
}

// ── Get current firmware version ──
const char *ota_get_version(void) {
    return FW_VERSION;
}

// ── Check server for new firmware version ──
static bool ota_check_version(char *out_version, size_t out_len) {
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%d/firmware/version",
             OTA_SERVER_HOST, OTA_SERVER_PORT);

    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = 10000,
        .transport_type = HTTP_TRANSPORT_OVER_TCP,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return false;

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Version check: open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }

    esp_http_client_fetch_headers(client);
    char *buf = malloc(512);
    if (!buf) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    int read = esp_http_client_read(client, buf, 511);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (read <= 0) {
        ESP_LOGW(TAG, "Version check: no data");
        free(buf);
        return false;
    }
    buf[read] = '\0';

    // Parse: {"version":"1.0.0","size":123456}
    char *p = strstr(buf, "\"version\"");
    if (!p) { free(buf); return false; }
    p = strchr(p + 9, '"');
    if (!p) { free(buf); return false; }
    p++;
    char *end = strchr(p, '"');
    if (!end) { free(buf); return false; }
    size_t vlen = end - p;
    if (vlen >= out_len) vlen = out_len - 1;
    memcpy(out_version, p, vlen);
    out_version[vlen] = '\0';

    free(buf);

    if (strcmp(out_version, FW_VERSION) == 0) {
        ESP_LOGI(TAG, "Firmware up to date (v%s)", FW_VERSION);
        return false;
    }

    ESP_LOGI(TAG, "Update available: v%s -> v%s", FW_VERSION, out_version);
    return true;
}

// ── Download firmware binary and flash to inactive OTA partition ──
static bool ota_download_and_flash(void) {
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%d/firmware",
             OTA_SERVER_HOST, OTA_SERVER_PORT);

    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = 300000,  // 5 min timeout for 4MB firmware
        .transport_type = HTTP_TRANSPORT_OVER_TCP,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "HTTP client init failed");
        return false;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }

    int content_len = esp_http_client_fetch_headers(client);
    ESP_LOGI(TAG, "Firmware binary size: %d bytes", content_len);
    if (content_len <= 0 || content_len > 0x3F0000) {  // max ~4MB (ota partition size)
        ESP_LOGE(TAG, "Invalid firmware size: %d", content_len);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        ESP_LOGE(TAG, "No OTA partition available");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }
    ESP_LOGI(TAG, "Writing to partition %s at offset 0x%lx",
             update_part->label, (unsigned long)update_part->address);

    esp_ota_handle_t ota_handle = 0;
    err = esp_ota_begin(update_part, OTA_SIZE_UNKNOWN, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    uint8_t *buf = malloc(OTA_BUF_SIZE);
    if (!buf) {
        esp_ota_abort(ota_handle);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return false;
    }

    int total_read = 0;
    bool success = true;

    while (1) {
        int read_len = esp_http_client_read(client, (char *)buf, OTA_BUF_SIZE);
        if (read_len < 0) {
            ESP_LOGE(TAG, "HTTP read error");
            success = false;
            break;
        }
        if (read_len == 0) break;

        err = esp_ota_write(ota_handle, buf, read_len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            success = false;
            break;
        }
        total_read += read_len;

        if (total_read % (64 * 1024) < OTA_BUF_SIZE) {
            ESP_LOGI(TAG, "OTA progress: %d / %d bytes (%d%%)",
                     total_read, content_len,
                     content_len > 0 ? (total_read * 100 / content_len) : 0);
        }
    }

    free(buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (!success || total_read == 0) {
        ESP_LOGE(TAG, "OTA download failed, read %d bytes", total_read);
        esp_ota_abort(ota_handle);
        return false;
    }

    ESP_LOGI(TAG, "Download complete: %d bytes", total_read);

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        return false;
    }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "OTA success! New boot partition: %s", update_part->label);
    return true;
}

// ── Check for update and apply if available ──
static bool s_wifi_connected_flag = false;

void ota_set_wifi_connected(bool connected) {
    s_wifi_connected_flag = connected;
}

bool ota_check_and_update(void) {
    if (!s_wifi_connected_flag) {
        ESP_LOGD(TAG, "WiFi not connected, skipping OTA check");
        return false;
    }

    char new_version[32] = {0};
    if (!ota_check_version(new_version, sizeof(new_version))) {
        return false;
    }

    ESP_LOGI(TAG, "Starting OTA update to v%s...", new_version);

    if (ota_download_and_flash()) {
        ESP_LOGI(TAG, "OTA update complete! Rebooting in 3s...");
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
        return true;
    }

    ESP_LOGE(TAG, "OTA update failed, staying on current firmware");
    return false;
}

// ── OTA task ──
static void ota_task(void *arg) {
    // Wait 30s after boot before first check
    vTaskDelay(pdMS_TO_TICKS(30000));

    ota_check_and_update();

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(OTA_CHECK_INTERVAL_MS));
        ota_check_and_update();
    }
}

// ── Start OTA task ──
void ota_start(void) {
    const char *label = ota_get_partition_label();
    ESP_LOGI(TAG, "Running from partition %s, firmware v%s", label, FW_VERSION);
    xTaskCreate(ota_task, "ota_gousset", 16384, NULL, 3, NULL);
}