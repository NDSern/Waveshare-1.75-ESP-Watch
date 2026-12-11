/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "motion_service.hpp"

#include "qmi8658.h"

#include <cmath>

#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace brookesia::motion_service {

namespace {

constexpr char TAG[] = "motion_service";

qmi8658_dev_t s_imu = {};
bool s_ready = false;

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
    float divisor = 4096.0F;  // 8 G default, matching qmi8658_init()
    switch ((ctrl2 >> 4) & 0x03) {
    case QMI8658_ACCEL_RANGE_2G:
        divisor = 16384.0F;
        break;
    case QMI8658_ACCEL_RANGE_4G:
        divisor = 8192.0F;
        break;
    case QMI8658_ACCEL_RANGE_8G:
        divisor = 4096.0F;
        break;
    case QMI8658_ACCEL_RANGE_16G:
        divisor = 2048.0F;
        break;
    default:
        break;
    }

    uint8_t raw[6] = {};
    err = qmi8658_read_register(&s_imu, QMI8658_AX_L, raw, 6);
    if (err != ESP_OK) {
        return err;
    }

    const int16_t raw_x = static_cast<int16_t>((raw[1] << 8) | raw[0]);
    const int16_t raw_y = static_cast<int16_t>((raw[3] << 8) | raw[2]);
    const int16_t raw_z = static_cast<int16_t>((raw[5] << 8) | raw[4]);

    if (x != nullptr) {
        *x = static_cast<float>(raw_x) / divisor;
    }
    if (y != nullptr) {
        *y = static_cast<float>(raw_y) / divisor;
    }
    if (z != nullptr) {
        *z = static_cast<float>(raw_z) / divisor;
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
    float divisor = 64.0F;  // 512 dps default, matching qmi8658_init()
    switch ((ctrl3 >> 4) & 0x07) {
    case QMI8658_GYRO_RANGE_16DPS:
        divisor = 2048.0F;
        break;
    case QMI8658_GYRO_RANGE_32DPS:
        divisor = 1024.0F;
        break;
    case QMI8658_GYRO_RANGE_64DPS:
        divisor = 512.0F;
        break;
    case QMI8658_GYRO_RANGE_128DPS:
        divisor = 256.0F;
        break;
    case QMI8658_GYRO_RANGE_256DPS:
        divisor = 128.0F;
        break;
    case QMI8658_GYRO_RANGE_512DPS:
        divisor = 64.0F;
        break;
    case QMI8658_GYRO_RANGE_1024DPS:
        divisor = 32.0F;
        break;
    case QMI8658_GYRO_RANGE_2048DPS:
        divisor = 16.0F;
        break;
    default:
        break;
    }

    uint8_t raw[6] = {};
    err = qmi8658_read_register(&s_imu, QMI8658_GX_L, raw, 6);
    if (err != ESP_OK) {
        return err;
    }

    const int16_t raw_x = static_cast<int16_t>((raw[1] << 8) | raw[0]);
    const int16_t raw_y = static_cast<int16_t>((raw[3] << 8) | raw[2]);
    const int16_t raw_z = static_cast<int16_t>((raw[5] << 8) | raw[4]);

    if (x != nullptr) {
        *x = static_cast<float>(raw_x) / divisor;
    }
    if (y != nullptr) {
        *y = static_cast<float>(raw_y) / divisor;
    }
    if (z != nullptr) {
        *z = static_cast<float>(raw_z) / divisor;
    }
    return ESP_OK;
}

}  // namespace brookesia::motion_service
