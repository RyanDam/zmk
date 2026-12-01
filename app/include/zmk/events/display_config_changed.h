/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/* Raised when the display config (backlight level or idle rungs) changes —
 * from Studio RPC or from the settings load at boot. */

#pragma once

#include <zephyr/kernel.h>
#include <zmk/display/display_config.h>
#include <zmk/event_manager.h>

struct zmk_display_config_changed {
    struct zmk_display_config config;
};

ZMK_EVENT_DECLARE(zmk_display_config_changed);
