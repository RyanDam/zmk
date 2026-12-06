/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI bus PROCPU endpoint (a19): owns the appcpu lifecycle (the SoC
 * loader boots it at POST_KERNEL), the heartbeat watchdog, and the
 * receive side of everything the UI image reports (logs, faults,
 * relays). State publication lives in state_client.c.
 */

#include <zephyr/kernel.h>
#include <zephyr/version.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>

#include <zmk/ui_link.h>

#include "transport.h"
#include "state.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if defined(CONFIG_ZMK_UI_REMOTE_CLIENT)

/* esp32s3-mp.c exports these without a public header; the in-tree
 * ipm_esp32 sample declares them the same way.
 */
extern int esp_appcpu_image_load(unsigned int hdr_offset, unsigned int *entry_addr);
extern void esp_appcpu_start(void *entry_point);
extern void esp_appcpu_image_stop(void);

#define APPCPU_HDR_OFFSET 0x20U
#define PING_PERIOD_MS 5000U
#define PONG_TIMEOUT_MS 15000U

static bool client_booted;
static bool server_online;
static bool ping_pending;
/* Heartbeat accounting: `ping_fn` runs from a timer, where a refused send
 * (-EBUSY, peer busy) is silently lost, so the console has to say whether the
 * beat was even attempted or only never got through.
 */
static uint32_t ping_attempted;
static uint32_t ping_accepted;
static int64_t last_pong_ms;

static void zero_mbox_busy(void) {
    /* Stale busy flags would wedge ui_send forever after a reboot of
     * only the appcpu image (mbox_esp32 zeroes them just at PROCPU
     * boot). The control block is the mbox0 reg node.
     */
    volatile uint32_t *ctrl = (volatile uint32_t *)DT_REG_ADDR(DT_NODELABEL(mbox0));

    ctrl[0] = 0;
    ctrl[1] = 0;
}

static int ui_restart(void) {
    uint32_t entry;

    LOG_WRN("ui_link: restarting APPCPU image");
    esp_appcpu_image_stop();
    zero_mbox_busy();

    int err = esp_appcpu_image_load(APPCPU_HDR_OFFSET, &entry);

    if (err != 0) {
        LOG_ERR("ui_link: appcpu image load failed (%d) — reflash it", err);
        return err;
    }

    esp_appcpu_start((void *)entry);
    server_online = false;
    return 0;
}

static void send_ready(void) {
    uint32_t payload[2] = {UI_BUS_VERSION, ZEPHYR_VERSION_CODE};

    ui_send(UI_T_D_READY, payload, sizeof(payload));
}

static void client_rx(uint8_t type, const uint8_t *payload, uint16_t len);

static int ui_link_init(void) {
    int err = ui_transport_init(false, client_rx);

    if (err != 0) {
        LOG_ERR("ui_link: transport init failed (%d)", err);
    }

    /* The heartbeat is the only thing that tells this core whether the UI
     * image is alive, so it must not wait on app start-up: main() runs after
     * settings_load(), and that is a flash op which can block (or never
     * return) on its own. A ping that fails is a visible counter, a ping that
     * never starts is silence.
     */
    zmk_ui_client_boot();
    return 0; /* keep the product path alive on a bench fault */
}

SYS_INIT(ui_link_init, APPLICATION, 55);

/* A flash op on this core parks the UI image, and frames sent to it while it is
 * parked are refused on purpose. Republishing everything is what makes that
 * loss invisible, and it is cheap enough to do after every op.
 */
static void resync_fn(struct k_work *work) {
    ARG_UNUSED(work);
    zmk_ui_state_client_resync();
}

K_WORK_DEFINE(ui_resync_work, resync_fn);

static void ping_fn(struct k_timer *timer) {
    ARG_UNUSED(timer);

    if (ping_pending) {
        ping_attempted++;
        if (ui_send(UI_T_D_PING, NULL, 0) == 0) {
            ping_accepted++;
        }
    }

    if (zmk_ui_flash_barrier_missed_ops()) {
        k_work_submit(&ui_resync_work);
    }

    if (server_online && k_uptime_get() - last_pong_ms > PONG_TIMEOUT_MS) {
        server_online = false;
        LOG_WRN("ui_link: server heartbeat lost");
        if (IS_ENABLED(CONFIG_ZMK_UI_CLIENT_AUTO_RESTART)) {
            ui_restart();
        }
    }
}

K_TIMER_DEFINE(ui_ping_timer, ping_fn, NULL);

void zmk_ui_client_boot(void) {
    client_booted = true;
    send_ready();
    ping_pending = true;
    k_timer_start(&ui_ping_timer, K_MSEC(PING_PERIOD_MS), K_MSEC(PING_PERIOD_MS));
}

static void client_rx(uint8_t type, const uint8_t *payload, uint16_t len) {
    switch (type) {
    case UI_T_U_READY:
        if (!server_online) {
            LOG_INF("ui_link: UI server online (bus v%u)", len >= 2 ? payload[1] : 0);
        } else {
            LOG_INF("ui_link: UI server re-sync request");
        }
        server_online = true;
        last_pong_ms = k_uptime_get();
        zmk_ui_state_client_resync();
        break;
    case UI_T_U_PONG:
        if (!server_online) {
            LOG_INF("ui_link: UI server online");
        }
        server_online = true;
        last_pong_ms = k_uptime_get();
        break;
    case UI_T_U_LOG:
        LOG_INF("apc| %.*s", MIN((int)(len - 1U), (int)UI_MSG_MAX - 1), (const char *)payload + 1);
        break;
    case UI_T_U_FAULT: {
        const struct ui_u_fault *f = (const struct ui_u_fault *)payload;

        LOG_ERR("ui_link: UI server fault code %u pc 0x%08x", f->code, f->pc);
        server_online = false;
        if (IS_ENABLED(CONFIG_ZMK_UI_CLIENT_AUTO_RESTART)) {
            ui_restart();
        }
        break;
    }
    default:
        if (zmk_ui_state_client_rx(type, payload, len)) {
            break;
        }
        LOG_DBG("ui_link: unhandled msg type 0x%02x len %u", type, len);
        break;
    }
}

#if defined(CONFIG_ZMK_UI_LINK_SHELL)

static int cmd_status(const struct shell *shell, size_t argc, void **argv) {
    struct ui_stats s = ui_transport_stats();
    struct ui_link_slot peer;
    struct ui_link_slot self;

    ui_transport_self(&self);
    shell_print(shell, "server: %s", server_online ? "online" : "offline");
    shell_print(shell, "tx ok/busy/dropped: %u/%u/%u", s.tx_ok, s.tx_busy, s.tx_dropped);
    shell_print(shell, "rx isr/ok/dropped/stale: %u/%u/%u/%u", s.rx_isr, s.rx_ok, s.rx_dropped,
                s.rx_stale);
    shell_print(shell, "ping attempted/accepted: %u/%u (uptime %lld ms)", ping_attempted,
                ping_accepted, k_uptime_get());
    shell_print(shell, "self init %d, last rx 0x%02x, last tx 0x%02x err %d", self.err,
                self.last_rx, (uint8_t)self.last_tx, (int)(int16_t)(self.last_tx >> 16));

    if (!ui_transport_peer_stats(&peer)) {
        shell_print(shell, "peer: no shared counters in this build");
        return 0;
    }

    if (peer.magic != UI_LINK_SLOT_MAGIC) {
        shell_print(shell, "peer: transport never came up (magic 0x%08x)", peer.magic);
        return 0;
    }

    /* Both sides in one line each, because only one image has a console: a peer
     * with rx counters climbing and no tx ones has a dispatch problem, not a
     * bus problem.
     */
    shell_print(shell, "peer (boot %u): rx isr/ok/dropped/stale: %u/%u/%u/%u", peer.boot,
                peer.stats.rx_isr, peer.stats.rx_ok, peer.stats.rx_dropped, peer.stats.rx_stale);
    shell_print(shell, "             tx ok/busy/dropped: %u/%u/%u", peer.stats.tx_ok,
                peer.stats.tx_busy, peer.stats.tx_dropped);
    shell_print(shell, "peer init %d, last rx 0x%02x, last tx 0x%02x err %d", peer.err,
                peer.last_rx, (uint8_t)peer.last_tx, (int)(int16_t)(peer.last_tx >> 16));

    return 0;
}

static int cmd_restart(const struct shell *shell, size_t argc, void **argv) {
    int err = ui_restart();

    shell_print(shell, err == 0 ? "appcpu restarted" : "restart failed (%d)", err);
    return 0;
}

static int cmd_ready(const struct shell *shell, size_t argc, void **argv) {
    if (client_booted) {
        zmk_ui_state_client_resend();
        shell_print(shell, "state re-published");
    }
    return 0;
}

static int cmd_park(const struct shell *shell, size_t argc, void **argv) {
    struct ui_flash_ops f;

    if (!zmk_ui_flash_barrier_stats(&f)) {
        shell_warn(shell, "no flash barrier in this build");
        return -ENOTSUP;
    }

    shell_print(shell, "ops %u: bus busy %u ms total, %u ms worst", f.ops, f.op_ms_total,
                f.op_ms_max);
    shell_print(shell, "             ui core parked %u ms total, %u ms worst", f.parked_ms_total,
                f.parked_ms_max);
    if (f.skip) {
        shell_warn(shell, "core 1 stopped answering the barrier: flash ops are unprotected");
    }

    return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
    ui_link_cmds, SHELL_CMD_ARG(status, NULL, "UI bus state and counters", cmd_status, 1, 0),
    SHELL_CMD_ARG(restart, NULL, "Reload and reboot the UI image", cmd_restart, 1, 0),
    SHELL_CMD_ARG(ready, NULL, "Re-publish all UI state", cmd_ready, 1, 0),
    SHELL_CMD_ARG(park, NULL, "Cost of PROCPU flash ops, per core", cmd_park, 1, 0),
    SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(ui, &ui_link_cmds, "UI bus (a19) controls", NULL);

#endif /* CONFIG_ZMK_UI_LINK_SHELL */

#endif /* CONFIG_ZMK_UI_REMOTE_CLIENT */
