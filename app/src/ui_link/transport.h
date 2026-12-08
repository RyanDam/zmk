/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Internal API of the UI bus — see transport.c.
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
 * Called once this image is up: an armed peer gets parked, and a core parked
 * mid-boot does not finish that boot (see flash_barrier.c).
 */
void zmk_ui_flash_barrier_install(void);

/* flash_barrier.c (server role): re-give the `armed` flag after the PROCPU
 * restarted alone. Its boot clears the shared block, and a live-but-unbelieved
 * park ISR makes every later flash op run with the shared cache suspended under
 * this core. Call from the PROCPU's READY frame, not from init.
 */
void zmk_ui_flash_barrier_rearm(void);

/* flash_barrier.c (client role): true once after each PROCPU flash operation.
 * While one runs the peer is parked with its interrupts parked, so frames sent
 * then are refused on purpose: this is how the client learns to publish its
 * state again rather than leave the peer showing a stale snapshot.
 */
bool zmk_ui_flash_barrier_missed_ops(void);

/* flash_barrier.c (client role): allow that long for a peer to arm the park ISR
 * before flash ops start running unprotected. Called at boot and again whenever
 * the UI image is (re)started, since that is when a new peer needs the time.
 */
void zmk_ui_flash_barrier_expect_peer(uint32_t within_ms);

/* flash_barrier.c (client role): retire the peer's `armed` flag when this core
 * stops the UI image, so a flag from that boot cannot be believed by the next
 * flash op. Pair it with zmk_ui_flash_barrier_expect_peer().
 */
void zmk_ui_flash_barrier_disarm(void);

/* flash_barrier.c (client role): the handshake counters, for the console. `skip`
 * counts ops that ran with the peer unparked and `missed_park` the subset where
 * the peer was armed but did not park; both must stay 0 across a flash storm.
 */
struct ui_flash_barrier_counters {
    uint32_t req;         /* flash ops started                               */
    uint32_t ack;         /* ops the peer confirmed it parked for            */
    uint32_t release;     /* ops the peer was released from                  */
    uint32_t skip;        /* ops that ran with the peer unparked             */
    uint32_t armed;       /* the peer's park ISR is connected                */
    uint32_t resync;      /* ops done while frames to the peer were refused  */
    uint32_t missed_park; /* armed peer failed to park (it was stuck)        */
};

void zmk_ui_flash_barrier_counters(struct ui_flash_barrier_counters *c);

/* flash_barrier.c (client half only): 1 while this core has a flash op in progress,
 * i.e. from before it masks interrupts and takes its cache down until after it puts
 * them back. Read by the crash breadcrumb to date a fault against that window.
 */
extern volatile uint32_t zmk_amp_in_flash_op;

/* client.c: republish this core's state to the UI image shortly now. Called from
 * the barrier when an op ends, since that is the moment frames were refused.
 */
void zmk_ui_client_request_resync(void);

/*
 * Send one message (<= UI_MSG_MAX payload). Returns 0 once the message
 * is latched in the peer's mbox buffer. The peer holds its busy flag for the
 * length of its RX ISR, so a refusal is retried here (counted once as
 * `tx_busy`); if it never clears, the peer is parked in a flash op or dead and
 * the frame is dropped (`tx_dropped`, -EBUSY). A frame that must not be missed is
 * `ui_send_wait`; host-authored state otherwise converges at the resync that
 * follows the flash op, so a caller must not queue a re-send of its own.
 */
int ui_send(uint8_t type, const void *data, size_t len);

/* ui_send, but a refusal is retried for that long instead of dropping the frame.
 * Callers that may sleep only (see ui_send_wait in transport.c).
 */
int ui_send_wait(uint8_t type, const void *data, size_t len, uint32_t within_ms);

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
