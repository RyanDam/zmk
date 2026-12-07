/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Studio `screen` subsystem: list/navigate the tab's screen manager, sync
 * the wall clock, and read/write the display config (backlight + idle rungs)
 * and the clock page's config. Talks only to zmk_display_screen_*,
 * zmk_display_config_*, zmk_display_clock_config_* and zmk_time_* — never to
 * a screen's widgets.
 */

#include <zephyr/logging/log.h>
#if IS_ENABLED(CONFIG_ZMK_STUDIO)
LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);
#else
/* The UI image compiles this handler file without the studio core (RPC
 * tunnel server): there is no zmk_studio log module registered there.
 */
LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);
#endif

#include <string.h>

#include <pb_encode.h>

#include <zmk/display/clock_screen.h>
#include <zmk/display/display_config.h>
#include <zmk/display/screens.h>
#include <zmk/display/time_src.h>
#include <zmk/events/clock_config_changed.h>
#include <zmk/events/display_config_changed.h>
#include <zmk/events/screen_changed.h>
#include <zmk/studio/rpc.h>

ZMK_RPC_SUBSYSTEM(screen)

#define SCREEN_RESPONSE(type, ...) ZMK_RPC_RESPONSE(screen, type, __VA_ARGS__)

#define ZMK_RPC_SUBSYSTEM_HANDLER_EX(prefix, request, func_name, _security)                        \
    STRUCT_SECTION_ITERABLE(zmk_rpc_subsystem_handler, prefix##_subsystem_handler_##request) = {   \
        .func = func_name,                                                                         \
        .subsystem_choice = zmk_studio_Request_##prefix##_tag,                                     \
        .request_choice = zmk_##prefix##_Request_##request##_tag,                                  \
        .security = _security,                                                                     \
    };

static bool encode_screen_list(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    for (int i = 0; i < zmk_display_screen_count(); i++) {
        const struct zmk_display_screen *s = zmk_display_screen_get(i);

        if (s == NULL) {
            continue;
        }

        zmk_screen_ScreenInfo info = zmk_screen_ScreenInfo_init_zero;

        info.order = s->order;
        snprintk(info.name, sizeof(info.name), "%s", s->name);

        if (!pb_encode_tag_for_field(stream, field)) {
            return false;
        }
        if (!pb_encode_submessage(stream, &zmk_screen_ScreenInfo_msg, &info)) {
            return false;
        }
    }
    return true;
}

zmk_studio_Response screen_get_screens(const zmk_studio_Request *req) {
    zmk_screen_GetScreensResponse resp = zmk_screen_GetScreensResponse_init_zero;

    resp.screens.funcs.encode = encode_screen_list;

    int cur = zmk_display_screen_current();
    const struct zmk_display_screen *s = zmk_display_screen_get(cur);

    if (s != NULL) {
        snprintk(resp.current, sizeof(resp.current), "%s", s->name);
    }

    return SCREEN_RESPONSE(get_screens, resp);
}

/* Transient UI navigation: UNSECURED by design. */
zmk_studio_Response screen_set_screen(const zmk_studio_Request *req) {
    const char *name = req->subsystem.screen.request_type.set_screen.name;
    int idx = zmk_display_screen_find(name);

    if (idx < 0) {
        LOG_WRN("screen RPC: unknown screen \"%s\"", name);
        return ZMK_RPC_SIMPLE_ERR(GENERIC);
    }

    int err = zmk_display_screen_goto(idx);

    return SCREEN_RESPONSE(set_screen, err == 0);
}

/* zmk_time_sync sets the wall clock (sim source until the DS1302 driver). */
zmk_studio_Response screen_set_time(const zmk_studio_Request *req) {
    uint32_t epoch_s = req->subsystem.screen.request_type.set_time.epoch_s;

    zmk_time_sync((int64_t)epoch_s);
    LOG_INF("screen RPC: time synced to epoch %u s", epoch_s);

    return SCREEN_RESPONSE(set_time, true);
}

zmk_studio_Response screen_get_time(const zmk_studio_Request *req) {
    bool synced = false;
    int64_t epoch = zmk_time_now_epoch(&synced);

    zmk_screen_GetTimeResponse resp = zmk_screen_GetTimeResponse_init_zero;

    resp.epoch_s = epoch > 0 ? (uint32_t)epoch : 0;
    resp.synced = synced;

    return SCREEN_RESPONSE(get_time, resp);
}

/* ------------------------------------------------------------------ */
/* Display config: backlight level + the idle rungs                     */
/* ------------------------------------------------------------------ */

static zmk_screen_DisplayConfig display_config_to_proto(const struct zmk_display_config *c) {
    zmk_screen_DisplayConfig out = zmk_screen_DisplayConfig_init_zero;

    out.brightness_pct = c->brightness_pct;
    out.dim_pct = c->dim_pct;
    out.dim_timeout_s = c->dim_timeout_ms / 1000;
    out.blank_timeout_s = c->blank_timeout_ms / 1000;

    return out;
}

zmk_studio_Response screen_get_display_config(const zmk_studio_Request *req) {
    struct zmk_display_config cfg;

    if (zmk_display_config_get(&cfg) != 0) {
        return ZMK_RPC_SIMPLE_ERR(GENERIC);
    }

    return SCREEN_RESPONSE(get_display_config, display_config_to_proto(&cfg));
}

/* Wire unit is seconds; bound it so the ms conversion cannot overflow before
 * the owner clamps it to the idle policy's own maximum. */
#define DISPLAY_TIMEOUT_MAX_S (65535u)

static uint32_t timeout_s_to_ms(uint32_t seconds) {
    return MIN(seconds, DISPLAY_TIMEOUT_MAX_S) * 1000;
}

zmk_studio_Response screen_set_display_config(const zmk_studio_Request *req) {
    const zmk_screen_SetDisplayConfigRequest *in =
        &req->subsystem.screen.request_type.set_display_config;
    struct zmk_display_config cfg;

    /* Partial update: start from the live config, patch what was sent. */
    if (zmk_display_config_get(&cfg) != 0) {
        return ZMK_RPC_SIMPLE_ERR(GENERIC);
    }
    if (in->has_brightness_pct) {
        cfg.brightness_pct = (uint8_t)CLAMP(in->brightness_pct.value, 0u, 100u);
    }
    if (in->has_dim_pct) {
        cfg.dim_pct = (uint8_t)CLAMP(in->dim_pct.value, 0u, 100u);
    }
    if (in->has_dim_timeout_s) {
        cfg.dim_timeout_ms = timeout_s_to_ms(in->dim_timeout_s.value);
    }
    if (in->has_blank_timeout_s) {
        cfg.blank_timeout_ms = timeout_s_to_ms(in->blank_timeout_s.value);
    }

    int err = zmk_display_config_set(&cfg);

    if (err != 0) {
        LOG_WRN("screen RPC: display config rejected (%d)", err);
        return ZMK_RPC_SIMPLE_ERR(GENERIC);
    }

    /* The reply is the truth after the device clamped, like every other write
     * here — the client never has to guess what it got. */
    zmk_display_config_get(&cfg);
    zmk_screen_SetDisplayConfigResponse resp = zmk_screen_SetDisplayConfigResponse_init_zero;

    resp.has_config = true;
    resp.config = display_config_to_proto(&cfg);

    return SCREEN_RESPONSE(set_display_config, resp);
}

/* ------------------------------------------------------------------ */
/* Clock page config: layout, faces, hour + date spelling               */
/* ------------------------------------------------------------------ */

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_CLOCK_SCREEN)

static zmk_screen_ClockConfig clock_config_to_proto(const struct zmk_display_clock_config *c) {
    zmk_screen_ClockConfig out = zmk_screen_ClockConfig_init_zero;

    out.layout = c->layout;
    out.clock_style = c->clock_style;
    out.calendar_style = c->calendar_style;
    out.hour_format = c->hour_format;
    out.hour_indicator = c->hour_indicator;
    out.date_format = c->date_format;
    out.date_visibility = c->date_visibility;

    return out;
}

zmk_studio_Response screen_get_clock_config(const zmk_studio_Request *req) {
    struct zmk_display_clock_config cfg;

    if (zmk_display_clock_config_get(&cfg) != 0) {
        return ZMK_RPC_SIMPLE_ERR(GENERIC);
    }

    return SCREEN_RESPONSE(get_clock_config, clock_config_to_proto(&cfg));
}

zmk_studio_Response screen_set_clock_config(const zmk_studio_Request *req) {
    const zmk_screen_ClockConfig *in = &req->subsystem.screen.request_type.set_clock_config.config;

    struct zmk_display_clock_config next = {
        .layout = (uint8_t)in->layout,
        .clock_style = (uint8_t)in->clock_style,
        .calendar_style = (uint8_t)in->calendar_style,
        .hour_format = (uint8_t)in->hour_format,
        .hour_indicator = (uint8_t)in->hour_indicator,
        .date_format = (uint8_t)in->date_format,
        .date_visibility = (uint8_t)in->date_visibility,
    };

    int err = zmk_display_clock_config_set(&next);

    if (err != 0) {
        LOG_WRN("screen RPC: clock config rejected (id out of range)");
        return ZMK_RPC_SIMPLE_ERR(GENERIC);
    }

    struct zmk_display_clock_config applied;

    zmk_display_clock_config_get(&applied);
    zmk_screen_SetClockConfigResponse resp = zmk_screen_SetClockConfigResponse_init_zero;

    resp.has_config = true;
    resp.config = clock_config_to_proto(&applied);

    return SCREEN_RESPONSE(set_clock_config, resp);
}

#endif /* CONFIG_ZMK_DISPLAY_CLOCK_SCREEN */

ZMK_RPC_SUBSYSTEM_HANDLER_EX(screen, get_screens, screen_get_screens,
                             ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(screen, set_screen, screen_set_screen,
                             ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(screen, set_time, screen_set_time, ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(screen, get_time, screen_get_time, ZMK_STUDIO_RPC_HANDLER_UNSECURED);
/* Reads and transient navigation stay UNSECURED; anything persisted is SECURED. */
ZMK_RPC_SUBSYSTEM_HANDLER_EX(screen, get_display_config, screen_get_display_config,
                             ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(screen, set_display_config, screen_set_display_config,
                             ZMK_STUDIO_RPC_HANDLER_SECURED);
#if IS_ENABLED(CONFIG_ZMK_DISPLAY_CLOCK_SCREEN)
ZMK_RPC_SUBSYSTEM_HANDLER_EX(screen, get_clock_config, screen_get_clock_config,
                             ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER_EX(screen, set_clock_config, screen_set_clock_config,
                             ZMK_STUDIO_RPC_HANDLER_SECURED);
#endif

static int screen_event_mapper(const zmk_event_t *eh, zmk_studio_Notification *n) {
    const struct zmk_display_screen_changed *ev = as_zmk_display_screen_changed(eh);

    if (!ev) {
        return -ENOTSUP;
    }

    zmk_screen_ScreenChanged msg = zmk_screen_ScreenChanged_init_zero;

    msg.index = ev->index;
    strncpy(msg.name, ev->name, sizeof(msg.name) - 1);

    *n = ZMK_RPC_NOTIFICATION(screen, screen_changed, msg);
    return 0;
}

ZMK_RPC_EVENT_MAPPER(screen, screen_event_mapper, zmk_display_screen_changed);

static int display_config_event_mapper(const zmk_event_t *eh, zmk_studio_Notification *n) {
    const struct zmk_display_config_changed *ev = as_zmk_display_config_changed(eh);

    if (!ev) {
        return -ENOTSUP;
    }

    *n = ZMK_RPC_NOTIFICATION(screen, display_config_changed,
                              display_config_to_proto(&ev->config));
    return 0;
}

/* Mapper names are section symbols: unique per mapper, not per subsystem. */
ZMK_RPC_EVENT_MAPPER(screen_display_config, display_config_event_mapper,
                     zmk_display_config_changed);

#if IS_ENABLED(CONFIG_ZMK_DISPLAY_CLOCK_SCREEN)
static int clock_config_event_mapper(const zmk_event_t *eh, zmk_studio_Notification *n) {
    const struct zmk_display_clock_config_changed *ev = as_zmk_display_clock_config_changed(eh);

    if (!ev) {
        return -ENOTSUP;
    }

    *n = ZMK_RPC_NOTIFICATION(screen, clock_config_changed, clock_config_to_proto(&ev->config));
    return 0;
}

ZMK_RPC_EVENT_MAPPER(screen_clock_config, clock_config_event_mapper,
                     zmk_display_clock_config_changed);
#endif
