/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI state replication, PROCPU client: listens to everything the
 * UI image renders from and publishes it down the bus. Snapshots are
 * re-published whenever the server (re)syncs; deltas ride the existing
 * events. Screen code on the server reads the mirror through
 * zmk/ui_state_remote.h wrappers, so it stays single-copy.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <string.h>
#include <time.h>

#include <zmk/keymap.h>
#include <zmk/matrix.h>
#include <zmk/pomodoro.h>
#include <zmk/stats.h>
#include <zmk/behavior_dynamic_macro.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/battery.h>
#include <zmk/usb.h>
#include <zmk/display/display_config.h>
#include <zmk/display/clock_screen.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/keymap_changed.h>
#include <zmk/events/pomo_state_changed.h>
#include <zmk/events/stats_config_changed.h>
#include <zmk/events/display_config_changed.h>

#if IS_ENABLED(CONFIG_ZMK_ASSETS)
#include <zmk/assets.h>
#include <zmk/events/assets_changed.h>
#endif

#include "../display/tile_label.h"

#include "protocol.h"
#include "transport.h"
#include "state.h"
#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC_UI_TUNNEL)
#include "rpc_tunnel.h"
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* Uses this module's LOG: must come after the declaration above. */
#include <zmk/settings_blob.h>

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE)

#define KEYMAP_POS_COUNT ZMK_KEYMAP_LEN

static void publish_keymap_layers(void) {
    unsigned int n_layers = 0;

    while (n_layers < UI_KEYMAP_MAX_LAYERS &&
           zmk_keymap_layer_index_to_id((zmk_keymap_layer_index_t)n_layers) !=
               ZMK_KEYMAP_LAYER_ID_INVAL) {
        n_layers++;
    }

    for (uint8_t l = 0; l < n_layers; l++) {
        zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id((zmk_keymap_layer_index_t)l);

        for (uint8_t first = 0; first < KEYMAP_POS_COUNT; first += UI_KEYMAP_TILE_CAP) {
            uint8_t count = MIN((uint8_t)(KEYMAP_POS_COUNT - first), (uint8_t)UI_KEYMAP_TILE_CAP);
            uint8_t
                buf[offsetof(struct ui_d_keymap, tiles) + count * sizeof(struct ui_keymap_tile)];
            struct ui_d_keymap *m = (struct ui_d_keymap *)buf;

            m->layer = l;
            m->first_pos = first;
            m->count = count;
            m->ready = 0;

            for (uint8_t i = 0; i < count; i++) {
                struct ui_keymap_tile *t = &m->tiles[i];

                memset(t, 0, sizeof(*t));
                zmk_display_binding_label(first + i, id, t->label, sizeof(t->label));

                const struct zmk_behavior_binding *b =
                    zmk_keymap_get_layer_binding_at_idx(id, first + i);

                t->color = (uint8_t)zmk_display_binding_color(b);
                t->visible = b != NULL && t->label[0] != '\0';
            }

            ui_send(UI_T_D_KEYMAP, buf, sizeof(buf));
        }
    }

    static const struct ui_d_keymap commit = {.layer = 0xFF, .ready = 1};

    ui_send(UI_T_D_KEYMAP, &commit, sizeof(commit));
}

/* Full layer state, so the server's mirror mask can be built (or rebuilt
 * after either core restarted), not just tracked by per-change events.
 * Same message the event listener sends, walked once.
 */
static void publish_layers(void) {
    for (zmk_keymap_layer_index_t i = 0; i < UI_KEYMAP_MAX_LAYERS; i++) {
        zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(i);

        if (id == ZMK_KEYMAP_LAYER_ID_INVAL) {
            break;
        }

        struct ui_d_layer l = {
            .layer = (uint8_t)i,
            .state = zmk_keymap_layer_active(id) ? 1 : 0,
        };

        ui_send(UI_T_D_LAYER, &l, sizeof(l));
    }
}

static void publish_macros(void) {
    uint8_t count = 0;

    while (count < UI_MACRO_MAX && zmk_dynamic_macro_get_name(count) != NULL) {
        count++;
    }

    ui_send(UI_T_D_MACRO_COUNT, &count, sizeof(count));

    for (uint8_t i = 0; i < count; i++) {
        struct ui_d_macro_text t = {.macro = i};
        const char *name = zmk_dynamic_macro_get_name(i);

        if (name != NULL) {
            snprintf(t.text, sizeof(t.text), "%s", name);
        }
        ui_send(UI_T_D_MACRO_TEXT, &t, sizeof(t));
    }
}

static void publish_pomo(void) {
    struct zmk_pomo_status st;

    zmk_pomo_get_status(&st);

    struct ui_d_pomo_snap s = {
        .state = st.state,
        .set_idx = st.set_idx,
        .sets = st.sets,
        .paused = st.paused ? 1 : 0,
        .phase_total_s = st.phase_total_s,
        .remaining_ms = zmk_pomo_remaining_ms(),
    };

    ui_send(UI_T_D_POMO_SNAP, &s, sizeof(s));

    const struct zmk_pomo_config *cfg = zmk_pomo_config_get();
    struct ui_d_pomo_cfg c = {.sets = cfg->sets,
                              .work_s = cfg->work_s,
                              .rest_s = cfg->rest_s,
                              .noti_mode = cfg->noti_mode};

    ui_send(UI_T_D_POMO_CFG, &c, sizeof(c));
}

static void publish_stats(void) {
    struct ui_d_stats_snap s = {};

    for (uint8_t id = 0; id < UI_STATS_MAX && id < ZMK_STATS_ID_COUNT; id++) {
        struct zmk_stats_reading r;

        if (zmk_stats_get(id, &r) && r.valid) {
            s.value[id] = r.value;
            s.max_value[id] = r.max_value;
            s.unit_id[id] = r.unit_id;
            s.valid[id] = 1 | (r.stale ? 2 : 0);
        }
    }
    ui_send(UI_T_D_STATS_SNAP, &s, sizeof(s));

    const struct zmk_stats_config *cfg = zmk_stats_config_get();
    struct ui_d_stats_cfg c = {.layout = cfg->layout};

    memcpy(c.metric_ids, cfg->metric_ids, MIN(sizeof(c.metric_ids), sizeof(cfg->metric_ids)));
    ui_send(UI_T_D_STATS_CFG, &c, sizeof(c));
}

/* The frame means "this was the epoch when the *sender* read uptime_ms", so the
 * peer stamps the offset with its own uptime at receipt: the two cores are
 * separate kernels and their uptimes have nothing to do with each other.
 * Returns what `ui_send` did: 0 once the peer took it, negative while it is
 * parked in a flash op — a caller that is answering a set_time must not report a
 * clock the peer has not received, so it gets to decide whether to retry.
 */
int zmk_ui_state_client_publish_time(void) {
    struct ui_d_time_sync t;

#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC_UI_TUNNEL)
    /* A Studio set_time synced the clock: this core is the keeper of that epoch
     * (it has the settings store), so the mirror is the truth — advanced to now
     * first, because it may be a snapshot restored from an earlier boot. The
     * sub-second remainder it loses here rides on the peer's own tick.
     */
    if (zmk_ui_link_rpc_tunnel_time_snapshot(&t)) {
        int64_t now_ms = k_uptime_get();
        int64_t age_ms = now_ms - t.uptime_ms;

        if (age_ms > 0) {
            t.epoch_s += (uint32_t)(age_ms / 1000);
        }

        t.uptime_ms = now_ms;

        return ui_send(UI_T_D_TIME_SYNC, &t, sizeof(t));
    }
#endif

    t.epoch_s = (uint32_t)time(NULL);
    t.uptime_ms = k_uptime_get();

    return ui_send(UI_T_D_TIME_SYNC, &t, sizeof(t));
}

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_SCREEN_MGR)
static int display_cfg_snapshot(struct zmk_display_config *out) {
    return zmk_display_config_get(out);
}

static void display_cfg_update(const struct zmk_display_config *cfg) {
    /* persists settings + re-raises to our mirror listener */
    zmk_display_config_set(cfg);
}
#else
/* No display stack on this core (UI lives on the peer): keep the host's
 * copy of the settings here so the mirror stays truthful and a Studio
 * write on the UI core round-trips. Settings persistence for these keys
 * belongs to whoever owns the display stack.
 */
static struct zmk_display_config cached_display_cfg = {
    .brightness_pct = 80,
    .dim_pct = 30,
    .dim_timeout_ms = 60000,
    .blank_timeout_ms = 300000,
};

static int display_cfg_snapshot(struct zmk_display_config *out) {
    *out = cached_display_cfg;
    return 0;
}

static void display_cfg_update(const struct zmk_display_config *cfg) {
    cached_display_cfg = *cfg;

    /* Feed the same event the native setter raises, so the mirror
     * listener below republishes the new value down the bus.
     */
    struct zmk_display_config_changed ev = {.config = *cfg};

    raise_zmk_display_config_changed(ev);
}
#endif /* CONFIG_ZMK_DISPLAY_SCREEN_MGR */

static void publish_display_cfg(void) {
    struct zmk_display_config d;

    if (display_cfg_snapshot(&d) != 0) {
        return;
    }

    struct ui_d_display_cfg m = {
        .brightness_pct = d.brightness_pct,
        .dim_pct = d.dim_pct,
        .dim_timeout_ms = d.dim_timeout_ms,
        .blank_timeout_ms = d.blank_timeout_ms,
    };

    ui_send(UI_T_D_DISPLAY_CFG, &m, sizeof(m));
}

static void publish_battery(void) {
    struct ui_d_battery b = {.level = 0xFF, .charging = 0};
    /* 0xFF stays on the wire when this image has no battery service: ZMK
     * gates battery reporting behind ZMK_BLE's imply, so a BLE-less build
     * (e.g. the wired-USB bench host) does not link zmk_battery.c at all.
     */
    if (IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)) {
        uint8_t level = zmk_battery_state_of_charge();

        if (level <= 100U) {
            b.level = level;
        }
        b.charging = zmk_usb_is_powered() ? 1 : 0;
    }
    ui_send(UI_T_D_BATTERY, &b, sizeof(b));
}

/*
 * Clock page config ownership. With the display stack on the peer core
 * this image still owns what the peer cannot: settings persistence and
 * the truthful copy the mirror re-reads on every resync. Same key as the
 * single-image clock screen uses, so a config survives switching shapes.
 */
#if !IS_ENABLED(CONFIG_ZMK_DISPLAY_CLOCK_SCREEN)
#define CLOCK_SETTINGS_SUBTREE "display/clock"
#define CLOCK_SETTINGS_KEY "config"

static struct ui_d_clock_cfg clock_cfg;
static bool clock_cfg_valid;

static uint8_t clock_cfg_sanitize(uint8_t value, uint8_t count) {
    return value < count ? value : 0; /* enum default is 0 */
}

static void clock_cfg_sanitize_all(struct ui_d_clock_cfg *c) {
    c->layout = clock_cfg_sanitize(c->layout, ZMK_DISPLAY_CLOCK_LAYOUT_COUNT);
    /* clock_style/calendar_style pass through: their enum counts live with
     * the widget on the display core, which sanitizes on apply.
     */
    c->hour_format = clock_cfg_sanitize(c->hour_format, ZMK_DISPLAY_CLOCK_HOUR_FORMAT_COUNT);
    c->hour_indicator =
        clock_cfg_sanitize(c->hour_indicator, ZMK_DISPLAY_CLOCK_HOUR_INDICATOR_COUNT);
    c->date_format = clock_cfg_sanitize(c->date_format, ZMK_DISPLAY_CLOCK_DATE_FORMAT_COUNT);
    c->date_visibility =
        clock_cfg_sanitize(c->date_visibility, ZMK_DISPLAY_CLOCK_DATE_VISIBILITY_COUNT);
}

#if IS_ENABLED(CONFIG_SETTINGS)
static int clock_cfg_settings_set(const char *key, size_t len, settings_read_cb read_cb,
                                  void *cb_arg) {
    struct ui_d_clock_cfg loaded;
    int err = zmk_settings_blob_read(key, len, read_cb, cb_arg, CLOCK_SETTINGS_KEY, &loaded,
                                     sizeof(loaded), "clock config");

    if (err <= 0) {
        return err;
    }

    clock_cfg_sanitize_all(&loaded);
    clock_cfg = loaded;
    clock_cfg_valid = true;

    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(ui_link_clock_cfg, CLOCK_SETTINGS_SUBTREE, NULL,
                               clock_cfg_settings_set, NULL, NULL);
#endif /* CONFIG_SETTINGS */

static void publish_clock_cfg(void) {
    if (clock_cfg_valid) {
        ui_send(UI_T_D_CLOCK_CFG, &clock_cfg, sizeof(clock_cfg));
    }
}

static void clock_cfg_update(const struct ui_d_clock_cfg *cfg) {
    clock_cfg = *cfg;
    clock_cfg_valid = true;

#if IS_ENABLED(CONFIG_SETTINGS)
    zmk_settings_blob_save(CLOCK_SETTINGS_SUBTREE "/" CLOCK_SETTINGS_KEY, &clock_cfg,
                           sizeof(clock_cfg), "clock config");
#endif
    /* Echo down: the UI core applied optimistically on tap and follows
     * the sanitized truth from here.
     */
    ui_send(UI_T_D_CLOCK_CFG, &clock_cfg, sizeof(clock_cfg));
}
#else /* this core owns the clock screen: the seam is the screen's own setter */
static void publish_clock_cfg(void) {
    struct zmk_display_clock_config c;

    if (zmk_display_clock_config_get(&c) != 0) {
        return;
    }

    struct ui_d_clock_cfg m = {
        .layout = c.layout,
        .clock_style = c.clock_style,
        .calendar_style = c.calendar_style,
        .hour_format = c.hour_format,
        .hour_indicator = c.hour_indicator,
        .date_format = c.date_format,
        .date_visibility = c.date_visibility,
    };

    ui_send(UI_T_D_CLOCK_CFG, &m, sizeof(m));
}

static void clock_cfg_update(const struct ui_d_clock_cfg *cfg) {
    struct zmk_display_clock_config next = {
        .layout = cfg->layout,
        .clock_style = cfg->clock_style,
        .calendar_style = cfg->calendar_style,
        .hour_format = cfg->hour_format,
        .hour_indicator = cfg->hour_indicator,
        .date_format = cfg->date_format,
        .date_visibility = cfg->date_visibility,
    };

    zmk_display_clock_config_set(&next); /* persists + raises; our listener republishes */
}
#endif

/*
 * Theme persistence: the UI image owns the live theme but not flash, so
 * every glass-side (or Studio) change arrives here to be saved, and the
 * saved copy rides every resync back down. The 15-byte blob is opaque
 * to this core — the layout contract lives in protocol.h.
 */
#define UI_THEME_SETTINGS_SUBTREE "zmk/ui/theme"
#define UI_THEME_SETTINGS_KEY "config"

static struct ui_d_theme cached_theme;
static bool cached_theme_valid;

#if IS_ENABLED(CONFIG_SETTINGS)
static int theme_settings_set(const char *key, size_t len, settings_read_cb read_cb,
                              void *cb_arg) {
    struct ui_d_theme loaded;
    int err = zmk_settings_blob_read(key, len, read_cb, cb_arg, UI_THEME_SETTINGS_KEY, &loaded,
                                     sizeof(loaded), "UI theme");

    if (err <= 0) {
        return err;
    }

    cached_theme = loaded;
    cached_theme_valid = true;

    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(ui_link_theme, UI_THEME_SETTINGS_SUBTREE, NULL,
                               theme_settings_set, NULL, NULL);
#endif /* CONFIG_SETTINGS */

static void publish_theme(void) {
    if (cached_theme_valid) {
        ui_send(UI_T_D_THEME, &cached_theme, sizeof(cached_theme));
    }
}

/* ---------------------------------------------------------------------
 * Anim persistence, same shape as the theme's: the UI image owns the
 * live anim state but not the settings store, so its changes arrive here
 * to be saved and the saved copy rides every resync back down.
 * ------------------------------------------------------------------- */
#define UI_ANIM_SETTINGS_SUBTREE "zmk/ui/anim"
#define UI_ANIM_SETTINGS_KEY "config"

static struct ui_d_anim_cfg cached_anim;
static bool cached_anim_valid;

#if IS_ENABLED(CONFIG_SETTINGS)
static int anim_settings_set(const char *key, size_t len, settings_read_cb read_cb,
                             void *cb_arg) {
    struct ui_d_anim_cfg loaded;
    int err = zmk_settings_blob_read(key, len, read_cb, cb_arg, UI_ANIM_SETTINGS_KEY, &loaded,
                                     sizeof(loaded), "UI anim");

    if (err <= 0) {
        return err;
    }

    cached_anim = loaded;
    cached_anim_valid = true;

    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(ui_link_anim, UI_ANIM_SETTINGS_SUBTREE, NULL, anim_settings_set,
                               NULL, NULL);
#endif /* CONFIG_SETTINGS */

static void publish_anim(void) {
    if (cached_anim_valid) {
        ui_send(UI_T_D_ANIM, &cached_anim, sizeof(cached_anim));
    }
}

/* The anim engine — and with it the active asset — lives on the UI core, so
 * listAssets on this core can only report the mirror the peer uplinks. Empty
 * until the first anim config change or a settings restore. */
const char *zmk_ui_state_client_active_asset(void) {
    return cached_anim_valid ? cached_anim.active : "";
}

/* ---------------------------------------------------------------------
 * Asset store: the UI core reads the partition through an aperture this
 * core installs (assets_xip_host.c) and cannot see a commit otherwise, so
 * every store change is announced. A frame refused while the peer was
 * parked is healed by the next resync, which also carries the aperture
 * being installed at boot.
 * ------------------------------------------------------------------- */
#if IS_ENABLED(CONFIG_ZMK_ASSETS)
static void publish_assets(void) {
#if IS_ENABLED(CONFIG_ZMK_ASSETS_XIP_HOST)
    /* The peer must not read the aperture before this core has it mapped: a
     * changed-note that arrives earlier makes it mark an unmapped window
     * live. The install raises this event once after verification, and a
     * note lost before the transport is up is healed by the resync that
     * follows the peer's READY.
     */
    if (!zmk_assets_xip_installed(NULL, NULL, NULL)) {
        return;
    }
#endif
    uint8_t gen = (uint8_t)zmk_assets_generation();

    ui_send(UI_T_D_ASSETS_CHANGED, &gen, sizeof(gen));
}

static int assets_listener(const zmk_event_t *eh) {
    const struct zmk_assets_changed *ev = as_zmk_assets_changed(eh);

    /* QUIESCE is a request to this core's own players; the peer only needs
     * to know when a new generation is live. */
    if (ev != NULL && ev->reason == ZMK_ASSETS_CHANGED) {
        publish_assets();
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(ui_link_assets, assets_listener);
ZMK_SUBSCRIPTION(ui_link_assets, zmk_assets_changed);
#endif /* CONFIG_ZMK_ASSETS */

/* This core is the source of these, so re-publishing them is always safe — that is
 * what heals a frame dropped while the peer was parked for a flash op.
 */
static void resync_host_state(void) {
    publish_keymap_layers();
    publish_layers();
    publish_macros();
    publish_pomo();
    publish_stats();
    publish_battery();
    zmk_ui_state_client_publish_time();
#if IS_ENABLED(CONFIG_ZMK_ASSETS)
    publish_assets();
#endif
}

void zmk_ui_state_client_resync(bool with_peer_state) {
    resync_host_state();

    if (!with_peer_state) {
        return;
    }

    /* The UI core authors these and this core only persists the echo, so its own
     * copy is the truth until it is gone (a reboot or a `ui restart`).
     */
    publish_display_cfg();
    publish_clock_cfg();
    publish_theme();
    publish_anim();
}

/* ---------------------------------------------------------------------
 * Event listeners
 * ------------------------------------------------------------------- */

static int position_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    if (ev != NULL) {
        struct ui_d_position p = {
            .position = ev->position,
            .state = ev->state ? 1 : 0,
        };

        ui_send(UI_T_D_POSITION, &p, sizeof(p));
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(ui_link_pos, position_listener);
ZMK_SUBSCRIPTION(ui_link_pos, zmk_position_state_changed);

static int layer_listener(const zmk_event_t *eh) {
    const struct zmk_layer_state_changed *ev = as_zmk_layer_state_changed(eh);

    if (ev != NULL) {
        struct ui_d_layer l = {
            .layer = (uint8_t)ev->layer,
            .state = ev->state ? 1 : 0,
        };

        ui_send(UI_T_D_LAYER, &l, sizeof(l));
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(ui_link_layer, layer_listener);
ZMK_SUBSCRIPTION(ui_link_layer, zmk_layer_state_changed);

static int keymap_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    publish_keymap_layers();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(ui_link_keymap, keymap_listener);
ZMK_SUBSCRIPTION(ui_link_keymap, zmk_keymap_changed);

static int pomo_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    publish_pomo();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(ui_link_pomo, pomo_listener);
ZMK_SUBSCRIPTION(ui_link_pomo, zmk_pomo_state_changed);

static int stats_cfg_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    publish_stats();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(ui_link_statscfg, stats_cfg_listener);
ZMK_SUBSCRIPTION(ui_link_statscfg, zmk_stats_config_changed);

static int display_cfg_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    publish_display_cfg();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(ui_link_dispcfg, display_cfg_listener);
ZMK_SUBSCRIPTION(ui_link_dispcfg, zmk_display_config_changed);

/* ---------------------------------------------------------------------
 * Periodic refresh: countdown/clock/stats have no per-change events and
 * 250 ms keeps the digits live on the server. One slot each, trivial.
 * ------------------------------------------------------------------- */

static void refresh_fn(struct k_work *work);

K_WORK_DELAYABLE_DEFINE(ui_refresh_work, refresh_fn);

static void refresh_fn(struct k_work *work) {
    ARG_UNUSED(work);
    publish_pomo();
    publish_stats();
    publish_battery();
    k_work_reschedule(&ui_refresh_work, K_MSEC(250));
}

static int ui_state_client_init(void) {
    k_work_reschedule(&ui_refresh_work, K_MSEC(250));
    return 0;
}

SYS_INIT(ui_state_client_init, APPLICATION, 90);

/* ---------------------------------------------------------------------
 * UP direction: commands from the UI image, applied to the real
 * subsystems exactly as if a hardware key or local UI action occurred.
 * ------------------------------------------------------------------- */

bool zmk_ui_state_client_rx(uint8_t type, const uint8_t *payload, uint16_t len) {
    switch (type) {
    case UI_T_U_POSITION: {
        if (len != sizeof(struct ui_u_position)) {
            return true;
        }
        const struct ui_u_position *m = (const struct ui_u_position *)payload;
        struct zmk_position_state_changed ev = {
            .source = ZMK_POSITION_STATE_CHANGE_SOURCE_LOCAL,
            .position = m->position,
            .state = m->state != 0,
            .timestamp = m->timestamp,
        };

        raise_zmk_position_state_changed(ev);
        break;
    }
    case UI_T_U_LAYER_TO: {
        if (len != 1) {
            return true;
        }
        zmk_keymap_layer_index_t idx = payload[0];
        zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(idx);

        if (id != ZMK_KEYMAP_LAYER_ID_INVAL) {
            zmk_keymap_layer_to(id, false);
        }
        break;
    }
    case UI_T_U_POMO_CMD: {
        if (len != 1) {
            return true;
        }
        switch (payload[0]) {
        case UI_POMO_START:
            zmk_pomo_start();
            break;
        case UI_POMO_PAUSE:
            zmk_pomo_pause();
            break;
        case UI_POMO_RESUME:
            zmk_pomo_resume();
            break;
        case UI_POMO_CANCEL:
            zmk_pomo_cancel();
            break;
        default:
            break;
        }
        break;
    }
    case UI_T_U_DISPLAY_CFG_SET: {
        if (len != sizeof(struct ui_d_display_cfg)) {
            return true;
        }
        const struct ui_d_display_cfg *m = (const struct ui_d_display_cfg *)payload;
        struct zmk_display_config cfg = {
            .brightness_pct = m->brightness_pct,
            .dim_pct = m->dim_pct,
            .dim_timeout_ms = m->dim_timeout_ms,
            .blank_timeout_ms = m->blank_timeout_ms,
        };

        display_cfg_update(&cfg); /* persists + re-raises to the mirror */
        break;
    }
    case UI_T_U_STATS_CFG_SET: {
        if (len != sizeof(struct ui_d_stats_cfg)) {
            return true;
        }
#if IS_ENABLED(CONFIG_ZMK_STATS)
        const struct ui_d_stats_cfg *m = (const struct ui_d_stats_cfg *)payload;
        struct zmk_stats_config cfg = {.layout = m->layout};

        memcpy(cfg.metric_ids, m->metric_ids, MIN(sizeof(cfg.metric_ids), sizeof(m->metric_ids)));

        /* Clamp + persist + raise: the stats listener republishes the
         * stored truth down, which is what repaints the UI core.
         */
        zmk_stats_config_set(&cfg);
#endif
        break;
    }
    case UI_T_U_CLOCK_CFG_SET: {
        if (len != sizeof(struct ui_d_clock_cfg)) {
            return true;
        }
        clock_cfg_update((const struct ui_d_clock_cfg *)payload);
        break;
    }
    case UI_T_U_RPC:
#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC_UI_TUNNEL)
        zmk_ui_link_rpc_tunnel_rx(payload, len);
#endif
        break;
    case UI_T_U_THEME_SET: {
        if (len != sizeof(struct ui_d_theme)) {
            return true;
        }
        memcpy(&cached_theme, payload, sizeof(cached_theme));
        cached_theme_valid = true;

        if (IS_ENABLED(CONFIG_SETTINGS)) {
            zmk_settings_blob_save(UI_THEME_SETTINGS_SUBTREE "/" UI_THEME_SETTINGS_KEY, payload,
                                   len, "UI theme");
        }
        break;
    }
    case UI_T_U_ANIM_SET: {
        if (len != sizeof(struct ui_d_anim_cfg)) {
            return true;
        }
        memcpy(&cached_anim, payload, sizeof(cached_anim));
        cached_anim_valid = true;

        if (IS_ENABLED(CONFIG_SETTINGS)) {
            zmk_settings_blob_save(UI_ANIM_SETTINGS_SUBTREE "/" UI_ANIM_SETTINGS_KEY, payload,
                                   len, "UI anim");
        }
        break;
    }
    default:
        return false;
    }
    return true;
}

#endif /* CONFIG_ZMK_UI_REMOTE */
