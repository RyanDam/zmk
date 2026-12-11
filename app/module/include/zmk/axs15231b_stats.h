/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Per-step prices of the AXS15231B frame path, for the responsiveness
 * bench (app/src/ui_link/appcpu_psram.c copies them into the AMP_BENCH_*
 * shared cells). Written by the driver only when the bench symbol is on;
 * readers take wrap-safe diffs of the *_sum cell over a window.
 */

#pragma once

#include <stdint.h>
#include <zephyr/sys/util.h>

#if IS_ENABLED(CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK)

struct zmk_axs_stats {
    volatile uint32_t push_n;       /* full frames streamed to the panel */
    volatile uint32_t push_us_last; /* one such stream: feed + bus */
    volatile uint32_t push_us_max;
    volatile uint32_t push_us_sum;      /* wraps; diff over a window */
    volatile uint32_t push_done_ms;     /* uptime at the last completed push */
    volatile uint32_t transpose_us_max; /* software rotate into the PSRAM frame */
    volatile uint32_t merge_n;          /* shadow-route partial region merges */
    volatile uint32_t merge_us_max;
    volatile uint32_t db_timeout_n; /* double-buffer: wait_free deadline exits */
    volatile uint32_t db_overlap_n; /* ... pusher still on the merge buf (tear) */
    volatile uint32_t db_skip_n;    /* ... an unpushed handoff still stood (skip) */
};

extern struct zmk_axs_stats zmk_axs_stats;

#endif /* CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK */

#if IS_ENABLED(CONFIG_AXS15231B_SHADOW_FB)

struct device;

/* Bench discriminator (app/src/ui_link `benchpat`): fill the shadow with one
 * colour and push it without LVGL — a still-noisy glass under this paint is
 * a bus or panel fault, a clean one indicts the render/merge path.
 */
int zmk_axs15231b_bench_pattern(const struct device *dev, uint16_t rgb565, uint32_t *rd_sample);

#endif /* CONFIG_AXS15231B_SHADOW_FB */
