/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Internal API of the UI bus (a19) — see transport.c.
 */

#ifndef ZMK_UI_LINK_TRANSPORT_H
#define ZMK_UI_LINK_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <zephyr/types.h>

#include "protocol.h"

typedef void (*ui_rx_cb_t)(uint8_t type, const uint8_t *payload, uint16_t len);

struct ui_stats {
    uint32_t tx_ok;
    uint32_t tx_busy;
    uint32_t tx_dropped;
    uint32_t rx_isr; /* doorbells taken; rx_ok below counts valid frames */
    uint32_t rx_ok;
    uint32_t rx_dropped;
    uint32_t rx_stale;
};

/*
 * The counters are also the only bench view into the core that has no console,
 * so with the AMP fabric present (`amp_link` in esp-port/bringup/tab1a-amp.overlay)
 * each image keeps its own slot in that shared uncached SRAM: it is what
 * separates "the peer never took a doorbell" from "the peer took it and stayed
 * silent". `magic` says the counters belong to a transport that finished coming
 * up and `boot` counts the times it did — the SRAM outlives a warm reset of the
 * peer, so without those two the numbers could be from a dead image.
 */
#define UI_LINK_SLOT_MAGIC 0x554c4e4b /* "ULNK" */

struct ui_link_slot {
    uint32_t magic;
    uint32_t boot;
    int32_t err;      /* what ui_transport_init() returned; 0 means RX is on */
    uint32_t last_rx; /* type byte of the last frame the RX ISR accepted */
    uint32_t last_tx; /* type byte of the last ui_send(), its errno in bits 16-31 */
    struct ui_stats stats;
};

/* amp_link holds exactly two slots, so this struct is the whole budget. */
_Static_assert(sizeof(struct ui_link_slot) == 48, "ui_link slot must stay 48 bytes");

/*
 * Registers the RX callback and enables the doorbell. Payloads reach
 * the callback on the system workqueue (never in ISR context). Call
 * once, from APPLICATION init. `is_server` only selects which stats
 * label to log; the wire itself is symmetric.
 */
int ui_transport_init(bool is_server, ui_rx_cb_t cb);

/* flash_barrier.c (server role): arm the core-1 park ISR around PROCPU
 * flash ops (see esp-port/patches/0013 + app/src/ui_link/flash_barrier.c).
 */
void zmk_ui_flash_barrier_install(void);

/* flash_barrier.c (client role): true once after each PROCPU flash operation.
 * While one runs the peer is parked with its interrupts parked, so frames sent
 * then are refused on purpose: this is how the client learns to publish its
 * state again rather than leave the peer showing a stale snapshot.
 */
bool zmk_ui_flash_barrier_missed_ops(void);

/*
 * What the flash ops so far have cost both cores (a19 G2). A PROCPU flash op is
 * paid for twice: this core cannot use the bus, and the UI core cannot run XIP.
 * Each core times what only it can see, so the two totals are independent
 * evidence. Counts CPU cycles converted to ms at the CPU's own tick rate.
 * Returns false when this build has no barrier.
 */
struct ui_flash_ops {
    uint32_t ops;
    uint32_t op_ms_total;   /* this core: summed pause..resume spans  */
    uint32_t op_ms_max;     /*         longest single op              */
    uint32_t parked_ms_max; /* peer: longest single park              */
    uint32_t parked_ms_total;
    bool skip; /* the peer stopped being parkable; ops are unprotected */
};

bool zmk_ui_flash_barrier_stats(struct ui_flash_ops *out);

/*
 * Send one message (<= UI_MSG_MAX payload). Returns 0 once the message
 * is latched in the peer's mbox buffer. The peer holds its busy flag for the
 * length of its RX ISR, so a refusal is retried here (counted once as
 * `tx_busy`); if it never clears, the peer is parked in a flash op or dead and
 * the frame is dropped (`tx_dropped`, -EBUSY): state converges again through
 * the resync that follows the flash op, so callers must not queue a re-send.
 */
int ui_send(uint8_t type, const void *data, size_t len);

/* This core's counters, as a snapshot (they may live in memory the peer
 * writes, so they are not handed out as a pointer).
 */
struct ui_stats ui_transport_stats(void);

/*
 * Copy the peer core's counters (its `magic`, `boot` and stats) into `out`.
 * Returns false when this build has no shared counters, i.e. no AMP fabric: the
 * caller then has no way to tell whether the peer is alive or dead and must say
 * so rather than guess.
 */
bool ui_transport_peer_stats(struct ui_link_slot *out);

/* Snapshot of this image's own slot: the same fields, so a console (or a log
 * relay) can line the two sides up and see which one stopped.
 */
void ui_transport_self(struct ui_link_slot *out);

#endif /* ZMK_UI_LINK_TRANSPORT_H */
