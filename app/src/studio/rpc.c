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

#include "../ui_link/crumb_shm.h"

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

/* Longest tolerable mid-frame silence from the host (frames arrive in one
 * burst; this only ever expires on a lost or corrupted tail). */
#define RPC_RX_BYTE_TIMEOUT_MS 15000

static K_MUTEX_DEFINE(rpc_transport_mutex);
static struct zmk_rpc_transport *selected_transport;

struct ring_buf *zmk_rpc_get_rx_buf(void) { return &rpc_rx_buf; }

#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
/* Where the last decoded chunk's bytes actually went: the a15 crash hunt prints
 * these from the crumb readout, so a faulting store's address can be compared
 * against the real request struct and the last read-callback window.
 */
volatile struct zmk_rpc_diag_s zmk_rpc_diag;

/* Stall-sentinel witnesses: where the RPC thread is and whether it moves. The
 * sentinel latches these on a stall — a frozen beat means the thread is stuck
 * inside one loop iteration, an advancing beat means it is spinning, and the
 * stage names the phase. */
volatile uint32_t zmk_rpc_wit_beat;    /* rpc_frame_collect outer iterations */
volatile uint32_t zmk_rpc_wit_stage;   /* 0 idle, 1 collect, 2 decode, 3 handle, 4 send */
volatile uint32_t zmk_rpc_wit_len;     /* bytes collected so far in the current frame */
volatile uint32_t zmk_rpc_wit_framing; /* framing state-machine state */

/* RX-path witnesses: did the bytes reach the decoder, and what happened to the
 * frames. rxbytes is committed by the transport's serial_cb (see
 * uart_rpc_transport.c); the rest are counted here. A wedge with rxbytes short
 * of the sent payload means the bytes never arrived (USB OUT); rxbytes complete
 * with a drop counter up means they arrived corrupt and framing discarded them. */
volatile uint32_t zmk_rpc_wit_rxbytes;   /* bytes serial_cb committed to the RX ring */
volatile uint32_t zmk_rpc_wit_frames_ok; /* frames collected whole and handed up */
volatile uint32_t zmk_rpc_wit_frames_err; /* frames dropped on a framing error */
volatile uint32_t zmk_rpc_wit_frames_tmo; /* frames dropped on the mid-frame byte timeout */
#endif

void zmk_rpc_rx_notify(void) { k_sem_give(&rpc_rx_sem); }

#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
/* The shm read-callback counters are post-mortem evidence while a fault record
 * is pending: this (post-reboot) boot's RPC traffic must not add to the dead
 * boot's totals before the host drains them.
 */
static bool rpc_diag_counters_live(void) {
    return ((const volatile struct amp_fatal *)(uintptr_t)AMP_FATAL_BASE)->magic != AMP_FATAL_MAGIC;
}
#endif

/* A frame larger than the RX ring could not be represented in the Request
 * struct anyway, so the ring's size is the cap past which dropping is the
 * same outcome decoding would reach.
 */
#define RPC_FRAME_BUF_SIZE CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE
static uint8_t rpc_frame_buf[RPC_FRAME_BUF_SIZE];

#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
/* The shm counters now count frames fed to the decoder, not ring reads: the
 * totals survive in shm while a fault record is still pending.
 */
static void rpc_diag_frame(size_t len) {
    zmk_rpc_diag.buf = (uint32_t)(uintptr_t)rpc_frame_buf;
    zmk_rpc_diag.count = (uint32_t)len;
    zmk_rpc_diag.written = (uint32_t)len;

    if (!rpc_diag_counters_live()) {
        return;
    }

    volatile struct amp_bench *bench = (volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;
    uint32_t slot = bench->cell[AMP_BENCH_RCB_ENTRY] & 3U;

    bench->cell[AMP_BENCH_RCB_HBUF + slot] = (uint32_t)(uintptr_t)rpc_frame_buf;
    bench->cell[AMP_BENCH_RCB_HCNT + slot] = (uint32_t)len;
    bench->cell[AMP_BENCH_RCB_CB] = 0U; /* memory-fed decode: no stream callback */
    bench->cell[AMP_BENCH_RCB_ST] = 0U;
    bench->cell[AMP_BENCH_RCB_ENTRY] += 1U;
    bench->cell[AMP_BENCH_RCB_CALLS] += 1U;
    bench->cell[AMP_BENCH_RCB_TOTAL] += len;

    if ((uint32_t)len > bench->cell[AMP_BENCH_RCB_MAXCNT]) {
        bench->cell[AMP_BENCH_RCB_MAXCNT] = (uint32_t)len;
    }

    bench->cell[AMP_BENCH_RCB_MAGIC] = AMP_RCB_LATCH;
}
#else
#define rpc_diag_frame(len)                                                                        \
    do {                                                                                           \
        (void)(len);                                                                               \
    } while (0)
#endif

/* Collect one whole SOF..EOF frame and hand back its length, or 0 to drop
 * and resync. Decoding only ever runs on fully arrived bytes from memory:
 * a decoder fed live from the ring suspends deep in its call tree (with
 * spilled register windows and half-evaluated callback arguments) on every
 * transport wait, and resumes into whatever refilled those slots. All the
 * waiting lives here, between bytes, where a yield is harmless.
 */
static size_t rpc_frame_collect(void) {
    size_t len = 0;

    rpc_framing_state = FRAMING_STATE_IDLE;

#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
    zmk_rpc_wit_stage = 1; /* collect */
#endif

    for (;;) {
        uint8_t *ring_data;
        uint32_t have = ring_buf_get_ptr(&rpc_rx_buf, &ring_data, 0);

#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
        zmk_rpc_wit_beat++;
        zmk_rpc_wit_len = (uint32_t)len;
        zmk_rpc_wit_framing = (uint32_t)rpc_framing_state;
#endif

        if (have == 0) {
            /* First byte of a frame may take forever (idle link); bytes of an
             * open frame are bounded, so a lost tail cannot pin the pump. */
            k_timeout_t wait = (len > 0) ? K_MSEC(RPC_RX_BYTE_TIMEOUT_MS) : K_FOREVER;

            if (k_sem_take(&rpc_rx_sem, wait) != 0) {
                LOG_WRN("RPC frame stalled after %zu B, dropping", len);
#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
                zmk_rpc_wit_frames_tmo++;
#endif
                return 0;
            }

            continue;
        }

        for (uint32_t i = 0; i < have; i++) {
            bool data_byte = studio_framing_process_byte(&rpc_framing_state, ring_data[i]);
            bool frame_done = rpc_framing_state == FRAMING_STATE_EOF;

            if (rpc_framing_state == FRAMING_STATE_ERR) {
                LOG_WRN("RPC framing error after %zu B, resyncing", len);
                ring_buf_consume(&rpc_rx_buf, i + 1);
#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
                zmk_rpc_wit_frames_err++;
#endif
                return 0;
            }

            if (data_byte) {
                if (len >= RPC_FRAME_BUF_SIZE) {
                    LOG_WRN("RPC frame exceeds %d B, dropping", RPC_FRAME_BUF_SIZE);
                    ring_buf_consume(&rpc_rx_buf, i + 1);
                    return 0;
                }

                rpc_frame_buf[len++] = ring_data[i];
            }

            if (frame_done) {
                ring_buf_consume(&rpc_rx_buf, i + 1);
                rpc_diag_frame(len);
#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
                zmk_rpc_wit_frames_ok++;
#endif
                return len;
            }
        }

        ring_buf_consume(&rpc_rx_buf, have);
    }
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

    LOG_DBG("send_response: response sent (type=%d), tx_buf remaining=%u", resp->which_type,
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
    if (ring_buf_put(&rpc_tx_buf, &framing_byte, 1) != 1) {
        /* TX ring full: a frame without its SOF desyncs the host's framing
         * state machine. Drop the whole frame rather than emit a malformed
         * one; the caller reports the relay failure. */
        ret = -EIO;
        goto payload_exit;
    }
    selected_transport->tx_notify(&rpc_tx_buf, 1, false, user_data);

    if (!rpc_tx_buffer_write(&stream, payload, len)) {
        ret = -EIO;
    }

    framing_byte = FRAMING_EOF;
    if (ring_buf_put(&rpc_tx_buf, &framing_byte, 1) != 1) {
        /* Payload is out but unterminated: the host resyncs on the next SOF,
         * but report that this reply may not have landed. */
        ret = -EIO;
    }
    selected_transport->tx_notify(&rpc_tx_buf, 1, true, user_data);

payload_exit:
    k_mutex_unlock(&rpc_transport_mutex);
    return ret;
}

/* One decoder instance exists (this thread), but the messages do not belong
 * on its stack: the Request union carries a 1 KiB upload-chunk buffer and
 * the Response is returned by value, so a single loop iteration costs about
 * half the thread's stack — decode state must not live where a deep call
 * chain runs. The bench diag pointers follow (&req just reports a static
 * address now).
 */
static zmk_studio_Request req_pool;
static zmk_studio_Response resp_pool;

static void rpc_main(void) {
    for (;;) {
        size_t frame_len = rpc_frame_collect();

        if (frame_len == 0) {
            continue;
        }

        pb_istream_t stream = pb_istream_from_buffer(rpc_frame_buf, frame_len);
        zmk_studio_Request *const req = &req_pool;

        *req = (zmk_studio_Request)zmk_studio_Request_init_zero;
#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
        zmk_rpc_diag.req = (uint32_t)(uintptr_t)req;
        zmk_rpc_diag.data =
            (uint32_t)(uintptr_t)req->subsystem.assets.request_type.upload_data.data.bytes;
#endif
#if IS_ENABLED(CONFIG_THREAD_ANALYZER)
        thread_analyzer_print(0);
#endif // IS_ENABLED(CONFIG_THREAD_ANALYZER)
#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
        zmk_rpc_wit_stage = 2; /* decode */
#endif
        bool status = pb_decode(&stream, &zmk_studio_Request_msg, req);

        if (status) {
            LOG_DBG("RPC request decoded: subsystem=%d", req->which_subsystem);
            bool tunneled = false;
#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC_UI_TUNNEL)
            tunneled = zmk_ui_link_rpc_tunnel_handle(req);
#endif
            if (!tunneled) {
                zmk_studio_Response *const resp = &resp_pool;

#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
                zmk_rpc_wit_stage = 3; /* handle */
#endif
                *resp = handle_request(req);

#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
                zmk_rpc_wit_stage = 4; /* send */
#endif
                int err = zmk_studio_send_response(resp);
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
