/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * a19 P0.5 bench probe: can the APPCPU (core 1) use PSRAM?
 *
 * Stage 2 of the LVGL-on-core-1 plan needs core 1 to run LVGL with its
 * heap and draw buffers in PSRAM. The ESP32-S3 MMU tables are shared
 * (one per bus, not per core), so a PSRAM VA mapped by the PROCPU image
 * should also translate on core 1 — this probe turns that hypothesis
 * into a measured bench fact instead of a guess.
 *
 * Layout:
 *   PROCPU  64 KB slice in `.ext_ram.bss` (linker: straight into PSRAM),
 *           pattern-filled, pointer published in shm0 (uncached SRAM).
 *   APPCPU  after ~3 s: map-test by pattern readback (with explicit
 *           esp_cache_msync, so the cache primitives stage 2 needs are
 *           exercised too), then a 10 s heartbeat that keeps verifying
 *           and exchanges markers with the PROCPU through the slice.
 *
 * A core-1 MMU/cache fault here panics the UI image only (fatal relay +
 * client watchdog bounce it); the host core keeps running.
 *
 * Bench flow (`ui_psram` on the host shell):
 *   boot      -> "psram probe: slice @0x3c.....", then on core 1
 *                "psram: pattern OK" (works) / mismatch counts / silence
 *                (fault: UI core died and restarted)
 *   ui_psram w  -> PROCPU writes a new marker into the slice; core 1
 *                  logs "psram: saw marker N" within one tick (<=10 s)
 *   ui_psram r  -> dump of the counters on the host side
 */

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/shell/shell.h>
#include <zephyr/logging/log.h>
#include <string.h>

#include <esp_attr.h>
#include <esp_cache.h>
#include <esp_rom_sys.h>

#include "protocol.h"
#include "transport.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define PROBE_LEN 65536 /* bytes; keep MMU-page friendly and small */

struct psram_probe_shm {
    volatile uint32_t magic; /* PROCPU publishes the slice       */
    uint32_t va;             /* slice VA (shared S3 MMU table)   */
    uint32_t len;
    volatile uint32_t seq_core0;   /* PROCPU bumped marker (word [5]) */
    volatile uint32_t marker;      /* PROCPU marker value              */
    volatile int32_t result_core1; /* 0 pending, +OK, -mismatches   */
    volatile uint32_t ticks_core1; /* core-1 heartbeat              */
};

#define PROBE_MAGIC 0x51a5905au
#define PSRAM_PROBE_NODE DT_NODELABEL(amp_barrier)
#define PROBE_SHM ((struct psram_probe_shm *)(DT_REG_ADDR(PSRAM_PROBE_NODE) + 0x40))

static inline void memw(void) { __asm__ volatile("memw" ::: "memory"); }

static int to_mem(void *p, size_t n) {
    return esp_cache_msync(p, n, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

static int to_cache(void *p, size_t n) {
    return esp_cache_msync(p, n, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

static inline uint32_t pattern_word(uint32_t i) { return 0x5a5a0000u ^ i; }

/* Words [5] (marker) and [6] (core-1 tick) are reserved protocol words. */
static uint32_t verify_slice(volatile uint32_t *w, uint32_t words) {
    uint32_t bad = 0;

    for (uint32_t i = 0; i < words; i++) {
        if (i == 5 || i == 6) {
            continue;
        }
        if (w[i] != pattern_word(i)) {
            bad++;
        }
    }
    return bad;
}

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_CLIENT)

/* The slice itself, linked straight into PSRAM (see the `.ext_ram.data`
 * output section in soc/espressif/esp32s3/default.ld).
 */
static __attribute__((section(".ext_ram.bss"), aligned(32))) uint32_t probe_slice[PROBE_LEN / 4];

static int psram_probe_client_init(void) {
    struct psram_probe_shm *p = PROBE_SHM;
    uint32_t words = PROBE_LEN / 4;

    for (uint32_t i = 0; i < words; i++) {
        if (i == 5 || i == 6) {
            continue;
        }
        probe_slice[i] = pattern_word(i);
    }
    probe_slice[5] = 0;
    probe_slice[6] = 0;

    int err = to_mem(probe_slice, PROBE_LEN);

    p->va = (uint32_t)probe_slice;
    p->len = PROBE_LEN;
    p->seq_core0 = 0;
    p->marker = 0;
    p->ticks_core1 = 0;
    memw();
    p->magic = PROBE_MAGIC; /* publish last */
    memw();

    LOG_INF("psram probe: slice @0x%08x (written %d, msync %d)", p->va, PROBE_LEN, err);

    return 0;
}

SYS_INIT(psram_probe_client_init, APPLICATION, 60);

static int cmd_psram(const struct shell *sh, size_t argc, char **argv) {
    struct psram_probe_shm *p = PROBE_SHM;

    if (p->magic != PROBE_MAGIC) {
        shell_error(sh, "probe not initialised");
        return -EINVAL;
    }

    volatile uint32_t *w = (volatile uint32_t *)p->va;

    if (argc > 1 && strcmp(argv[1], "w") == 0) {
        uint32_t m = ++p->marker;

        to_mem((void *)&probe_slice[5], 4); /* write-back the marker */
        (void)m;
        p->seq_core0++;
        memw();
        shell_print(sh, "marker %u written to PSRAM (seq %u)", m, p->seq_core0);
        return 0;
    }

    to_cache((void *)w, 64); /* refresh the header words */

    uint32_t bad = verify_slice(w, p->len / 4);

    shell_print(sh, "result_core1=%d ticks_core1=%u mismatches_core0=%u marker=%u seq=%u",
                p->result_core1, p->ticks_core1, bad, p->marker, p->seq_core0);
    shell_print(sh, "slice[0..3]=%08x %08x %08x %08x tick_word=%08x marker_word=%08x", w[0], w[1],
                w[2], w[3], w[6], w[5]);
    return 0;
}

SHELL_CMD_REGISTER(ui_psram, NULL, "a19 P0.5 PSRAM-on-core-1 probe", cmd_psram);

#endif /* CONFIG_ZMK_UI_REMOTE_CLIENT */

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_SERVER)

static uint32_t seen_seq;

static void probe_check(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(probe_work, probe_check);

static void probe_check(struct k_work *work) {
    struct psram_probe_shm *p = PROBE_SHM;

    if (p->magic != PROBE_MAGIC) {
        esp_rom_printf("psram: no slice published by procpu\n");
        return;
    }

    volatile uint32_t *w = (volatile uint32_t *)p->va;

    /* Bring the lines into THIS core's cache first: on the S3 the
     * LX7 L1 caches are per core, so stage 2 must msync around every
     * cross-core exchange — this is that measurement.
     */
    int err = to_cache((void *)w, p->len);
    uint32_t bad = verify_slice(w, p->len / 4);

    if (p->result_core1 == 0) {
        p->result_core1 = (bad == 0) ? 1 : -(int32_t)bad;
        esp_rom_printf("psram: %s map on core 1 (msync %d, mismatches %u)\n",
                       bad == 0 ? "PATTERN OK" : "PATTERN WRONG", err, bad);
        LOG_INF("psram probe: %s on core 1 (msync %d)", bad == 0 ? "pattern OK" : "MISMATCH", err);
    } else if (bad != 0) {
        esp_rom_printf("psram: %u mismatches at tick %u\n", bad, p->ticks_core1);
    }

    /* core0 -> core1: did we see the host marker? */
    if (p->seq_core0 != seen_seq) {
        seen_seq = p->seq_core0;
        esp_rom_printf("psram: saw marker %u (seq %u) tick %u\n", p->marker, seen_seq,
                       p->ticks_core1);
    }

    /* core1 -> core0: bump our tick word inside the slice. */
    w[6] = ++p->ticks_core1;
    to_mem((void *)&w[6], 4);

    k_work_reschedule(&probe_work, K_SECONDS(10));
}

static int psram_probe_server_init(void) {
    PROBE_SHM->result_core1 = 0;
    memw();
    k_work_reschedule(&probe_work, K_SECONDS(3));
    return 0;
}

SYS_INIT(psram_probe_server_init, APPLICATION, 60);

#endif /* CONFIG_ZMK_UI_REMOTE_SERVER */
