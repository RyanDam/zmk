/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Coban Tab 1a clock screen config seam.
 * Which layout is live, which style each widget shows and how the time and
 * date are spelled is one persistent config: settings "display/clock/config",
 * seeded by the ZMK_DISPLAY_CLOCK_* Kconfig defaults. The Studio RPC `screen`
 * subsystem writes it, and every writer lands on one rebuild.
 * Implemented only when CONFIG_ZMK_DISPLAY_CLOCK_SCREEN and
 * CONFIG_ZMK_DISPLAY_DESIGN_SYSTEM are enabled (cobantab1a).
 */

#pragma once

#include <stdint.h>

enum zmk_display_clock_layout {
    ZMK_DISPLAY_CLOCK_LAYOUT_CLOCK_ONLY = 0,    /* big HH:MM, date caption on top */
    ZMK_DISPLAY_CLOCK_LAYOUT_CALENDAR_ONLY = 1, /* year + month header, full grid */
    ZMK_DISPLAY_CLOCK_LAYOUT_FUSION = 2,        /* clock left, calendar right     */
    ZMK_DISPLAY_CLOCK_LAYOUT_COUNT,
};

/* Hour face. Note the inversion: pad10a's 0x55 time_format is 0 = 12 h,
 * 1 = 24 h, while here 0 keeps the behaviour every tab build shipped with
 * (24 h) — which is also what proto3 gives an omitted field. */
enum zmk_display_clock_hour_format {
    ZMK_DISPLAY_CLOCK_HOUR_24 = 0,
    ZMK_DISPLAY_CLOCK_HOUR_12 = 1,
    ZMK_DISPLAY_CLOCK_HOUR_FORMAT_COUNT,
};

/* AM/PM marker beside a 12 h face (pad10a's timeIndicator). Ignored by a 24 h
 * face; the fusion clock puts it beside the hour row. */
enum zmk_display_clock_hour_indicator {
    ZMK_DISPLAY_CLOCK_HOUR_INDICATOR_HIDE = 0,
    ZMK_DISPLAY_CLOCK_HOUR_INDICATOR_SHOW = 1,
    ZMK_DISPLAY_CLOCK_HOUR_INDICATOR_COUNT,
};

/* The clock page's date caption. pad10a's dateFormat ids 0..2 are the same
 * three orders here, spelled with a four-digit year; 3 is Tab-only. */
enum zmk_display_clock_date_format {
    ZMK_DISPLAY_CLOCK_DATE_DDMMYYYY = 0, /* 05/12/2026   */
    ZMK_DISPLAY_CLOCK_DATE_MMDDYYYY = 1, /* 12/05/2026   */
    ZMK_DISPLAY_CLOCK_DATE_YYYYMMDD = 2, /* 2026/12/05   */
    ZMK_DISPLAY_CLOCK_DATE_DMONYYYY = 3, /* 5 Dec 2026   */
    ZMK_DISPLAY_CLOCK_DATE_FORMAT_COUNT,
};

/* pad10a's dateVisibility: 0 shows the caption, 1 hides it. The calendar is the
 * date in the CALENDAR_ONLY and FUSION layouts, so those ignore this. */
enum zmk_display_clock_date_visibility {
    ZMK_DISPLAY_CLOCK_DATE_VISIBLE = 0,
    ZMK_DISPLAY_CLOCK_DATE_HIDDEN = 1,
    ZMK_DISPLAY_CLOCK_DATE_VISIBILITY_COUNT,
};

/** Field values are the stable ids of the widget style enums
 *  (clock_style: zmk_clock_style, calendar_style: zmk_calendar_style) and the
 *  RPC wire values. Never renumber. */
struct zmk_display_clock_config {
    uint8_t layout;          /* enum zmk_display_clock_layout        */
    uint8_t clock_style;     /* enum zmk_clock_style                 */
    uint8_t calendar_style;  /* enum zmk_calendar_style              */
    uint8_t hour_format;     /* enum zmk_display_clock_hour_format   */
    uint8_t hour_indicator;  /* enum zmk_display_clock_hour_indicator */
    uint8_t date_format;     /* enum zmk_display_clock_date_format   */
    uint8_t date_visibility; /* enum zmk_display_clock_date_visibility */
};

/** Read the live config. Safe from any thread. 0, or -EINVAL. */
int zmk_display_clock_config_get(struct zmk_display_clock_config *out);

/** Apply a config: validate, persist to settings, rebuild the page (posted to
 *  the display work queue — nothing renders here). Safe from any thread.
 *  @return 0 on apply (also when unchanged), -EINVAL on an out-of-range id. */
int zmk_display_clock_config_set(const struct zmk_display_clock_config *cfg);
