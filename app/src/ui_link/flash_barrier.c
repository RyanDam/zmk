/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * AMP flash-op barrier.
 *
 * A flash operation suspends the MSPI bus: while it runs, neither core
 * may execute flash- or PSRAM-mapped code. Under CONFIG_SMP the HAL
 * parks the peer core via soc_mp_pause_others(); the AMP shape runs with
 * CONFIG_SMP=n, so esp-port/patches/0013 rewires SPI_FLASH_PAUSE_OTHERS()
 * to the two functions implemented here (client side) — with the peer's
 * park loop delivered as an IRAM ISR (server side).
 *
 * Handshake (single shared struct in shm0, uncached internal SRAM, so
 * plain volatile stores are coherent across cores):
 *   APPCPU  park ISR connected, armed=1   (nothing parks core 1 before this)
 *   PROCPU  waits for armed, req++ -> FROM_CPU_INTR2 (before the cache goes down)
 *   APPCPU  clear IRQ, ack=req, spin      (parked in IRAM for the op)
 *   PROCPU  cache down, flash op, cache up
 *   PROCPU  release=req                   (core 1 spins out, resumes)
 * If the peer has not armed yet (it boots seconds after this core starts it) the
 * op waits for it — sleeping when the caller may, since the cache is still up
 * here — and only past a deadline does it run unprotected, counted rather than
 * latched: an op that runs with the peer unparked can fault whichever core's
 * cache is down, so "unprotected" has to be re-decided every time, and a peer
 * that arms late is protected again.
 * The peer arms once its own image is up (server.c, APPLICATION), not as early as
 * its kernel allows: a core that gets parked while its boot is still running does
 * not finish that boot (measured on the bench pair — arming at POST_KERNEL left
 * core 1 stuck in the panel driver's init, screen dead for the session), so an op
 * waits for `armed` instead of the peer arming ahead of its own boot.
 */

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>

#include <esp_attr.h>
#include <esp_intr_alloc.h>
#include <esp_rom_sys.h>
#include <soc/system_reg.h>

#include <zephyr/dt-bindings/interrupt-controller/esp32s3-xtensa-intmux.h>

#include "protocol.h"
#include "transport.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE)

#define BARRIER_NODE DT_NODELABEL(amp_barrier)

/* The client (real host core) must have the fabric; the archived P0 hello
 * shape has no overlay, so its server side compiles to nothing instead.
 */
#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_CLIENT)
BUILD_ASSERT(DT_NODE_HAS_STATUS(BARRIER_NODE, okay),
             "CONFIG_ZMK_UI_REMOTE requires the AMP fabric overlay (tab1a-amp.overlay): "
             "&amp_barrier is missing");
#endif

struct amp_barrier_shm {
    volatile uint32_t req;     /* PROCPU: a flash op is starting   */
    volatile uint32_t ack;     /* APPCPU: parked, no XIP from here */
    volatile uint32_t release; /* PROCPU: cache is back, go ahead  */
    volatile uint32_t skip;    /* PROCPU: ops that ran with core 1 unparked */
    volatile uint32_t armed;   /* APPCPU: the park ISR is connected */
    volatile uint32_t resync;  /* PROCPU: ops done, peer missed frames */
};

/* shm0 gives this block a 128 B slot. */
_Static_assert(sizeof(struct amp_barrier_shm) <= 0x80, "barrier block overruns its shm0 slot");

#define BARRIER ((struct amp_barrier_shm *)DT_REG_ADDR(BARRIER_NODE))

static inline void memw(void) { __asm__ volatile("memw" ::: "memory"); }

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_SERVER) && DT_NODE_HAS_STATUS(BARRIER_NODE, okay)

/* Runs at INTLEVEL 3 (above the mbox doorbell), which keeps the doorbell
 * and everything below it masked while core 1 parks — there is nothing
 * this core may do with the cache down except spin here.
 */
static void IRAM_ATTR amp_barrier_isr(void *arg) {
    ARG_UNUSED(arg);

    WRITE_PERI_REG(SYSTEM_CPU_INTR_FROM_CPU_2_REG, 0); /* level source */
    BARRIER->ack = BARRIER->req;
    memw();

    while (BARRIER->release != BARRIER->ack) {
    }
    memw();
}

/* A ring from before this core could answer — the other core's first flash
 * op, or a previous boot whose ISR never ran to clear it — is still latched in
 * the SYSTEM block, and the ISR that takes it spins until `release` catches its
 * `ack`. So the level bit and the tokens are made consistent before anything
 * advertises this core as parkable, not after.
 */
static void align_tokens(void) {
    WRITE_PERI_REG(SYSTEM_CPU_INTR_FROM_CPU_2_REG, 0);
    BARRIER->ack = BARRIER->req;
    BARRIER->release = BARRIER->ack;
    memw();
}

/* The park ISR belongs to this boot: a second esp_intr_alloc for the same source
 * does not replace the handler, it fails, so allocation is once-per-boot while
 * the `armed` flag below is not (see zmk_ui_flash_barrier_rearm).
 */
static bool park_isr_live;

void zmk_ui_flash_barrier_install(void) {
    align_tokens();

    int err = esp_intr_alloc(FROM_CPU_INTR2_SOURCE, ESP_PRIO_TO_FLAGS(3) | ESP_INTR_FLAG_IRAM,
                             (intr_handler_t)amp_barrier_isr, NULL, NULL);

    if (err != 0) {
        LOG_ERR("flash barrier IRQ alloc failed (%d) — flash ops are unsafe while core 1 lives",
                err);
        return; /* the peer still runs; every op just reports itself unprotected */
    }

    park_isr_live = true;

    /* Last: the PROCPU may start parking this core from here on. */
    BARRIER->armed = 1;
    memw();

    LOG_INF("flash barrier armed (core 1 parks around flash ops)");
}

/* The PROCPU clears `armed` when it starts, because a warm reboot of this pair
 * must not inherit a peer flag from a dead boot. A PROCPU that restarts *alone*
 * therefore finds this core's park ISR live but permanently unbelievable: every
 * op waits out the arm deadline and then suspends the shared cache while this
 * core is still fetching instructions from flash, which faults it for good.
 * READY is the PROCPU's (re)boot announcement, so the flag is re-given there;
 * the ISR itself is not re-allocated.
 */
void zmk_ui_flash_barrier_rearm(void) {
    if (!park_isr_live) {
        return; /* install() has not run, or its alloc failed: nothing to believe */
    }

    align_tokens();

    BARRIER->armed = 1;
    memw();
}

static int amp_barrier_server_early_init(void) {
    /* `armed` has to mean "the park ISR of *this* boot is connected": a core 1 that
     * restarts alone leaves the previous boot's 1, while its replacement allocates
     * the ISR only at APPLICATION, so an op believing the stale 1 faults a core
     * that is still coming up.
     */
    BARRIER->armed = 0;
    memw();

    return 0;
}

SYS_INIT(amp_barrier_server_early_init, PRE_KERNEL_1, 0);

#endif /* CONFIG_ZMK_UI_REMOTE_SERVER */

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_CLIENT)

/* Strong definitions for esp-port/patches/0013 (cache_utils.c): called
 * around every flash operation on the PROCPU, with the cache still up.
 */

/* Ops that ran with the peer unparked, and the subset where the peer was armed
 * but did not park. `b->skip` carries the first so a rebooted host console can
 * still read it; both are what a bench run checks after a flash storm.
 */
static uint32_t unprotected_ops;
static uint32_t missed_park_ops;
static bool parked_this_op;

/* 1 from just before a flash op masks this core's interrupts and takes its cache
 * down, until just after the cache is back. A crash breadcrumb records it to answer
 * "was the fault inside the protected window" — the ops are not nested (all of them
 * take the same SPI flash spinlock), so a flag is enough. DRAM: it has to be
 * readable while the flash mapping is gone.
 */
volatile uint32_t zmk_amp_in_flash_op;

/* Sleep while waiting if the caller may sleep: this hook runs before interrupts
 * are masked and before the cache comes down (cache_utils.c parks first, then
 * enters its critical section), and its caller holds a mutex — so a peer that is
 * still booting can be waited for without spinning a core for seconds.
 */
static bool barrier_may_sleep(void) { return !k_is_in_isr() && k_is_preempt_thread(); }

static void barrier_wait_ms(uint32_t ms) {
    if (barrier_may_sleep()) {
        k_msleep((int)ms);
    } else {
        esp_rom_delay_us(ms * 1000U);
    }
}

/* Until core 1's park ISR is connected nothing can park it, and a ring that early
 * is taken as a spurious interrupt instead: with this core's cache down, core 1
 * would still be fetching instructions from flash. So wait for it to arm — but
 * only for as long as a peer that is coming up could plausibly still be booting
 * (`arm_deadline_ms`, re-armed by `ui restart`), because an op cannot wait
 * forever: the caller is a settings save or an upload chunk.
 */
static int64_t arm_deadline_ms;

static void wait_for_peer_armed(struct amp_barrier_shm *b) {
    while (b->armed == 0) {
        int64_t left = arm_deadline_ms - k_uptime_get();

        if (left <= 0) {
            return;
        }

        barrier_wait_ms(left > 20 ? 20 : (uint32_t)left);
    }
}

void IRAM_ATTR esp_amp_pause_appcpu(void) {
    struct amp_barrier_shm *b = BARRIER;
    uint32_t t;

    parked_this_op = false;
    zmk_amp_in_flash_op = 1U;

    if (b->armed == 0) {
        wait_for_peer_armed(b);
    }

    if (b->armed == 0) {
        if (unprotected_ops == 0) {
            esp_rom_printf("amp: core 1 has not armed the flash barrier; flash ops run "
                           "unprotected\n");
        }
        unprotected_ops++;
        b->skip = unprotected_ops;
        memw();

        return;
    }

    t = b->req + 1;

    b->req = t;
    memw();
    WRITE_PERI_REG(SYSTEM_CPU_INTR_FROM_CPU_2_REG, SYSTEM_CPU_INTR_FROM_CPU_2);

    for (uint32_t i = 0; i < CONFIG_ZMK_UI_FLASH_BARRIER_ACK_WAIT_MS; i++) {
        if (b->ack == t) {
            parked_this_op = true;

            return;
        }

        barrier_wait_ms(1);
    }

    /* Armed but not parking: the peer is stuck somewhere the park ISR cannot
     * reach. Continuing unprotected is the lesser evil than holding every later
     * flash op for this long, but it is exactly the state that faults a core
     * whose cache is down, so it is counted and loud. The token is still
     * released: a peer that parks late would otherwise spin here waiting for a
     * release this op will never give, and the next op's release jumps past it.
     */
    if (missed_park_ops == 0) {
        esp_rom_printf("amp: core 1 armed but missed the flash barrier; ops may be "
                       "unprotected\n");
    }
    missed_park_ops++;
    unprotected_ops++;
    b->skip = unprotected_ops;
    b->release = t;
    memw();
}

void IRAM_ATTR esp_amp_resume_appcpu(void) {
    struct amp_barrier_shm *b = BARRIER;

    zmk_amp_in_flash_op = 0U;

    if (!parked_this_op) {
        return; /* nothing was parked: no release to give, and no frame was refused */
    }

    b->release = b->req;
    memw();

    /* Anything this core tried to send while core 1 was parked was refused, so
     * the peer's view of this core is now behind by an unknown amount. Mark it
     * once per operation and ask for the republish now: a read that follows the
     * op must not have to wait for a heartbeat. The heartbeat's own check of
     * `resync` stays as the backstop.
     */
    b->resync++;
    memw();
    zmk_ui_client_request_resync();
}

void zmk_ui_flash_barrier_expect_peer(uint32_t within_ms) {
    arm_deadline_ms = k_uptime_get() + (int64_t)within_ms;
}

/* This core owns `armed` only to take it away: the flag describes a peer boot, so
 * stopping that image has to retire the flag with it, or the next op believes a
 * core whose replacement has not allocated the park ISR yet.
 */
void zmk_ui_flash_barrier_disarm(void) {
    BARRIER->armed = 0;
    memw();
}

/* True once after each completed flash operation, so a client that lost frames
 * while the peer was parked knows to publish everything again.
 */
bool zmk_ui_flash_barrier_missed_ops(void) {
    static uint32_t seen;
    struct amp_barrier_shm *b = BARRIER;

    if (b->resync == seen) {
        return false;
    }

    seen = b->resync;
    return true;
}

void zmk_ui_flash_barrier_counters(struct ui_flash_barrier_counters *out) {
    struct amp_barrier_shm *b = BARRIER;

    out->req = b->req;
    out->ack = b->ack;
    out->release = b->release;
    out->skip = b->skip;
    out->armed = b->armed;
    out->resync = b->resync;
    out->missed_park = missed_park_ops;
}

static int amp_barrier_client_init(void) {
    /* Warm-reboot stale DRAM: never start a flash op believing a previous boot's
     * counts, and never believe an `armed` flag the previous boot's core 1 left
     * behind — it is dead now, and its replacement arms again when it boots.
     */
    BARRIER->skip = 0;
    BARRIER->armed = 0;
    BARRIER->req = 0;
    BARRIER->ack = 0;
    BARRIER->release = 0;
    BARRIER->resync = 0;
    memw();

    unprotected_ops = 0;
    missed_park_ops = 0;
    parked_this_op = false;
    zmk_ui_flash_barrier_expect_peer(CONFIG_ZMK_UI_FLASH_BARRIER_ARM_WAIT_MS);

    return 0;
}

SYS_INIT(amp_barrier_client_init, PRE_KERNEL_1, 0);

#endif /* CONFIG_ZMK_UI_REMOTE_CLIENT */

#endif /* CONFIG_ZMK_UI_REMOTE */
