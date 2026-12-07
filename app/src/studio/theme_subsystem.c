/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Studio `theme` subsystem: live get/set of the design-system theme
 * (5 RGB888 slots). zmk_display_theme_set is the single persist +
 * re-render choke point; its theme_changed event is mapped back below.
 */

#include <zephyr/logging/log.h>
#if IS_ENABLED(CONFIG_ZMK_STUDIO)
LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);
#else
/* RPC tunnel server build: handlers without the studio core (ui_link). */
LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);
#endif

#include <lvgl.h>

#include <zmk/events/theme_changed.h>
#include <zmk/studio/rpc.h>

#include "../display/theme.h"

ZMK_RPC_SUBSYSTEM(theme)

#define THEME_RESPONSE(type, ...) ZMK_RPC_RESPONSE(theme, type, __VA_ARGS__)

#define ZMK_RPC_SUBSYSTEM_HANDLER_EX(prefix, request, func_name, _security)                        \
    STRUCT_SECTION_ITERABLE(zmk_rpc_subsystem_handler, prefix##_subsystem_handler_##request) = {   \
        .func = func_name,                                                                         \
        .subsystem_choice = zmk_studio_Request_##prefix##_tag,                                     \
        .request_choice = zmk_##prefix##_Request_##request##_tag,                                  \
        .security = _security,                                                                     \
    };

static void rgb_from_color(uint32_t c, zmk_theme_Rgb *out) {
    out->r = (c >> 16) & 0xFF;
    out->g = (c >> 8) & 0xFF;
    out->b = c & 0xFF;
}

/* Each Theme colour is an OPTIONAL message: nanopb drops it unless its
 * has_ flag is set, so a filled Rgb with has_==false encodes to nothing
 * and the whole reply arrives empty. */
static void put_slot(bool *has, zmk_theme_Rgb *dst, uint32_t c) {
    rgb_from_color(c, dst);
    *has = true;
}

static uint32_t rgb_to_color(const zmk_theme_Rgb *in) {
    uint32_t r = CLAMP(in->r, 0u, 255u);
    uint32_t g = CLAMP(in->g, 0u, 255u);
    uint32_t b = CLAMP(in->b, 0u, 255u);

    return (r << 16) | (g << 8) | b;
}

static zmk_theme_Theme theme_to_proto(const struct zmk_display_theme *t) {
    zmk_theme_Theme out = zmk_theme_Theme_init_zero;

    put_slot(&out.has_background, &out.background, t->background);
    put_slot(&out.has_text_primary, &out.text_primary, t->text_primary);
    put_slot(&out.has_text_secondary, &out.text_secondary, t->text_secondary);
    put_slot(&out.has_accent, &out.accent, t->accent);
    put_slot(&out.has_inactive, &out.inactive, t->inactive);

    return out;
}

zmk_studio_Response theme_get_theme(const zmk_studio_Request *req) {
    return THEME_RESPONSE(get_theme, theme_to_proto(zmk_display_theme_get()));
}

zmk_studio_Response theme_set_theme(const zmk_studio_Request *req) {
    const zmk_theme_Theme *in = &req->subsystem.theme.request_type.set_theme.theme;

    struct zmk_display_theme next = {
        .background = rgb_to_color(&in->background),
        .text_primary = rgb_to_color(&in->text_primary),
        .text_secondary = rgb_to_color(&in->text_secondary),
        .accent = rgb_to_color(&in->accent),
        .inactive = rgb_to_color(&in->inactive),
    };

    int err = zmk_display_theme_set(&next);

    LOG_INF("theme RPC: set (%s)", err == 0 ? "ok" : "persist failed, live applied");

    return THEME_RESPONSE(set_theme, err == 0);
}

ZMK_RPC_SUBSYSTEM_HANDLER_EX(theme, get_theme, theme_get_theme, ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(theme, set_theme, theme_set_theme, ZMK_STUDIO_RPC_HANDLER_SECURED);

static int theme_event_mapper(const zmk_event_t *eh, zmk_studio_Notification *n) {
    const struct zmk_display_theme_changed *ev = as_zmk_display_theme_changed(eh);

    if (!ev) {
        return -ENOTSUP;
    }

    zmk_theme_Theme msg = zmk_theme_Theme_init_zero;

    put_slot(&msg.has_background, &msg.background, ev->background);
    put_slot(&msg.has_text_primary, &msg.text_primary, ev->text_primary);
    put_slot(&msg.has_text_secondary, &msg.text_secondary, ev->text_secondary);
    put_slot(&msg.has_accent, &msg.accent, ev->accent);
    put_slot(&msg.has_inactive, &msg.inactive, ev->inactive);

    *n = ZMK_RPC_NOTIFICATION(theme, theme_changed, msg);
    return 0;
}

ZMK_RPC_EVENT_MAPPER(theme, theme_event_mapper, zmk_display_theme_changed);
