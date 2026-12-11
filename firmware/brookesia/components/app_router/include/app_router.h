/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

/* Small indirection so UI components (clock face, panels) can open an app by
 * name without depending on main.cpp or on every app component. main.cpp
 * installs the opener once at boot. */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef bool (*app_open_fn_t)(const char *name);
typedef bool (*app_home_fn_t)(void);

void app_router_set_opener(app_open_fn_t opener);

/* Opens/resumes the installed app with this name. False if not registered. */
bool app_router_open(const char *name);

/* Installs the "return to the watch face" action. main.cpp owns it because the
 * watch face is not reachable through the app manager's public API. */
void app_router_set_home_handler(app_home_fn_t handler);

/* Shows the watch face again. Used when navigation ends so the watch does not
 * stay parked on a map with nothing to show. */
bool app_router_home(void);

#ifdef __cplusplus
}
#endif