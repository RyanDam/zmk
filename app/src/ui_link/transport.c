/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI bus transport: message-per-doorbell over the esp32 mbox
 * driver. The driver owns the payload staging (ipmmem0: 512 B per
 * direction) and its busy flag is the only flow control: exactly one
 * doorbell in flight, sender gets -EBUSY while the peer's ISR has not
 * completed. Internal SRAM is not L1-cached on the S3, so barriers are
 * sufficient — no cache maintenance anywhere on this path.
 *
 * TX: a global spinlock serialises senders on this core (the driver's
 * own lock is only an irq_lock around one send, and we must not let two
 * threads interleave a busy-retry). -EBUSY is retried here with a tiny
 * busy wait; a caller never has to repeat a send that returned 0.
 *
 * RX: the driver's callback runs at IRQ level 1 with interrupts masked.
 * It copies each payload into a FIFO and submits work; dispatch (zmk
 * event raising, LVGL) happens on the system workqueue.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/logging/log.h>

#include "transport.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if !DT_NODE_EXISTS(DT_PATH(mbox_consumer))
#error "ui_link requires the mbox-consumer node from bringup/tab1a-amp.overlay"
#endif

static const struct mbox_dt_spec link_tx = MBOX_DT_SPEC_GET(DT_PATH(mbox_consumer), tx);
static const struct mbox_dt_spec link_rx = MBOX_DT_SPEC_GET(DT_PATH(mbox_consumer), rx);

_Static_assert(UI_FRAME_MAX <= DT_PROP_OR(DT_NODELABEL(mbox0), shared_memory_size, 512) / 2,
               "UI frame exceeds the mbox payload half");

struct rx_item {
    uint16_t len;
    uint8_t type;
    uint8_t payload[UI_MSG_MAX];
};

#define RX_STAGE 4U

static struct k_msgq rx_msgq __aligned(4);
static struct rx_item rx_stage[RX_STAGE];
static struct k_work rx_work;
static struct k_spinlock tx_lock;
static ui_rx_cb_t rx_cb;

/*
 * Where this image keeps its counters. With the AMP fabric they go to shm0 —
 * uncached SRAM both images can read — because only one of the two images has a
 * console, and the one that has it is the one that needs to know whether the
 * other is working. Slots are indexed by how the image is built, not by a
 * runtime core id: a UI image is compiled with a single CPU, so `_cpu` and any
 * query built on it say 0 there too.
 */
#if DT_NODE_HAS_STATUS(DT_NODELABEL(amp_link), okay)
#define AMP_LINK_NODE DT_NODELABEL(amp_link)
#define AMP_LINK_SLOTS 2U

BUILD_ASSERT(sizeof(struct ui_link_slot) <= DT_REG_SIZE(AMP_LINK_NODE) / AMP_LINK_SLOTS,
             "amp_link region too small for one slot per core");

static volatile struct ui_link_slot *const link_slots =
    (volatile struct ui_link_slot *)DT_REG_ADDR(AMP_LINK_NODE);
static const uint32_t link_me = IS_ENABLED(CONFIG_SOC_ESP32S3_APPCPU) ? 1U : 0U;
#else
static struct ui_link_slot link_ram_slot;
static volatile struct ui_link_slot *const link_slots =
    (volatile struct ui_link_slot *)&link_ram_slot;
static const uint32_t link_me;
#endif

static volatile struct ui_stats *const stats = &link_slots[link_me].stats;

/* Word-wise snapshot: the slot is read where it may be written by the peer's
 * ISR, so a struct assignment through a non-volatile alias is not enough.
 */
static void link_slot_copy(const volatile struct ui_link_slot *src, struct ui_link_slot *dst) {
    const volatile uint32_t *w = (const volatile uint32_t *)src;
    uint32_t *d = (uint32_t *)dst;

    BUILD_ASSERT(sizeof(*dst) % sizeof(uint32_t) == 0, "ui_link slot must be word sized");

    for (size_t i = 0; i < sizeof(*dst) / sizeof(uint32_t); i++) {
        d[i] = w[i];
    }
}

static void rx_fn(struct k_work *work) {
    ARG_UNUSED(work);

    struct rx_item item;

    while (k_msgq_get(&rx_msgq, &item, K_NO_WAIT) == 0) {
        stats->rx_ok++;
        if (rx_cb != NULL) {
            rx_cb(item.type, item.payload, item.len);
        }
    }
}

/* Copied through statics: a whole frame is held here, and this ISR runs on the
 * per-core interrupt stack where a `struct rx_item` local would eat over half of
 * it. This core's own mbox ISR is the only user of these buffers and it does not
 * nest, so a static is exactly as private as the local was.
 */
static struct rx_item rx_isr_item;
static struct rx_item rx_isr_oldest;

static void rx_isr(const struct device *dev, mbox_channel_id_t channel_id, void *user_data,
                   struct mbox_msg *msg) {
    ARG_UNUSED(dev);
    ARG_UNUSED(channel_id);
    ARG_UNUSED(user_data);

    stats->rx_isr++;

    /* The driver reports its whole receive buffer as `size` and keeps no
     * length of its own, so only the frame header says where the message
     * ends: a stale buffer (a doorbell with nothing behind it) is filtered by
     * the reserved type and the bound here, not by the size the driver
     * quotes.
     */
    if (msg == NULL || msg->data == NULL || msg->size < UI_FRAME_HDR) {
        stats->rx_stale++;
        return;
    }

    struct rx_item *item = &rx_isr_item;
    const uint8_t *frame = msg->data;
    uint16_t len = (uint16_t)frame[1] | ((uint16_t)frame[2] << 8);

    if (frame[0] == UI_MSG_INVALID || len > UI_MSG_MAX || (size_t)len + UI_FRAME_HDR > msg->size) {
        stats->rx_stale++;
        k_work_submit(&rx_work);
        return;
    }

    item->type = frame[0];
    item->len = len;
    link_slots[link_me].last_rx = frame[0];
    memcpy(item->payload, frame + UI_FRAME_HDR, len);

    if (k_msgq_put(&rx_msgq, item, K_NO_WAIT) != 0) {
        /* Room is made by discarding the oldest frame, not this one: what
         * travels here is state that the next frame supersedes, so the stale
         * frame is the worthless one.
         */
        if (k_msgq_get(&rx_msgq, &rx_isr_oldest, K_NO_WAIT) == 0) {
            stats->rx_dropped++;
            (void)k_msgq_put(&rx_msgq, item, K_NO_WAIT);
        } else {
            stats->rx_dropped++;
        }
    }

    k_work_submit(&rx_work);
}

/* One frame buffer for the whole core, owned by `tx_lock` for the copy and the
 * doorbell: a stack buffer here would put UI_FRAME_MAX bytes on whichever
 * thread sends, and the system workqueue that carries state publishing cannot
 * afford that next to the publishers' own frames.
 */
static uint8_t tx_frame[UI_FRAME_MAX];

/* Send, waiting out a peer that cannot take the frame right now. A refusal that
 * outlives the peer's RX ISR means its cache is down in a flash op, and that ends
 * with the op — so a frame the caller cannot afford to lose waits here instead of
 * being dropped. Only for contexts that may sleep; a duplicate re-send is safe
 * only when the receiver matches by id or the payload is idempotent.
 */
int ui_send_wait(uint8_t type, const void *data, size_t len, uint32_t within_ms) {
    int64_t deadline = k_uptime_get() + (int64_t)within_ms;
    int err;

    do {
        err = ui_send(type, data, len);
        if (err == 0 || err != -EBUSY) {
            return err;
        }

        k_msleep(5);
    } while (k_uptime_get() < deadline);

    return err;
}

int ui_send(uint8_t type, const void *data, size_t len) {
    if (len > UI_MSG_MAX) {
        return -EMSGSIZE;
    }

    k_spinlock_key_t key = k_spin_lock(&tx_lock);

    tx_frame[0] = type;
    tx_frame[1] = (uint8_t)(len & 0xffU);
    tx_frame[2] = (uint8_t)(len >> 8);
    if (len > 0) {
        memcpy(&tx_frame[UI_FRAME_HDR], data, len);
    }

    struct mbox_msg msg = {.data = tx_frame, .size = len + UI_FRAME_HDR};
    int err;
    int attempts = 0;

    do {
        err = mbox_send_dt(&link_tx, &msg);
        if (err == -EBUSY) {
            /* One count per frame, not per attempt: the peer's busy flag
             * is held for the length of its RX ISR, so a retry is normal
             * and counting attempts would bury the frames that were
             * actually lost (tx_dropped).
             */
            if (attempts == 0) {
                stats->tx_busy++;
            }
            attempts++;
            /* The peer ISR clears busy on exit; short IRAM-safe
             * spin is cheaper than any sleeping path here (this
             * may run from a timer or syscall context).
             */
            for (volatile int i = 0; i < 60; i++) {
            }
        }
    } while (err == -EBUSY && attempts < 8);

    k_spin_unlock(&tx_lock, key);

    /* One frame's outcome, kept for the peer's console: the counters say how
     * many sends happened, this says whether the last one that should have
     * answered a request was refused by a busy flag or by the driver.
     */
    link_slots[link_me].last_tx = (uint32_t)type | ((uint32_t)(uint16_t)err << 16);
    if (err == 0) {
        stats->tx_ok++;
    } else {
        stats->tx_dropped++;
    }
    return err;
}

int ui_transport_init(bool is_server, ui_rx_cb_t cb) {
    k_msgq_init(&rx_msgq, (char *)rx_stage, sizeof(struct rx_item), RX_STAGE);
    k_work_init(&rx_work, rx_fn);
    rx_cb = cb;

    int err = 0;

    if (!mbox_is_ready_dt(&link_tx) || !mbox_is_ready_dt(&link_rx)) {
        LOG_ERR("ui_link: mbox not ready");
        err = -ENODEV;
    } else {
        err = mbox_register_callback_dt(&link_rx, rx_isr, NULL);
        if (err == 0) {
            err = mbox_set_enabled_dt(&link_rx, true);
        }
    }

    /* Publish what happened, including the failure: the core running the
     * other half of the bus may have no console at all, and "init failed with
     * -ENODEV" is the difference between a fixable bench problem and a dead
     * core. Counters are zeroed first — the SRAM outlives a warm reset of
     * this core, so numbers from a previous image would read as live ones.
     */
    volatile struct ui_link_slot *me = &link_slots[link_me];
    volatile uint32_t *counters = (volatile uint32_t *)&me->stats;
    bool was_up = me->magic == UI_LINK_SLOT_MAGIC;

    me->magic = 0U;
    for (size_t i = 0; i < sizeof(me->stats) / sizeof(uint32_t); i++) {
        counters[i] = 0U;
    }
    me->boot = was_up ? me->boot + 1U : 1U;
    me->err = err;
    barrier_dsync_fence_full();
    me->magic = UI_LINK_SLOT_MAGIC;

    if (err == 0) {
        LOG_INF("ui_link: %s transport up (mtu %u)", is_server ? "server" : "client", UI_MSG_MAX);
    }

    return err;
}

struct ui_stats ui_transport_stats(void) {
    struct ui_link_slot mine;

    link_slot_copy(&link_slots[link_me], &mine);
    return mine.stats;
}

bool ui_transport_peer_stats(struct ui_link_slot *out) {
#if DT_NODE_HAS_STATUS(DT_NODELABEL(amp_link), okay)
    link_slot_copy(&link_slots[1U - link_me], out);
    return true;
#else
    return false;
#endif
}

void ui_transport_self(struct ui_link_slot *out) { link_slot_copy(&link_slots[link_me], out); }
