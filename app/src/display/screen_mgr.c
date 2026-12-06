/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Screen manager + touch shell; its activity signal is touch, not keypress.
 *
 * Swipes are recognised from the raw Zephyr input events of the touch device,
 * not LVGL gestures: LVGL 9.5 needs CONFIG_LV_USE_GESTURE_RECOGNITION (and
 * LV_USE_FLOAT) for LV_EVENT_GESTURE, and on a ~16 fps full-refresh panel a
 * flick-following scroll container repaints worse than one discrete move
 * animation. Those events also reset the idle timer and feed LVGL's pointer.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <lvgl.h>

#include <zmk/assets.h>
#include <zmk/display.h>
#include <zmk/display/display_config.h>
#include <zmk/display/screens.h>
#include <zmk/events/display_config_changed.h>
#include <zmk/events/screen_changed.h>

#include "styles.h"
#include "ui_helpers.h"
#include "debug_layout.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include <zmk/settings_blob.h>

#if IS_ENABLED(CONFIG_AXS15231B_TOUCH) && IS_ENABLED(CONFIG_ZMK_DISPLAY_DEBUG_OVERLAY_TOUCH)
/* Only the debug overlay reads the controller's watchdog counters. */
#include <zmk/axs15231b_recovery.h>
#endif

#define MAX_SCREENS CONFIG_ZMK_DISPLAY_SCREEN_MGR_MAX_SCREENS

/* A swipe must travel this far horizontally and be mostly horizontal. */
#define SWIPE_MIN_DX (ZMK_GRID_UNIT * 8) /* 64 px */

/* Screen registry (sorted view of the linker section) */

static const struct zmk_display_screen *registry[MAX_SCREENS];
static int registry_count;

static int screen_find_locked(const char *name) {
    for (int i = 0; i < registry_count; i++) {
        if (strcmp(registry[i]->name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void registry_collect(void) {
    const struct zmk_display_screen *s;
    int insertion, shift;

    registry_count = 0;
    STRUCT_SECTION_FOREACH(zmk_display_screen, item) {
        if (registry_count >= MAX_SCREENS) {
            LOG_WRN("more than %d screens registered; extra ignored", MAX_SCREENS);
            break;
        }
        registry[registry_count++] = item;
    }

    /* Insertion sort by `order`: page order independent of link order. */
    for (insertion = 1; insertion < registry_count; insertion++) {
        s = registry[insertion];
        for (shift = insertion; shift > 0 && registry[shift - 1]->order > s->order; shift--) {
            registry[shift] = registry[shift - 1];
        }
        registry[shift] = s;
    }

    for (int i = 0; i < registry_count; i++) {
        LOG_INF("screen[%d] = %s", i, registry[i]->name);
    }
}

int zmk_display_screen_count(void) { return registry_count; }

const struct zmk_display_screen *zmk_display_screen_get(int index) {
    if (index < 0 || index >= registry_count) {
        return NULL;
    }
    return registry[index];
}

int zmk_display_screen_find(const char *name) { return screen_find_locked(name); }

/* Pages, page dots, and navigation (display work queue only) */

struct page {
    lv_obj_t *obj;               /* NULL until the page is first shown */
    lv_obj_t *dots[MAX_SCREENS]; /* page-dot pips, NULL if count == 1  */
};

static struct page pages[MAX_SCREENS];
static lv_obj_t *splash_page;

static atomic_t current_idx = ATOMIC_INIT(0);
static atomic_t pending_nav = ATOMIC_INIT(-1);
/* Static K_WORK_DEFINE: a submit before init must find a valid handler. */
static void nav_work_cb(struct k_work *work);
K_WORK_DEFINE(display_nav_work, nav_work_cb);

static void build_dots(struct page *page, int index) {
    int n = registry_count;
    int dot = ZMK_GRID_UNIT; /* 8 px pips                        */
    int gap = ZMK_GRID_UNIT; /* one grid unit between them       */
    int hor_res = lv_display_get_horizontal_resolution(lv_display_get_default());
    int total = n * dot + (n - 1) * gap;
    int x = (hor_res - total) / 2;

    for (int i = 0; i < n; i++) {
        lv_obj_t *pip = lv_obj_create(page->obj);
        lv_obj_remove_style_all(pip);
        /* Hint pips must never eat a page's touch (plain lv_obj is clickable). */
        lv_obj_remove_flag(pip, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(pip, dot, dot);
        lv_obj_set_style_radius(pip, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(pip, LV_OPA_COVER, 0);
        /* Pip centres align to BOTTOM_MID: exact pixels without flex math. */
        lv_obj_align(pip, LV_ALIGN_BOTTOM_MID, x + i * (dot + gap) + dot / 2 - hor_res / 2,
                     -ZMK_GRID_MARGIN / 2);
        lv_obj_add_style(pip,
                         i == index ? zmk_display_style(ZMK_STYLE_ACCENT)
                                    : zmk_display_style(ZMK_STYLE_INACTIVE),
                         0);
        page->dots[i] = pip;
    }
}

static void restyle_dots(int index) {
    for (int p = 0; p < MAX_SCREENS; p++) {
        struct page *page = &pages[p];
        if (page->obj == NULL || page->dots[0] == NULL) {
            continue;
        }
        for (int i = 0; i < registry_count; i++) {
            if (page->dots[i] == NULL) {
                continue;
            }
            lv_obj_remove_style(page->dots[i], zmk_display_style(ZMK_STYLE_ACCENT), 0);
            lv_obj_remove_style(page->dots[i], zmk_display_style(ZMK_STYLE_INACTIVE), 0);
            lv_obj_add_style(page->dots[i],
                             i == index ? zmk_display_style(ZMK_STYLE_ACCENT)
                                        : zmk_display_style(ZMK_STYLE_INACTIVE),
                             0);
        }
    }
}

/* Dots are a hint: shown when a navigation lands, auto-hidden after a beat.
 * Hiding covers every cached page, because mid-slide the outgoing page's row is
 * still on screen and both rows must go quiet together. */
#define DOTS_HINT_MS 2000

static void dots_set_visible(bool vis) {
    for (int p = 0; p < MAX_SCREENS; p++) {
        struct page *page = &pages[p];

        if (page->obj == NULL || page->dots[0] == NULL) {
            continue;
        }
        for (int i = 0; i < registry_count; i++) {
            if (page->dots[i] != NULL) {
                lv_obj_set_flag(page->dots[i], LV_OBJ_FLAG_HIDDEN, !vis);
            }
        }
    }
}

static void dots_hide_work_cb(struct k_work *work);
K_WORK_DEFINE(display_dots_hide_work, dots_hide_work_cb);

static void dots_hide_timer_cb(struct k_timer *timer) {
    ARG_UNUSED(timer);
    k_work_submit_to_queue(zmk_display_work_q(), &display_dots_hide_work);
}
K_TIMER_DEFINE(display_dots_hide_timer, dots_hide_timer_cb, NULL);

static void dots_hide_work_cb(struct k_work *work) {
    ARG_UNUSED(work);
    dots_set_visible(false);
}

static void dots_show_and_hint(void) {
    dots_set_visible(true);
    /* One-shot re-arm: every navigation restarts the beat. */
    k_timer_start(&display_dots_hide_timer, K_MSEC(DOTS_HINT_MS), K_NO_WAIT);
}

/* ------------------------------------------------------------------ */
/* Bench overlay: on-glass touch readout                               */
/* ------------------------------------------------------------------ */
/* Behind CONFIG_ZMK_DISPLAY_DEBUG_OVERLAY_TOUCH: it paints over every page and
 * adds a page to the swipe order. The stubs at the end of the block keep the
 * call sites in page_get(), nav_apply() and mgr_touch_cb() readable either way. */

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_DEBUG_OVERLAY_TOUCH)

static atomic_t dbg_events;
static atomic_t dbg_swipes;
static atomic_t dbg_pressed;
static atomic_t dbg_x;
static atomic_t dbg_y;
static char dbg_verdict[48] = "-";
#if IS_ENABLED(CONFIG_AXS15231B_TOUCH)
static lv_obj_t *dbg_big;
static lv_obj_t *dbg_dot;
#endif

/* One label per page, refreshed in one pass (A06). */
#define DBG_LABELS_MAX 8
static lv_obj_t *dbg_labels[DBG_LABELS_MAX];

static void dbg_refresh_fn(struct k_work *work);
K_WORK_DEFINE(dbg_overlay_work, dbg_refresh_fn);

/* What the swipe math decided is the whole point of the overlay. */
#define DBG_VERDICT(...) snprintk(dbg_verdict, sizeof(dbg_verdict), __VA_ARGS__)
#define DBG_SWIPE() atomic_inc(&dbg_swipes)

static void dbg_overlay_on_delete(lv_event_t *e) {
    lv_obj_t *obj = lv_event_get_target(e);

    for (int i = 0; i < DBG_LABELS_MAX; i++) {
        if (dbg_labels[i] == obj) {
            dbg_labels[i] = NULL;
            return;
        }
    }
}

static void touch_dbg_overlay_create(lv_obj_t *parent) {
    for (int i = 0; i < DBG_LABELS_MAX; i++) {
        if (dbg_labels[i] == NULL) {
            dbg_labels[i] = lv_label_create(parent);
            lv_obj_add_event_cb(dbg_labels[i], dbg_overlay_on_delete, LV_EVENT_DELETE, NULL);
            lv_obj_set_style_text_font(dbg_labels[i], LV_FONT_DEFAULT, 0);
            lv_obj_set_style_text_color(dbg_labels[i], lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_color(dbg_labels[i], lv_color_hex(0x000000), 0);
            lv_obj_set_style_bg_opa(dbg_labels[i], LV_OPA_60, 0);
            lv_obj_set_style_pad_all(dbg_labels[i], 3, 0);
            lv_obj_align(dbg_labels[i], LV_ALIGN_TOP_LEFT, 4, 4);
            lv_label_set_text(dbg_labels[i], "touch dbg");
            break;
        }
    }
}

static void dbg_refresh_fn(struct k_work *work) {
    char buf[176];

    ARG_UNUSED(work);
    snprintk(buf, sizeof(buf), "ev%u sw%u [%s] %d,%d\n%s", (unsigned int)atomic_get(&dbg_events),
             (unsigned int)atomic_get(&dbg_swipes), atomic_get(&dbg_pressed) ? "TOUCHED" : "idle",
             (int)atomic_get(&dbg_x), (int)atomic_get(&dbg_y), dbg_verdict);
    for (int i = 0; i < DBG_LABELS_MAX; i++) {
        if (dbg_labels[i] != NULL) {
            lv_label_set_text(dbg_labels[i], buf);
        }
    }

#if IS_ENABLED(CONFIG_AXS15231B_TOUCH)
    if (dbg_big != NULL) {
        bool frozen;
        unsigned int same, stale, rec;
        uint8_t fr[8];
        int x = (int)atomic_get(&dbg_x), y = (int)atomic_get(&dbg_y);

        zmk_axs15231b_touch_status(&frozen, &same, &stale, &rec, fr);
        snprintk(buf, sizeof(buf),
                 "%s  ev%u sw%u\nstate: %s  at %d , %d\nverdict: %s\nwd %s same%u stale%u rec%u\n"
                 "%02x %02x %02x %02x %02x %02x %02x %02x",
                 frozen ? "CONTROLLER FROZEN" : "controller ok",
                 (unsigned int)atomic_get(&dbg_events), (unsigned int)atomic_get(&dbg_swipes),
                 atomic_get(&dbg_pressed) ? "TOUCHED" : "idle", x, y, dbg_verdict,
                 frozen ? "FRZ" : "ok", same, stale, rec, fr[0], fr[1], fr[2], fr[3], fr[4], fr[5],
                 fr[6], fr[7]);
        lv_label_set_text(dbg_big, buf);
        /* dbg_x/dbg_y are RAW panel coords; the dot plots the logical page. */
        int dx = x, dy = y;

        zmk_ui_touch_to_logical(&dx, &dy);
        lv_obj_set_pos(dbg_dot, dx - 8, dy - 8);
    }
#endif
}

#if IS_ENABLED(CONFIG_AXS15231B_TOUCH)
static lv_obj_t *dbg_page_create(lv_obj_t *parent) {
    dbg_big = lv_label_create(parent);
    lv_obj_add_style(dbg_big, zmk_display_style(ZMK_STYLE_TEXT_TITLE), 0);
    lv_obj_align(dbg_big, LV_ALIGN_TOP_MID, 0, ZMK_GRID_MARGIN);
    lv_label_set_text(dbg_big, "touch debug\nwaiting…");

    dbg_dot = lv_obj_create(parent);
    lv_obj_remove_style_all(dbg_dot);
    lv_obj_set_size(dbg_dot, 16, 16);
    lv_obj_set_style_radius(dbg_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dbg_dot, lv_color_hex(0xFF4040), 0);
    lv_obj_set_style_bg_opa(dbg_dot, LV_OPA_COVER, 0);

    lv_obj_t *hint = lv_label_create(parent);
    lv_obj_add_style(hint, zmk_display_style(ZMK_STYLE_TEXT_CAPTION), 0);
    lv_label_set_text(hint, "red dot follows touch (text shows raw x,y)");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -ZMK_GRID_MARGIN * 4);
    return NULL;
}

ZMK_DISPLAY_DEFINE_SCREEN(touchdbg, "dbg", dbg_page_create, 900);
#endif

/* Re-print every page's chip after a page change. */
static void touch_dbg_refresh(void) {
    k_work_submit_to_queue(zmk_display_work_q(), &dbg_overlay_work);
}

/* Raw-stream tap: position, press state, refresh every 5th event so the
 * readout adds no bus chatter. */
static void touch_dbg_event(struct input_event *evt) {
    atomic_inc(&dbg_events);
    if (evt->type == INPUT_EV_ABS) {
        if (evt->code == INPUT_ABS_X) {
            atomic_set(&dbg_x, evt->value);
        } else if (evt->code == INPUT_ABS_Y) {
            atomic_set(&dbg_y, evt->value);
        }
    } else if (evt->type == INPUT_EV_KEY && evt->code == INPUT_BTN_TOUCH) {
        atomic_set(&dbg_pressed, evt->value);
    }
    if ((unsigned int)atomic_get(&dbg_events) % 5 == 0) {
        touch_dbg_refresh();
    }
}

#else /* !CONFIG_ZMK_DISPLAY_DEBUG_OVERLAY_TOUCH */

/* The overlay is compiled out, and the verdict strings and counters with it. */
#define DBG_VERDICT(...)                                                                           \
    do {                                                                                           \
    } while (0)
#define DBG_SWIPE()                                                                                \
    do {                                                                                           \
    } while (0)

static inline void touch_dbg_overlay_create(lv_obj_t *parent) { ARG_UNUSED(parent); }
static inline void touch_dbg_refresh(void) {}
static inline void touch_dbg_event(struct input_event *evt) { ARG_UNUSED(evt); }

#endif /* CONFIG_ZMK_DISPLAY_DEBUG_OVERLAY_TOUCH */

static lv_obj_t *page_get(int index) {
    struct page *page = &pages[index];

    if (page->obj == NULL) {
        page->obj = lv_obj_create(NULL);
        /* Default-SCROLLABLE roots hijack any press that drifts past
         * scroll_limit (PRESS_LOST, tap lost), so paging stays manual. */
        lv_obj_remove_flag(page->obj, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_style(page->obj, zmk_display_style(ZMK_STYLE_SCREEN), 0);
        registry[index]->create(page->obj);
        if (registry_count > 1) {
            build_dots(page, index);
        }
        touch_dbg_overlay_create(page->obj);
        zmk_display_debug_layout_watch(page->obj);
    } else if (registry_count > 1 && page->dots[0] != NULL) {
        restyle_dots(index);
    }

    return page->obj;
}

/* Persistence helpers (defined with the home-screen block below). */
static int32_t persisted_home_idx;
static void screens_settings_save(int index);

static void nav_apply(void) {
    int target = atomic_get(&pending_nav);

    atomic_set(&pending_nav, -1);
    if (target < 0 || target >= registry_count) {
        return;
    }

    int from = atomic_get(&current_idx);
    bool from_splash = splash_page != NULL;

    if (target == from && !from_splash) {
        return;
    }

    lv_obj_t *page = page_get(target);
    lv_screen_load_anim_t anim = LV_SCREEN_LOAD_ANIM_FADE_ON;

    if (from_splash) {
        /* First real navigation tears down the splash for good. */
        splash_page = NULL;
    } else if (target > from) {
        anim = LV_SCREEN_LOAD_ANIM_MOVE_LEFT;
    } else if (target < from) {
        anim = LV_SCREEN_LOAD_ANIM_MOVE_RIGHT;
    }

    /* ~61 ms per full frame, so the animation is short; auto_del frees the
     * splash and keeps the cached pages. */
    lv_screen_load_anim(page, anim, 250, 0, from_splash);
    touch_dbg_refresh();
    atomic_set(&current_idx, target);
    restyle_dots(target);
    dots_show_and_hint();

    /* The last-shown page becomes tomorrow's home; no write when the splash
     * already landed there, and no debounce (swipes are rare for NVS). */
    if (target != persisted_home_idx) {
        persisted_home_idx = target;
        screens_settings_save(target);
    }

    LOG_INF("screen -> %d (%s)", target, registry[target]->name);

    /* The Studio `screen` mapper follows from here: every path lands in
     * nav_apply. */
    struct zmk_display_screen_changed ev = {.index = target};

    strncpy(ev.name, registry[target]->name, sizeof(ev.name) - 1);
    raise_zmk_display_screen_changed(ev);
}

static void nav_work_cb(struct k_work *work) {
    ARG_UNUSED(work);
    nav_apply();
}

int zmk_display_screen_current(void) { return atomic_get(&current_idx); }

int zmk_display_screen_goto(int index) {
    if (registry_count == 0) {
        return -ENODEV;
    }
    if (index < 0) {
        index = 0;
    }
    if (index >= registry_count) {
        index = registry_count - 1;
    }
    atomic_set(&pending_nav, index);
    k_work_submit_to_queue(zmk_display_work_q(), &display_nav_work);
    return 0;
}

int zmk_display_screen_next(void) {
    int n = registry_count;
    if (n == 0) {
        return -ENODEV;
    }
    return zmk_display_screen_goto((atomic_get(&current_idx) + 1) % n);
}

int zmk_display_screen_prev(void) {
    int n = registry_count;
    if (n == 0) {
        return -ENODEV;
    }
    return zmk_display_screen_goto((atomic_get(&current_idx) + n - 1) % n);
}

/* ------------------------------------------------------------------ */
/* Home screen persistence                                             */
/* ------------------------------------------------------------------ */
/* "Home" follows the last navigation (nav_apply re-persists it), so a reboot
 * lands where the user left off; zmk_display_screen_set_home() overrides until
 * the next swipe. */

#if IS_ENABLED(CONFIG_SETTINGS)
#define SCREENS_SETTINGS_SUBTREE "display/screens"
#define SCREENS_SETTINGS_HOME_KEY "home"

static int32_t persisted_home_idx = -1;

static int screens_settings_handle_set(const char *key, size_t len, settings_read_cb read_cb,
                                       void *cb_arg) {
    int err =
        zmk_settings_blob_read(key, len, read_cb, cb_arg, SCREENS_SETTINGS_HOME_KEY,
                               &persisted_home_idx, sizeof(persisted_home_idx), "home screen");

    if (err <= 0) {
        return err;
    }

    LOG_INF("home screen loaded from settings: %d", (int)persisted_home_idx);
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(display_screens, SCREENS_SETTINGS_SUBTREE, NULL,
                               screens_settings_handle_set, NULL, NULL);

static void screens_settings_save(int index) {
    int32_t value = index;

    zmk_settings_blob_save(SCREENS_SETTINGS_SUBTREE "/" SCREENS_SETTINGS_HOME_KEY, &value,
                           sizeof(value), "home screen");
}
#else
static int32_t persisted_home_idx = -1;
static void screens_settings_save(int index) { ARG_UNUSED(index); }
#endif /* CONFIG_SETTINGS */

int zmk_display_screen_set_home(int index) {
    if (index < 0 || index >= registry_count) {
        return -EINVAL;
    }
    persisted_home_idx = index;
    screens_settings_save(index);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Display config: backlight level + the idle rungs                    */
/* ------------------------------------------------------------------ */
/* One blob at settings "display/idle/config", seeded by the ZMK_DISPLAY_*
 * knobs. zmk_display_config_set() is the only writer (Studio RPC today), so a
 * change persists, re-applies the duty and re-arms the rungs from now. */

/* The longest dim/blank wait the device accepts; 0 means "this rung is off". */
#define DISPLAY_TIMEOUT_MAX_MS (60 * 60 * 1000)

static struct zmk_display_config display_config = {
    .brightness_pct = CONFIG_ZMK_DISPLAY_BRIGHTNESS_PCT,
    .dim_pct = CONFIG_ZMK_DISPLAY_DIM_LEVEL,
    .dim_timeout_ms = CONFIG_ZMK_DISPLAY_DIM_TIMEOUT_MS,
    .blank_timeout_ms = CONFIG_ZMK_DISPLAY_BLANK_TIMEOUT_MS,
};

#if IS_ENABLED(CONFIG_SETTINGS)
#define DISPLAY_CONFIG_SETTINGS_SUBTREE "display/idle"
#define DISPLAY_CONFIG_SETTINGS_KEY "config"
#endif

/* A dim rung brighter than the active level would make idle brighter than use,
 * so the two are clamped against each other rather than rejected. */
static uint8_t display_config_dim_pct(const struct zmk_display_config *cfg) {
    return MIN(cfg->dim_pct, cfg->brightness_pct);
}

static void display_config_clamp(struct zmk_display_config *cfg) {
    if (cfg->brightness_pct > 100) {
        cfg->brightness_pct = 100;
    }
    if (cfg->dim_pct > 100) {
        cfg->dim_pct = 100;
    }
    if (cfg->dim_timeout_ms > DISPLAY_TIMEOUT_MAX_MS) {
        cfg->dim_timeout_ms = DISPLAY_TIMEOUT_MAX_MS;
    }
    if (cfg->blank_timeout_ms > DISPLAY_TIMEOUT_MAX_MS) {
        cfg->blank_timeout_ms = DISPLAY_TIMEOUT_MAX_MS;
    }
}

int zmk_display_config_get(struct zmk_display_config *out) {
    if (out == NULL) {
        return -EINVAL;
    }
    *out = display_config;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Idle backlight policy: full -> dim -> blank, wake on touch          */
/* ------------------------------------------------------------------ */
/* The rungs come from display_config (above), so Studio can retune them; a
 * rung of 0 drops it, and a blank of 0 leaves the panel lit at the dim duty. */

enum idle_state { IDLE_ACTIVE, IDLE_DIMMED, IDLE_BLANKED };

static atomic_t state = ATOMIC_INIT(IDLE_ACTIVE);
static atomic_t last_activity_ms;
static atomic_t blank_locks;
static void idle_work_cb(struct k_work *work);
K_WORK_DEFINE(display_idle_work, idle_work_cb);

static void idle_timer_cb(struct k_timer *timer) {
    ARG_UNUSED(timer);
    k_work_submit_to_queue(zmk_display_work_q(), &display_idle_work);
}
K_TIMER_DEFINE(idle_timer, idle_timer_cb, NULL);

/*
 * Backlight PWM straight from the panel node's `pwms` (the AXS driver owns
 * only on/off; dimming needs a mid duty). 100 % duty never lit the backlight
 * through the LEDC idle level, so full on is period-1, as in the driver.
 */
#if DT_HAS_CHOSEN(zephyr_display) && DT_NODE_HAS_PROP(DT_CHOSEN(zephyr_display), pwms)
static const struct pwm_dt_spec backlight_pwm = PWM_DT_SPEC_GET(DT_CHOSEN(zephyr_display));
#define HAS_BACKLIGHT_PWM 1
#endif

static void backlight_set_percent(uint8_t percent) {
#if HAS_BACKLIGHT_PWM
    if (!pwm_is_ready_dt(&backlight_pwm)) {
        return;
    }

    uint32_t pulse = (percent >= 100) ? backlight_pwm.period - 1
                                      : (uint32_t)((uint64_t)backlight_pwm.period * percent / 100);
    int err = pwm_set_dt(&backlight_pwm, backlight_pwm.period, pulse);
    if (err) {
        LOG_WRN("backlight set %u%% failed (%d)", percent, err);
    }
#else
    ARG_UNUSED(percent);
#endif
}

/* Duty for an idle rung under the live config. BLANKED is left to
 * zmk_display_updates_stop(), which drives the panel's own blank. */
static void backlight_apply_state(enum idle_state st) {
    switch (st) {
    case IDLE_ACTIVE:
        backlight_set_percent(display_config.brightness_pct);
        break;
    case IDLE_DIMMED:
        backlight_set_percent(display_config_dim_pct(&display_config));
        break;
    case IDLE_BLANKED:
        break;
    }
}

static void set_state(enum idle_state next) {
    enum idle_state prev = atomic_get(&state);
    if (prev == next) {
        return;
    }

    if (prev == IDLE_BLANKED && next != IDLE_BLANKED) {
        /* Coming out of a blank always restarts ticking: a rung entered
         * without it would show a lit but frozen page. */
        zmk_display_updates_start();
    }

    switch (next) {
    case IDLE_ACTIVE:
        backlight_apply_state(IDLE_ACTIVE);
        break;
    case IDLE_DIMMED:
        backlight_apply_state(IDLE_DIMMED);
        break;
    case IDLE_BLANKED:
        zmk_display_updates_stop();
        break;
    }

    atomic_set(&state, next);
}

static void idle_work_cb(struct k_work *work) {
    ARG_UNUSED(work);

    uint32_t now = (uint32_t)k_uptime_get();
    int32_t idle = now - (uint32_t)atomic_get(&last_activity_ms);

    if (atomic_get(&blank_locks) > 0) {
        set_state(IDLE_ACTIVE);
        return;
    }

    /* A rung of 0 means "never": idle stops at the rung below it, so a blank
     * timeout of 0 keeps the panel lit at the dim duty (ambient-display intent). */
    if (display_config.blank_timeout_ms > 0 && idle >= (int32_t)display_config.blank_timeout_ms) {
        set_state(IDLE_BLANKED);
    } else if (display_config.dim_timeout_ms > 0 &&
               idle >= (int32_t)display_config.dim_timeout_ms) {
        set_state(IDLE_DIMMED);
    } else {
        set_state(IDLE_ACTIVE);
    }
}

/* The setter's apply: duty now, rungs re-armed from now, other clients told.
 * Runs on the caller's thread; only the LVGL/panel side needs the display
 * work queue, which set_state() already routes through. */
static void display_config_apply(void) {
    backlight_apply_state(atomic_get(&state));
    k_work_submit_to_queue(zmk_display_work_q(), &display_idle_work);

    raise_zmk_display_config_changed(
        (struct zmk_display_config_changed){.config = display_config});
}

int zmk_display_config_set(const struct zmk_display_config *next) {
    struct zmk_display_config cfg;

    if (next == NULL) {
        return -EINVAL;
    }

    cfg = *next;
    display_config_clamp(&cfg);

    if (memcmp(&cfg, &display_config, sizeof(cfg)) == 0) {
        return 0;
    }

    display_config = cfg;
    LOG_INF("display cfg <- host: bright %u%% dim %u%%/%ums blank %ums",
            display_config.brightness_pct, display_config_dim_pct(&display_config),
            display_config.dim_timeout_ms, display_config.blank_timeout_ms);

#if IS_ENABLED(CONFIG_SETTINGS)
    zmk_settings_blob_save(DISPLAY_CONFIG_SETTINGS_SUBTREE "/" DISPLAY_CONFIG_SETTINGS_KEY,
                           &display_config, sizeof(display_config), "display config");
#endif
    display_config_apply();
    return 0;
}

#if IS_ENABLED(CONFIG_SETTINGS)
static int display_config_settings_handle_set(const char *key, size_t len,
                                              settings_read_cb read_cb, void *cb_arg) {
    struct zmk_display_config loaded;
    int err = zmk_settings_blob_read(key, len, read_cb, cb_arg, DISPLAY_CONFIG_SETTINGS_KEY,
                                     &loaded, sizeof(loaded), "display config");

    if (err <= 0) {
        return err;
    }

    display_config_clamp(&loaded);
    display_config = loaded;
    LOG_INF("display config loaded: bright %u%% dim %u%%", loaded.brightness_pct, loaded.dim_pct);
    display_config_apply();
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(display_idle, DISPLAY_CONFIG_SETTINGS_SUBTREE, NULL,
                               display_config_settings_handle_set, NULL, NULL);
#endif /* CONFIG_SETTINGS */

static void touch_activity(void) {
    atomic_set(&last_activity_ms, (int32_t)(uint32_t)k_uptime_get());
    if (atomic_get(&state) != IDLE_ACTIVE) {
        k_work_submit_to_queue(zmk_display_work_q(), &display_idle_work);
    }
}

void zmk_display_backlight_wake(void) { touch_activity(); }

void zmk_display_blank_lock(void) {
    atomic_inc(&blank_locks);
    touch_activity();
}

void zmk_display_blank_unlock(void) {
    if (atomic_get(&blank_locks) > 0) {
        atomic_dec(&blank_locks);
    }
    /* Re-arm the timers from now so an unlock does not blank instantly. */
    touch_activity();
}

/* Touch: swipe gestures + the activity signal */

static struct {
    bool pressed;
    uint16_t x, y; /* logical (post-rotation) for the swipe math */
    uint16_t start_x, start_y;
    uint16_t raw_x, raw_y; /* last raw pair, for the axis remap */
} touch;

/* The driver reports raw panel coordinates; the swipe contract is about the
 * logical screen, so remap first (ui_helpers.h). */
static void touch_raw_updated(uint16_t value, bool is_x) {
    int32_t lx, ly;

    if (is_x) {
        touch.raw_x = value;
    } else {
        touch.raw_y = value;
    }
    lx = touch.raw_x;
    ly = touch.raw_y;
    zmk_ui_touch_to_logical(&lx, &ly);
    touch.x = (uint16_t)lx;
    touch.y = (uint16_t)ly;
}

static void mgr_touch_cb(struct input_event *evt, void *user_data) {
    ARG_UNUSED(user_data);

    /* Debug overlay: live counters, throttled refresh. */
    touch_dbg_event(evt);

    switch (evt->type) {
    case INPUT_EV_ABS:
        if (evt->code == INPUT_ABS_X) {
            touch_raw_updated(evt->value, true);
        } else if (evt->code == INPUT_ABS_Y) {
            touch_raw_updated(evt->value, false);
        } else {
            break;
        }
        touch_activity();
        if (!touch.pressed) {
            /* Coords can arrive with/before the press: latch a start point. */
            touch.start_x = touch.x;
            touch.start_y = touch.y;
        }
        break;

    case INPUT_EV_KEY:
        if (evt->code != INPUT_BTN_TOUCH) {
            break;
        }
        touch_activity();
        if (evt->value) {
            /* BTN_TOUCH=1 arrives on every pressed frame (polled driver): latch
             * only on the press edge, or the start chases the finger. */
            if (!touch.pressed) {
                touch.pressed = true;
                touch.start_x = touch.x;
                touch.start_y = touch.y;
                DBG_VERDICT("press @%d,%d tracking…", touch.start_x,
                            touch.start_y); /* TEMP debug overlay */
            }
        } else if (touch.pressed) {
            int32_t dx = (int32_t)touch.x - (int32_t)touch.start_x;
            int32_t dy = (int32_t)touch.y - (int32_t)touch.start_y;
            int32_t adx = dx < 0 ? -dx : dx;
            int32_t ady = dy < 0 ? -dy : dy;

            touch.pressed = false;
            /* Debug overlay: verdict plus the deciding math. */
            if (adx >= SWIPE_MIN_DX && adx >= 2 * ady) {
                DBG_SWIPE();
                DBG_VERDICT("SWIPE %s dx%ld dy%ld ok(%ld>=64,%ld>%ld)", dx < 0 ? "next>" : "<prev",
                            (long)dx, (long)dy, (long)adx, (long)adx, (long)(2 * ady));
                /* Finger moves right = reveal the page to the left. */
                if (dx < 0) {
                    zmk_display_screen_next();
                } else {
                    zmk_display_screen_prev();
                }
            } else if (adx < 25 && ady < 25) {
                DBG_VERDICT("TAP dx%ld dy%ld (<24 each)", (long)dx, (long)dy);
            } else if (adx < SWIPE_MIN_DX) {
                DBG_VERDICT("NO dx%ld<64 dy%ld", (long)dx, (long)dy);
            } else {
                DBG_VERDICT("NO vert dx%ld<2*dy%ld", (long)dx, (long)ady);
            }
        }
        break;
    }
}
INPUT_CALLBACK_DEFINE(NULL, mgr_touch_cb, NULL);

/* Boot splash -> home */

/* Implemented in boot_screen.c. */
lv_obj_t *zmk_display_boot_screen_create(void);

#define IDLE_POLICY_PERIOD_MS 250

static int splash_home_idx;
static void splash_done_work_cb(struct k_work *work);
K_WORK_DEFINE(display_splash_done_work, splash_done_work_cb);

static void splash_done_work_cb(struct k_work *work) {
    ARG_UNUSED(work);
    atomic_set(&pending_nav, splash_home_idx);
    nav_apply();
}

static void splash_timer_cb(struct k_timer *timer) {
    ARG_UNUSED(timer);
    k_work_submit_to_queue(zmk_display_work_q(), &display_splash_done_work);
}
K_TIMER_DEFINE(splash_timer, splash_timer_cb, NULL);

/* Init */

int zmk_display_screen_mgr_init(void) {
    int home_idx = 0;

    /* Probe the store before any gif opens: its SYS_INIT runs at APPLICATION
     * priority, which need not precede this first page build. Builds without
     * the asset store (e.g. the AMP UI image, where flash belongs to the host
     * core) must still link — the seam is optional, not universal. */
    if (IS_ENABLED(CONFIG_ZMK_ASSETS)) {
        zmk_assets_probe_early();
    }

    if (!IS_ENABLED(CONFIG_ZMK_TAB1A_APPCPU_SKIP_UI_INDEV)) {
        zmk_ui_indev_init(); /* clickable widgets need LVGL pointer events */
    }

    registry_collect();
    if (registry_count == 0) {
        LOG_ERR("screen manager: no screens registered");
        return -ENODEV;
    }

    if (persisted_home_idx >= 0 && persisted_home_idx < registry_count) {
        home_idx = persisted_home_idx;
    }
    atomic_set(&current_idx, home_idx);

    atomic_set(&last_activity_ms, (int32_t)(uint32_t)k_uptime_get());

    if (CONFIG_ZMK_DISPLAY_BOOT_SPLASH_MS > 0) {
        splash_page = zmk_display_boot_screen_create();
        touch_dbg_overlay_create(splash_page); /* TEMP debug overlay (A06) */
        zmk_display_debug_layout_watch(splash_page);
        splash_home_idx = home_idx;
        /* nav_apply() loads home and frees the splash when it expires. */
        lv_screen_load(splash_page);
        k_timer_start(&splash_timer, K_MSEC(CONFIG_ZMK_DISPLAY_BOOT_SPLASH_MS), K_NO_WAIT);
    } else {
        atomic_set(&pending_nav, home_idx);
        k_work_submit_to_queue(zmk_display_work_q(), &display_nav_work);
    }

    /* The idle policy may run during the splash; its shortest timeout is
     * minutes away. */
    k_timer_start(&idle_timer, K_MSEC(IDLE_POLICY_PERIOD_MS), K_MSEC(IDLE_POLICY_PERIOD_MS));

    return 0;
}
