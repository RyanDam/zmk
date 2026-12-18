/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI bus APPCPU server endpoint: heartbeat, log relay to the
 * PROCPU console, and a fatal-error report that leaves the core parked
 * (the PROCPU image keeps USB/BLE alive and owns recovery).
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_msg.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/logging/log_backend.h>

#include <esp_rom_sys.h>
#include <zephyr/fatal.h>

#include "transport.h"
#include "crumb_shm.h"

/*
 * Weak default: images that carry only the transport half of the
 * server (e.g. the bench hello image, no ZMK app) link against this and
 * treat every state message as unknown. The full UI image compiles
 * state_server.c, whose strong definition takes over.
 */
__weak bool zmk_ui_state_server_rx(uint8_t type, const uint8_t *payload, uint16_t len) {
    ARG_UNUSED(type);
    ARG_UNUSED(payload);
    ARG_UNUSED(len);
    return false;
}
#include "state.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if defined(CONFIG_ZMK_UI_REMOTE_SERVER)

static bool client_online;

void zmk_ui_server_report_ready(void); /* defined below */

static void server_rx(uint8_t type, const uint8_t *payload, uint16_t len) {
    switch (type) {
    case UI_T_D_PING:
        ui_send(UI_T_U_PONG, NULL, 0);
        /* The client's READY is one-shot and can be lost while we are still
         * booting. Re-announce on the first ping after boot so the client
         * resyncs even if it never saw our READY. */
        if (!client_online) {
            zmk_ui_server_report_ready();
        }
        if (!client_online) {
            LOG_INF("ui_link: client online");
        }
        client_online = true;
        break;
    case UI_T_D_READY: {
        /* Client payload is {bus version, zephyr version} as two u32s. The
         * images flash independently, so a version skew is operational
         * reality: log it loudly rather than block the handshake.
         */
        uint32_t peer_bus = len >= sizeof(uint32_t) ? ((const uint32_t *)payload)[0] : 0U;
        uint32_t peer_zephyr = len >= 2 * sizeof(uint32_t) ? ((const uint32_t *)payload)[1] : 0U;

        if (peer_bus != UI_BUS_VERSION) {
            LOG_ERR("ui_link: bus version mismatch (client v%u, this image v%u) - state sync "
                    "may be wrong",
                    peer_bus, UI_BUS_VERSION);
        }

        LOG_INF("ui_link: client ready (bus v%u, zephyr v%u)", peer_bus, peer_zephyr);
        client_online = true;

        /* The client re-announces after booting or restarting alone: re-arm the
         * park ISR (its own boot cleared the flag, and a flash op that finds this
         * core unbelievable runs with the shared cache suspended under it), then
         * ask it to re-publish all state we may have missed meanwhile.
         */
#if DT_NODE_HAS_STATUS(DT_NODELABEL(amp_barrier), okay)
        zmk_ui_flash_barrier_rearm();
#endif

        uint32_t mine = UI_BUS_VERSION;

        ui_send(UI_T_U_READY, &mine, sizeof(mine));
        break;
    }
    default:
        if (zmk_ui_state_server_rx(type, payload, len)) {
            break;
        }
        LOG_DBG("ui_link: unhandled msg type 0x%02x len %u", type, len);
        break;
    }
}

static int ui_link_server_init(void) {
    /* Park core 1 around PROCPU flash ops (settings saves etc.);
     * absent without the AMP fabric overlay (P0 hello shapes). This is the
     * earliest point that is safe to arm at: before the image is up, being
     * parked would stop this core's own boot (see flash_barrier.c), so the
     * PROCPU waits for `armed` rather than this arming sooner. Arming comes
     * before the transport opens because the first frame is what makes this
     * core look live to the peer: from there its flash ops must find a
     * parkable peer, not a moment later.
     */
#if DT_NODE_HAS_STATUS(DT_NODELABEL(amp_barrier), okay)
    zmk_ui_flash_barrier_install();
#endif

    int err = ui_transport_init(true, server_rx);

    if (err != 0) {
        LOG_ERR("ui_link: transport init failed (%d)", err);
    }

    return 0; /* keep the image alive; the client watchdog reports */
}

SYS_INIT(ui_link_server_init, APPLICATION, 55);

#if defined(CONFIG_LOG)

/* Immediate-mode log backend: the message is already formatted in this
 * image, so copy level + text across; the PROCPU side prints them with
 * an `apc|` prefix. Drops when the bus is down (ring full).
 */
#define LOGQ_DEPTH 8
#define LOGTXT_MAX (UI_MSG_MAX - 1U)

struct logq_item {
    char text[LOGTXT_MAX];
    uint8_t level;
    uint16_t len; /* LOGTXT_MAX is 499: a byte would truncate the tail */
};

K_MSGQ_DEFINE(log_msgq, sizeof(struct logq_item), LOGQ_DEPTH, 4);

/* Line accumulator fed by the standard formatter (the same log_output
 * route log_backend_net uses — this tree's log messages are opaque
 * cbprintf packages, not plain strings).
 */
static uint8_t log_fmt_buf[128];
static char log_line[LOGTXT_MAX];
static size_t log_line_len;
static uint8_t log_line_level;

static void logc_flush(void) {
    struct logq_item item;

    if (log_line_len == 0U) {
        return;
    }
    item.level = log_line_level;
    item.len = log_line_len;
    memcpy(item.text, log_line, log_line_len);
    item.text[log_line_len] = '\0';
    (void)k_msgq_put(&log_msgq, &item, K_NO_WAIT);
    log_line_len = 0;
}

static int logc_sink(uint8_t *buf, size_t size, void *ctx) {
    ARG_UNUSED(ctx);
    const uint8_t *p = buf;

    for (size_t i = 0; i < size; i++) {
        if (p[i] == '\n' || log_line_len >= LOGTXT_MAX - 1U) {
            logc_flush();
        } else {
            log_line[log_line_len++] = (char)p[i];
        }
    }
    return (int)size;
}

static int logc_avail(void *ctx) {
    ARG_UNUSED(ctx);
    return (int)sizeof(log_fmt_buf);
}

static const struct log_output ui_log_output = {
    .func = logc_sink,
    .get_available = logc_avail,
    .buf = log_fmt_buf,
    .size = sizeof(log_fmt_buf),
};

static void logc_process(const struct log_backend *const backend, union log_msg_generic *msg) {
    ARG_UNUSED(backend);

    log_line_level = msg->log.hdr.desc.level;
    log_format_func_t fmt = log_format_func_t_get(LOG_OUTPUT_TEXT);

    if (fmt == NULL) { /* CONFIG_LOG_OUTPUT off: level-only relay */
        logc_flush();
        return;
    }
    fmt(&ui_log_output, &msg->log, LOG_OUTPUT_FLAG_LEVEL);
    logc_flush();
}

static void logc_init(const struct log_backend *const backend) { ARG_UNUSED(backend); }

/* Nothing buffered to push: frames go out as they are produced. */
static void logc_panic(const struct log_backend *const backend) { ARG_UNUSED(backend); }

static const struct log_backend_api logc_api = {
    .process = logc_process,
    .init = logc_init,
    .panic = logc_panic,
};

LOG_BACKEND_DEFINE(log_backend_ui_link, logc_api, true);

static void logc_thread(void *p1, void *p2, void *p3) {
    struct logq_item item;

    while (true) {
        k_msgq_get(&log_msgq, &item, K_FOREVER);
        char buf[UI_MSG_MAX];

        buf[0] =
            (item.level <= LOG_LEVEL_WRN)
                ? (item.level == LOG_LEVEL_ERR ? 'E' : (item.level == LOG_LEVEL_WRN ? 'W' : 'I'))
                : 'D';
        memcpy(&buf[1], item.text, item.len + 1U);
        ui_send(UI_T_U_LOG, buf, item.len + 1U);
    }
}

K_THREAD_DEFINE(logc_thread_id, 2048, logc_thread, NULL, NULL, NULL, 7, 0, 0);

#endif /* CONFIG_LOG */

void zmk_ui_server_report_ready(void) {
    uint32_t mine = UI_BUS_VERSION;

    ui_send(UI_T_U_READY, &mine, sizeof(mine));
}

#if defined(CONFIG_ZMK_UI_SERVER_FAULT_RELAY)

/*
 * Xtensa's struct arch_esf is a placeholder (the faulting window's
 * registers live in the stack spill area), so there is no PC to read
 * here; the reason code is the useful part.
 */
void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf) {
    ARG_UNUSED(esf);
    struct ui_u_fault f = {
        .code = reason,
        .pc = 0U,
    };

    /* The reason has to land somewhere that is not this core's console: on the
     * bench unit its uart0 leg is dead, and the ROM's printf blocks there once
     * the FIFO has no reader — which is how a fault relay ends up being the
     * thing that kills the core.
     */
    if (IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)) {
        zmk_tab1a_crumb_reason(reason);
    } else {
        esp_rom_printf("apc0: FATAL code=%u pc=0x%08x\n", reason, f.pc);
    }

    /* Best effort across the bus; if it misses, the client's
     * heartbeat watchdog notices anyway.
     */
    (void)ui_send(UI_T_U_FAULT, &f, sizeof(f));

    for (;;) {
        /* Park this core: the PROCPU image survives and the user
         * keeps HID/BLE. Recovery is `ui restart` or a reboot.
         */
        __asm__ __volatile__("waiti 0");
    }
    CODE_UNREACHABLE;
}

#endif /* CONFIG_ZMK_UI_SERVER_FAULT_RELAY */

#endif /* CONFIG_ZMK_UI_REMOTE_SERVER */
