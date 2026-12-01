/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Coban Tab 1a display config seam: the backlight level and the touch-idle
 * rungs (full -> dim -> blank) the screen manager applies. One persistent
 * blob at settings "display/idle/config", seeded by ZMK_DISPLAY_BRIGHTNESS_PCT,
 * ZMK_DISPLAY_DIM_LEVEL, ZMK_DISPLAY_DIM_TIMEOUT_MS and
 * ZMK_DISPLAY_BLANK_TIMEOUT_MS. The Studio RPC `screen` subsystem and any
 * future on-glass control both write it through zmk_display_config_set(),
 * which persists, re-applies and raises zmk_display_config_changed so other
 * clients follow. Implemented only with CONFIG_ZMK_DISPLAY_SCREEN_MGR.
 */

#pragma once

#include <stdint.h>

struct zmk_display_config {
    uint8_t brightness_pct;  /* duty while active, 0..100 (0 = panel dark)   */
    uint8_t dim_pct;         /* duty while idle-dimmed, 0..100               */
    uint32_t dim_timeout_ms; /* touch-idle before dimming, 0 = never dim     */
    uint32_t blank_timeout_ms; /* touch-idle before blanking, 0 = never blank */
};

/** Read the live config. Safe from any thread. 0, or -EINVAL. */
int zmk_display_config_get(struct zmk_display_config *out);

/** Apply a config: clamp out-of-range fields (never reject), persist, update
 *  the backlight now and re-arm the idle rungs from now. Safe from any thread;
 *  the LVGL side of a blank/wake transition runs on the display work queue.
 *  @return 0 on apply (also when unchanged). */
int zmk_display_config_set(const struct zmk_display_config *next);
