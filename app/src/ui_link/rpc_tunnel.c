/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Studio RPC tunnel, host half. The screen manager, the panel's config
 * and the wall clock live in the UI image, so the screen and theme
 * subsystem handlers are compiled there; this file forwards their raw
 * zmk.studio.Request bytes over the UI bus and streams the peer's
 * framed replies (and event notifications) back to the connected Studio
 * client without ever decoding them.
 *
 * What stays on this core:
 *  - Locking. The peer's handler table records security exactly like a
 *    local build would, but the lock STATE lives here, so the gate is
 *    re-stated below and must track the registrations in
 *    src/studio/{screen,theme}_subsystem.c.
 *  - The wall clock. set_time is mirrored into settings (the peer has no
 *    flash), so resync can re-publish a real epoch after a pair reboot.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <string.h>

#include <pb_encode.h>

#include <zmk/studio/core.h>
#include <zmk/studio/rpc.h>

#include "rpc_tunnel.h"
#include "transport.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include <zmk/settings_blob.h>

#define TUNNEL_TIMEOUT_MS 5000
#define TUNNEL_TIME_SUBTREE "zmk/ui/time"
#define TUNNEL_TIME_KEY "config"

static K_MUTEX_DEFINE(tunnel_lock);
static K_SEM_DEFINE(tunnel_reply, 0, 1);

static uint8_t reply_buf[CONFIG_ZMK_STUDIO_RPC_TX_BUF_SIZE];
static uint16_t reply_len;
static bool awaiting_reply;

static struct ui_d_time_sync mirrored_time;
static bool mirrored_time_valid;

#if IS_ENABLED(CONFIG_SETTINGS)
static int time_settings_set(const char *key, size_t len, settings_read_cb read_cb,
                             void *cb_arg) {
    struct ui_d_time_sync loaded;
    int err = zmk_settings_blob_read(key, len, read_cb, cb_arg, TUNNEL_TIME_KEY, &loaded,
                                     sizeof(loaded), "synced time");

    if (err <= 0) {
        return err;
    }

    /* The blob's uptime belongs to a previous boot: rebase so the
     * snapshot advances the saved epoch from now. */
    loaded.uptime_ms = k_uptime_get();
    mirrored_time = loaded;
    mirrored_time_valid = true;

    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(ui_link_time, TUNNEL_TIME_SUBTREE, NULL, time_settings_set, NULL,
                               NULL);
#endif /* CONFIG_SETTINGS */

static bool is_tunnelled(uint8_t subsystem) {
    return subsystem == zmk_studio_Request_screen_tag ||
           subsystem == zmk_studio_Request_theme_tag;
}

static uint8_t tunnel_request_choice(const zmk_studio_Request *req) {
    switch (req->which_subsystem) {
    case zmk_studio_Request_screen_tag:
        return req->subsystem.screen.which_request_type;
    case zmk_studio_Request_theme_tag:
        return req->subsystem.theme.which_request_type;
    default:
        return 0;
    }
}

/* Mirrors the SECURED registrations beside the handlers themselves;
 * anything that persists settings on the peer is gated here. */
static bool tunnel_request_secured(uint8_t subsystem, uint8_t choice) {
    if (subsystem == zmk_studio_Request_screen_tag) {
        return choice == zmk_screen_Request_set_display_config_tag ||
               choice == zmk_screen_Request_set_clock_config_tag;
    }
    return subsystem == zmk_studio_Request_theme_tag &&
           choice == zmk_theme_Request_set_theme_tag;
}

static void tunnel_answer_local(zmk_studio_Response resp) {
    int err = zmk_studio_send_response(&resp);

    if (err < 0) {
        LOG_WRN("tunnel: local response failed (%d)", err);
    }
}

static void mirror_set_time(const zmk_studio_Request *req) {
    struct ui_d_time_sync ts = {
        .epoch_s = req->subsystem.screen.request_type.set_time.epoch_s,
        .uptime_ms = k_uptime_get(),
    };

    mirrored_time = ts;
    mirrored_time_valid = true;

    if (IS_ENABLED(CONFIG_SETTINGS)) {
        zmk_settings_blob_save(TUNNEL_TIME_SUBTREE "/" TUNNEL_TIME_KEY, &ts, sizeof(ts),
                               "synced time");
    }
}

bool zmk_ui_link_rpc_tunnel_handle(const zmk_studio_Request *req) {
    uint8_t subsystem = req->which_subsystem;

    if (!is_tunnelled(subsystem)) {
        return false;
    }

    uint8_t choice = tunnel_request_choice(req);

    if (tunnel_request_secured(subsystem, choice) &&
        zmk_studio_core_get_lock_state() != ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED) {
        tunnel_answer_local(
            ZMK_RPC_RESPONSE(meta, simple_error, zmk_meta_ErrorConditions_UNLOCK_REQUIRED));
        return true;
    }

    if (subsystem == zmk_studio_Request_screen_tag &&
        choice == zmk_screen_Request_set_time_tag) {
        mirror_set_time(req);
    }

    static uint8_t req_buf[512];
    pb_ostream_t stream = pb_ostream_from_buffer(req_buf, sizeof(req_buf));

    if (!pb_encode(&stream, &zmk_studio_Request_msg, req) ||
        stream.bytes_written > UI_MSG_MAX) {
        LOG_WRN("tunnel: request too large or unencodable for the UI bus");
        tunnel_answer_local(
            ZMK_RPC_RESPONSE(meta, simple_error, zmk_meta_ErrorConditions_GENERIC));
        return true;
    }

    if (k_mutex_lock(&tunnel_lock, K_MSEC(TUNNEL_TIMEOUT_MS)) != 0) {
        LOG_WRN("tunnel: another tunneled request is still outstanding");
        tunnel_answer_local(
            ZMK_RPC_RESPONSE(meta, simple_error, zmk_meta_ErrorConditions_GENERIC));
        return true;
    }

    k_sem_reset(&tunnel_reply);
    awaiting_reply = true;

    int err = ui_send(UI_T_D_RPC, req_buf, stream.bytes_written);
    if (err) {
        awaiting_reply = false;
        k_mutex_unlock(&tunnel_lock);
        LOG_WRN("tunnel: ui_send failed (%d)", err);
        tunnel_answer_local(
            ZMK_RPC_RESPONSE(meta, simple_error, zmk_meta_ErrorConditions_GENERIC));
        return true;
    }

    if (k_sem_take(&tunnel_reply, K_MSEC(TUNNEL_TIMEOUT_MS)) != 0) {
        awaiting_reply = false;
        k_mutex_unlock(&tunnel_lock);
        LOG_WRN("tunnel: UI core did not answer subsystem %d request %d", subsystem, choice);
        tunnel_answer_local(
            ZMK_RPC_RESPONSE(meta, simple_error, zmk_meta_ErrorConditions_GENERIC));
        return true;
    }

    awaiting_reply = false;

    err = zmk_studio_send_response_payload(reply_buf, reply_len);
    k_mutex_unlock(&tunnel_lock);

    if (err < 0) {
        LOG_WRN("tunnel: response relay failed (%d)", err);
    }

    return true;
}

/* RX worker context (UI bus). Framed zmk.studio.Response payloads are
 * one of: a reply to the outstanding tunneled request, or an unsolicited
 * notification (screen_changed, theme_changed, ...). Top-level wire tag
 * says which: field 1 (request_response) is tag 0x0A, field 2
 * (notification) is 0x12 — decoded nowhere, just dispatched. */
void zmk_ui_link_rpc_tunnel_rx(const uint8_t *payload, uint16_t len) {
    bool is_reply = len > 0 && payload[0] == 0x0A;

    if (is_reply && awaiting_reply && len <= sizeof(reply_buf)) {
        /* No tunnel_lock here: the waiting rpc_main thread HOLDS it while
         * waiting on the semaphore — taking it would deadlock. Single
         * writer is guaranteed: awaiting_reply is only true while the one
         * in-flight request owns the mutex. */
        memcpy(reply_buf, payload, len);
        reply_len = len;
        k_sem_give(&tunnel_reply);
        return;
    }

    if (is_reply) {
        LOG_DBG("tunnel: reply with no request outstanding, forwarding as event");
    }

    /* Notifications: drop quietly while no client holds the transport. */
    int err = zmk_studio_send_response_payload(payload, len);

    if (err < 0 && err != -ENOTCONN) {
        LOG_DBG("tunnel: notification relay failed (%d)", err);
    }
}

bool zmk_ui_link_rpc_tunnel_time_snapshot(struct ui_d_time_sync *out) {
    if (!mirrored_time_valid) {
        return false;
    }

    *out = mirrored_time;
    out->epoch_s += (uint32_t)((k_uptime_get() - mirrored_time.uptime_ms) / 1000);
    out->uptime_ms = k_uptime_get();
    return true;
}
