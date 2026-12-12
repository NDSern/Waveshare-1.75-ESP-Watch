/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Shared QMI8658 motion sensor.
 *
 * The board has one IMU at I2C 0x6B and only one I2C device handle can be
 * registered for that address. This service owns it; apps adopt the handle
 * instead of calling qmi8658_init() themselves.
 *
 * This header deliberately does not include qmi8658.h: that vendor header puts
 * its closing `extern "C"` outside the include guard, so a second inclusion in
 * the same translation unit fails to compile. Callers that need the typed
 * device pointer should include qmi8658.h themselves (once).
 */

#pragma once

#include <esp_err.h>

#include <cstdint>

namespace brookesia::motion_service {

// Initializes the shared IMU and leaves it in the low-power idle profile.
// Never fatal: returns an error when the part is missing.
esp_err_t start(void);

bool available(void);

// The shared `qmi8658_dev_t *`, or nullptr when the IMU is unavailable.
// Cast to qmi8658_dev_t * after including qmi8658.h in your own source.
void *imu_device(void);

// Low-power idle profile (2 g / 62.5 Hz accelerometer) used while the screen
// is dark. Safe to call repeatedly; also restores the profile after an app that
// reconfigured the sensor exits.
esp_err_t configure_idle(void);

// Acceleration in g (1.0 = earth gravity).
esp_err_t read_accel_g(float *x, float *y, float *z);

// Angular velocity in degrees per second.
esp_err_t read_gyro_dps(float *x, float *y, float *z);

// Acceleration (g) and angular velocity (dps) in one go: two I2C transactions
// (both range registers, then both data blocks) instead of four. The ranges
// are still decoded live, so another owner changing them is handled.
esp_err_t read_motion(float accel_g[3], float gyro_dps[3]);

// Wake-on-motion. Switches the IMU to a low-power accelerometer-only mode in
// which it raises INT2 (GPIO21) when movement passes `threshold_mg`, with the
// gyro off and no data output. configure_idle() (or disarm) restores the
// normal idle profile. Experimental: see CONFIG_WATCH_IMU_WAKE_ON_MOTION.
esp_err_t arm_wake_on_motion(uint8_t threshold_mg);
esp_err_t disarm_wake_on_motion(void);
bool wake_on_motion_armed(void);

// Cheap check for a wake-on-motion event: compares the INT2 line with its
// level when armed, without touching I2C. Only reads STATUS1 (which also
// clears the event) when the line has changed. Returns true once per event.
bool take_wake_on_motion_event(void);

}  // namespace brookesia::motion_service
