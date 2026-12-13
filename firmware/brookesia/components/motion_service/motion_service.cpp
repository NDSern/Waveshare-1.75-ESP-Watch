/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "motion_service.hpp"

#include "qmi8658.h"

#include <cmath>

#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace brookesia::motion_service {

namespace {

constexpr char TAG[] = "motion_service";

qmi8658_dev_t s_imu = {};
bool s_ready = false;
bool s_wom_armed = false;
int s_wom_baseline_level = 1;
bool s_wom_gpio_ready = false;

// QMI8658 registers the vendor header does not name.
constexpr uint8_t REG_CAL1_L = 0x0B;
constexpr uint8_t REG_CAL1_H = 0x0C;
constexpr uint8_t REG_CTRL9 = 0x0A;
constexpr uint8_t REG_STATUSINT = 0x2D;
constexpr uint8_t CTRL9_CMD_ACK = 0x00;
constexpr uint8_t CTRL9_CMD_WRITE_WOM_SETTING = 0x08;
constexpr uint8_t CTRL1_INT2_ENABLE = 0x10;
constexpr uint8_t STATUS1_WOM = 0x04;
// QMI_INT2 is wired straight to the S3 (HARDWARE_REFERENCE.md).
constexpr gpio_num_t IMU_INT2_GPIO = GPIO_NUM_21;

float accel_divisor(uint8_t ctrl2)
{
    switch ((ctrl2 >> 4) & 0x03) {
    case QMI8658_ACCEL_RANGE_2G:
        return 16384.0F;
    case QMI8658_ACCEL_RANGE_4G:
        return 8192.0F;
    case QMI8658_ACCEL_RANGE_8G:
        return 4096.0F;
    case QMI8658_ACCEL_RANGE_16G:
        return 2048.0F;
    default:
        return 4096.0F;  // 8 G default, matching qmi8658_init()
    }
}

float gyro_divisor(uint8_t ctrl3)
{
    switch ((ctrl3 >> 4) & 0x07) {
    case QMI8658_GYRO_RANGE_16DPS:
        return 2048.0F;
    case QMI8658_GYRO_RANGE_32DPS:
        return 1024.0F;
    case QMI8658_GYRO_RANGE_64DPS:
        return 512.0F;
    case QMI8658_GYRO_RANGE_128DPS:
        return 256.0F;
    case QMI8658_GYRO_RANGE_256DPS:
        return 128.0F;
    case QMI8658_GYRO_RANGE_512DPS:
        return 64.0F;
    case QMI8658_GYRO_RANGE_1024DPS:
        return 32.0F;
    case QMI8658_GYRO_RANGE_2048DPS:
        return 16.0F;
    default:
        return 64.0F;  // 512 dps default, matching qmi8658_init()
    }
}

int16_t le16(const uint8_t *p)
{
    return static_cast<int16_t>((p[1] << 8) | p[0]);
}

// CTRL9 handshake: write the command, wait for CmdDone, acknowledge, wait for
// CmdDone to clear. The part answers within a millisecond or two.
esp_err_t ctrl9_command(uint8_t cmd)
{
    esp_err_t err = qmi8658_write_register(&s_imu, REG_CTRL9, cmd);
    if (err != ESP_OK) {
        return err;
    }
    uint8_t status = 0;
    int tries = 0;
    for (; tries < 20; ++tries) {
        err = qmi8658_read_register(&s_imu, REG_STATUSINT, &status, 1);
        if (err == ESP_OK && (status & 0x80) != 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1) > 0 ? pdMS_TO_TICKS(1) : 1);
    }
    if (tries == 20) {
        return ESP_ERR_TIMEOUT;
    }
    err = qmi8658_write_register(&s_imu, REG_CTRL9, CTRL9_CMD_ACK);
    if (err != ESP_OK) {
        return err;
    }
    for (tries = 0; tries < 20; ++tries) {
        err = qmi8658_read_register(&s_imu, REG_STATUSINT, &status, 1);
        if (err == ESP_OK && (status & 0x80) == 0) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(1) > 0 ? pdMS_TO_TICKS(1) : 1);
    }
    return ESP_ERR_TIMEOUT;
}

}  // namespace

esp_err_t start(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == nullptr) {
        ESP_LOGW(TAG, "Board I2C bus unavailable");
        return ESP_ERR_INVALID_STATE;
    }

    const esp_err_t init_err = qmi8658_init(&s_imu, bus, QMI8658_ADDRESS_HIGH);
    if (init_err != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 unavailable: %s", esp_err_to_name(init_err));
        return init_err;
    }
    s_ready = true;

    const esp_err_t idle_err = configure_idle();
    if (idle_err != ESP_OK) {
        ESP_LOGW(TAG, "Idle profile failed: %s", esp_err_to_name(idle_err));
    }

    ESP_LOGI(TAG, "QMI8658 ready (shared, idle profile)");
    return ESP_OK;
}

bool available(void)
{
    return s_ready;
}

void *imu_device(void)
{
    return s_ready ? &s_imu : nullptr;
}
esp_err_t configure_idle(void)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_wom_armed) {
        (void)disarm_wake_on_motion();
    }

    // 2 G / 62.5 Hz keeps the wrist-shake signal well inside range at the
    // lowest useful rate.
    esp_err_t err = qmi8658_set_accel_range(&s_imu, QMI8658_ACCEL_RANGE_2G);
    if (err == ESP_OK) {
        err = qmi8658_set_accel_odr(&s_imu, QMI8658_ACCEL_ODR_62_5HZ);
    }
    // Keep the gyro block enabled: on this part CTRL7 = 0x01 (accelerometer
    // only) stops the output registers from updating (STATUS0 stays 0x00 and
    // the raw bytes freeze). 0x03 streams normally.
    if (err == ESP_OK) {
        err = qmi8658_enable_sensors(&s_imu, QMI8658_ENABLE_ACCEL | QMI8658_ENABLE_GYRO);
    }
    // Leave CTRL5 (accelerometer low-pass) alone: Gravitysphere sets 0x03, and
    // writing 0x00 here stops the output registers from updating on this part.

    qmi8658_set_accel_unit_mg(&s_imu, true);
    return err;
}

esp_err_t read_accel_g(float *x, float *y, float *z)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    // Read the range field live instead of trusting the driver's cached
    // divisor: another owner (Gravitysphere runs at 8 G) may have changed the
    // range after our own configuration.
    uint8_t ctrl2 = 0;
    esp_err_t err = qmi8658_read_register(&s_imu, QMI8658_CTRL2, &ctrl2, 1);
    if (err != ESP_OK) {
        return err;
    }
    const float divisor = accel_divisor(ctrl2);

    uint8_t raw[6] = {};
    err = qmi8658_read_register(&s_imu, QMI8658_AX_L, raw, 6);
    if (err != ESP_OK) {
        return err;
    }

    if (x != nullptr) {
        *x = static_cast<float>(le16(&raw[0])) / divisor;
    }
    if (y != nullptr) {
        *y = static_cast<float>(le16(&raw[2])) / divisor;
    }
    if (z != nullptr) {
        *z = static_cast<float>(le16(&raw[4])) / divisor;
    }
    return ESP_OK;
}

esp_err_t read_gyro_dps(float *x, float *y, float *z)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    // Same live-range rule as the accelerometer: the range may have been
    // changed by another owner, so decode it from CTRL3 every read.
    uint8_t ctrl3 = 0;
    esp_err_t err = qmi8658_read_register(&s_imu, QMI8658_CTRL3, &ctrl3, 1);
    if (err != ESP_OK) {
        return err;
    }
    const float divisor = gyro_divisor(ctrl3);

    uint8_t raw[6] = {};
    err = qmi8658_read_register(&s_imu, QMI8658_GX_L, raw, 6);
    if (err != ESP_OK) {
        return err;
    }

    if (x != nullptr) {
        *x = static_cast<float>(le16(&raw[0])) / divisor;
    }
    if (y != nullptr) {
        *y = static_cast<float>(le16(&raw[2])) / divisor;
    }
    if (z != nullptr) {
        *z = static_cast<float>(le16(&raw[4])) / divisor;
    }
    return ESP_OK;
}

esp_err_t read_motion(float accel_g[3], float gyro_dps[3])
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_wom_armed) {
        // No data output in wake-on-motion mode.
        return ESP_ERR_INVALID_STATE;
    }

    // CTRL2 and CTRL3 are adjacent, and so are the accelerometer (0x35-0x3A)
    // and gyro (0x3B-0x40) output blocks, so two burst reads cover what used
    // to take four transactions. Ranges stay live-decoded for the same reason
    // as above.
    uint8_t ctrl[2] = {};
    esp_err_t err = qmi8658_read_register(&s_imu, QMI8658_CTRL2, ctrl, 2);
    if (err != ESP_OK) {
        return err;
    }
    uint8_t raw[12] = {};
    err = qmi8658_read_register(&s_imu, QMI8658_AX_L, raw, 12);
    if (err != ESP_OK) {
        return err;
    }

    const float a_div = accel_divisor(ctrl[0]);
    const float g_div = gyro_divisor(ctrl[1]);
    for (int i = 0; i < 3; ++i) {
        if (accel_g != nullptr) {
            accel_g[i] = static_cast<float>(le16(&raw[i * 2])) / a_div;
        }
        if (gyro_dps != nullptr) {
            gyro_dps[i] = static_cast<float>(le16(&raw[6 + i * 2])) / g_div;
        }
    }
    return ESP_OK;
}

esp_err_t arm_wake_on_motion(uint8_t threshold_mg)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_wom_gpio_ready) {
        const gpio_config_t config = {
            .pin_bit_mask = 1ULL << IMU_INT2_GPIO,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        esp_err_t gerr = gpio_config(&config);
        if (gerr != ESP_OK) {
            return gerr;
        }
        s_wom_gpio_ready = true;
    }

    // Sequence from the QMI8658A datasheet's wake-on-motion section (and the
    // SensorLib reference driver): sensors off, accelerometer range and a
    // low-power ODR, threshold and pin selection in CAL1, CTRL9 command,
    // accelerometer on, INT2 enabled.
    esp_err_t err = qmi8658_enable_sensors(&s_imu, QMI8658_DISABLE_ALL);
    if (err == ESP_OK) {
        err = qmi8658_set_accel_range(&s_imu, QMI8658_ACCEL_RANGE_2G);
    }
    if (err == ESP_OK) {
        err = qmi8658_set_accel_odr(&s_imu, QMI8658_ACCEL_ODR_LOWPOWER_21HZ);
    }
    if (err == ESP_OK) {
        err = qmi8658_write_register(&s_imu, REG_CAL1_L, threshold_mg);
    }
    if (err == ESP_OK) {
        // [7:6] = 0b11: INT2, idle level high. [5:0]: ignore the first 16
        // samples after arming so the mode switch itself is not an event.
        err = qmi8658_write_register(&s_imu, REG_CAL1_H, static_cast<uint8_t>((0x3 << 6) | 0x10));
    }
    if (err == ESP_OK) {
        err = ctrl9_command(CTRL9_CMD_WRITE_WOM_SETTING);
    }
    if (err == ESP_OK) {
        err = qmi8658_enable_sensors(&s_imu, QMI8658_ENABLE_ACCEL);
    }
    if (err == ESP_OK) {
        uint8_t ctrl1 = 0;
        err = qmi8658_read_register(&s_imu, QMI8658_CTRL1, &ctrl1, 1);
        if (err == ESP_OK) {
            err = qmi8658_write_register(&s_imu, QMI8658_CTRL1,
                                         static_cast<uint8_t>(ctrl1 | CTRL1_INT2_ENABLE));
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wake-on-motion arm failed: %s", esp_err_to_name(err));
        s_wom_armed = true;  // so disarm restores the idle profile fully
        (void)disarm_wake_on_motion();
        return err;
    }
    // Clear any stale event, then remember the idle level of the line.
    uint8_t status1 = 0;
    (void)qmi8658_read_register(&s_imu, QMI8658_STATUS1, &status1, 1);
    s_wom_baseline_level = gpio_get_level(IMU_INT2_GPIO);
    s_wom_armed = true;
    return ESP_OK;
}

esp_err_t disarm_wake_on_motion(void)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_wom_armed) {
        return ESP_OK;
    }
    s_wom_armed = false;
    esp_err_t err = qmi8658_enable_sensors(&s_imu, QMI8658_DISABLE_ALL);
    uint8_t ctrl1 = 0;
    if (err == ESP_OK) {
        err = qmi8658_read_register(&s_imu, QMI8658_CTRL1, &ctrl1, 1);
    }
    if (err == ESP_OK) {
        err = qmi8658_write_register(&s_imu, QMI8658_CTRL1,
                                     static_cast<uint8_t>(ctrl1 & ~CTRL1_INT2_ENABLE));
    }
    // A zero threshold turns wake-on-motion off.
    if (err == ESP_OK) {
        err = qmi8658_write_register(&s_imu, REG_CAL1_L, 0x00);
    }
    if (err == ESP_OK) {
        err = qmi8658_write_register(&s_imu, REG_CAL1_H, 0x00);
    }
    if (err == ESP_OK) {
        err = ctrl9_command(CTRL9_CMD_WRITE_WOM_SETTING);
    }
    const esp_err_t idle_err = configure_idle();
    return err != ESP_OK ? err : idle_err;
}

bool wake_on_motion_armed(void)
{
    return s_wom_armed;
}

bool take_wake_on_motion_event(void)
{
    if (!s_wom_armed) {
        return false;
    }
    if (gpio_get_level(IMU_INT2_GPIO) == s_wom_baseline_level) {
        return false;
    }
    // The line moved. Read STATUS1 to confirm (and clear) the event, then take
    // whatever level the line now rests at as the new baseline, so either
    // pulse or toggle behaviour of the pin is handled.
    uint8_t status1 = 0;
    const esp_err_t err = qmi8658_read_register(&s_imu, QMI8658_STATUS1, &status1, 1);
    s_wom_baseline_level = gpio_get_level(IMU_INT2_GPIO);
    if (err != ESP_OK) {
        return true;  // the line changed; treat it as motion rather than miss it
    }
    return (status1 & STATUS1_WOM) != 0;
}

}  // namespace brookesia::motion_service
