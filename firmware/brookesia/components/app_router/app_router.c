/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: MIT
 */

#include "app_router.h"

#include <stddef.h>

static app_open_fn_t s_opener;
static app_home_fn_t s_home_handler;

void app_router_set_opener(app_open_fn_t opener)
{
    s_opener = opener;
}

bool app_router_open(const char *name)
{
    return (s_opener != nullptr) && (name != nullptr) && s_opener(name);
}

void app_router_set_home_handler(app_home_fn_t handler)
{
    s_home_handler = handler;
}

bool app_router_home(void)
{
    return (s_home_handler != nullptr) && s_home_handler();
}