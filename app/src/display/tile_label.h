/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Keymap tile rendering helpers, shared with the a19 UI bus client so
 * the PROCPU publishes exactly what keymap_screen.c would draw.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <zmk/keymap.h>

/* Label for the binding at (position, layer); em-dash for empty cells. */
void zmk_display_binding_label(uint32_t position, zmk_keymap_layer_id_t layer, char *out,
                               size_t n);

/* Coarse color class for the tile, matching the screen's own tinting:
 * see enum ui_tile_color in ui_link/protocol.h. */
enum ui_tile_color;

int zmk_display_binding_color(const struct zmk_behavior_binding *b);
