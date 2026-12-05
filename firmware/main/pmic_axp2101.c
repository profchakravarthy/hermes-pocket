#include "pmic_axp2101.h"

#include <string.h>
#include "esp_log.h"
#include "driver/i2c_master.h"
#include "bsp/esp32_s3_touch_amoled_1_75.h"

static const char *TAG = "axp2101";

/* X-Powers AXP2101 7-bit I2C address & register map */
#define AXP2101_I2C_ADDR            0x34
#define AXP2101_REG_STATUS1         0x00
#define AXP2101_REG_STATUS2         0x01
#define AXP2101_REG_CHIP_ID         0x03
#define AXP2101_REG_CHARGE_GAUGE    0x18
#define AXP2101_REG_ADC_CH_EN0      0x30
#define AXP2101_REG_VBAT_H          0x34
#define AXP2101_REG_VBAT_L          0x35
#define AXP2101_REG_BAT_PERCENT     0xA4

static i2c_master_dev_handle_t s_axp_dev = NULL;
static bool s_axp_present = false;

static esp_err_t axp_read_reg(uint8_t reg, uint8_t *val)
{
    if (!s_axp_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_axp_dev, &reg, 1, val, 1, 50);
}

static esp_err_t axp_write_reg(uint8_t reg, uint8_t val)
{
    if (!s_axp_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_axp_dev, buf, sizeof(buf), 50);
}

esp_err_t pmic_axp2101_init(void)
{
    if (s_axp_dev != NULL) {
        return s_axp_present ? ESP_OK : ESP_ERR_NOT_FOUND;
    }

    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus) {
        ESP_LOGE(TAG, "Failed to obtain BSP I2C bus handle");
        return ESP_FAIL;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = AXP2101_I2C_ADDR,
        .scl_speed_hz    = CONFIG_BSP_I2C_CLK_SPEED_HZ,
    };

    esp_err_t err = i2c_master_bus_add_device(bus, &dev_cfg, &s_axp_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add AXP2101 device to I2C bus: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t chip_id = 0;
    err = axp_read_reg(AXP2101_REG_CHIP_ID, &chip_id);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AXP2101 not responding at 0x%02X (%s)", AXP2101_I2C_ADDR, esp_err_to_name(err));
        s_axp_present = false;
        return err;
    }

    s_axp_present = true;
    ESP_LOGI(TAG, "AXP2101 detected (chip_id=0x%02X)", chip_id);

    /* Ensure battery voltage ADC channel (bit 0) is enabled */
    uint8_t adc_en = 0;
    if (axp_read_reg(AXP2101_REG_ADC_CH_EN0, &adc_en) == ESP_OK) {
        if ((adc_en & 0x01) == 0) {
            axp_write_reg(AXP2101_REG_ADC_CH_EN0, adc_en | 0x01);
        }
    }

    /* Ensure E-Gauge fuel gauge (bit 3) and battery detection (bit 0) are enabled */
    uint8_t gauge_ctrl = 0;
    if (axp_read_reg(AXP2101_REG_CHARGE_GAUGE, &gauge_ctrl) == ESP_OK) {
        uint8_t desired = gauge_ctrl | (1U << 3) | (1U << 0);
        if (desired != gauge_ctrl) {
            axp_write_reg(AXP2101_REG_CHARGE_GAUGE, desired);
        }
    }

    return ESP_OK;
}

esp_err_t pmic_axp2101_read_battery(hermes_battery_info_t *info)
{
    if (!info) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(info, 0, sizeof(*info));
    info->percent = -1;

    if (!s_axp_present) {
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t st1 = 0, st2 = 0, soc = 0, vbat_h = 0, vbat_l = 0;
    esp_err_t err = axp_read_reg(AXP2101_REG_STATUS1, &st1);
    if (err != ESP_OK) {
        return err;
    }
    axp_read_reg(AXP2101_REG_STATUS2, &st2);
    axp_read_reg(AXP2101_REG_BAT_PERCENT, &soc);
    axp_read_reg(AXP2101_REG_VBAT_H, &vbat_h);
    axp_read_reg(AXP2101_REG_VBAT_L, &vbat_l);

    info->vbus_present    = (st1 & (1U << 5)) != 0;
    info->battery_present = (st1 & (1U << 3)) != 0;
    /* STATUS2 bits [6:5]: 01 = charging, 10 = discharging, 00 = standby */
    info->charging        = ((st2 >> 5) & 0x03) == 0x01;
    info->voltage_mv      = (int)(((uint16_t)(vbat_h & 0x3F) << 8) | vbat_l);

    if (info->battery_present && soc <= 100) {
        info->percent = (int)soc;
    } else if (info->voltage_mv >= 3000 && info->voltage_mv <= 4350) {
        /* Fallback linear estimate if fuel gauge has not calibrated yet */
        int est = (info->voltage_mv - 3300) * 100 / (4200 - 3300);
        if (est < 0) est = 0;
        if (est > 100) est = 100;
        info->percent = est;
    }

    return ESP_OK;
}
