/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI state replication, APPCPU server (a19): the mirror the display
 * screens read when their subsystems live on the other core. Types and
 * storage live here; the accessors screens call live in
 * zmk/ui_state_remote.h. Every setter just stores — consumers poll at
 * render time, so no locking is needed (single writer: the RX worker).
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>

#include "protocol.h"
#include "state.h"
#include "transport.h"
#include <zmk/ui_state_remote.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h> /* ZMK_KEYMAP_LEN: the mirror's geometry */
#include <zmk/events/position_state_changed.h>
#include <zmk/events/layer_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE)

/*
 * The mirror is dimensioned by the keymap THIS image compiles, not by the wire
 * maxima: both images build the same shield, so ZMK_KEYMAP_LEN and
 * ZMK_KEYMAP_LAYERS_LEN agree with what the client walks when it publishes, and
 * the tile arrays stay a render view rather than a worst-case wire capture
 * buffer. The maxima still guard the format (see protocol.h), and a keymap
 * bigger than the format is a build error rather than silently dropped tiles.
 */
BUILD_ASSERT(ZMK_KEYMAP_LEN >= 1 && ZMK_KEYMAP_LEN <= UI_KEYMAP_MAX_POS);
BUILD_ASSERT(ZMK_KEYMAP_LAYERS_LEN >= 1 && ZMK_KEYMAP_LAYERS_LEN <= UI_KEYMAP_MAX_LAYERS);

#define KEYMAP_MIRROR_POS ZMK_KEYMAP_LEN
#define KEYMAP_MIRROR_LAYERS ZMK_KEYMAP_LAYERS_LEN

struct ui_keymap_state {
    struct ui_keymap_tile tiles[KEYMAP_MIRROR_LAYERS][KEYMAP_MIRROR_POS];
    uint8_t layers;
    uint8_t ready; /* a full snapshot has been committed */
};

static struct ui_keymap_state keymap;
static struct ui_keymap_state keymap_next; /* chunks land here until commit */

static struct {
    struct ui_d_pomo_snap snap;
    struct ui_d_pomo_cfg cfg;
} pomo;

static struct {
    struct ui_d_stats_snap snap;
    struct ui_d_stats_cfg cfg;
} stats;

static struct {
    struct ui_d_display_cfg cfg;
    bool valid;
} display;

static struct {
    uint8_t count;
    char text[UI_MACRO_MAX][UI_MACRO_TEXT_MAX];
} macros;

static struct {
    uint32_t position;
    uint8_t state;
    uint32_t seq;
} last_position;

static struct {
    uint8_t layer;
    uint8_t state;
} last_layer;

static struct {
    int64_t epoch_offset_ms; /* epoch_ms - uptime_ms at sync */
    int64_t uptime_ms;
    bool valid;
} clock;

static uint8_t battery_level = 0xFF;
static uint8_t battery_charging;
static uint8_t assets_generation;

/* ------------------------------------------------------------------ */
/* Accessors (declared in zmk/ui_state_remote.h)                       */
/* ------------------------------------------------------------------ */

bool zmk_ui_remote_keymap_ready(void) { return keymap.ready != 0; }

const struct ui_keymap_tile *zmk_ui_remote_keymap_tile(uint8_t layer, uint8_t pos) {
    if (layer >= KEYMAP_MIRROR_LAYERS || pos >= KEYMAP_MIRROR_POS) {
        return NULL;
    }
    return &keymap.tiles[layer][pos];
}

uint8_t zmk_ui_remote_keymap_layers(void) { return keymap.layers; }

const struct ui_d_pomo_snap *zmk_ui_remote_pomo_snap(void) { return &pomo.snap; }

const struct ui_d_pomo_cfg *zmk_ui_remote_pomo_cfg(void) { return &pomo.cfg; }

const struct ui_d_stats_snap *zmk_ui_remote_stats_snap(void) { return &stats.snap; }

const struct ui_d_stats_cfg *zmk_ui_remote_stats_cfg(void) { return &stats.cfg; }

bool zmk_ui_remote_display_cfg(struct ui_d_display_cfg *out) {
    if (!display.valid) {
        return false;
    }
    *out = display.cfg;
    return true;
}

uint8_t zmk_ui_remote_display_brightness_pct(void) {
    return display.valid ? display.cfg.brightness_pct : 0;
}

const char *zmk_ui_remote_macro_text(uint8_t ordinal) {
    return ordinal < macros.count ? macros.text[ordinal] : NULL;
}

uint8_t zmk_ui_remote_macro_count(void) { return macros.count; }

bool zmk_ui_remote_last_position(uint32_t *position, uint8_t *state, uint32_t *seq) {
    if (last_position.seq == 0) {
        return false;
    }
    *position = last_position.position;
    *state = last_position.state;
    *seq = last_position.seq;
    return true;
}

bool zmk_ui_remote_last_layer(uint8_t *layer, uint8_t *state) {
    if (last_layer.state == 0xFF) {
        return false;
    }
    *layer = last_layer.layer;
    *state = last_layer.state;
    return true;
}

int64_t zmk_ui_remote_epoch_ms(void) {
    if (!clock.valid) {
        return -1;
    }
    return clock.epoch_offset_ms + k_uptime_get();
}

uint8_t zmk_ui_remote_battery_level(void) { return battery_level; }

bool zmk_ui_remote_battery_charging(void) { return battery_charging != 0; }

uint8_t zmk_ui_remote_assets_generation(void) { return assets_generation; }

/* ------------------------------------------------------------------ */
/* RX dispatch                                                        */
/* ------------------------------------------------------------------ */

bool zmk_ui_state_server_rx(uint8_t type, const uint8_t *payload, uint16_t len) {
    switch (type) {
    case UI_T_D_POSITION: {
        if (len != sizeof(struct ui_d_position)) {
            return true;
        }
        const struct ui_d_position *m = (const struct ui_d_position *)payload;

        last_position.position = m->position;
        last_position.state = m->state;
        last_position.seq++;

        /* Echo as a local event so unmodified screen listeners
         * (tile press highlights) react; the UP send path is the
         * only way state leaves this core, so no echo loop.
         */
        struct zmk_position_state_changed ev = {
            .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
            .position = m->position,
            .state = m->state != 0,
            .timestamp = k_uptime_get(),
        };

        raise_zmk_position_state_changed(ev);
        break;
    }
    case UI_T_D_LAYER: {
        if (len != sizeof(struct ui_d_layer)) {
            return true;
        }
        const struct ui_d_layer *m = (const struct ui_d_layer *)payload;

        last_layer.layer = m->layer;
        last_layer.state = m->state;

        struct zmk_layer_state_changed lev = {
            .layer = (zmk_keymap_layer_index_t)m->layer,
            .state = m->state != 0,
        };

        raise_zmk_layer_state_changed(lev);
        break;
    }
    case UI_T_D_KEYMAP: {
        const struct ui_d_keymap *m = (const struct ui_d_keymap *)payload;

        if (m->ready) {
            keymap = keymap_next;
            keymap.ready = 1;
            break;
        }
        if (m->layer >= KEYMAP_MIRROR_LAYERS) {
            return true;
        }
        if ((uint16_t)m->first_pos + m->count > KEYMAP_MIRROR_POS ||
            len < offsetof(struct ui_d_keymap, tiles) + m->count * sizeof(struct ui_keymap_tile)) {
            return true;
        }
        memcpy(&keymap_next.tiles[m->layer][m->first_pos], m->tiles,
               m->count * sizeof(struct ui_keymap_tile));
        if (m->layer + 1 > keymap_next.layers) {
            keymap_next.layers = m->layer + 1;
        }
        break;
    }
    case UI_T_D_MACRO_COUNT:
        if (len == 1) {
            macros.count = MIN(payload[0], (uint8_t)UI_MACRO_MAX);
        }
        break;
    case UI_T_D_MACRO_TEXT: {
        if (len != sizeof(struct ui_d_macro_text)) {
            return true;
        }
        const struct ui_d_macro_text *m = (const struct ui_d_macro_text *)payload;

        if (m->macro < UI_MACRO_MAX) {
            memcpy(macros.text[m->macro], m->text, UI_MACRO_TEXT_MAX);
        }
        break;
    }
    case UI_T_D_POMO_SNAP:
        if (len == sizeof(struct ui_d_pomo_snap)) {
            memcpy(&pomo.snap, payload, len);
        }
        break;
    case UI_T_D_POMO_CFG:
        if (len == sizeof(struct ui_d_pomo_cfg)) {
            memcpy(&pomo.cfg, payload, len);
        }
        break;
    case UI_T_D_STATS_SNAP:
        if (len == sizeof(struct ui_d_stats_snap)) {
            memcpy(&stats.snap, payload, len);
        }
        break;
    case UI_T_D_STATS_CFG:
        if (len == sizeof(struct ui_d_stats_cfg)) {
            memcpy(&stats.cfg, payload, len);
        }
        break;
    case UI_T_D_DISPLAY_CFG:
        if (len == sizeof(struct ui_d_display_cfg)) {
            memcpy(&display.cfg, payload, len);
            display.valid = true;
        }
        break;
    case UI_T_D_TIME_SYNC: {
        if (len != sizeof(struct ui_d_time_sync)) {
            return true;
        }
        const struct ui_d_time_sync *m = (const struct ui_d_time_sync *)payload;

        clock.epoch_offset_ms = (int64_t)m->epoch_s * 1000 - m->uptime_ms;
        clock.uptime_ms = m->uptime_ms;
        clock.valid = true;
        break;
    }
    case UI_T_D_BATTERY:
        if (len == sizeof(struct ui_d_battery)) {
            const struct ui_d_battery *m = (const struct ui_d_battery *)payload;

            battery_level = m->level;
            battery_charging = m->charging;
        }
        break;
    case UI_T_D_ASSETS_CHANGED:
        if (len == 1) {
            assets_generation = payload[0];
        }
        break;
    default:
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------
 * UP direction: UI actions on this core applied to the real subsystems
 * on the host core. keymap_screen.c and friends call these through
 * zmk/ui_state_remote.h; on non-server builds the same names resolve to
 * the native local calls.
 * ---------------------------------------------------------------- */

void zmk_ui_remote_send_position_at(uint32_t position, bool pressed, int64_t timestamp) {
    struct ui_u_position m = {
        .position = position,
        .state = pressed ? 1 : 0,
        .timestamp = timestamp,
    };

    ui_send(UI_T_U_POSITION, &m, sizeof(m));
}

void zmk_ui_remote_send_position(uint32_t position, bool pressed) {
    zmk_ui_remote_send_position_at(position, pressed, k_uptime_get());
}

void zmk_ui_remote_send_layer_to(uint8_t layer_index) {
    ui_send(UI_T_U_LAYER_TO, &layer_index, sizeof(layer_index));
}

void zmk_ui_remote_send_pomo_cmd(uint8_t op) {
    struct ui_u_pomo_cmd m = {.op = op};

    ui_send(UI_T_U_POMO_CMD, &m, sizeof(m));
}

void zmk_ui_remote_send_display_cfg_set(const struct ui_d_display_cfg *cfg) {
    ui_send(UI_T_U_DISPLAY_CFG_SET, cfg, sizeof(*cfg));
}

#endif /* CONFIG_ZMK_UI_REMOTE */
