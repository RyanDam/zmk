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

#ifndef _ASMLANGUAGE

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
