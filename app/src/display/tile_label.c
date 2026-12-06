/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Tile labeling shared by the display (keymap_screen.c) and the UI bus
 * client (ui_link/state_client.c). Deliberately LVGL-free: the UI-bus
 * client pre-formats labels on the host core for a core that may have no
 * display stack at all, so this TU builds without CONFIG_ZMK_DISPLAY.
 */

#include <zephyr/kernel.h>
#include <string.h>

#include <zmk/keymap.h>
#include <zmk/behavior_dynamic_macro.h>

#include "key_labels.h"
#include "tile_label.h"
#include "../ui_link/protocol.h"

/* &kp and any plain keycode caller: "S/ENT", "CG/K", "PLAY" ... */
static void key_press_label(char *out, size_t n, uint32_t keycode, uint32_t mods) {
    char base[9]; /* "?FF.FFFF": the widest label zmk_ui_keycode_base() can build */
    char pre[5];

    zmk_ui_keycode_base(base, sizeof(base), keycode);
    zmk_ui_key_mods_prefix(pre, sizeof(pre), mods);

    if (pre[0] != '\0') {
        snprintk(out, n, "%s/%s", pre, base);
    } else {
        snprintk(out, n, "%s", base);
    }
}

void zmk_display_binding_label(uint32_t position, zmk_keymap_layer_id_t layer, char *out,
                               size_t n) {
    const struct zmk_behavior_binding *b = zmk_keymap_get_layer_binding_at_idx(layer, position);

    if (b == NULL || b->behavior_dev == NULL) {
        strcpy(out, "—");
        return;
    }
    if (strcmp(b->behavior_dev, "none") == 0) {
        strcpy(out, "—");
        return;
    }
    if (strcmp(b->behavior_dev, "dynamic_macro") == 0) {
        const char *name = zmk_dynamic_macro_get_name(b->param1);

        if (name[0] != '\0') {
            snprintk(out, n, "%s", name);
        } else {
            snprintk(out, n, "M%u", (unsigned int)(b->param1 + 1));
        }
        return;
    }
    if (strcmp(b->behavior_dev, "key_press") == 0) {
        key_press_label(out, n, b->param1, b->param2);
        return;
    }
    /* Composite bindings show both halves: "S/A", "MO1/ENT", "STK/G". */
    if (strcmp(b->behavior_dev, "mod_tap") == 0) {
        char base[9];
        char pre[5];

        zmk_ui_keycode_base(base, sizeof(base), b->param2);
        zmk_ui_key_mods_prefix(pre, sizeof(pre), b->param1 & 0x7F); /* bit7: right-hand mods */
        snprintk(out, n, "%s/%s", pre, base);
        return;
    }
    if (strcmp(b->behavior_dev, "layer_tap") == 0) {
        char base[9];

        zmk_ui_keycode_base(base, sizeof(base), b->param2);
        snprintk(out, n, "MO%u/%s", (unsigned int)b->param1, base);
        return;
    }
    if (strcmp(b->behavior_dev, "sticky_key") == 0) {
        char base[9];

        zmk_ui_keycode_base(base, sizeof(base), b->param1);
        snprintk(out, n, "STK/%s", base);
        return;
    }
    if (strcmp(b->behavior_dev, "bluetooth") == 0) {
        if (b->param1 <= 4) {
            snprintk(out, n, "BT%u", (unsigned int)b->param1); /* &bt 0..4 = profile slot */
        } else {
            strcpy(out, "BT"); /* SEL/NEXT/PREV/CLEAR... */
        }
        return;
    }
    if (strcmp(b->behavior_dev, "outputs") == 0) {
        strcpy(out, b->param1 == 0 ? "USB" : "BLE");
        return;
    }
    unsigned int fmt_param;
    const char *fmt = zmk_ui_key_dev_label(b->behavior_dev, &fmt_param);

    if (fmt != NULL) {
        /* Icons in these strings are FontAwesome codepoints: barlow_24 chains
         * lv_font_tab1a_icons_24 as its fallback, so they render on the tiles.
         */
        snprintk(out, n, fmt, (unsigned int)b->param1);
        return;
    }
    snprintk(out, n, "%.*s", (int)(n - 1), b->behavior_dev);
}

/* Tile tint class (enum ui_tile_color in ui_link/protocol.h), shared with
 * the UI bus; the display maps it to a paint, the UI core to its theme.
 */
int zmk_display_binding_color(const struct zmk_behavior_binding *b) {
    if (b == NULL || b->behavior_dev == NULL || strcmp(b->behavior_dev, "none") == 0) {
        return UI_TILE_OFF;
    }
    const char *d = b->behavior_dev;

    if (strcmp(d, "key_press") == 0 || strcmp(d, "enc_key_press") == 0) {
        return UI_TILE_KEY;
    }
    if (strcmp(d, "momentary_layer") == 0 || strcmp(d, "to_layer") == 0 ||
        strcmp(d, "toggle_layer") == 0 || strcmp(d, "layer_tap") == 0 ||
        strcmp(d, "key_toggle") == 0) {
        return UI_TILE_LAYER;
    }
    if (strcmp(d, "mod_tap") == 0 || strcmp(d, "sticky_key") == 0) {
        return UI_TILE_MOD;
    }
    if (strcmp(d, "macro") == 0 || strcmp(d, "dynamic_macro") == 0) {
        return UI_TILE_MACRO;
    }
    return UI_TILE_SPECIAL;
}
