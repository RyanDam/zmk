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
 *  - The wall clock. The peer's clock is a mirror of this core's, so `set_time`
 *    is answered here: the epoch is mirrored into settings (the peer has no
 *    flash) and published down the bus, which also lets resync re-publish a real
 *    epoch after a pair reboot.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <string.h>

#include <pb_encode.h>

#include <zmk/studio/core.h>
#include <zmk/studio/rpc.h>

#include "rpc_tunnel.h"
#include "state.h"
#include "transport.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#include <zmk/settings_blob.h>

/* The peer gets this long to answer before the caller is told GENERIC, and it is
 * also the ceiling on how long one tunneled call occupies the thread that serves
 * every Studio subsystem — a host-local call queued behind it inherits it. The
 * measured tunneled round trip is 6-14 ms, so this keeps ~200x of slack.
 */
#define TUNNEL_TIMEOUT_MS 3000
#define TUNNEL_TIME_SUBTREE "zmk/ui/time"
#define TUNNEL_TIME_KEY "config"

/* A request the UI core refused because it is parked in a flash op is offered again
 * for this long instead of being dropped: a refusal is cheap to retry, and the peer
 * cannot have acted on a frame it never took.
 */
#define TUNNEL_DELIVERY_MS 1000

/* The bus has no FIFO: the frame that overlaps a park is lost, and losing it is
 * indistinguishable from a slow peer, so the request itself is offered again
 * rather than waiting out the caller's timeout. That is only safe because every
 * choice this tunnel carries is a read or an idempotent set — adding a
 * non-idempotent one to `is_tunnelled` means re-reading this.
 */
#define TUNNEL_RETRY_MS 500

static K_MUTEX_DEFINE(tunnel_lock);
static K_SEM_DEFINE(tunnel_reply, 0, 1);

static uint8_t reply_buf[CONFIG_ZMK_STUDIO_RPC_TX_BUF_SIZE];
static uint16_t reply_len;
static bool awaiting_reply;
static uint32_t awaiting_id;

/* `request_response` is field 1 of Response (wire tag 0x0A) and `request_id` is
 * field 1 of it (varint, tag 0x08), so the id is readable without a decode.
 * Needed because a request can be offered more than once: a reply to whatever was
 * outstanding before must never be handed to the request in flight.
 */
static bool reply_request_id(const uint8_t *p, uint16_t len, uint32_t *id) {
    uint16_t i = 1;
    uint32_t v = 0;
    uint8_t shift = 0;

    /* An event frame is also UI_T_U_RPC; only a `request_response` may match, or a
     * misread notification could be handed to the RPC caller as its reply.
     */
    if (len < 3 || p[0] != 0x0A) {
        return false;
    }

    while (i < len && (p[i] & 0x80U) != 0) { /* sub-message length varint */
        i++;
    }

    if (++i >= len) {
        return false;
    }

    if (p[i] != 0x08) { /* proto3 drops a zero request_id */
        *id = 0;

        return true;
    }

    i++;

    while (i < len) {
        uint8_t b = p[i++];

        v |= (uint32_t)(b & 0x7fU) << shift;

        if ((b & 0x80U) == 0) {
            *id = v;

            return true;
        }

        shift += 7;
    }

    return false;
}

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

/* Which requests belong to the UI core. Screen and theme travel whole:
 * their state is entirely there. `assets` splits by choice — the store
 * (list, upload, delete, GC) is answered here because this core owns the
 * flash, while the anim face is answered there because that core has the
 * art, the players and the anim screen.
 */
static uint8_t tunnel_request_choice(const zmk_studio_Request *req) {
    switch (req->which_subsystem) {
    case zmk_studio_Request_screen_tag:
        return req->subsystem.screen.which_request_type;
    case zmk_studio_Request_theme_tag:
        return req->subsystem.theme.which_request_type;
    case zmk_studio_Request_assets_tag:
        return req->subsystem.assets.which_request_type;
    default:
        return 0;
    }
}

static bool is_tunnelled(uint8_t subsystem, uint8_t choice) {
    switch (subsystem) {
    case zmk_studio_Request_screen_tag:
    case zmk_studio_Request_theme_tag:
        return true;
    case zmk_studio_Request_assets_tag:
        return choice == zmk_assets_Request_activate_asset_tag ||
               choice == zmk_assets_Request_get_background_tag ||
               choice == zmk_assets_Request_set_background_tag;
    default:
        return false;
    }
}

/* Mirrors the SECURED registrations beside the handlers themselves;
 * anything that persists settings on the peer is gated here. */
static bool tunnel_request_secured(uint8_t subsystem, uint8_t choice) {
    if (subsystem == zmk_studio_Request_screen_tag) {
        return choice == zmk_screen_Request_set_display_config_tag ||
               choice == zmk_screen_Request_set_clock_config_tag;
    }
    if (subsystem == zmk_studio_Request_theme_tag) {
        return choice == zmk_theme_Request_set_theme_tag;
    }
    return subsystem == zmk_studio_Request_assets_tag &&
           (choice == zmk_assets_Request_activate_asset_tag ||
            choice == zmk_assets_Request_set_background_tag);
}

/* A response built here has to carry the id of the request it answers: the RPC
 * core only stamps the id onto a handler's *return* value, so anything sent from
 * inside the handler would otherwise reach the client with id 0 and be dropped as
 * an unknown response.
 */
static void tunnel_answer_local(const zmk_studio_Request *req, zmk_studio_Response resp) {
    resp.type.request_response.request_id = req->request_id;

    int err = zmk_studio_send_response(&resp);

    if (err < 0) {
        LOG_WRN("tunnel: local response failed (%d)", err);
    }
}

static void tunnel_answer_error(const zmk_studio_Request *req, zmk_meta_ErrorConditions why) {
    tunnel_answer_local(req, ZMK_RPC_RESPONSE(meta, simple_error, why));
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

/* The mirror frame is the peer's only source for the wall clock, and persisting
 * the synced epoch above is itself a flash op that parks the peer — so the mirror
 * is retried until the peer has taken it, and only then is set_time answered: a
 * reply that says "synced" must not precede the clock. Bounded, because the
 * resync that follows every flash op is the backstop.
 */
#define TIME_MIRROR_DELIVERY_MS 500

static void mirror_time_delivered(void) {
    int64_t deadline = k_uptime_get() + TIME_MIRROR_DELIVERY_MS;

    while (zmk_ui_state_client_publish_time() != 0) {
        if (k_uptime_get() >= deadline) {
            LOG_WRN("tunnel: time mirror refused — the next resync carries it");
            return;
        }

        k_msleep(10);
    }
}

bool zmk_ui_link_rpc_tunnel_handle(const zmk_studio_Request *req) {
    uint8_t subsystem = req->which_subsystem;
    uint8_t choice = tunnel_request_choice(req);

    if (!is_tunnelled(subsystem, choice)) {
        return false;
    }

    if (tunnel_request_secured(subsystem, choice) &&
        zmk_studio_core_get_lock_state() != ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED) {
        tunnel_answer_error(req, zmk_meta_ErrorConditions_UNLOCK_REQUIRED);
        return true;
    }

    if (subsystem == zmk_studio_Request_screen_tag &&
        choice == zmk_screen_Request_set_time_tag) {
        /* Answered here instead of forwarded: the peer's wall clock is a mirror of
         * this core's (ui_d_time_sync), so a synced epoch only sticks if it is
         * published down the bus — writing it into the peer's own clock would be
         * undone by the next mirror frame.
         */
        mirror_set_time(req);
        mirror_time_delivered();
        tunnel_answer_local(req, ZMK_RPC_RESPONSE(screen, set_time, true));
        return true;
    }

    static uint8_t req_buf[512];
    pb_ostream_t stream = pb_ostream_from_buffer(req_buf, sizeof(req_buf));

    if (!pb_encode(&stream, &zmk_studio_Request_msg, req) ||
        stream.bytes_written > UI_MSG_MAX) {
        LOG_WRN("tunnel: request too large or unencodable for the UI bus");
        tunnel_answer_error(req, zmk_meta_ErrorConditions_GENERIC);
        return true;
    }

    if (k_mutex_lock(&tunnel_lock, K_MSEC(TUNNEL_TIMEOUT_MS)) != 0) {
        LOG_WRN("tunnel: another tunneled request is still outstanding");
        tunnel_answer_error(req, zmk_meta_ErrorConditions_GENERIC);
        return true;
    }

    k_sem_reset(&tunnel_reply);
    awaiting_reply = true;
    awaiting_id = req->request_id;

    const int64_t deadline = k_uptime_get() + TUNNEL_TIMEOUT_MS;
    int err = 0;
    bool answered = false;

    for (;;) {
        /* Bound every step by what is left, because this thread is the one Studio
         * uses for everything: an overrun here is a timeout on an unrelated call
         * that happens to be queued behind it.
         */
        int64_t left = deadline - k_uptime_get();

        if (left <= 0) {
            break;
        }

        err = ui_send_wait(UI_T_D_RPC, req_buf, stream.bytes_written,
                           (uint32_t)MIN((int64_t)TUNNEL_DELIVERY_MS, left));
        if (err != 0) {
            break; /* the bus itself is refusing: waiting for a reply cannot help */
        }

        left = deadline - k_uptime_get();

        if (left > 0 && k_sem_take(&tunnel_reply, K_MSEC(MIN((int64_t)TUNNEL_RETRY_MS, left))) ==
                               0) {
            answered = true;
            break;
        }

        if (k_uptime_get() >= deadline) {
            break;
        }

        LOG_WRN("tunnel: subsystem %u request %u unanswered, resending",
                (unsigned int)subsystem, (unsigned int)choice);
    }

    awaiting_reply = false;

    if (!answered) {
        k_mutex_unlock(&tunnel_lock);
        LOG_WRN("tunnel: UI core did not answer subsystem %d request %d (send %d)", subsystem,
                choice, err);
        tunnel_answer_error(req, zmk_meta_ErrorConditions_GENERIC);
        return true;
    }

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
         * in-flight request owns the mutex.
         */
        uint32_t id;

        if (reply_request_id(payload, len, &id) && id == awaiting_id) {
            memcpy(reply_buf, payload, len);
            reply_len = len;
            k_sem_give(&tunnel_reply);
            return;
        }
    }

    if (is_reply) {
        LOG_DBG("tunnel: reply for a finished request, forwarding as event");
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
