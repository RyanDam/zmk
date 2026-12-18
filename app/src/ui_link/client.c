/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI bus PROCPU endpoint: owns the appcpu lifecycle (the SoC
 * loader boots it at POST_KERNEL), the heartbeat watchdog, and the
 * receive side of everything the UI image reports (logs, faults,
 * relays). State publication lives in state_client.c.
 */

#include <zephyr/kernel.h>
#include <zephyr/version.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>

#include <zmk/ui_link.h>
#include <zmk/assets.h>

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
    /* The new image needs time to arm the flash barrier before this core's flash
     * ops can be protected again, and the flag it left behind says the opposite:
     * take it away with the image, or the first op after this (settings_load in
     * main, usually) rings a core whose new ISR does not exist yet.
     */
    zmk_ui_flash_barrier_disarm();
    zmk_ui_flash_barrier_expect_peer(CONFIG_ZMK_UI_FLASH_BARRIER_ARM_WAIT_MS);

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
    zmk_ui_state_client_resync(false);
}

K_WORK_DEFINE(ui_resync_work, resync_fn);

/* Asked for by the barrier at the end of every op: a frame this core pushed while
 * the peer was parked for that op was dropped, and this is what heals it. Two
 * bounds, because a republish is 12 frames onto a bus the peer services with one
 * worker: the one-shot timer collapses a burst of ops into one republish in the
 * first gap between them, and the minimum gap bounds the frame rate of a long one.
 */
#define RESYNC_AFTER_FLASH_MS 20
#define RESYNC_MIN_GAP_MS 500

static int64_t resync_started_ms;

static void resync_timer_fn(struct k_timer *timer) {
    int64_t left = resync_started_ms + RESYNC_MIN_GAP_MS - k_uptime_get();

    if (left > 0) {
        k_timer_start(timer, K_MSEC(left), K_NO_WAIT);
        return;
    }

    resync_started_ms = k_uptime_get();
    k_work_submit(&ui_resync_work);
}

K_TIMER_DEFINE(ui_resync_timer, resync_timer_fn, NULL);

void zmk_ui_client_request_resync(void) {
    k_timer_start(&ui_resync_timer, K_MSEC(RESYNC_AFTER_FLASH_MS), K_NO_WAIT);
}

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
    send_ready();
    ping_pending = true;
    k_timer_start(&ui_ping_timer, K_MSEC(PING_PERIOD_MS), K_MSEC(PING_PERIOD_MS));
}

static void client_rx(uint8_t type, const uint8_t *payload, uint16_t len) {
    switch (type) {
    case UI_T_U_READY: {
        /* The server answers with ONE u32: word 0 is its bus version. */
        uint32_t peer_bus = len >= sizeof(uint32_t) ? ((const uint32_t *)payload)[0] : 0U;

        if (peer_bus != UI_BUS_VERSION) {
            LOG_ERR("ui_link: bus version mismatch (server v%u, this image v%u) - state sync "
                    "may be wrong",
                    peer_bus, UI_BUS_VERSION);
        }

        if (!server_online) {
            LOG_INF("ui_link: UI server online (bus v%u)", peer_bus);
        } else {
            LOG_INF("ui_link: UI server re-sync request");
        }
        server_online = true;
        last_pong_ms = k_uptime_get();
        zmk_ui_state_client_resync(true);
        break;
    }
    case UI_T_U_PONG:
        if (!server_online) {
            LOG_INF("ui_link: UI server online");
        }
        server_online = true;
        last_pong_ms = k_uptime_get();
        break;
    case UI_T_U_LOG:
        /* len == 0 would wrap the precision to -1, and %.*s with a negative
         * precision reads until NUL (cbprintf falls back to strlen). The log
         * relay always sends >= 1 byte, so a zero-length frame is a corrupt
         * bus frame: drop it. */
        if (len > 0) {
            LOG_INF("apc| %.*s", MIN((int)(len - 1U), (int)UI_MSG_MAX - 1),
                    (const char *)payload + 1);
        }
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
#if IS_ENABLED(CONFIG_ZMK_ASSETS_XIP_HOST)
    /* Only this core can say whether the peer has art to read: the window sits in
     * the peer's MMU table but is installed here.
     */
    {
        uint32_t vaddr = 0, paddr = 0, len = 0;

        if (zmk_assets_xip_installed(&vaddr, &paddr, &len)) {
            shell_print(shell, "asset window: core 1 @0x%08x <- flash 0x%08x + %u KiB (%u pages)",
                        vaddr, paddr, len / 1024, len / CONFIG_MMU_PAGE_SIZE);
        } else {
            shell_print(shell, "asset window: NOT installed — the UI core's store is offline");
        }
    }
#endif
    /* The flash-op handshake with the peer. `unprotected` counts ops that ran
     * with core 1 unparked — the state that faults a core whose cache is down —
     * so it is the number a flash storm is judged by.
     */
    {
        struct ui_flash_barrier_counters bc;

        zmk_ui_flash_barrier_counters(&bc);
        shell_print(shell,
                    "barrier: ops %u, unprotected %u (missed parks %u), armed %u, "
                    "resync %u",
                    bc.req, bc.skip, bc.missed_park, bc.armed, bc.resync);
        if (bc.skip != 0) {
            shell_warn(shell, "%u flash op(s) ran with the UI core unparked", bc.skip);
        }
    }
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

SHELL_STATIC_SUBCMD_SET_CREATE(
    ui_link_cmds, SHELL_CMD_ARG(status, NULL, "UI bus state and counters", cmd_status, 1, 0),
    SHELL_CMD_ARG(restart, NULL, "Reload and reboot the UI image", cmd_restart, 1, 0),
    SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(ui, &ui_link_cmds, "UI bus controls", NULL);

#endif /* CONFIG_ZMK_UI_LINK_SHELL */

#endif /* CONFIG_ZMK_UI_REMOTE_CLIENT */
