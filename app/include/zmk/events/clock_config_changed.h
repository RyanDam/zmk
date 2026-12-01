/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/* Raised when the clock page's config (layout, faces, hour/date format)
 * changes — from Studio RPC or from the settings load at boot. */

#pragma once

#include <zephyr/kernel.h>
#include <zmk/display/clock_screen.h>
#include <zmk/event_manager.h>

struct zmk_display_clock_config_changed {
    struct zmk_display_clock_config config;
};

ZMK_EVENT_DECLARE(zmk_display_clock_config_changed);
