/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI-image half of the Studio RPC tunnel: the peer core forwards raw
 * zmk.studio.Request bytes for the subsystems whose state lives here
 * (screen, theme); this decodes them, dispatches through the handler
 * table the subsystem files build beside the screens, and streams the
 * framed reply — or an event notification — back over the UI bus.
 *
 * Deliberately missing, by design: any transport, the lock state and
 * the endpoint machinery. The host core enforces the SECURED handlers
 * against its own lock before a request ever reaches this core, so the
 * delegate below skips that check (its table entries still carry the
 * flag: it is the host's gate list, kept honest beside the handlers).
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>

#include <pb_decode.h>
#include <pb_encode.h>

#include <zmk/event_manager.h>
#include <zmk/studio/rpc.h>

#include "rpc_tunnel.h"
#include "transport.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_RPC_SERVER)

ZMK_EVENT_IMPL(zmk_studio_rpc_notification);

static K_MUTEX_DEFINE(rpc_lock);
static uint8_t rsp_buf[512];

static struct zmk_rpc_subsystem *find_subsystem_for_choice(uint8_t choice) {
    STRUCT_SECTION_FOREACH(zmk_rpc_subsystem, sub) {
        if (sub->subsystem_choice == choice) {
            return sub;
        }
    }

    return NULL;
}

zmk_studio_Response zmk_rpc_subsystem_delegate_to_subs(const struct zmk_rpc_subsystem *subsys,
                                                       const zmk_studio_Request *req,
                                                       uint8_t which_req) {
    for (int i = subsys->handlers_start_index; i <= subsys->handlers_end_index; i++) {
        struct zmk_rpc_subsystem_handler *sub_handler;

        STRUCT_SECTION_GET(zmk_rpc_subsystem_handler, i, &sub_handler);
        if (sub_handler->request_choice == which_req) {
            return sub_handler->func(req);
        }
    }

    LOG_ERR("tunnel server: no handler func found for %d", which_req);
    return ZMK_RPC_RESPONSE(meta, simple_error, zmk_meta_ErrorConditions_RPC_NOT_FOUND);
}

static int send_frame(const zmk_studio_Response *resp) {
    int err;

    k_mutex_lock(&rpc_lock, K_FOREVER);

    pb_ostream_t stream = pb_ostream_from_buffer(rsp_buf, sizeof(rsp_buf));

    if (!pb_encode(&stream, &zmk_studio_Response_msg, resp)) {
        k_mutex_unlock(&rpc_lock);
        LOG_WRN("tunnel server: response encode failed");
        return -EMSGSIZE;
    }

    /* The host is waiting on exactly this frame, and its RX ISR is masked while
     * it is in a flash op: a refusal here is a 5 s stall on the other side, not a
     * dropped byte. A duplicate reply is harmless — Studio matches by request id.
     */
    err = ui_send_wait(UI_T_U_RPC, rsp_buf, stream.bytes_written, 1000);
    k_mutex_unlock(&rpc_lock);

    return err;
}

static void send_local_error(zmk_meta_ErrorConditions code) {
    zmk_studio_Response resp = ZMK_RPC_RESPONSE(meta, simple_error, code);

    send_frame(&resp);
}

/* Decode state must not live on the workqueue stack: the Request union
 * carries a 1 KiB upload buffer (1556 B measured) and the Response is 528 B.
 * One caller (the rx work item) touches these, so statics are safe.
 */
static zmk_studio_Request req_pool;
static zmk_studio_Response resp_pool;

void zmk_ui_link_rpc_server_rx(const uint8_t *payload, uint16_t len) {
    zmk_studio_Request *const req = &req_pool;
    zmk_studio_Response *const reply = &resp_pool;

    *req = (zmk_studio_Request)zmk_studio_Request_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(payload, len);

    if (!pb_decode(&stream, &zmk_studio_Request_msg, req)) {
        LOG_WRN("tunnel server: request decode failed");
        send_local_error(zmk_meta_ErrorConditions_MSG_DECODE_FAILED);
        return;
    }

    struct zmk_rpc_subsystem *sub = find_subsystem_for_choice(req->which_subsystem);

    if (!sub) {
        LOG_WRN("tunnel server: subsystem %d is not served here", (int)req->which_subsystem);
        *reply = ZMK_RPC_RESPONSE(meta, simple_error, zmk_meta_ErrorConditions_RPC_NOT_FOUND);
        reply->type.request_response.request_id = req->request_id;
        send_frame(reply);
        return;
    }

    *reply = sub->func(sub, req);

    /* Mirror rpc.c handle_request: the caller stamps the id, the subsystem
     * handlers never do. Studio clients correlate on it, so the reply must
     * carry the request's id or the client drops it as stale. */
    if (reply->which_type == zmk_studio_Response_request_response_tag) {
        reply->type.request_response.request_id = req->request_id;
    }

    int err = send_frame(reply);

    if (err < 0) {
        LOG_WRN("tunnel server: reply send failed (%d)", err);
    }
}

/*
 * Notifications (glass-side events a Studio client listens for): same
 * mapper-table flow as rpc.c, but the "transport" is the UI bus.
 */
static int studio_rpc_listener_cb(const zmk_event_t *eh) {
    struct zmk_studio_rpc_notification *rpc_notify = as_zmk_studio_rpc_notification(eh);

    if (rpc_notify) {
        zmk_studio_Response resp = zmk_studio_Response_init_zero;

        resp.which_type = zmk_studio_Response_notification_tag;
        resp.type.notification = rpc_notify->notification;
        send_frame(&resp);
        return ZMK_EV_EVENT_BUBBLE;
    }

    zmk_studio_Notification n = zmk_studio_Notification_init_zero;

    STRUCT_SECTION_FOREACH(zmk_rpc_event_mapper, mapper) {
        if (mapper->func(eh, &n) >= 0) {
            raise_zmk_studio_rpc_notification(
                (struct zmk_studio_rpc_notification){.notification = n});
            break;
        }
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(studio_rpc, studio_rpc_listener_cb);
ZMK_SUBSCRIPTION(studio_rpc, zmk_studio_rpc_notification);

/* Handler index ranges: same assignment rpc.c does, minus transports. */
static int ui_rpc_server_init(void) {
    int prev_choice = -1;
    struct zmk_rpc_subsystem *prev_sub = NULL;
    int i = 0;

    STRUCT_SECTION_FOREACH(zmk_rpc_subsystem_handler, handler) {
        struct zmk_rpc_subsystem *sub = find_subsystem_for_choice(handler->subsystem_choice);

        __ASSERT(sub != NULL, "RPC handler for unknown subsystem choice %d",
                 handler->subsystem_choice);

        /* A SECURED handler the tunnel forwards but the gate list misses would
         * be reachable from any Studio client while the device is locked: the
         * host cannot compile our table, so fail here instead. Assets forwards
         * only its anim-face choices — the SECURED store handlers registered
         * here (delete_asset) are legitimately not gated.
         */
        bool tunneled = handler->subsystem_choice == zmk_studio_Request_screen_tag ||
                        handler->subsystem_choice == zmk_studio_Request_theme_tag ||
                        (handler->subsystem_choice == zmk_studio_Request_assets_tag &&
                         ui_tunnel_assets_forwarded(handler->request_choice));

        if (handler->security == ZMK_STUDIO_RPC_HANDLER_SECURED && tunneled) {
            __ASSERT(ui_tunnel_request_secured(handler->subsystem_choice, handler->request_choice),
                     "SECURED tunneled handler (%d,%d) is missing from the tunnel gate list",
                     handler->subsystem_choice, handler->request_choice);
        }

        if (prev_choice < 0) {
            sub->handlers_start_index = i;
        } else if ((prev_choice != handler->subsystem_choice) && prev_sub) {
            prev_sub->handlers_end_index = i - 1;
            sub->handlers_start_index = i;
        }

        prev_choice = handler->subsystem_choice;
        prev_sub = sub;
        i++;
    }

    if (prev_sub) {
        prev_sub->handlers_end_index = i - 1;
    }

    return 0;
}

SYS_INIT(ui_rpc_server_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

#endif /* CONFIG_ZMK_UI_REMOTE_RPC_SERVER */
