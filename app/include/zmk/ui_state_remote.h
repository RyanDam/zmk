/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * a19 UI core state mirror. The UI image (APPCPU, CONFIG_ZMK_UI_REMOTE
 * + server) renders its screens from this API instead of the subsystems
 * that stay on the host core; on the host core and in single-core
 * builds every wrapper resolves to the local subsystem call, so screen
 * code keeps one code path.
 *
 * Snapshots are moment-in-time copies; consumers poll at render time.
 * The bus RX worker is the only writer, and it stores whole structs,
 * so no locking is required for read-only snapshot access.
 */

#pragma once

#include <zephyr/types.h>
#include <stdbool.h>
#include <stddef.h>

#include <zmk/pomodoro.h>
#include <zmk/stats.h>

/* Wire types (fixed-size mirrors of the subsystem structs named below).
 * A header-only include: single-core builds use the same types in the
 * local fallback wrappers, so screens speak one API either way.
 */
#include "../src/ui_link/protocol.h"

#if defined(CONFIG_ZMK_UI_REMOTE_SERVER)

/* Mirror storage lives in ui_link/state_server.c. */

bool zmk_ui_remote_keymap_ready(void);
uint8_t zmk_ui_remote_keymap_layers(void);
const struct ui_keymap_tile *zmk_ui_remote_keymap_tile(uint8_t layer, uint8_t pos);

const struct ui_d_pomo_snap *zmk_ui_remote_pomo_snap(void);
const struct ui_d_pomo_cfg *zmk_ui_remote_pomo_cfg(void);

const struct ui_d_stats_snap *zmk_ui_remote_stats_snap(void);
const struct ui_d_stats_cfg *zmk_ui_remote_stats_cfg(void);

bool zmk_ui_remote_display_cfg(struct ui_d_display_cfg *out);
uint8_t zmk_ui_remote_display_brightness_pct(void);

uint8_t zmk_ui_remote_macro_count(void);
const char *zmk_ui_remote_macro_text(uint8_t ordinal);

bool zmk_ui_remote_last_position(uint32_t *position, uint8_t *state, uint32_t *seq);
bool zmk_ui_remote_last_layer(uint8_t *layer, uint8_t *state);

int64_t zmk_ui_remote_epoch_ms(void); /* -1 until synced */

uint8_t zmk_ui_remote_battery_level(void); /* 0xFF = unknown */
bool zmk_ui_remote_battery_charging(void);

uint8_t zmk_ui_remote_assets_generation(void);

/* UP direction: UI actions performed on this core, applied to the real
 * subsystems on the host core (ui_link/state_server.c sends them).
 */
void zmk_ui_remote_send_position(uint32_t position, bool pressed);
void zmk_ui_remote_send_position_at(uint32_t position, bool pressed, int64_t timestamp);
void zmk_ui_remote_send_layer_to(uint8_t layer_index);
void zmk_ui_remote_send_pomo_cmd(uint8_t op); /* enum ui_pomo_op */
void zmk_ui_remote_send_display_cfg_set(const struct ui_d_display_cfg *cfg);

#else /* !CONFIG_ZMK_UI_REMOTE_SERVER */

static inline bool zmk_ui_remote_keymap_ready(void) { return true; }

/*
 * UP direction without a bus: the same names perform the native local
 * action, so screen code keeps one call path. Only instantiated where
 * the display code that calls them is built (the native callees exist
 * there too: keymap + display stack).
 */

#include <zephyr/kernel.h>

#include <zmk/keymap.h>
#include <zmk/display/display_config.h>
#include <zmk/events/position_state_changed.h>

static inline void zmk_ui_remote_send_position_at(uint32_t position, bool pressed,
                                                  int64_t timestamp) {
    struct zmk_position_state_changed ev = {
        .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
        .position = position,
        .state = pressed,
        .timestamp = timestamp,
    };

    raise_zmk_position_state_changed(ev);
}

static inline void zmk_ui_remote_send_position(uint32_t position, bool pressed) {
    zmk_ui_remote_send_position_at(position, pressed, k_uptime_get());
}

static inline void zmk_ui_remote_send_layer_to(uint8_t layer_index) {
    zmk_keymap_layer_to((zmk_keymap_layer_index_t)layer_index, false);
}

static inline void zmk_ui_remote_send_pomo_cmd(uint8_t op) {
    switch (op) {
    case 0: /* UI_POMO_START */
        zmk_pomo_start();
        break;
    case 1: /* UI_POMO_PAUSE */
        zmk_pomo_pause();
        break;
    case 2: /* UI_POMO_RESUME */
        zmk_pomo_resume();
        break;
    default: /* UI_POMO_CANCEL */
        zmk_pomo_cancel();
        break;
    }
}

static inline void zmk_ui_remote_send_display_cfg_set(const struct ui_d_display_cfg *cfg) {
    struct zmk_display_config next = {
        .brightness_pct = cfg->brightness_pct,
        .dim_pct = cfg->dim_pct,
        .dim_timeout_ms = cfg->dim_timeout_ms,
        .blank_timeout_ms = cfg->blank_timeout_ms,
    };

    zmk_display_config_set(&next);
}

#endif /* CONFIG_ZMK_UI_REMOTE_SERVER */
