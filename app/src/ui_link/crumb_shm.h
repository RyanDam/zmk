/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Internal API of the AMP crash breadcrumb — see crumb.c. crumb.S writes the
 * same record from hand-written assembly, so the layout is spelled out as
 * offsets here and cross-checked against the struct in crumb.c.
 */

#ifndef ZMK_UI_LINK_CRUMB_SHM_H
#define ZMK_UI_LINK_CRUMB_SHM_H

/* Must equal the `amp_crumb` reg in esp-port/bringup/tab1a-amp.overlay; crumb.c
 * asserts it, because crumb.S cannot read devicetree.
 */
#define AMP_CRUMB_BASE 0x3fce5480

#define AMP_CRUMB_SLOT_SIZE 0x80

/* Which slot the image running this code owns: each records in its own so neither core
 * overwrites the other's death record. Defined here rather than per file because the assembly
 * hook and every C reader must agree — a core that reports on the other core's slot reads
 * silence and calls it a hang.
 */
#ifdef CONFIG_SOC_ESP32S3_APPCPU
#define AMP_CRUMB_SLOT 1
#else
#define AMP_CRUMB_SLOT 0
#endif

#define AMP_CRUMB_SLOT_ADDR (AMP_CRUMB_BASE + AMP_CRUMB_SLOT * AMP_CRUMB_SLOT_SIZE)

#define AMP_CRUMB_OFF_MAGIC 0x00
#define AMP_CRUMB_OFF_SEQ 0x04
#define AMP_CRUMB_OFF_CAUSE 0x08
#define AMP_CRUMB_OFF_EPC1 0x0c
#define AMP_CRUMB_OFF_DEPC 0x10
#define AMP_CRUMB_OFF_EXCVADDR 0x14
#define AMP_CRUMB_OFF_PS 0x18
#define AMP_CRUMB_OFF_SAR 0x1c
#define AMP_CRUMB_OFF_SP 0x20
#define AMP_CRUMB_OFF_WINDOWSTART 0x24
#define AMP_CRUMB_OFF_WINDOWBASE 0x28
#define AMP_CRUMB_OFF_A0 0x2c
#define AMP_CRUMB_OFF_A2 0x30
#define AMP_CRUMB_OFF_A3 0x34
#define AMP_CRUMB_OFF_ZSRCPU 0x38
#define AMP_CRUMB_OFF_VECBASE 0x3c
#define AMP_CRUMB_OFF_REASON 0x40

/* Which record stopped the core, and the only sign a core died here: the
 * terminal spin of the double-exception vector saves no register frame, so
 * there is no fatal-error dump to read — or Zephyr's fatal handler, whose
 * reason code is stamped into `reason` (see zmk_tab1a_crumb_reason()).
 *
 * shm0 survives a warm reset, so a record outlives the boot that wrote it: the
 * host core clears the UI core's slot (and the stage cells) before releasing it,
 * which is what makes a record here evidence about *this* boot.
 */
#define AMP_CRUMB_WHY_TRIPLE 0x5a1b0000
#define AMP_CRUMB_WHY_FATAL 0x5a1b0001
/* The kernel's fatal hook ran, but the arch hook next to it recorded no frame:
 * the core got to C, so whatever it died of was not (only) the vector path.
 */
#define AMP_CRUMB_WHY_RELAY 0x5a1b0002

/*
 * Progress cells: the UI core reporting on itself while it is still running. They exist
 * because that core has no console on this board (its uart0 leg is dead) and the ROM's
 * printf blocks there, so without them there is no way to tell "rendering" from "booted
 * and silent" short of looking at the glass. `spare` is used deliberately: a crash record
 * writes the fields above it and never these, so the report survives the fault someone is
 * watching for.
 *
 * The host clears the UI core's slot before releasing that core, so a magic here is
 * evidence about the current boot.
 */
#define AMP_PROGRESS_MAGIC 0x5a1b1100

#define AMP_SPARE_PROGRESS 0   /* AMP_PROGRESS_MAGIC once the UI core's check has run */
#define AMP_SPARE_REPORTS 1    /* reports since init: proves its work loop runs */
#define AMP_SPARE_LV_TICK 2    /* lv_tick_get(): advancing means LVGL's OS layer is live */
#define AMP_SPARE_DISP 3       /* 1 when a display device exists */
#define AMP_SPARE_CHILDREN 4   /* widgets on the active screen: the UI tree was built */
#define AMP_SPARE_SLICE_USED 5 /* bytes of the PSRAM slice this image's buffers occupy */
#define AMP_SPARE_DEV_READY 6  /* 1 when the chosen display device is ready */
#define AMP_SPARE_DEV_INIT 7   /* that device's init result, as a positive errno (0 = ok) */
#define AMP_SPARE_TRACE 8      /* panel driver's last frame: [stage|mode|cmd|errno] */
#define AMP_SPARE_FLUSHES 9    /* LV_EVENT_FLUSH_FINISH: a frame reached the panel driver */
#define AMP_SPARE_INJECT 10    /* touch-injection test: 100 = both injected clicks landed */
#define AMP_SPARE_INDEV_PX 11  /* the pointer indev's current point x (LVGL read it) */
#define AMP_SPARE_CYCLE 12     /* screen cycle: (screen index << 8) | screens registered */
#define AMP_SPARE_PRESSES 13   /* touch-downs seen on this core's input bus */
#define AMP_SPARE_TOUCH_EV 14  /* input events this core has broadcast (touches) */
#define AMP_SPARE_INDEV_DIAG                                                                       \
    15 /* pointer indevs: [31]=first cb is bench, [15:12]=count, [11:0]=events (capped) */

/*
 * Responsiveness bench cells (a19 perf work): the UI core's render/flush/touch
 * pipeline priced per step, written by appcpu_psram.c from the panel driver's
 * stats plus its own timers, read by the host's `crash`. A separate fixed
 * block, not more `spare` cells, because the crumb slot is exactly 0x80 bytes
 * (a 16th spare would spill into the unused third slot — fine by accident, not
 * by design) and these cells need room to grow with the measurement plan.
 */
#define AMP_BENCH_BASE 0x3fce56a0
#define AMP_BENCH_MAGIC 0x5a1b2200U

#define AMP_BENCH_MAGIC_CELL 0
#define AMP_BENCH_PUSH_N 1 /* panel pushes (full frames streamed) since init */
#define AMP_BENCH_PUSH_US_LAST 2
#define AMP_BENCH_PUSH_US_MAX 3
#define AMP_BENCH_PUSH_US_SUM 4 /* wraps; the host prints rates the bench computed per window */
#define AMP_BENCH_FPS_PUSH 5    /* pushes/s over the bench's last 5 s window */
#define AMP_BENCH_FPS_ANIM 6    /* shadow-region merges/s: LVGL's partial render rate */
#define AMP_BENCH_MERGE_N 7     /* partial-region merges into the shadow frame */
#define AMP_BENCH_MERGE_US_MAX 8
#define AMP_BENCH_GAP_MAX_MS 9  /* worst gap between indev read_cb calls: the touch-blind window */
#define AMP_BENCH_LAT_MAX_MS 10 /* worst touch-event-to-LVGL-poll latency */
#define AMP_BENCH_LAG_MS 11     /* animation move -> next push completion (pixels latency) */
#define AMP_BENCH_TRANSPOSE_US_MAX 12 /* software-rotate pass into the PSRAM frame */
#define AMP_BENCH_LG1 13              /* last indev poll gap sample, ms */
#define AMP_BENCH_PUSH_US_AVG 14      /* mean push time over the window */
#define AMP_BENCH_WINDOW_MS 15        /* the window the per-second figures came from */
#define AMP_BENCH_RECOVER_REQ 16      /* host writes N; UI recovers when N changes */
#define AMP_BENCH_RECOVER_DONE_N 17   /* UI counts completed recoveries */
#define AMP_BENCH_RECOVER_LAST_ERR 18 /* what the last recovery returned */
#define AMP_BENCH_PAT                                                                              \
    19                       /* pattern req: 0xffffffff off, 0..4 LVGL route,                      \
                              * 0x100..0x104 driver-direct shadow paint */
#define AMP_BENCH_PAT_ERR 20 /* what the last direct pattern paint returned */
#define AMP_BENCH_PAT_RD                                                                           \
    21 /* shadow readback sample after fill: [31:16][15:0] two u16 —                             \
        * equals colour<<0|16 iff the bytes the push sends are the                                 \
        * bytes the paint wrote (exonerates PSRAM and the feed) */
#define AMP_BENCH_ACT_RES                                                                          \
    22 /* action-loop self-verify: bit0 layer flip, bit1 pomo flip,                                \
        * bit2 stats cfg round trip, bit3 clock cfg round trip,                                    \
        * bit7 sequence ran (action bit clear with bit7 set = it failed) */
#define AMP_BENCH_ACT_FAIL                                                                         \
    23 /* first failed assert: [31:24] step, [23:8] observed,                                      \
        * [7:0] expected (0 until a failure) */
#define AMP_ACT_LAYER 0x01U
#define AMP_ACT_POMO 0x02U
#define AMP_ACT_STATS 0x04U
#define AMP_ACT_CLOCK 0x08U
#define AMP_ACT_DONE 0x80U

#ifndef _ASMLANGUAGE

#include <stdint.h>

struct amp_bench {
    volatile uint32_t cell[24];
};

#include <stdint.h>

struct amp_crumb {
    volatile uint32_t magic;
    volatile uint32_t seq;
    volatile uint32_t cause;
    volatile uint32_t epc1;
    volatile uint32_t depc;
    volatile uint32_t excvaddr;
    volatile uint32_t ps;
    volatile uint32_t sar;
    volatile uint32_t sp;
    volatile uint32_t windowstart;
    volatile uint32_t windowbase;
    volatile uint32_t a0;
    volatile uint32_t a2;
    volatile uint32_t a3;
    /* `_cpu` lives in MISC1 (zephyr/zsr.h) and is installed by the SoC's core
     * entry; a zero here means the fault predates that, i.e. the core was not
     * running a Zephyr context yet. `vecbase` says whether the core had its own
     * vector table at all.
     */
    volatile uint32_t zsr_cpu;
    volatile uint32_t vecbase;
    /* `enum k_errors` from the kernel's fatal hook: the only field that says
     * what the kernel made of the fault, and the one the UI bus relay carries.
     */
    volatile uint32_t reason;
    volatile uint32_t spare[15];
};

/*
 * How far core 1's own startup reached, written by the entry code in
 * soc/espressif/esp32s3/soc_appcpu.c (bench patch
 * esp-port/bringup/a19-tab1a-appcpu-early.patch) before BSS exists, so the cells
 * are a fixed address rather than a symbol. A stage that never reaches
 * AMP_STAGE_ZPREP says the core died inside its own entry sequence, not in code
 * the other core woke it up to run.
 *
 * Must equal the `amp_stage` reg in esp-port/bringup/tab1a-amp.overlay.
 */
#define AMP_STAGE_BASE 0x3fce5600

/* The stages, in the order the entry sequence runs them. */
#define AMP_STAGE_ENTRY 1   /* first instruction of the core's own entry */
#define AMP_STAGE_VECBASE 2 /* vector table installed */
#define AMP_STAGE_MASKED 3  /* interrupts masked */
#define AMP_STAGE_BSS 4     /* BSS zeroed */
#define AMP_STAGE_CPU 5     /* `_cpu` installed */
#define AMP_STAGE_MATRIX 6  /* interrupt matrix cleared */
#define AMP_STAGE_ZPREP 7   /* about to run z_prep_c */

struct amp_stage {
    volatile uint32_t stage;
    volatile uint32_t sp;
    volatile uint32_t ps;
    volatile uint32_t zsr_cpu;
    /* Which init entry the core was entering when it stopped, and what it
     * thought was running: `init_fn` is the function about to be called (for a
     * device entry, the device's own init), `init_level` is `enum init_level`,
     * `current` is the kernel's running-thread pointer. All three zero means the
     * core stopped outside the init sequence. Written by the bench patch
     * esp-port/bringup/a19-tab1a-appcpu-early.patch in kernel/init.c.
     */
    volatile uint32_t init_fn;
    volatile uint32_t init_level;
    volatile uint32_t current;
    volatile uint32_t init_name[5]; /* device name, packed little-endian bytes */
};

/*
 * Stamp the kernel's fatal reason into the calling core's record, for a core
 * whose fatal path is running but cannot print: the UI core's uart0 leg is dead
 * on tab-01, and the ROM's printf blocks there once its FIFO has no reader, so
 * the reason code is otherwise lost. Creates a record if the arch hook never got
 * there. Implemented in crumb.c.
 */
void zmk_tab1a_crumb_reason(uint32_t reason);

#endif /* !_ASMLANGUAGE */

#endif /* ZMK_UI_LINK_CRUMB_SHM_H */
