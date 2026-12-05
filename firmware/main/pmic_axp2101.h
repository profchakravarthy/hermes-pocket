#pragma once

#include "esp_err.h"
#include "app_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize AXP2101 PMIC on the shared Waveshare BSP I2C bus (0x34).
 */
esp_err_t pmic_axp2101_init(void);

/**
 * @brief Read current battery percentage, voltage, and charging state from AXP2101.
 */
esp_err_t pmic_axp2101_read_battery(hermes_battery_info_t *info);

#ifdef __cplusplus
}
#endif
