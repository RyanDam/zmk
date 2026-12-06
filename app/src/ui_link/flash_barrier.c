/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * a19 AMP flash-op barrier (plan P3 safety item).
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
 * If core 1 never arms or never acks (wedged UI image) the PROCPU gives up
 * after ~1 s, flags `skip` and proceeds: a settings save must not die with
 * the UI.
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
    volatile uint32_t skip;    /* PROCPU: core 1 unreachable       */
    volatile uint32_t armed;   /* APPCPU: the park ISR is connected */
    volatile uint32_t resync;  /* PROCPU: ops done, peer missed frames */
    /* Park accounting (a19 G2): an op's cost is paid twice — core 0 cannot
     * touch the bus, and core 1 cannot run XIP. Each side measures what only
     * it can see, so the two totals are independent evidence, not one number
     * read twice. Written by one core each; a shared word would race.
     */
    volatile uint32_t ticks_per_ms; /* PROCPU publishes, both cores' CCOUNT */
    volatile uint32_t ops;          /* PROCPU: ops bracketed                */
    volatile uint32_t op_ticks;     /* PROCPU: summed pause..resume spans   */
    volatile uint32_t op_ticks_max; /* PROCPU: longest single op            */
    volatile uint32_t parked_ticks; /* APPCPU: summed time core 1 could not */
    volatile uint32_t parked_max;   /*         run XIP                      */
};

/* shm0 gives this block a 128 B slot; the probe block is a separate node. */
_Static_assert(sizeof(struct amp_barrier_shm) <= 0x80, "barrier block overruns its shm0 slot");

#define BARRIER ((struct amp_barrier_shm *)DT_REG_ADDR(BARRIER_NODE))

static inline void memw(void) { __asm__ volatile("memw" ::: "memory"); }

/* The core's own cycle counter: readable from IRAM with no call, which matters
 * because these functions run with the flash cache about to go down.
 */
static inline uint32_t barrier_ticks(void) {
    uint32_t v;

    __asm__ volatile("rsr.ccount %0" : "=r"(v));
    return v;
}

/* Either role may read the accounting: the host core prints it, and the UI core
 * needs its own park figure to tell a PSRAM loss apart from a park. Guarded by
 * the node rather than by a runtime test, because DT_REG_ADDR of a node the
 * overlay never created is a compile error, not a null pointer.
 */
#if DT_NODE_HAS_STATUS(BARRIER_NODE, okay)
bool zmk_ui_flash_barrier_stats(struct ui_flash_ops *out) {
    struct amp_barrier_shm *b = BARRIER;
    uint32_t per_ms = b->ticks_per_ms;

    if (per_ms == 0) {
        return false; /* no calibration published: the counters are meaningless */
    }

    out->ops = b->ops;
    out->op_ms_total = b->op_ticks / per_ms;
    out->op_ms_max = b->op_ticks_max / per_ms;
    out->parked_ms_total = b->parked_ticks / per_ms;
    out->parked_ms_max = b->parked_max / per_ms;
    out->skip = b->skip != 0;

    return true;
}
#else
bool zmk_ui_flash_barrier_stats(struct ui_flash_ops *out) {
    ARG_UNUSED(out);
    return false;
}
#endif

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_SERVER) && DT_NODE_HAS_STATUS(BARRIER_NODE, okay)

/* Runs at INTLEVEL 3 (above the mbox doorbell), which keeps the doorbell
 * and everything below it masked while core 1 parks — there is nothing
 * this core may do with the cache down except spin here.
 */
static void IRAM_ATTR amp_barrier_isr(void *arg) {
    ARG_UNUSED(arg);

    WRITE_PERI_REG(SYSTEM_CPU_INTR_FROM_CPU_2_REG, 0); /* level source */
    uint32_t t0 = barrier_ticks();
    BARRIER->ack = BARRIER->req;
    memw();

    while (BARRIER->release != BARRIER->ack) {
    }

    /* Out of the park loop means the cache is back, so this core may touch
     * arithmetic helpers again — but nothing before this point may.
     */
    uint32_t parked = barrier_ticks() - t0;

    BARRIER->parked_ticks += parked;
    if (parked > BARRIER->parked_max) {
        BARRIER->parked_max = parked;
    }
    memw();
}

void zmk_ui_flash_barrier_install(void) {
    /* A ring from before this core could answer — the other core's first flash
     * op, or a previous boot whose ISR never ran to clear it — is still latched
     * in the SYSTEM block, and would be taken the instant the handler is
     * connected. Level bit first, then align with whatever `req` says.
     */
    WRITE_PERI_REG(SYSTEM_CPU_INTR_FROM_CPU_2_REG, 0);
    BARRIER->ack = BARRIER->req;
    BARRIER->release = BARRIER->ack;
    memw();

    int err = esp_intr_alloc(FROM_CPU_INTR2_SOURCE, ESP_PRIO_TO_FLAGS(3) | ESP_INTR_FLAG_IRAM,
                             (intr_handler_t)amp_barrier_isr, NULL, NULL);

    if (err != 0) {
        LOG_ERR("flash barrier IRQ alloc failed (%d) — flash ops are unsafe while core 1 lives",
                err);
        return;
    }

    /* Last: the PROCPU may start parking this core from here on. */
    BARRIER->armed = 1;
    memw();

    LOG_INF("flash barrier armed (core 1 parks around flash ops)");
}

#endif /* CONFIG_ZMK_UI_REMOTE_SERVER */

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_CLIENT)

/* Strong definitions for esp-port/patches/0013 (cache_utils.c): called
 * around every flash operation on the PROCPU, with the cache still up.
 */
static uint32_t op_t0; /* one op at a time: s_flash_op_mutex serialises them */

void IRAM_ATTR esp_amp_pause_appcpu(void) {
    struct amp_barrier_shm *b = BARRIER;

    if (b->skip != 0) {
        return;
    }

    /* Until core 1's park ISR is connected nothing can park it, and a ring that
     * early is taken as a spurious interrupt instead: with this core's cache
     * down, core 1 would still be fetching instructions from flash. Wait for it
     * to arm rather than start an operation nothing protects.
     */
    for (int i = 0; i < 1000 && b->armed == 0; i++) {
        esp_rom_delay_us(1000);
    }

    if (b->armed == 0) {
        b->skip = 1;
        memw();
        esp_rom_printf("amp: core 1 never armed the flash barrier; flash ops now unprotected\n");
        return;
    }

    uint32_t t = b->req + 1;

    b->req = t;
    memw();
    WRITE_PERI_REG(SYSTEM_CPU_INTR_FROM_CPU_2_REG, SYSTEM_CPU_INTR_FROM_CPU_2);

    op_t0 = barrier_ticks();

    for (int i = 0; i < 1000; i++) {
        if (b->ack == t) {
            return;
        }
        esp_rom_delay_us(1000);
    }

    b->skip = 1;
    memw();
    esp_rom_printf("amp: core 1 missed flash barrier; flash ops now unprotected\n");
}

void IRAM_ATTR esp_amp_resume_appcpu(void) {
    struct amp_barrier_shm *b = BARRIER;

    if (b->skip != 0) {
        return;
    }

    uint32_t span = barrier_ticks() - op_t0;

    b->ops++;
    b->op_ticks += span;
    if (span > b->op_ticks_max) {
        b->op_ticks_max = span;
    }
    memw();

    b->release = b->req;
    memw();

    /* Anything this core tried to send while core 1 was parked was refused, so
     * the peer's view of this core is now behind by an unknown amount. Mark it
     * once per operation; the client republishes, which is idempotent and costs
     * one resync per heartbeat at worst.
     */
    b->resync++;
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

static int amp_barrier_client_init(void) {
    /* Warm-reboot stale DRAM: never start a flash op in skip mode, and never
     * believe an `armed` flag the previous boot's core 1 left behind.
     */
    BARRIER->skip = 0;
    BARRIER->armed = 0;
    BARRIER->req = 0;
    BARRIER->ack = 0;
    BARRIER->release = 0;
    BARRIER->resync = 0;
    BARRIER->ops = 0;
    BARRIER->op_ticks = 0;
    BARRIER->op_ticks_max = 0;
    BARRIER->parked_ticks = 0;
    BARRIER->parked_max = 0;

    /* CCOUNT counts CPU clocks, not the Zephyr ticker, so the divisor is read
     * from the ROM rather than derived from CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC.
     */
    BARRIER->ticks_per_ms = esp_rom_get_cpu_ticks_per_us() * 1000u;
    memw();

    return 0;
}

SYS_INIT(amp_barrier_client_init, PRE_KERNEL_1, 0);

#endif /* CONFIG_ZMK_UI_REMOTE_CLIENT */

#endif /* CONFIG_ZMK_UI_REMOTE */
