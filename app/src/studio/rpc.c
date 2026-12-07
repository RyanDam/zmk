/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include "msg_framing.h"

#include <pb_encode.h>
#include <pb_decode.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/debug/thread_analyzer.h>
#include <zephyr/logging/log.h>

#include <string.h>

LOG_MODULE_REGISTER(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/studio/core.h>
#include <zmk/studio/rpc.h>

#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC_UI_TUNNEL)
#include "../ui_link/rpc_tunnel.h"
#endif

ZMK_EVENT_IMPL(zmk_studio_rpc_notification);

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
    // LOG_DBG("Got subsystem func for %d", subsys->subsystem_choice);

    for (int i = subsys->handlers_start_index; i <= subsys->handlers_end_index; i++) {
        struct zmk_rpc_subsystem_handler *sub_handler;
        STRUCT_SECTION_GET(zmk_rpc_subsystem_handler, i, &sub_handler);
        if (sub_handler->request_choice == which_req) {
            if (sub_handler->security == ZMK_STUDIO_RPC_HANDLER_SECURED &&
                zmk_studio_core_get_lock_state() != ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED) {
                return ZMK_RPC_RESPONSE(meta, simple_error,
                                        zmk_meta_ErrorConditions_UNLOCK_REQUIRED);
            }
            return sub_handler->func(req);
        }
    }
    LOG_ERR("No handler func found for %d", which_req);
    return ZMK_RPC_RESPONSE(meta, simple_error, zmk_meta_ErrorConditions_RPC_NOT_FOUND);
}

static zmk_studio_Response handle_request(const zmk_studio_Request *req) {
    zmk_studio_core_reschedule_lock_timeout();
    struct zmk_rpc_subsystem *sub = find_subsystem_for_choice(req->which_subsystem);
    if (!sub) {
        LOG_WRN("No subsystem found for choice %d", req->which_subsystem);
        return ZMK_RPC_RESPONSE(meta, simple_error, zmk_meta_ErrorConditions_RPC_NOT_FOUND);
    }

    zmk_studio_Response resp = sub->func(sub, req);
    resp.type.request_response.request_id = req->request_id;

    return resp;
}

RING_BUF_DECLARE(rpc_rx_buf, CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE);

static K_SEM_DEFINE(rpc_rx_sem, 0, 1);

static enum studio_framing_state rpc_framing_state;

static K_MUTEX_DEFINE(rpc_transport_mutex);
static struct zmk_rpc_transport *selected_transport;

struct ring_buf *zmk_rpc_get_rx_buf(void) { return &rpc_rx_buf; }

void zmk_rpc_rx_notify(void) { k_sem_give(&rpc_rx_sem); }

static bool rpc_read_cb(pb_istream_t *stream, uint8_t *buf, size_t count) {
    uint32_t write_offset = 0;

    do {
        uint8_t *buffer;
        /* get_ptr hands back the whole contiguous run, so cap it at what the
         * caller still needs: write_offset indexes their buffer. */
        uint32_t len = MIN(ring_buf_get_ptr(&rpc_rx_buf, &buffer, 0), count - write_offset);

        if (len > 0) {
            for (uint32_t i = 0; i < len; i++) {
                if (studio_framing_process_byte(&rpc_framing_state, buffer[i])) {
                    buf[write_offset++] = buffer[i];
                }
            }
        } else {
            k_sem_take(&rpc_rx_sem, K_FOREVER);
        }

        ring_buf_consume(&rpc_rx_buf, len);
    } while (write_offset < count && rpc_framing_state != FRAMING_STATE_EOF);

    if (rpc_framing_state == FRAMING_STATE_EOF) {
        stream->bytes_left = 0;
        return false;
    } else {
        return true;
    }
}

static pb_istream_t pb_istream_for_rx_ring_buf() {
    pb_istream_t stream = {&rpc_read_cb, NULL, SIZE_MAX};
    return stream;
}

RING_BUF_DECLARE(rpc_tx_buf, CONFIG_ZMK_STUDIO_RPC_TX_BUF_SIZE);

struct ring_buf *zmk_rpc_get_tx_buf(void) { return &rpc_tx_buf; }

/* How long to wait for the TX ring to drain when it is full (transport
 * back-pressure, e.g. the USB bus is suspended). Bounded so a stalled
 * transport drops the message instead of spinning forever while holding
 * rpc_transport_mutex, which would deadlock both the RPC thread and the
 * event thread. */
#define RPC_TX_BUF_DRAIN_TIMEOUT_MS 500

static bool rpc_tx_buffer_write(pb_ostream_t *stream, const uint8_t *buf, size_t count) {
    void *user_data = stream->state;
    size_t written = 0;

    int64_t wait_start = k_uptime_get();
    do {
        uint32_t write_idx = 0;
        size_t in_idx = 0;

        /* Claimed by available space, not by the remaining payload: an escaped
         * byte needs two slots, so a one-byte window must fall through to the
         * back-pressure path below instead of stalling the loop. The payload
         * bound is in_idx < count - written. */
        uint8_t *write_buf;
        uint32_t claim_len = ring_buf_put_ptr(&rpc_tx_buf, &write_buf, 0);

        if (claim_len == 0) {
            if (k_uptime_delta(&wait_start) > RPC_TX_BUF_DRAIN_TIMEOUT_MS) {
                LOG_ERR("RPC TX buffer did not drain in %d ms, dropping message",
                        RPC_TX_BUF_DRAIN_TIMEOUT_MS);
                return false;
            }
            k_sleep(K_MSEC(1));
            continue;
        }

        /* An escaped byte needs two slots, so a window whose last slot is left
         * is not big enough: stop there and let the next claim write the escape
         * and the byte together, rather than committing a lone escape and
         * losing the byte it stands for. */
        while (in_idx < count - written && write_idx < claim_len) {
            uint8_t b = buf[written + in_idx];
            bool needs_escape = false;

            switch (b) {
            case FRAMING_EOF:
            case FRAMING_ESC:
            case FRAMING_SOF:
                needs_escape = true;
                break;
            default:
                break;
            }

            if (needs_escape && write_idx + 1 >= claim_len) {
                break;
            }

            if (needs_escape) {
                write_buf[write_idx++] = FRAMING_ESC;
            }

            write_buf[write_idx++] = b;
            in_idx++;
        }

        ring_buf_commit(&rpc_tx_buf, write_idx);

        written += in_idx;

        selected_transport->tx_notify(&rpc_tx_buf, write_idx, false, user_data);
    } while (written < count);

    return true;
}

static pb_ostream_t pb_ostream_for_tx_buf(void *user_data) {
    pb_ostream_t stream = {&rpc_tx_buffer_write, (void *)user_data, SIZE_MAX, 0};
    return stream;
}

int zmk_studio_send_response(const zmk_studio_Response *resp) {
    k_mutex_lock(&rpc_transport_mutex, K_FOREVER);

    if (!selected_transport) {
        LOG_WRN("send_response: no transport selected, dropping response");
        goto exit;
    }

    void *user_data = selected_transport->tx_user_data ? selected_transport->tx_user_data() : NULL;

    pb_ostream_t stream = pb_ostream_for_tx_buf(user_data);

    uint8_t framing_byte = FRAMING_SOF;
    ring_buf_put(&rpc_tx_buf, &framing_byte, 1);

    selected_transport->tx_notify(&rpc_tx_buf, 1, false, user_data);

    /* Now we are ready to encode the message! */
    bool status = pb_encode(&stream, &zmk_studio_Response_msg, resp);

    if (!status) {
#if !IS_ENABLED(CONFIG_NANOPB_NO_ERRMSG)
        LOG_ERR("Failed to encode the message %s", stream.errmsg);
#endif // !IS_ENABLED(CONFIG_NANOPB_NO_ERRMSG)
        /* Still terminate the framing so the receiver can resynchronize
         * after the truncated message. */
        framing_byte = FRAMING_EOF;
        ring_buf_put(&rpc_tx_buf, &framing_byte, 1);
        selected_transport->tx_notify(&rpc_tx_buf, 1, true, user_data);
        return -EINVAL;
    }

    framing_byte = FRAMING_EOF;
    ring_buf_put(&rpc_tx_buf, &framing_byte, 1);

    selected_transport->tx_notify(&rpc_tx_buf, 1, true, user_data);

    LOG_INF("send_response: response sent (type=%d), tx_buf remaining=%u", resp->which_type,
            ring_buf_size_get(&rpc_tx_buf));

exit:
    k_mutex_unlock(&rpc_transport_mutex);
    return 0;
}

/*
 * Hand an already-encoded zmk.studio.Response to the transport: same SOF /
 * escaping / EOF sequence as zmk_studio_send_response, but the payload bytes
 * are never decoded or re-encoded. Used by the UI-link RPC tunnel to stream
 * a peer core's replies and notifications through verbatim.
 */
int zmk_studio_send_response_payload(const uint8_t *payload, size_t len) {
    int ret = 0;

    k_mutex_lock(&rpc_transport_mutex, K_FOREVER);

    if (!selected_transport) {
        LOG_WRN("send_response_payload: no transport selected, dropping %zu B", len);
        ret = -ENOTCONN;
        goto payload_exit;
    }

    void *user_data = selected_transport->tx_user_data ? selected_transport->tx_user_data() : NULL;
    pb_ostream_t stream = pb_ostream_for_tx_buf(user_data);

    uint8_t framing_byte = FRAMING_SOF;
    ring_buf_put(&rpc_tx_buf, &framing_byte, 1);
    selected_transport->tx_notify(&rpc_tx_buf, 1, false, user_data);

    if (!rpc_tx_buffer_write(&stream, payload, len)) {
        ret = -EIO;
    }

    framing_byte = FRAMING_EOF;
    ring_buf_put(&rpc_tx_buf, &framing_byte, 1);
    selected_transport->tx_notify(&rpc_tx_buf, 1, true, user_data);

payload_exit:
    k_mutex_unlock(&rpc_transport_mutex);
    return ret;
}

static void rpc_main(void) {
    for (;;) {
        pb_istream_t stream = pb_istream_for_rx_ring_buf();
        zmk_studio_Request req = zmk_studio_Request_init_zero;
#if IS_ENABLED(CONFIG_THREAD_ANALYZER)
        thread_analyzer_print(0);
#endif // IS_ENABLED(CONFIG_THREAD_ANALYZER)
        bool status = pb_decode(&stream, &zmk_studio_Request_msg, &req);

        rpc_framing_state = FRAMING_STATE_IDLE;

        if (status) {
            LOG_INF("RPC request decoded: subsystem=%d", req.which_subsystem);
            bool tunneled = false;
#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC_UI_TUNNEL)
            tunneled = zmk_ui_link_rpc_tunnel_handle(&req);
#endif
            if (!tunneled) {
                zmk_studio_Response resp = handle_request(&req);

                int err = zmk_studio_send_response(&resp);
#if IS_ENABLED(CONFIG_THREAD_ANALYZER)
                thread_analyzer_print(0);
#endif // IS_ENABLED(CONFIG_THREAD_ANALYZER)
                if (err < 0) {
                    LOG_ERR("Failed to send the RPC response %d", err);
                }
            }
        } else {
            LOG_DBG("Decode failed");
        }
    }
}

K_THREAD_DEFINE(studio_rpc_thread, CONFIG_ZMK_STUDIO_RPC_THREAD_STACK_SIZE, rpc_main, NULL, NULL,
                NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

static void refresh_selected_transport(void) {
    enum zmk_transport transport = zmk_endpoint_get_selected().transport;
    struct zmk_rpc_transport *next = NULL;

#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC_TRANSPORT_UART_PREFERRED)
    /* Endpoint-less devices (Coban Tab 1a) have no USB endpoint to key transport
     * selection off; pin the UART transport by name while the Kconfig option is on. */
    STRUCT_SECTION_FOREACH(zmk_rpc_transport, t) {
        if (t->name != NULL && strcmp(t->name, "uart") == 0) {
            next = t;
            break;
        }
    }
#endif

    if (next == NULL) {
        STRUCT_SECTION_FOREACH(zmk_rpc_transport, t) {
            if (t->transport == transport) {
                next = t;
                break;
            }
        }
    }

    k_mutex_lock(&rpc_transport_mutex, K_FOREVER);

    if (selected_transport && selected_transport == next) {
        goto exit_refresh;
    }

    if (selected_transport) {
        if (selected_transport->rx_stop) {
            selected_transport->rx_stop();
        }
        selected_transport = NULL;
#if IS_ENABLED(CONFIG_ZMK_STUDIO_LOCK_ON_DISCONNECT)
        zmk_studio_core_lock();
#endif
    }

    selected_transport = next;
    if (selected_transport) {
        if (selected_transport->rx_start) {
            selected_transport->rx_start();
        }
        LOG_INF("RPC transport selected: %s (endpoint transport=%d)", selected_transport->name,
                transport);
    } else {
        LOG_WRN("Failed to select a transport! (endpoint transport=%d)", transport);
    }

exit_refresh:
    k_mutex_unlock(&rpc_transport_mutex);
}

static int zmk_rpc_init(void) {
    int prev_choice = -1;
    struct zmk_rpc_subsystem *prev_sub = NULL;
    int i = 0;

    STRUCT_SECTION_FOREACH(zmk_rpc_subsystem_handler, handler) {
        struct zmk_rpc_subsystem *sub = find_subsystem_for_choice(handler->subsystem_choice);

        __ASSERT(sub != NULL, "RPC Handler for unknown subsystem choice %d",
                 handler->subsystem_choice);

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

    refresh_selected_transport();

    return 0;
}

SYS_INIT(zmk_rpc_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static int studio_rpc_listener_cb(const zmk_event_t *eh) {
    struct zmk_endpoint_changed *ep_changed = as_zmk_endpoint_changed(eh);
    if (ep_changed) {
        refresh_selected_transport();
        return ZMK_EV_EVENT_BUBBLE;
    }

    struct zmk_studio_rpc_notification *rpc_notify = as_zmk_studio_rpc_notification(eh);
    if (rpc_notify) {
        zmk_studio_Response resp = zmk_studio_Response_init_zero;
        resp.which_type = zmk_studio_Response_notification_tag;
        resp.type.notification = rpc_notify->notification;
        zmk_studio_send_response(&resp);
        return ZMK_EV_EVENT_BUBBLE;
    }

    zmk_studio_Notification n = zmk_studio_Notification_init_zero;
    STRUCT_SECTION_FOREACH(zmk_rpc_event_mapper, mapper) {
        int ret = mapper->func(eh, &n);
        if (ret >= 0) {
            raise_zmk_studio_rpc_notification(
                (struct zmk_studio_rpc_notification){.notification = n});
            break;
        }
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(studio_rpc, studio_rpc_listener_cb);
ZMK_SUBSCRIPTION(studio_rpc, zmk_endpoint_changed);
ZMK_SUBSCRIPTION(studio_rpc, zmk_studio_rpc_notification);
