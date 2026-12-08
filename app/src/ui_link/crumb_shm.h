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

/* Which slot this image owns: each core records in its own, and the assembly
 * hook plus every C reader must agree — reporting on the other core's slot
 * reads back silence and looks like a hang.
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

/* Which record stopped the core — the only sign a core died in the terminal
 * spin of the double-exception vector, which saves no register frame. shm0
 * survives warm reset, so the host clears the peer's slot before releasing it:
 * a record here is evidence about *this* boot.
 */
#define AMP_CRUMB_WHY_TRIPLE 0x5a1b0000
#define AMP_CRUMB_WHY_FATAL 0x5a1b0001
/* Fatal hook ran but the arch hook recorded no frame: the core got to C. */
#define AMP_CRUMB_WHY_RELAY 0x5a1b0002

/*
 * Progress cells: the UI core reporting on itself while running — it has no
 * console, so without these there is no telling "rendering" from "booted and
 * silent" short of looking at the glass. Uses `spare` deliberately: a crash
 * record writes the fields above it and never these. The host clears the
 * slot before releasing the core, so a magic here is evidence of this boot.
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

/* `spare` is the whole remaining slot and every index in it is taken, so a writer that
 * uses AMP_SPARE_LAST + 1 lands in whatever block follows this core's slot — which is
 * another record's magic word, turning a dead core's evidence into "no crash".
 */
#define AMP_SPARE_COUNT 15
#define AMP_SPARE_LAST AMP_SPARE_TOUCH_EV

/*
 * Fault-time snapshot (bench only): written by the fatal hook of the core that
 * dies, read by the host's readout after the warm reboot. A crash record writes
 * only the fields the crumb slot has room for, and its `spare` cells belong to
 * core 1's live progress, so this goes in the 128 B at the end of the crumb
 * node's reg: 0x3fce5480 + 0x180 covers two 0x80 slots and this.
 */
#define AMP_FATAL_BASE 0x3fce5580
#define AMP_FATAL_MAGIC 0x5a1b3300

/*
 * Responsiveness bench cells: the UI core's render/flush/touch pipeline,
 * written by appcpu_psram.c, read by the host's `crash`. Separate fixed block:
 * the crumb slot is exactly 0x80 and these need room to grow.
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
#define AMP_BENCH_INDEV_DIAG                                                                       \
    24 /* pointer indevs: [24]=first cb is bench, [15:12]=count, [11:0]=read_cb polls */

#ifndef _ASMLANGUAGE

#include <stdbool.h>
#include <stdint.h>

/* Stack high-water marks, published by core 0 and read with the crash record. A
 * stack's init pattern is destroyed once and never restored, so the walk reports the
 * whole session's peak however late it runs, and the peak belongs to the boot that
 * crashed: these cells keep a running minimum instead of this boot's value. This
 * image puts the uploader's stack directly above the Studio RPC thread's, so an
 * overrun there is seen as a corrupt frame in an unrelated thread, not as a stack
 * problem — which is why the three smallest stacks and the interrupt stack are all
 * reported, by stack address (nm names it).
 */
#define AMP_BENCH_STK_MAGIC 25 /* AMP_STACK_MAGIC once the sampler has published */
#define AMP_BENCH_STK_ISR 26   /* interrupt stack: bytes never touched */
#define AMP_BENCH_STK_ISR_SZ 27
#define AMP_BENCH_STK_N 28     /* sample rows below that hold a stack */
#define AMP_BENCH_STK0_FREE 29 /* least free bytes ever seen, of AMP_BENCH_STK_N rows */
#define AMP_BENCH_STK0_STK 30  /* that stack's base address */
#define AMP_BENCH_STK1_FREE 31
#define AMP_BENCH_STK1_STK 32
#define AMP_BENCH_STK2_FREE 33
#define AMP_BENCH_STK2_STK 34
#define AMP_STACK_MAGIC 0x5a1b4400U

struct amp_bench {
    volatile uint32_t cell[40];
};

/*
 * What the faulting core could see about itself, beyond the register frame: the
 * thread that was running (the ELF names it `_k_thread_<name>`), the stack it
 * owns and how many bytes of it still held the init pattern at the fault, the
 * stack pointer as the fatal handler found it, and whether this core was holding
 * the MSPI bus with the cache down. Together they turn "did it run off the end"
 * and "was it inside the protected window" into two subtractions.
 */
struct amp_fatal {
    volatile uint32_t magic;
    volatile uint32_t core;   /* `_cpu` at the fault: which core wrote this */
    volatile uint32_t seq;    /* the crumb record's seq this snapshot belongs to */
    volatile uint32_t thread; /* the k_thread object */
    volatile uint32_t stk_start;
    volatile uint32_t stk_size;
    volatile uint32_t stk_free; /* never-overwritten bytes at the stack's low end */
    volatile uint32_t live_sp;  /* SP inside the fatal handler */
    volatile uint32_t in_op;    /* 1 = a flash op had the bus to itself */
    /* Where the faulting frame was, not where the handler is: the entry leaves the
     * interrupted context's registers between the BSA and the frame it interrupted, so
     * the BSA's end is the interrupted SP (debug_helpers_asm.S:37 does the same to
     * unwind). With the extent above, "was this the bottom of the thread's stack" is a
     * subtraction. The high registers themselves are not recoverable here: asking for a
     * window spill is not something a fault handler may do.
     */
    volatile uint32_t fault_sp;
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
    /* `_cpu` lives in MISC1 (zephyr/zsr.h), installed by the SoC core entry:
     * zero here = the fault predates a Zephyr context. `vecbase` says whether
     * the core had its own vector table.
     */
    volatile uint32_t zsr_cpu;
    volatile uint32_t vecbase;
    /* `enum k_errors` from the kernel's fatal hook — the field the UI bus relay carries. */
    volatile uint32_t reason;
    volatile uint32_t spare[AMP_SPARE_COUNT];
};

/*
 * How far core 1's startup reached, written by the entry code before BSS
 * exists (fixed address, not a symbol). A stage below AMP_STAGE_ZPREP = the
 * core died inside its own entry sequence. The writer lives in a bench-only
 * zephyr source hack, kept as a recipe in appcpu-amp-findings.md.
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
    /* Which init entry the core was entering when it stopped: `init_fn` is the
     * function about to be called, `init_level` is `enum init_level`, `current`
     * is the running-thread pointer. All three zero = stopped outside init.
     */
    volatile uint32_t init_fn;
    volatile uint32_t init_level;
    volatile uint32_t current;
    volatile uint32_t init_name[5]; /* device name, packed little-endian bytes */
};

/* Stamp the kernel's fatal reason into the calling core's record, for a core
 * whose fatal path runs but cannot print. Creates a record if the arch hook
 * never got there. Implemented in crumb.c.
 */
void zmk_tab1a_crumb_reason(uint32_t reason);

/* Bench only (CONFIG_ZMK_ASSET_STORE_BENCH): copy core `core`'s record into *out,
 * false when that slot holds no fault. Implemented in crumb.c.
 */
#ifdef CONFIG_ZMK_ASSET_STORE_BENCH
bool zmk_tab1a_crumb_copy(unsigned core, struct amp_crumb *out);

/* Copy the fault-time snapshot, false when no core has taken one this boot. */
bool zmk_tab1a_fatal_copy(struct amp_fatal *out);
#endif

#endif /* !_ASMLANGUAGE */

#endif /* ZMK_UI_LINK_CRUMB_SHM_H */
