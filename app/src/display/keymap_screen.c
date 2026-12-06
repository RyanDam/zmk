/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Key matrix screen. The tab's keys are real keymap positions (zmk-config
 * cobantab1a.keymap, 4x4): row 0 (0..3) are the physical keys and are never
 * drawn; this page renders the 12 virtual positions (4..15).
 *
 * A tile touch raises zmk_position_state_changed() at the touch edges, so
 * press, hold, tap-hold, layermasks and macros behave exactly like a physical
 * key; tile flash follows the resulting key events, so hardware keys and Studio
 * edits light the grid too. Layer switching is the bottom pip row (tap pip n ->
 * layer n). One matrix, one source of truth: no parallel vkeymap model.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <lvgl.h>

#include <zmk/behavior_dynamic_macro.h>
#include <zmk/display.h>
#include <zmk/display/screens.h>
#include <zmk/events/keymap_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h>

#include <dt-bindings/zmk/hid_usage.h>
#include <dt-bindings/zmk/hid_usage_pages.h>

#include "key_labels.h"
#include "styles.h"

#include "tile_label.h"
#include <zmk/ui_state_remote.h>
#include "../ui_link/protocol.h" /* enum ui_tile_color */
#include "ui_helpers.h"
#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)
#include "anim.h"
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define PAGE_NAME "keymap"

/* Keep in step with the zmk-config matrix: 0..3 physical (not drawn), the
 * 3x4 grid is 4..15. */
#define ZMK_PHYS_ROW 4
#define ZMK_VKEY_ROWS 3
#define ZMK_VKEY_COLS 4
#define ZMK_VKEY_CELLS (ZMK_VKEY_ROWS * ZMK_VKEY_COLS)
BUILD_ASSERT(ZMK_PHYS_ROW + ZMK_VKEY_CELLS == ZMK_KEYMAP_LEN,
             "screen grid + physical row must match the keymap size");

#define TILE_GAP ZMK_GRID_UNIT                             /* 8 px  */
#define TILE_W                                               \
    ((ZMK_GRID_SCREEN_W - ZMK_GRID_UNIT * 3 -               \
      (ZMK_VKEY_COLS - 1) * TILE_GAP) / ZMK_VKEY_COLS)       /* 108  */
#define TILE_H (TILE_W - ZMK_GRID_UNIT * 4)                 /* 76    */
#define GRID_X                                                \
    ((ZMK_GRID_SCREEN_W -                                     \
      (ZMK_VKEY_COLS * TILE_W + (ZMK_VKEY_COLS - 1) * TILE_GAP)) / 2)
#define GRID_Y ZMK_GRID_UNIT /* keys to the top (owner pass 5)    */
#define GRID_BOT (GRID_Y + ZMK_VKEY_ROWS * TILE_H + (ZMK_VKEY_ROWS - 1) * TILE_GAP)
/* Indicator band = the whole strip under the grid. It is invisible, but it is
 * the region the pips' click padding may spread into: lv_indev_search_obj only
 * looks at children for a point inside the PARENT's own box, so pad reaching
 * past dots_row would be dead glass.
 */
#define BAND_H (ZMK_GRID_SCREEN_H - GRID_BOT)
BUILD_ASSERT(BAND_H >= ZMK_GRID_UNIT * 4, "indicator band must hold a pip and its click pad");

static lv_obj_t *screen_root;
static lv_obj_t *tiles[ZMK_VKEY_CELLS];
static lv_obj_t *tile_labels[ZMK_VKEY_CELLS];
static char tile_cache[ZMK_VKEY_CELLS][16];
static bool tile_lit[ZMK_VKEY_CELLS];
static lv_obj_t *dots_row;
static lv_obj_t *dots[ZMK_KEYMAP_LAYERS_LEN];
static lv_obj_t *dots_num[ZMK_KEYMAP_LAYERS_LEN];
static bool dot_active_cache[ZMK_KEYMAP_LAYERS_LEN];
static unsigned int dot_count;

/* Firing: touch edges -> real key positions */

/* Ring so two fast taps cannot rebind a pending edge. The timestamp is taken at
 * the touch edge (LVGL thread) and executed on the display work queue, the same
 * context a kscan driver raises from. */
struct key_edge {
    uint32_t position;
    bool pressed;
    int64_t timestamp;
};

#define EDGE_RING 8
static struct key_edge edges[EDGE_RING];
static uint8_t edges_in, edges_out;

/* Per-position held state: post_edge mirrors the kscan contract (edges only on
 * real transitions). Without it LVGL's PRESS_LOST + RELEASED pair fires two
 * releases, and unpaired edges corrupt per-position layer state and leave keys
 * stuck in HID reports. */
static bool edge_held[ZMK_PHYS_ROW + ZMK_VKEY_CELLS];

ZMK_UI_WORK_DEFINE(edge_work, edge_work_cb) {
    ARG_UNUSED(work);
    while (edges_out != edges_in) {
        struct key_edge *e = &edges[edges_out];

        edges_out = (edges_out + 1) % EDGE_RING;

        /* Seam call: locally on the host core, UP the UI bus when this
         * screen runs on the UI core (hold-tap needs the stored edge
         * timestamp, not "now" at drain time).
         */
        zmk_ui_remote_send_position_at(e->position, e->pressed, e->timestamp);
    }
}

static void post_edge(uint32_t position, bool pressed) {
    struct key_edge *slot;

    if (position >= ARRAY_SIZE(edge_held) || edge_held[position] == pressed) {
        return;
    }
    edge_held[position] = pressed;

    slot = &edges[edges_in];
    slot->position = position;
    slot->pressed = pressed;
    slot->timestamp = k_uptime_get();
    edges_in = (edges_in + 1) % EDGE_RING;

    zmk_ui_post(&edge_work);
}

/* Layer switching (the indicator pips fire this) */

#define NAV_IDLE 0
#define NAV_GOTO 1 /* jump straight to nav_goto's layer index (pip tap) */
static volatile uint8_t nav_cmd;
static volatile uint8_t nav_goto;

static unsigned int layer_count(void);

/* All 12 tiles are plain keys; switching layers is the pips' job. */

ZMK_UI_WORK_DEFINE(nav_work, nav_work_cb) {
    ARG_UNUSED(work);

    if (nav_cmd != NAV_GOTO) {
        return;
    }

    unsigned int target = nav_goto;
    zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id((zmk_keymap_layer_index_t)target);

    nav_cmd = NAV_IDLE;
    if (id == ZMK_KEYMAP_LAYER_ID_INVAL) {
        return;
    }

    LOG_INF("keymap screen layer -> %u", target);
    /* The bus carries the INDEX (host maps it where the keymap lives);
     * shipping the devicetree id here only looked right while the
     * index->id table was the identity.
     */
    zmk_ui_remote_send_layer_to((uint8_t)target);
}

/* Tile labels: built in tile_label.c (shared with the UI bus client) */

/* Refresh (display work queue) */

static void dots_rebuild(unsigned int count);
static void pip_event_cb(lv_event_t *e);

static unsigned int layer_count(void) {
    unsigned int n = 0;

    while (n < ZMK_KEYMAP_LAYERS_LEN &&
           zmk_keymap_layer_index_to_id((zmk_keymap_layer_index_t)n) != ZMK_KEYMAP_LAYER_ID_INVAL) {
        n++;
    }
    return n;
}

static void dots_rebuild(unsigned int count) {
    for (unsigned int i = 0; i < ZMK_KEYMAP_LAYERS_LEN; i++) {
        if (dots[i] != NULL) {
            lv_obj_del(dots[i]); /* takes the index label with it */
            dots[i] = NULL;
        }
        dots_num[i] = NULL;
    }

    for (unsigned int i = 0; i < count; i++) {
        lv_obj_t *dot = lv_obj_create(dots_row);

        lv_obj_remove_style_all(dot);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE); /* see zmk_ui_flex */
        lv_obj_add_style(dot, zmk_display_style(ZMK_STYLE_LAYER_DOT), 0);
        /* Each pip is a key-sized button: tap pip n -> layer n. */
        lv_obj_add_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        /* Invisible +24 px padding makes the hit box 96x68: adjacent zones butt
         * up exactly and cover the band edge to edge — reachable only because
         * BAND_H/dots_row keep that pad inside the row's own box. */
        lv_obj_set_ext_click_area(dot, TILE_GAP * 3);
        lv_obj_add_event_cb(dot, pip_event_cb, LV_EVENT_ALL, (void *)(uintptr_t)i);

        /* 1-based for humans; ZMK and Studio still call them 0..n-1. */
        lv_obj_t *num = zmk_ui_label(dot, ZMK_STYLE_TEXT_LAYER_NUM);

        lv_obj_center(num);
        lv_label_set_text_fmt(num, "%u", i + 1);
        dots[i] = dot;
        dots_num[i] = num;
    }
    /* Fresh pips have no state styles: re-apply from scratch. */
    memset(dot_active_cache, 0, sizeof(dot_active_cache));
    dot_count = count;
}

static void refresh(void) {
    /* Boot race: events can be raised before the page is built. */
    if (screen_root == NULL) {
        return;
    }

    /* Mirror on the UI core, engine here: the bus never mutates a local
     * keymap, so reading the engine on the peer would freeze the pips.
     */
    zmk_keymap_layer_index_t cur = zmk_ui_remote_highest_layer_active();
    zmk_keymap_layer_id_t layer = zmk_keymap_layer_index_to_id(cur);
    unsigned int count = layer_count();
    char buf[16];

    if (count != dot_count) {
        dots_rebuild(count);
    }

    for (unsigned int i = 0; i < count; i++) {
        bool active = (i == (unsigned int)cur);

        if (dots[i] == NULL || dot_active_cache[i] == active) {
            continue;
        }
        dot_active_cache[i] = active;
        zmk_ui_style_toggle(dots[i], zmk_display_style(ZMK_STYLE_LAYER_DOT_ACTIVE), active);
        if (dots_num[i] != NULL) {
            zmk_ui_style_toggle(dots_num[i], zmk_display_style(ZMK_STYLE_TEXT_LAYER_NUM_ON),
                                active);
        }
    }

    if (layer == ZMK_KEYMAP_LAYER_ID_INVAL) {
        return;
    }

    for (unsigned int pos = 0; pos < ZMK_VKEY_CELLS; pos++) {
        if (tile_labels[pos] == NULL) {
            continue;
        }
        zmk_display_binding_label(pos + ZMK_PHYS_ROW, layer, buf, sizeof(buf));
        zmk_ui_set_text(tile_cache[pos], sizeof(tile_cache[pos]), tile_labels[pos], buf);
    }
}

static void lit_apply(void) {
    for (unsigned int pos = 0; pos < ZMK_VKEY_CELLS; pos++) {
        if (tiles[pos] == NULL) {
            continue;
        }
        zmk_ui_style_toggle(tiles[pos], zmk_display_style(ZMK_STYLE_KEY_TILE_PRESSED),
                            tile_lit[pos]);
    }
}

ZMK_UI_WORK_DEFINE(refresh_work, refresh_work_cb) {
    ARG_UNUSED(work);
    refresh();
}

ZMK_UI_WORK_DEFINE(lit_work, lit_work_cb) {
    ARG_UNUSED(work);
    lit_apply();
}

/* Event plumbing */

/* The grid mirrors the real layer, whatever changed it (keys, Studio, pips). */
static int layer_changed_event_cb(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    zmk_ui_post(&refresh_work);
    return 0;
}

ZMK_LISTENER(keymap_screen, layer_changed_event_cb);
ZMK_SUBSCRIPTION(keymap_screen, zmk_layer_state_changed);

/* Bindings/layers changed under us (Studio RPC, vkey shell, settings). */
static int keymap_changed_event_cb(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    zmk_ui_post(&refresh_work);
    return 0;
}

ZMK_LISTENER(keymap_screen_tbl, keymap_changed_event_cb);
ZMK_SUBSCRIPTION(keymap_screen_tbl, zmk_keymap_changed);

/* Tile flash follows key events, so press-mode macros light a tile too. */
static int position_changed_event_cb(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    if (ev != NULL && ev->position >= ZMK_PHYS_ROW &&
        ev->position < ZMK_PHYS_ROW + ZMK_VKEY_CELLS) {
        tile_lit[ev->position - ZMK_PHYS_ROW] = ev->state;
        zmk_ui_post(&lit_work);
    }
    return 0;
}

ZMK_LISTENER(keymap_screen_pos, position_changed_event_cb);
ZMK_SUBSCRIPTION(keymap_screen_pos, zmk_position_state_changed);

/* Macro names show on the tiles: rename -> relabel (Studio or shell). */
static void macro_changed_cb(uint32_t macro_idx) {
    ARG_UNUSED(macro_idx);
    zmk_ui_post(&refresh_work);
}

/* Tile input */

static void tile_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    unsigned int pos = (unsigned int)(uintptr_t)lv_event_get_user_data(e);

    /* Touch edges fire the position; the flash follows the key event. */
    switch (code) {
    case LV_EVENT_PRESSED:
        post_edge(pos, true);
        break;
    case LV_EVENT_RELEASED:
    case LV_EVENT_PRESS_LOST:
        post_edge(pos, false);
        break;
    default:
        break;
    }
}

/* Each pip behaves like a key: its fill lights under the finger, and releasing
 * on it jumps to that layer. */
static void pip_event_cb(lv_event_t *e) {
    lv_obj_t *pip = lv_event_get_target(e);
    unsigned int idx = (unsigned int)(uintptr_t)lv_event_get_user_data(e);

    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED:
        lv_obj_add_style(pip, zmk_display_style(ZMK_STYLE_LAYER_DOT_PRESSED), 0);
        break;
    case LV_EVENT_RELEASED:
    case LV_EVENT_PRESS_LOST:
        lv_obj_remove_style(pip, zmk_display_style(ZMK_STYLE_LAYER_DOT_PRESSED), 0);
        break;
    case LV_EVENT_CLICKED:
        nav_goto = idx;
        nav_cmd = NAV_GOTO;
        zmk_ui_post(&nav_work);
        break;
    default:
        break;
    }
}

/* Build */

static lv_obj_t *keymap_page_create(lv_obj_t *parent) {
    screen_root = lv_obj_create(parent);
    lv_obj_remove_style_all(screen_root);
    lv_obj_remove_flag(screen_root, LV_OBJ_FLAG_SCROLLABLE); /* see zmk_ui_flex */
    lv_obj_set_size(screen_root, lv_pct(100), lv_pct(100));

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_ANIM)
    /* Animated background under the tiles. */
    zmk_anim_bg_attach(screen_root, PAGE_NAME);
#endif

    /* Layer indicator (bottom band, owner pass 5): the band itself is a
     * passive frame — the individual pips are the buttons (tap pip n ->
     * layer n, key-style press fill); ‹/› step prev/next with wrap. */
    lv_obj_t *band = lv_obj_create(screen_root);

    lv_obj_remove_style_all(band);
    lv_obj_set_size(band, ZMK_GRID_SCREEN_W, BAND_H);
    lv_obj_align(band, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_remove_flag(band, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(band, LV_OBJ_FLAG_SCROLLABLE); /* see zmk_ui_flex */

    dots_row = zmk_ui_flex(band, LV_FLEX_FLOW_ROW, TILE_GAP * 6);
    lv_obj_remove_flag(dots_row, LV_OBJ_FLAG_CLICKABLE);
    /* The row fills the band and flex centres the group: a content-sized row
     * would clip the outer pips' click pad (see BAND_H).
     */
    lv_obj_set_size(dots_row, lv_pct(100), lv_pct(100));

    for (unsigned int pos = 0; pos < ZMK_VKEY_CELLS; pos++) {
        unsigned int row = pos / ZMK_VKEY_COLS;
        unsigned int col = pos % ZMK_VKEY_COLS;

        lv_obj_t *tile = lv_obj_create(screen_root);

        lv_obj_remove_style_all(tile);
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE); /* see zmk_ui_flex */
        lv_obj_add_style(tile, zmk_display_style(ZMK_STYLE_KEY_TILE), 0);
        lv_obj_set_size(tile, TILE_W, TILE_H);
        lv_obj_set_pos(tile, GRID_X + col * (TILE_W + TILE_GAP),
                       GRID_Y + row * (TILE_H + TILE_GAP));
        lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        /* user_data = the REAL keymap position (physical row offsets it) */
        lv_obj_add_event_cb(tile, tile_event_cb, LV_EVENT_ALL,
                            (void *)(uintptr_t)(pos + ZMK_PHYS_ROW));
        tiles[pos] = tile;
        tile_lit[pos] = false;

        lv_obj_t *lbl = zmk_ui_label(tile, ZMK_STYLE_TEXT_KEY_LABEL);

        lv_obj_set_width(lbl, TILE_W - TILE_GAP);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_center(lbl);
        tile_labels[pos] = lbl;
    }

    zmk_dynamic_macro_add_listener(macro_changed_cb);
    dots_rebuild(layer_count());
    refresh();
    return parent;
}

ZMK_DISPLAY_DEFINE_SCREEN(keymap, PAGE_NAME, keymap_page_create, 40);
