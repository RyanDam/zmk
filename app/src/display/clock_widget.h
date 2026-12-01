/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Clock widget module: one "HH:MM" readout, 24 or 12 hour with an optional
 * AM/PM marker. The screen decides where and how big (it picks a size class);
 * the widget style picks the face and the format picks the spelling.
 * The style and format enums are the Studio RPC seam: ids never renumber, a new
 * face adds an id plus registry styles. set_style/update run on the display work
 * queue only; zmk_display_clock_config_set() is the any-thread entry point.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <lvgl.h>

#include <zmk/display/time_src.h>

enum zmk_clock_style {
    ZMK_CLOCK_STYLE_SANS = 0, /* Bai Jamjuree (144 / 48 px slots)  */
    ZMK_CLOCK_STYLE_COUNT,
};

/* Size classes the container asks for; each style maps them onto a registry
 * slot (see clock_widget.c). */
enum zmk_clock_size {
    ZMK_CLOCK_SIZE_HUGE = 0,    /* clock-only hero: HH:MM 144 px      */
    ZMK_CLOCK_SIZE_LARGE = 1,   /* side clock: HH:MM 48 px            */
    ZMK_CLOCK_SIZE_STACKED = 2, /* fusion: hour over minute, 72 px    */
    ZMK_CLOCK_SIZE_COUNT,
};

/* Hour spelling. hour12 counts 1..12; ampm_marker adds "AM"/"PM" beside the
 * hour row (a 144 px hero has no room to spell it inline). */
struct zmk_clock_format {
    bool hour12;
    bool ampm_marker;
};

typedef struct zmk_clock_widget zmk_clock_widget_t;

/** Build the widget inside @p parent (the container positions it).
 *  @p format NULL = 24 h. Returns NULL on a bad arg or LVGL OOM. */
zmk_clock_widget_t *zmk_clock_widget_create(lv_obj_t *parent, enum zmk_clock_size size,
                                            enum zmk_clock_style style,
                                            const struct zmk_clock_format *format);

/** The widget's LVGL object, for the container to align. */
lv_obj_t *zmk_clock_widget_obj(zmk_clock_widget_t *w);

/** Swap the face live (display work queue). 0, or -EINVAL. */
int zmk_clock_widget_set_style(zmk_clock_widget_t *w, enum zmk_clock_style style);

enum zmk_clock_style zmk_clock_widget_get_style(const zmk_clock_widget_t *w);

/** Redraw HH:MM (skip-if-unchanged). NULL-safe; call from the page tick. */
void zmk_clock_widget_update(zmk_clock_widget_t *w, const struct zmk_time *t);
