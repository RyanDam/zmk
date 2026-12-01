/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/* Raised when the shared background art changes (on/off, or its scrim):
 * the Studio RPC `assets` subsystem is the writer, and its notification lets a
 * second client follow. Carries truth, not a delta. */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zmk/event_manager.h>

struct zmk_display_anim_config_changed {
    bool background_enabled;
    uint8_t tint_opa; /* raw LVGL scrim opacity, 0-255 */
};

ZMK_EVENT_DECLARE(zmk_display_anim_config_changed);
