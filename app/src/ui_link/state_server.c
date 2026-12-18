/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI state replication, APPCPU server: the mirror the display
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
#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_RPC_SERVER)
#include "rpc_tunnel.h"
#endif
#include <zmk/ui_state_remote.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h> /* ZMK_KEYMAP_LEN: the mirror's geometry */
#include <zmk/display/display_config.h>
#include <zmk/display/clock_screen.h>
#include <zmk/display/time_src.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#if IS_ENABLED(CONFIG_ZMK_DISPLAY_SCREEN_MGR)
#include "../display/theme.h"
#include <zmk/event_manager.h>
#include <zmk/events/theme_changed.h>

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)
#include <zmk/assets.h>
#include <zmk/events/anim_config_changed.h>
#include "../display/anim.h"

/* The wire carries asset names in a fixed field; both ends must agree. */
_Static_assert(UI_ANIM_NAME_MAX == ZMK_ASSET_NAME_MAX, "ui_d_anim_cfg.name width drifted");
#endif
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE)

/*
 * The mirror is dimensioned by the keymap THIS image compiles: both images
 * build the same shield, so the geometry agrees with what the client walks,
 * and the tile arrays stay a render view, not a worst-case wire buffer. The
 * format maxima still guard the wire (protocol.h); a keymap bigger than the
 * format is a build error, never silently dropped tiles.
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
    int64_t snap_at;                  /* k_uptime_get() when snap landed: decays remaining_ms */
    struct zmk_pomo_config cfg_local; /* cfg re-typed for the screen's API */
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
    struct ui_d_clock_cfg cfg;
    bool valid;
} clock_cfg;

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

/* Per-layer-index active bits, reconstructed from D_LAYER events. ZMK
 * keeps layer 0 active by default; a resync (publish_layers) confirms the
 * full set shortly after either core starts.
 */
static uint16_t layer_mask = BIT(0);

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

bool zmk_ui_remote_clock_cfg(struct ui_d_clock_cfg *out) {
    if (!clock_cfg.valid) {
        return false;
    }
    *out = clock_cfg.cfg;
    return true;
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

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_CLOCK_SCREEN)
/* The clock page asks time_src for epoch seconds; hand it the bus-synced
 * wall clock instead of this core's simulated seed.
 */
static int64_t bus_time_fn(bool *synced_out) {
    int64_t ms = zmk_ui_remote_epoch_ms();

    if (ms < 0) {
        *synced_out = false;
        return -1;
    }

    *synced_out = true;

    return ms / 1000;
}
#endif

uint8_t zmk_ui_remote_battery_level(void) { return battery_level; }

bool zmk_ui_remote_battery_charging(void) { return battery_charging != 0; }

uint8_t zmk_ui_remote_assets_generation(void) { return assets_generation; }

uint8_t zmk_ui_remote_highest_layer_active(void) {
    for (uint8_t i = 15; i > 0; i--) {
        if (layer_mask & BIT(i)) {
            return i;
        }
    }
    return 0;
}

void zmk_ui_remote_pomo_get_status(struct zmk_pomo_status *out) {
    const struct ui_d_pomo_snap *m = &pomo.snap;
    struct zmk_pomo_status s = {
        .state = m->state,
        .paused = m->paused != 0,
        .set_idx = m->set_idx,
        .sets = m->sets,
        .phase_total_s = m->phase_total_s,
    };

    if (m->state != ZMK_POMO_STATE_IDLE) {
        /* remaining_ms froze at publish; re-expand it into uptime terms so
         * a live countdown and a segment bar agree. Elapsed is exact while
         * paused (deadline frozen), up to one publish period behind live.
         */
        int64_t elapsed = (int64_t)m->phase_total_s * 1000 - m->remaining_ms;

        if (s.paused) {
            s.pause_at_ms = elapsed;
        } else {
            s.phase_start_ms = k_uptime_get() - elapsed;
        }
    }

    *out = s;
}

bool zmk_ui_remote_pomo_running(void) { return pomo.snap.state != ZMK_POMO_STATE_IDLE; }

int64_t zmk_ui_remote_pomo_remaining_ms(void) {
    const struct ui_d_pomo_snap *m = &pomo.snap;

    if (m->state == ZMK_POMO_STATE_IDLE) {
        return 0;
    }
    if (m->paused) {
        return m->remaining_ms;
    }

    return m->remaining_ms - (k_uptime_get() - pomo.snap_at);
}

const struct zmk_pomo_config *zmk_ui_remote_pomo_config_get(void) { return &pomo.cfg_local; }

/* Engine-fed: RX stores the host config through the engine's own setter,
 * so this core's config copy always matches the host's (clamped) truth.
 */
const struct zmk_stats_config *zmk_ui_remote_stats_config_get(void) {
    return zmk_stats_config_get();
}

bool zmk_ui_remote_stats_get(uint8_t id, struct zmk_stats_reading *out) {
    if (id >= UI_STATS_MAX) {
        return false;
    }

    out->value = stats.snap.value[id];
    out->max_value = stats.snap.max_value[id];
    out->unit_id = stats.snap.unit_id[id];
    out->valid = (stats.snap.valid[id] & BIT(0)) != 0;
    out->stale = (stats.snap.valid[id] & BIT(1)) != 0;

    /* Known ids answer even when never fed: matches the local engine. */
    return true;
}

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

        if (m->layer < 16) {
            if (m->state != 0) {
                layer_mask |= BIT(m->layer);
            } else {
                layer_mask &= (uint16_t)~BIT(m->layer);
            }
        }

        struct zmk_layer_state_changed lev = {
            .layer = (zmk_keymap_layer_index_t)m->layer,
            .state = m->state != 0,
        };

        raise_zmk_layer_state_changed(lev);
        break;
    }
    case UI_T_D_KEYMAP: {
        /* The header fields read below (ready/layer/first_pos/count) must be
         * covered by a length check too: every sibling case validates len
         * first, and the tiles guard below does not cover the 4-byte header.
         * A short (corrupt) frame would otherwise commit a stale ready byte. */
        if (len < sizeof(struct ui_d_keymap)) {
            return true;
        }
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
    case UI_T_D_POMO_SNAP: {
        if (len != sizeof(struct ui_d_pomo_snap)) {
            return true;
        }
        /* Store only: the page renders from the wrappers at 1 Hz and the
         * 250 ms republish keeps the countdown live. No event raise — a
         * mirrored phase swap must not run this core's engine listeners.
         */
        pomo.snap_at = k_uptime_get();
        pomo.snap = *(const struct ui_d_pomo_snap *)payload;
        break;
    }
    case UI_T_D_POMO_CFG: {
        if (len != sizeof(struct ui_d_pomo_cfg)) {
            return true;
        }
        const struct ui_d_pomo_cfg *m = (const struct ui_d_pomo_cfg *)payload;

        pomo.cfg = *m;
        pomo.cfg_local = (struct zmk_pomo_config){
            .sets = m->sets,
            .work_s = m->work_s,
            .rest_s = m->rest_s,
            .noti_mode = m->noti_mode,
        };
        break;
    }
    case UI_T_D_STATS_SNAP:
        if (len == sizeof(struct ui_d_stats_snap)) {
            memcpy(&stats.snap, payload, len);
        }
        break;
    case UI_T_D_STATS_CFG: {
        if (len != sizeof(struct ui_d_stats_cfg)) {
            return true;
        }
        const struct ui_d_stats_cfg *m = (const struct ui_d_stats_cfg *)payload;

        stats.cfg = *m;

#if IS_ENABLED(CONFIG_ZMK_STATS)
        /* Feed the local stats CONFIG through its own setter: no-ops while
         * unchanged, raises the change event the screen redraws on; its
         * settings save compiles out here (persistence is the host's).
         */
        struct zmk_stats_config cfg = {.layout = m->layout};

        memcpy(cfg.metric_ids, m->metric_ids, MIN(sizeof(cfg.metric_ids), sizeof(m->metric_ids)));
        zmk_stats_config_set(&cfg);
#endif
        break;
    }
    case UI_T_D_DISPLAY_CFG: {
        if (len != sizeof(struct ui_d_display_cfg)) {
            return true;
        }
        const struct ui_d_display_cfg *m = (const struct ui_d_display_cfg *)payload;

        display.cfg = *m;
        display.valid = true;

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_SCREEN_MGR)
        struct zmk_display_config cfg = {
            .brightness_pct = m->brightness_pct,
            .dim_pct = m->dim_pct,
            .dim_timeout_ms = m->dim_timeout_ms,
            .blank_timeout_ms = m->blank_timeout_ms,
        };

        /* The panel's real owner on this core: clamps, applies backlight
         * and idle timers, no-ops while unchanged.
         */
        zmk_display_config_set(&cfg);
#endif
        break;
    }
    case UI_T_D_CLOCK_CFG: {
        if (len != sizeof(struct ui_d_clock_cfg)) {
            return true;
        }
        const struct ui_d_clock_cfg *m = (const struct ui_d_clock_cfg *)payload;

        clock_cfg.cfg = *m;
        clock_cfg.valid = true;

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_CLOCK_SCREEN)
        /* Apply through the page's own setter: it sanitates nothing the
         * host did not clamp, rebuilds on real change only (memcmp guard)
         * and its settings save compiles out here.
         */
        struct zmk_display_clock_config cfg = {
            .layout = m->layout,
            .clock_style = m->clock_style,
            .calendar_style = m->calendar_style,
            .hour_format = m->hour_format,
            .hour_indicator = m->hour_indicator,
            .date_format = m->date_format,
            .date_visibility = m->date_visibility,
        };

        zmk_display_clock_config_set(&cfg);
#endif
        break;
    }
    case UI_T_D_TIME_SYNC: {
        if (len != sizeof(struct ui_d_time_sync)) {
            return true;
        }
        const struct ui_d_time_sync *m = (const struct ui_d_time_sync *)payload;

        /* epoch_s is the sender's clock at send time; this core's uptime is a
         * different kernel's clock, so the offset is stamped with the uptime read
         * here. Subtracting the sender's uptime instead made every synced epoch
         * come out behind by however long after the host this core started. One
         * sample, because `uptime_ms` is defined as the sample the offset used.
         */
        int64_t now = k_uptime_get();

        clock.epoch_offset_ms = (int64_t)m->epoch_s * 1000 - now;
        clock.uptime_ms = now;
        clock.valid = true;

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_CLOCK_SCREEN)
        static bool time_armed;

        if (!time_armed) {
            zmk_time_source_set(bus_time_fn);
            time_armed = true;
        }
#endif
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
#if IS_ENABLED(CONFIG_ZMK_ASSETS_XIP)
        /* The art is on the host's flash, so this note means both "the aperture
         * now holds it" and "the manifest moved". Only this core can drop its
         * own cached lines for the window, so the refresh invalidates, re-probes
         * and raises the local CHANGED event that reaps the players.
         */
        (void)zmk_assets_xip_refresh();
#endif
        break;
    case UI_T_D_RPC:
#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_RPC_SERVER)
        zmk_ui_link_rpc_server_rx(payload, len);
#endif
        break;
    case UI_T_D_THEME: {
        if (len != sizeof(struct ui_d_theme)) {
            return true;
        }
#if IS_ENABLED(CONFIG_ZMK_DISPLAY_SCREEN_MGR)
        const struct ui_d_theme *m = (const struct ui_d_theme *)payload;
        struct zmk_display_theme theme = {
            .background = ((uint32_t)m->rgb[0] << 16) | ((uint32_t)m->rgb[1] << 8) | m->rgb[2],
            .text_primary =
                ((uint32_t)m->rgb[3] << 16) | ((uint32_t)m->rgb[4] << 8) | m->rgb[5],
            .text_secondary =
                ((uint32_t)m->rgb[6] << 16) | ((uint32_t)m->rgb[7] << 8) | m->rgb[8],
            .accent = ((uint32_t)m->rgb[9] << 16) | ((uint32_t)m->rgb[10] << 8) | m->rgb[11],
            .inactive =
                ((uint32_t)m->rgb[12] << 16) | ((uint32_t)m->rgb[13] << 8) | m->rgb[14],
        };

        /* The display work queue applies it and re-raises; our own
         * theme listener relays the same value back up, which the host
         * re-saves unchanged. Converges, no loop: nothing re-sends down.
         */
        zmk_display_theme_set(&theme);
#endif
        break;
    }
    case UI_T_D_ANIM: {
        if (len != sizeof(struct ui_d_anim_cfg)) {
            return true;
        }
#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)
        const struct ui_d_anim_cfg *m = (const struct ui_d_anim_cfg *)payload;

        /* Same shape as the theme restore: applying raises the config event, the
         * listener below relays the live value back up, the host re-saves it
         * unchanged. Re-applying a resync would restyle the page and notify
         * Studio for nothing, so an unchanged triple is left alone.
         */
        if (zmk_anim_bg_enabled() != (m->bg_enabled != 0)) {
            zmk_anim_bg_set(m->bg_enabled != 0);
        }
        if (zmk_anim_tint_get() != m->tint_opa) {
            zmk_anim_tint_set(m->tint_opa);
        }
        if (m->active[0] != '\0' && strcmp(zmk_anim_active_get(), m->active) != 0) {
            zmk_anim_active_set(m->active);
        }
#endif
        break;
    }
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

void zmk_ui_remote_stats_config_set(const struct zmk_stats_config *cfg) {
    struct ui_d_stats_cfg m = {.layout = cfg->layout};

    memcpy(m.metric_ids, cfg->metric_ids, MIN(sizeof(m.metric_ids), sizeof(cfg->metric_ids)));
    ui_send(UI_T_U_STATS_CFG_SET, &m, sizeof(m));
}

void zmk_ui_remote_send_clock_cfg_set(const struct ui_d_clock_cfg *cfg) {
    ui_send(UI_T_U_CLOCK_CFG_SET, cfg, sizeof(*cfg));
}

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_SCREEN_MGR)
static void pack_theme_rgb(uint32_t c, uint8_t *out) {
    out[0] = (c >> 16) & 0xFF;
    out[1] = (c >> 8) & 0xFF;
    out[2] = c & 0xFF;
}

/* The live theme has no settings store on this core: every change, from
 * wherever (glass cycle, RPC set, boot restore), goes up for the host
 * to save. */
static int theme_cfg_listener(const zmk_event_t *eh) {
    const struct zmk_display_theme_changed *ev = as_zmk_display_theme_changed(eh);

    if (ev) {
        struct ui_d_theme m;

        pack_theme_rgb(ev->background, &m.rgb[0]);
        pack_theme_rgb(ev->text_primary, &m.rgb[3]);
        pack_theme_rgb(ev->text_secondary, &m.rgb[6]);
        pack_theme_rgb(ev->accent, &m.rgb[9]);
        pack_theme_rgb(ev->inactive, &m.rgb[12]);

        ui_send(UI_T_U_THEME_SET, &m, sizeof(m));
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(ui_link_themecfg, theme_cfg_listener);
ZMK_SUBSCRIPTION(ui_link_themecfg, zmk_display_theme_changed);
#endif

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)
/* The anim triple has no settings store on this core either, so every change —
 * glass, RPC, or the restore above — travels up for the host to save.
 */
static int anim_cfg_listener(const zmk_event_t *eh) {
    const struct zmk_display_anim_config_changed *ev = as_zmk_display_anim_config_changed(eh);

    if (ev) {
        struct ui_d_anim_cfg m = {
            .bg_enabled = ev->background_enabled ? 1 : 0,
            .tint_opa = ev->tint_opa,
        };

        /* The activated asset has no event of its own and rides along here:
         * activating one raises this event (see zmk_anim_active_set). */
        snprintk(m.active, sizeof(m.active), "%s", zmk_anim_active_get());

        ui_send(UI_T_U_ANIM_SET, &m, sizeof(m));
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(ui_link_animcfg, anim_cfg_listener);
ZMK_SUBSCRIPTION(ui_link_animcfg, zmk_display_anim_config_changed);
#endif

#endif /* CONFIG_ZMK_UI_REMOTE */
