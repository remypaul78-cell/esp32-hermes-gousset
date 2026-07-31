#include <stdio.h>
#include <cstring>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_err.h"
#include "sdkconfig.h"

#define XPOWERS_CHIP_AXP2101
#include "XPowersLib.h"
#include "bsp/esp32_s3_touch_amoled_1_75c.h"

#include "enseigne2_power.h"

static const char *TAG = "ENSEIGNE2_PWR";

// PMU I2C address
#define PMU_I2C_ADDR        AXP2101_SLAVE_ADDRESS  // 0x34
#define PMU_I2C_TIMEOUT_MS  1000

static i2c_master_dev_handle_t pmu_dev = NULL;
static XPowersPMU PMU;
static bool pmu_initialized = false;

// Power key event queue
static QueueHandle_t pkey_evt_queue = NULL;
static volatile int last_pkey_event = 0;

// PMU register read/write callbacks for XPowersLib
static int pmu_read_cb(uint8_t devAddr, uint8_t regAddr, uint8_t *data, uint8_t len)
{
    esp_err_t ret = i2c_master_transmit_receive(pmu_dev, &regAddr, 1, data, len, PMU_I2C_TIMEOUT_MS);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PMU read failed: reg=0x%02x err=%d", regAddr, ret);
        return -1;
    }
    return 0;
}

static int pmu_write_cb(uint8_t devAddr, uint8_t regAddr, uint8_t *data, uint8_t len)
{
    uint8_t *buffer = (uint8_t *)malloc(len + 1);
    if (!buffer) return -1;
    buffer[0] = regAddr;
    memcpy(&buffer[1], data, len);
    esp_err_t ret = i2c_master_transmit(pmu_dev, buffer, len + 1, PMU_I2C_TIMEOUT_MS);
    free(buffer);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PMU write failed: reg=0x%02x err=%d", regAddr, ret);
        return -1;
    }
    return 0;
}

// PMU polling task - reads status periodically
static void pmu_poll_task(void *args)
{
    while (1) {
        if (!pmu_initialized) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        // Read IRQ status
        uint32_t irq_status = PMU.getIrqStatus();
        
        if (irq_status & XPOWERS_AXP2101_PKEY_SHORT_IRQ) {
            ESP_LOGI(TAG, "PKEY short press");
            last_pkey_event = 1;
            if (pkey_evt_queue) {
                int evt = 1;
                xQueueSend(pkey_evt_queue, &evt, 0);
            }
        }
        if (irq_status & XPOWERS_AXP2101_PKEY_LONG_IRQ) {
            ESP_LOGI(TAG, "PKEY long press");
            last_pkey_event = 2;
            if (pkey_evt_queue) {
                int evt = 2;
                xQueueSend(pkey_evt_queue, &evt, 0);
            }
        }
        if (irq_status & XPOWERS_AXP2101_BAT_INSERT_IRQ) {
            ESP_LOGI(TAG, "Battery inserted");
        }
        if (irq_status & XPOWERS_AXP2101_BAT_REMOVE_IRQ) {
            ESP_LOGI(TAG, "Battery removed");
        }
        if (irq_status & XPOWERS_AXP2101_VBUS_INSERT_IRQ) {
            ESP_LOGI(TAG, "USB connected");
        }
        if (irq_status & XPOWERS_AXP2101_VBUS_REMOVE_IRQ) {
            ESP_LOGI(TAG, "USB disconnected");
        }

        PMU.clearIrqStatus();
        
        // Log battery status every 10 seconds
        static int log_counter = 0;
        if (++log_counter >= 10) {
            log_counter = 0;
            ESP_LOGI(TAG, "Batt: %d%% %dmV | Charging:%s USB:%s",
                     PMU.getBatteryPercent(),
                     PMU.getBattVoltage(),
                     PMU.isCharging() ? "Y" : "N",
                     PMU.isVbusIn() ? "Y" : "N");
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

esp_err_t enseigne2_power_init(void)
{
    esp_rom_printf("\n=== enseigne2_power_init() CALLED ===\n");

    if (pmu_initialized) {
        return ESP_OK;
    }

    // Create power key event queue
    pkey_evt_queue = xQueueCreate(5, sizeof(int));

    // Get the BSP I2C bus (already initialized by bsp_display_start)
    i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_handle();

    // Add PMU device to the existing I2C bus
    i2c_device_config_t dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PMU_I2C_ADDR,
        .scl_speed_hz = 400000,
        .scl_wait_us = 0,
        .flags = {
            .disable_ack_check = 0,
        },
    };
    esp_err_t ret = i2c_master_bus_add_device(i2c_bus, &dev_config, &pmu_dev);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add PMU device to I2C bus: %d", ret);
        return ret;
    }
    ESP_LOGI(TAG, "PMU device added to BSP I2C bus (GPIO14/15)");

    // Initialize XPowersLib
    if (!PMU.begin(PMU_I2C_ADDR, pmu_read_cb, pmu_write_cb)) {
        ESP_LOGE(TAG, "PMU AXP2101 init FAILED!");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "PMU AXP2101 initialized");

    // Disable TS pin (no battery temp sensor on this board)
    PMU.disableTSPinMeasure();

    // Enable measurements
    PMU.enableVbusVoltageMeasure();
    PMU.enableBattVoltageMeasure();
    PMU.enableSystemVoltageMeasure();
    PMU.enableTemperatureMeasure();

    // Configure charging
    PMU.setPrechargeCurr(XPOWERS_AXP2101_PRECHARGE_50MA);
    PMU.setChargerConstantCurr(XPOWERS_AXP2101_CHG_CUR_400MA);
    PMU.setChargerTerminationCurr(XPOWERS_AXP2101_CHG_ITERM_25MA);
    PMU.setChargeTargetVoltage(XPOWERS_AXP2101_CHG_VOL_4V2);

    // Enable charger (keeps BATFET on when VBUS removed)
    PMU.enableCellbatteryCharge();

    // Enable power rails (DCDC, ALDO, BLDO, DLDO, CPUSLDO)
    PMU.enableDC1();
    PMU.enableDC2();
    PMU.enableDC3();
    PMU.enableDC4();
    PMU.enableDC5();
    PMU.enableALDO1();
    PMU.enableALDO2();
    PMU.enableALDO3();
    PMU.enableALDO4();
    PMU.enableBLDO1();
    PMU.enableBLDO2();
    PMU.enableDLDO1();
    PMU.enableDLDO2();
    PMU.enableCPUSLDO();

    // Enable power key interrupts
    PMU.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    PMU.clearIrqStatus();
    PMU.enableIRQ(
        XPOWERS_AXP2101_BAT_INSERT_IRQ | XPOWERS_AXP2101_BAT_REMOVE_IRQ |
        XPOWERS_AXP2101_VBUS_INSERT_IRQ | XPOWERS_AXP2101_VBUS_REMOVE_IRQ |
        XPOWERS_AXP2101_PKEY_SHORT_IRQ | XPOWERS_AXP2101_PKEY_LONG_IRQ |
        XPOWERS_AXP2101_BAT_CHG_DONE_IRQ | XPOWERS_AXP2101_BAT_CHG_START_IRQ
    );

    // Log initial status
    ESP_LOGI(TAG, "Batt: %d%% (%dmV) | USB:%s Charging:%s", 
             PMU.getBatteryPercent(), PMU.getBattVoltage(),
             PMU.isVbusIn() ? "Y" : "N",
             PMU.isCharging() ? "Y" : "N");

    // Start polling task
    xTaskCreate(pmu_poll_task, "pmu_poll", 4096, NULL, 5, NULL);

    pmu_initialized = true;
    return ESP_OK;
}

int enseigne2_power_get_battery_pct(void)
{
    if (!pmu_initialized) return -1;
    return PMU.getBatteryPercent();
}

bool enseigne2_power_is_usb_connected(void)
{
    if (!pmu_initialized) return false;
    return PMU.isVbusIn();
}

bool enseigne2_power_is_charging(void)
{
    if (!pmu_initialized) return false;
    return PMU.isCharging();
}

esp_err_t enseigne2_power_shutdown(void)
{
    if (!pmu_initialized) return ESP_ERR_INVALID_STATE;
    ESP_LOGI(TAG, "Shutting down...");
    PMU.shutdown();
    return ESP_OK;
}

int enseigne2_power_get_key_event(void)
{
    int evt = last_pkey_event;
    last_pkey_event = 0;
    return evt;
}
