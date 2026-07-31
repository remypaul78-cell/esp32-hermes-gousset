#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize AXP2101 PMU for power management
 * 
 * Sets up I2C communication with the PMU, configures battery charging,
 * enables power key detection, and sets up interrupt handling.
 * 
 * @return ESP_OK on success
 */
esp_err_t enseigne2_power_init(void);

/**
 * @brief Get battery percentage (0-100)
 * 
 * @return Battery percentage, or -1 if PMU not initialized
 */
int enseigne2_power_get_battery_pct(void);

/**
 * @brief Check if USB power is connected
 * 
 * @return true if VBUS is present
 */
bool enseigne2_power_is_usb_connected(void);

/**
 * @brief Check if battery is charging
 * 
 * @return true if charging
 */
bool enseigne2_power_is_charging(void);

/**
 * @brief Power off the device via PMU
 * 
 * Sends shutdown command to AXP2101.
 * 
 * @return ESP_OK on success
 */
esp_err_t enseigne2_power_shutdown(void);

/**
 * @brief Get the power key press type from last interrupt
 * 
 * @return 0=none, 1=short press, 2=long press
 */
int enseigne2_power_get_key_event(void);

#ifdef __cplusplus
}
#endif
