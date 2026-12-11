/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * AMP crash breadcrumb: read a core's death back from the core that has a
 * console.
 *
 * A dead UI core is parked in the double-exception vector's terminal spin —
 * no register frame, no fatal dump — and its uart0 leg is dead on this board,
 * so nothing it prints survives. crumb.S writes AMP_CRUMB_WHY_TRIPLE from that
 * spin; the arch fatal path, which has a full save area, writes
 * AMP_CRUMB_WHY_FATAL. Triple-only means it died before C ever ran. shm0 is
 * uncached SRAM: plain volatile stores are coherent across cores.
 *
 * Bench instrument: CONFIG_ZMK_TAB1A_CRUMB defaults to n; one 64 B slot per core.
 */

#include <zephyr/devicetree.h>
#include <zephyr/fatal.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>

#include <string.h>

#include <xtensa_breadcrumb.h>

#include <esp_attr.h>

#include <zmk/studio/rpc.h>

#include "crumb_shm.h"
#include "transport.h"

#if IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)

#define CRUMB_NODE DT_NODELABEL(amp_crumb)

BUILD_ASSERT(DT_NODE_HAS_STATUS(CRUMB_NODE, okay),
             "CONFIG_ZMK_TAB1A_CRUMB needs the AMP fabric overlay (tab1a-amp.overlay): &amp_crumb "
             "is missing");
/* crumb.S cannot read devicetree, so the layout is a contract between them. */
BUILD_ASSERT(DT_REG_ADDR(CRUMB_NODE) == (uintptr_t)AMP_CRUMB_BASE,
             "AMP_CRUMB_BASE does not match &amp_crumb reg");
BUILD_ASSERT(sizeof(struct amp_crumb) == AMP_CRUMB_SLOT_SIZE, "crumb slot size drift");
BUILD_ASSERT(offsetof(struct amp_crumb, magic) == AMP_CRUMB_OFF_MAGIC &&
                 offsetof(struct amp_crumb, seq) == AMP_CRUMB_OFF_SEQ &&
                 offsetof(struct amp_crumb, cause) == AMP_CRUMB_OFF_CAUSE &&
                 offsetof(struct amp_crumb, epc1) == AMP_CRUMB_OFF_EPC1 &&
                 offsetof(struct amp_crumb, depc) == AMP_CRUMB_OFF_DEPC &&
                 offsetof(struct amp_crumb, excvaddr) == AMP_CRUMB_OFF_EXCVADDR &&
                 offsetof(struct amp_crumb, ps) == AMP_CRUMB_OFF_PS &&
                 offsetof(struct amp_crumb, sar) == AMP_CRUMB_OFF_SAR &&
                 offsetof(struct amp_crumb, sp) == AMP_CRUMB_OFF_SP &&
                 offsetof(struct amp_crumb, windowstart) == AMP_CRUMB_OFF_WINDOWSTART &&
                 offsetof(struct amp_crumb, windowbase) == AMP_CRUMB_OFF_WINDOWBASE &&
                 offsetof(struct amp_crumb, a0) == AMP_CRUMB_OFF_A0 &&
                 offsetof(struct amp_crumb, a2) == AMP_CRUMB_OFF_A2 &&
                 offsetof(struct amp_crumb, a3) == AMP_CRUMB_OFF_A3 &&
                 offsetof(struct amp_crumb, zsr_cpu) == AMP_CRUMB_OFF_ZSRCPU &&
                 offsetof(struct amp_crumb, vecbase) == AMP_CRUMB_OFF_VECBASE &&
                 offsetof(struct amp_crumb, reason) == AMP_CRUMB_OFF_REASON,
             "crumb_shm.h offsets do not match struct amp_crumb");
BUILD_ASSERT(DT_NODE_HAS_STATUS(DT_NODELABEL(amp_stage), okay) &&
                 DT_REG_ADDR(DT_NODELABEL(amp_stage)) == (uintptr_t)AMP_STAGE_BASE &&
                 sizeof(struct amp_stage) == DT_REG_SIZE(DT_NODELABEL(amp_stage)),
             "AMP_STAGE_BASE does not match &amp_stage reg");
/* The snapshot shares &amp_crumb's reg with the two slots: it must fit inside it and
 * stop before &amp_stage, or a fault record silently writes over boot progress.
 */
BUILD_ASSERT(AMP_FATAL_BASE + sizeof(struct amp_fatal) <=
                 DT_REG_ADDR(CRUMB_NODE) + DT_REG_SIZE(CRUMB_NODE),
             "amp_fatal overruns &amp_crumb reg");
BUILD_ASSERT(AMP_FATAL_BASE + sizeof(struct amp_fatal) <= (uintptr_t)AMP_STAGE_BASE,
             "amp_fatal overruns &amp_stage");
/* `spare` is the last thing in the slot, so an index past it lands in whichever block
 * follows this core's slot: writing a progress cell there silently overwrites another
 * record's magic word, and a crash with its magic gone reads back as no crash.
 */
BUILD_ASSERT(AMP_SPARE_LAST < ARRAY_SIZE(((struct amp_crumb *)0)->spare),
             "core 1 progress cell index runs past struct amp_crumb::spare");
BUILD_ASSERT(DT_NODE_HAS_STATUS(DT_NODELABEL(amp_bench), okay) &&
                 DT_REG_ADDR(DT_NODELABEL(amp_bench)) == (uintptr_t)AMP_BENCH_BASE &&
                 sizeof(struct amp_bench) <= DT_REG_SIZE(DT_NODELABEL(amp_bench)),
             "AMP_BENCH_BASE / &amp_bench reg does not cover struct amp_bench");

#if IS_ENABLED(CONFIG_SOC_ESP32S3_APPCPU)
#define MY_CRUMB (&((volatile struct amp_crumb *)AMP_CRUMB_BASE)[1])
#else
#define MY_CRUMB ((volatile struct amp_crumb *)AMP_CRUMB_BASE)
#endif

/*
 * Strong override of the no-op the arch provides for
 * CONFIG_XTENSA_FATAL_BREADCRUMB, called from the arch fatal path with the base
 * save area of the first exception. Only the first record is kept — it is the one
 * that explains the rest — later ones bump `seq`.
 */
static bool crumb_valid(uint32_t magic) {
    return magic == AMP_CRUMB_WHY_TRIPLE || magic == AMP_CRUMB_WHY_FATAL ||
           magic == AMP_CRUMB_WHY_RELAY;
}

#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
/* For a shape that faults with no console attached: hand out the records `crash`
 * prints so a bench command can carry them back over the Studio wire. Reads only —
 * clearing stays with `crash`, so the records survive until someone asks for them.
 */
bool zmk_tab1a_crumb_copy(unsigned core, struct amp_crumb *out) {
    const volatile struct amp_crumb *crumbs = (const volatile struct amp_crumb *)AMP_CRUMB_BASE;

    if (core > 1 || !crumb_valid(crumbs[core].magic)) {
        return false;
    }

    *out = crumbs[core];

    return true;
}

bool zmk_tab1a_fatal_copy(struct amp_fatal *out) {
    const volatile struct amp_fatal *f = (const volatile struct amp_fatal *)AMP_FATAL_BASE;

    if (f->magic != AMP_FATAL_MAGIC) {
        return false;
    }

    *out = *f;

    return true;
}
#endif

/* `_cpu`, the vector table and the window state, straight from the core that is dying:
 * the first two say whether it had its kernel context and vectors up at all. Every
 * helper the fatal path reaches needs IRAM_ATTR: this code is the one thing that has to
 * work with the flash cache suspended, and inlining is not a section guarantee.
 */
static IRAM_ATTR void crumb_read_sr(uint32_t *zsr_cpu, uint32_t *vecbase, uint32_t *windowstart,
                                    uint32_t *windowbase) {
    __asm__ __volatile__("rsr %0, misc1" : "=r"(*zsr_cpu));
    __asm__ __volatile__("rsr %0, vecbase" : "=r"(*vecbase));

    /* Optional: only the fault context's own window state means anything, and by the
     * time the kernel's fatal hook runs, this core has already called through C.
     */
    if (windowstart != NULL) {
        __asm__ __volatile__("rsr %0, windowstart" : "=r"(*windowstart));
    }

    if (windowbase != NULL) {
        __asm__ __volatile__("rsr %0, windowbase" : "=r"(*windowbase));
    }
}

#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
/* Bytes at the stack's low end still holding the init pattern: the walk the kernel
 * does for `unused_cstack_size`, open-coded because this runs inside a fatal handler,
 * where every call is a code fetch and a code fetch is the thing being investigated.
 * The bounds are not paranoia: a thread with a wild `stack_info` would otherwise turn
 * the walk into reads of whatever follows internal SRAM, and a fault here loses the
 * whole record.
 */
/* Internal SRAM only: whether a pointer came from a thread or is whatever a corrupted
 * register says it is, and a fatal handler cannot tell without looking.
 */
static IRAM_ATTR bool crumb_in_dram(const void *p) {
    uintptr_t a = (uintptr_t)p;

    return a >= DT_REG_ADDR(DT_NODELABEL(sram1)) &&
           a <= DT_REG_ADDR(DT_NODELABEL(sram2)) + DT_REG_SIZE(DT_NODELABEL(sram2));
}

static IRAM_ATTR uint32_t crumb_stack_free(const uint8_t *start, uint32_t size) {
    const volatile uint32_t *w = (const volatile uint32_t *)start;
    uint32_t words;
    uint32_t i = 0;

    if (!crumb_in_dram(start) || size == 0U || size > 8192U || ((uintptr_t)start & 3U) != 0U) {
        return 0U;
    }

    words = size / sizeof(uint32_t);

    while (i < words && w[i] == 0xaaaaaaaaU) {
        i++;
    }

    return i * sizeof(uint32_t);
}

/* The in-flight chunk leaves a copy wherever a copy ran with a bad destination, so
 * at the fault walk internal SRAM for every mirror of it and keep the extents: the
 * longest runs are the ones to explain, so the list keeps them. Reads are byte-wise
 * because the chunk sits at req+0x12, word-misaligned, so a mirror's bytes cross
 * every grid. The probes sit at chunk+40 and chunk+52: the stack poison seen so far
 * spans only chunk[17..90), so probes outside that window walk right past it; 64
 * bits of GIF-compressed payload across 512 KiB still name the copies exactly.
 */
static IRAM_ATTR uint32_t crumb_rd4(const volatile uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static IRAM_ATTR void crumb_payload_scan(volatile struct amp_bench *b, uintptr_t anchor,
                                         uintptr_t fault_sp) {
    if (b->cell[AMP_BENCH_PSCAN_MAGIC] == AMP_STALL_LATCH) {
        return; /* the stall sentinel published its own map into these cells */
    }

    uintptr_t lo = DT_REG_ADDR(DT_NODELABEL(sram1));
    uintptr_t hi = DT_REG_ADDR(DT_NODELABEL(sram2)) + DT_REG_SIZE(DT_NODELABEL(sram2));
    unsigned int runs = 0;

    b->cell[AMP_BENCH_PSCAN_ANCHOR] = (uint32_t)anchor;
    b->cell[AMP_BENCH_PSCAN_RUNS] = 0U;

    /* Below the faulting SP lies the poison's floor, never dumped raw until now:
     * words there are the missing half of the run the frame[] slot captured above.
     */
    for (unsigned int i = 0; i < AMP_BENCH_PSCAN_WIN_N; i++) {
        const volatile uint32_t *src =
            (const volatile uint32_t *)(uintptr_t)(fault_sp - 4U * (AMP_BENCH_PSCAN_WIN_N - i));

        b->cell[AMP_BENCH_PSCAN_WIN + i] = crumb_in_dram(src) ? *src : 0xDEADBE00U;
    }

    if (!crumb_in_dram((const void *)anchor) || anchor + 119U > hi) {
        return;
    }

    const volatile uint8_t *a = (const volatile uint8_t *)anchor;
    uint32_t p0 = crumb_rd4(a + 40U);
    uint32_t p1 = crumb_rd4(a + 52U);

    /* Stride 1, not 4: a copy preserves the chunk's odd byte alignment, so a
     * word-stride grid would sit between every mirror and its probe.
     */
    for (uintptr_t d = lo; d + 56U <= hi; d++) {
        const volatile uint8_t *w = (const volatile uint8_t *)d;
        uintptr_t dst0, src0, len;
        unsigned int r = runs;

        if (d == anchor) {
            continue; /* the copy the request actually is: every byte self-matches */
        }

        if (crumb_rd4(w + 40U) != p0 || crumb_rd4(w + 52U) != p1) {
            continue;
        }

        dst0 = d + 40U;
        src0 = anchor + 40U;
        len = 16U;

        while (dst0 >= lo + 4U && src0 >= lo + 4U &&
               crumb_rd4((const volatile uint8_t *)(dst0 - 4U)) ==
                   crumb_rd4((const volatile uint8_t *)(src0 - 4U))) {
            dst0 -= 4U;
            src0 -= 4U;
            len += 4U;
        }

        while (dst0 + len + 4U <= hi && src0 + len + 4U <= hi &&
               crumb_rd4((const volatile uint8_t *)(dst0 + len)) ==
                   crumb_rd4((const volatile uint8_t *)(src0 + len))) {
            len += 4U;
        }

        if (r >= AMP_BENCH_PSCAN_MAX) {
            if (len <= b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * (r - 1U) + 2U]) {
                continue; /* shorter than every run kept */
            }
            r--; /* replace the shortest */
        }

        while (r > 0U && len > b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * (r - 1U) + 2U]) {
            b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * r] = b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * (r - 1U)];
            b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * r + 1U] =
                b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * (r - 1U) + 1U];
            b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * r + 2U] =
                b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * (r - 1U) + 2U];
            r--;
        }

        b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * r] = (uint32_t)dst0;
        b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * r + 1U] = (uint32_t)src0;
        b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * r + 2U] = (uint32_t)len;

        if (runs < AMP_BENCH_PSCAN_MAX) {
            runs++;
        }
    }

    b->cell[AMP_BENCH_PSCAN_RUNS] = runs;
    b->cell[AMP_BENCH_PSCAN_BUF] = zmk_rpc_diag.buf;
    b->cell[AMP_BENCH_PSCAN_CNT] = zmk_rpc_diag.count;
    b->cell[AMP_BENCH_PSCAN_MAGIC] = AMP_PSCAN_LATCH;
}

/* What the dying core could still see about itself: data reads only, because the
 * thread object names itself offline (`_k_thread_<name>`) and a string in
 * flash-mapped rodata must not be dereferenced here.
 */
static IRAM_ATTR void crumb_fatal_snapshot(const _xtensa_irq_bsa_t *bsa, uint32_t zsr_cpu) {
    volatile struct amp_fatal *f = (volatile struct amp_fatal *)AMP_FATAL_BASE;
    struct k_thread *self = k_current_get();
    uint32_t sp;

    __asm__ __volatile__("mov %0, sp" : "=r"(sp));

    f->core = zsr_cpu;
    f->seq = 1U;
    f->live_sp = sp;
    f->fault_sp = (uint32_t)((uintptr_t)bsa + sizeof(*bsa));
    for (unsigned int i = 0; i < ARRAY_SIZE(f->frame); i++) {
        const volatile uint32_t *src = (const volatile uint32_t *)(uintptr_t)f->fault_sp;

        f->frame[i] = crumb_in_dram(src + i) ? src[i] : 0xDEADBE00U + i;
    }
    /* The frame slot ends at fault_sp+0x38. Beyond it, the bench cells carry the
     * payload-mirror scan instead of a raw window: where the crash copy of the
     * upload stream lives, and what it mirrors, beats dumping words around a SP
     * that is in a known place anyway.
     */
    volatile struct amp_bench *b = (volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;

    crumb_payload_scan(b, (uintptr_t)zmk_rpc_diag.data, f->fault_sp);
#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_CLIENT)
    f->in_op = zmk_amp_in_flash_op;
#else
    f->in_op = 0U; /* only the client half runs flash ops; the UI image never holds the bus */
#endif
    f->thread = (uint32_t)(uintptr_t)self;

#if IS_ENABLED(CONFIG_THREAD_STACK_INFO)
    if (crumb_in_dram(self)) {
        f->stk_start = (uint32_t)(uintptr_t)self->stack_info.start;
        f->stk_size = self->stack_info.size;
        f->stk_free = crumb_stack_free(self->stack_info.start, self->stack_info.size);
    }
#endif

    f->magic = AMP_FATAL_MAGIC;
}
#endif /* CONFIG_ZMK_ASSET_STORE_BENCH */

IRAM_ATTR void xtensa_fatal_breadcrumb(const _xtensa_irq_bsa_t *bsa, int cause) {
    volatile struct amp_crumb *c = MY_CRUMB;
    uint32_t zsr_cpu, vecbase;
    uint32_t windowstart, windowbase;

    if (crumb_valid(c->magic)) {
        if (c->magic == AMP_CRUMB_WHY_FATAL) {
            c->seq++;
        }

        return;
    }

    crumb_read_sr(&zsr_cpu, &vecbase, &windowstart, &windowbase);
    c->cause = (uint32_t)cause;
    c->epc1 = (uint32_t)bsa->pc;
    c->depc = 0U; /* not a double exception: handling did not fault */
    c->excvaddr = (uint32_t)bsa->excvaddr;
    c->ps = (uint32_t)bsa->ps;
    c->sar = (uint32_t)bsa->sar;
    c->sp = (uint32_t)bsa->scratch; /* NOT the SP: the entry stashes its C handler here */
    c->a0 = (uint32_t)bsa->a0;
    c->a2 = (uint32_t)bsa->a2;
    c->a3 = (uint32_t)bsa->a3;
    c->zsr_cpu = zsr_cpu;
    c->vecbase = vecbase;
    c->windowstart = windowstart;
    c->windowbase = windowbase;
    c->seq = 1U;
    c->magic = AMP_CRUMB_WHY_FATAL;

#if IS_ENABLED(CONFIG_ZMK_ASSET_STORE_BENCH)
    /* Last, so a fault inside the snapshot cannot lose the record above it. */
    crumb_fatal_snapshot(bsa, zsr_cpu);
#endif
}

/*
 * The kernel's own verdict, stamped by the UI server's fault relay on the core
 * that is dying. Called there rather than only printed there because that core's
 * console is the thing that may be killing it: see crumb_shm.h.
 */
IRAM_ATTR void zmk_tab1a_crumb_reason(uint32_t reason) {
    volatile struct amp_crumb *c = MY_CRUMB;

    if (!crumb_valid(c->magic)) {
        uint32_t zsr_cpu, vecbase;

        crumb_read_sr(&zsr_cpu, &vecbase, NULL, NULL);
        c->zsr_cpu = zsr_cpu;
        c->vecbase = vecbase;
        c->seq = 1U;
        c->magic = AMP_CRUMB_WHY_RELAY;
    }

    c->reason = reason;
}

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_CLIENT)

/* EXCCAUSE names (hal/espressif xtensa_core_bits.h): only what this core can
 * report, and only the meaning that matters on the bench.
 */
#if IS_ENABLED(CONFIG_SHELL)

/* Reporting half: `crash` is typed on the host core, the only image with a
 * console (one internal USB PHY; the UI image must not fight core 0 for it).
 * The writer above is compiled into both images.
 */

static const char *const cause_names[] = {
    [0] = "ILLEGAL_INSTRUCTION",
    [1] = "SYSCALL",
    [2] = "INSTR_ERROR (instruction fetch failed)",
    [3] = "LOAD_STORE_ERROR",
    [4] = "LEVEL1_INTERRUPT",
    [5] = "ALLOCA",
    [6] = "DIVIDE_BY_ZERO",
    [7] = "PC_ERROR (next PC illegal)",
    [8] = "PRIVILEGED_INSTRUCTION",
    [9] = "UNALIGNED",
    [12] = "INSTR_DATA_ERROR",
    [13] = "LOAD_STORE_DATA_ERROR",
    [14] = "INSTR_ADDR_ERROR",
    [15] = "LOAD_STORE_ADDR_ERROR",
    [16] = "ITLB_MISS",
    [17] = "ITLB_MULTIHIT",
    [18] = "INSTR_RING",
    [20] = "INSTR_PROHIBITED (fetch not allowed by cache attribute)",
    [24] = "DTLB_MISS",
    [25] = "DTLB_MULTIHIT",
    [26] = "LOAD_STORE_RING",
    [28] = "LOAD_PROHIBITED",
    [29] = "STORE_PROHIBITED",
};

static const char *cause_name(uint32_t cause) {
    if (cause < ARRAY_SIZE(cause_names) && cause_names[cause] != NULL) {
        return cause_names[cause];
    }

    return "UNKNOWN";
}

static const char *reason_name(uint32_t reason) {
    static const char *const names[] = {
        [K_ERR_CPU_EXCEPTION] = "CPU_EXCEPTION",   [K_ERR_SPURIOUS_IRQ] = "SPURIOUS_IRQ",
        [K_ERR_STACK_CHK_FAIL] = "STACK_CHK_FAIL", [K_ERR_KERNEL_OOPS] = "KERNEL_OOPS",
        [K_ERR_KERNEL_PANIC] = "KERNEL_PANIC",
    };

    if (reason < ARRAY_SIZE(names) && names[reason] != NULL) {
        return names[reason];
    }

    return "arch-specific";
}

static const char *why_name(uint32_t magic) {
    switch (magic) {
    case AMP_CRUMB_WHY_TRIPLE:
        return "triple fault (double-exception spin)";
    case AMP_CRUMB_WHY_FATAL:
        return "fatal error (frame saved)";
    case AMP_CRUMB_WHY_RELAY:
        return "fatal hook reached, no frame saved";
    default:
        return "no crash recorded";
    }
}

static void print_crumb(const struct shell *sh, const char *who,
                        const volatile struct amp_crumb *c) {
    if (!crumb_valid(c->magic)) {
        shell_print(sh, "%s: no crash recorded", who);
        return;
    }

    shell_print(sh, "%s: %s, seq %u", who, why_name(c->magic), c->seq);
    if (c->reason != 0U || c->magic == AMP_CRUMB_WHY_RELAY) {
        shell_print(sh, "  kernel said: %u %s", c->reason, reason_name(c->reason));
    }
    shell_print(sh, "  first fault: cause %u %s at epc1 0x%08x", c->cause, cause_name(c->cause),
                c->epc1);
    shell_print(sh, "  depc 0x%08x  excvaddr 0x%08x  ps 0x%08x", c->depc, c->excvaddr, c->ps);
    shell_print(sh, "  windowstart 0x%08x  windowbase 0x%08x  sp 0x%08x  sar 0x%08x",
                c->windowstart, c->windowbase, c->sp, c->sar);
    shell_print(sh, "  a0 0x%08x  a2 0x%08x  a3 0x%08x", c->a0, c->a2, c->a3);
    shell_print(sh, "  _cpu (misc1) 0x%08x  vecbase 0x%08x", c->zsr_cpu, c->vecbase);
    shell_print(sh, "  symbolize: addr2line -f -i -e <appcpu zmk.elf> 0x%08x 0x%08x", c->epc1,
                c->depc);
}

static const char *const stage_names[] = {
    [AMP_STAGE_ENTRY] = "at the first instruction of its entry code",
    [AMP_STAGE_VECBASE] = "vector table installed",
    [AMP_STAGE_MASKED] = "interrupts masked",
    [AMP_STAGE_BSS] = "BSS zeroed",
    [AMP_STAGE_CPU] = "_cpu installed",
    [AMP_STAGE_MATRIX] = "interrupt matrix cleared",
    [AMP_STAGE_ZPREP] = "about to run z_prep_c",
};

static const char *const level_names[] = {
    "EARLY", "PRE_KERNEL_1", "PRE_KERNEL_2", "POST_KERNEL", "APPLICATION", "SMP",
};

static void print_stage(const struct shell *sh) {
    const volatile struct amp_stage *s = (const volatile struct amp_stage *)AMP_STAGE_BASE;
    const char *name = "never reached its own entry code";

    if (s->stage < ARRAY_SIZE(stage_names) && stage_names[s->stage] != NULL) {
        name = stage_names[s->stage];
    }

    shell_print(sh, "core 1 boot stage %u (%s)", s->stage, name);
    shell_print(sh, "  there: sp 0x%08x  ps 0x%08x  _cpu 0x%08x", s->sp, s->ps, s->zsr_cpu);

    if (s->init_fn != 0U || s->init_level != 0U || s->current != 0U) {
        const char *level =
            s->init_level < ARRAY_SIZE(level_names) ? level_names[s->init_level] : "?";
        char name[ARRAY_SIZE(s->init_name) * 4U + 1U];

        for (size_t i = 0; i < ARRAY_SIZE(s->init_name); i++) {
            for (size_t b = 0; b < 4U; b++) {
                name[i * 4U + b] = (char)((s->init_name[i] >> (8U * b)) & 0xffU);
            }
        }
        name[sizeof(name) - 1U] = '\0';

        shell_print(sh, "  last init: fn 0x%08x in %s, dev \"%s\", current 0x%08x", s->init_fn,
                    level, name, s->current);
    }
}

/* The UI core's own report. Written by appcpu_psram.c; see the cell layout in
 * crumb_shm.h for why this is shared memory and not a log line.
 */
static void print_progress(const struct shell *sh, const volatile struct amp_crumb *c) {
    if (c->spare[AMP_SPARE_PROGRESS] != AMP_PROGRESS_MAGIC) {
        shell_print(sh, "core 1 progress: not reported (its check never ran)");
        return;
    }

    shell_print(sh, "core 1 progress: report %u, lvgl tick %u, display %s, screen children %u",
                c->spare[AMP_SPARE_REPORTS], c->spare[AMP_SPARE_LV_TICK],
                c->spare[AMP_SPARE_DISP] != 0U ? "yes" : "none", c->spare[AMP_SPARE_CHILDREN]);
    shell_print(sh, "  flushes to the panel: %u", c->spare[AMP_SPARE_FLUSHES]);
    shell_print(sh,
                "  screen cycle: last stop %u of %u | screens visited %02x, registry order ok %02x "
                "(clock,pomodoro,stats,keymap)",
                c->spare[AMP_SPARE_CYCLE] >> 8, c->spare[AMP_SPARE_CYCLE] & 0xFFU,
                c->spare[AMP_SPARE_INDEV_PX] & 0xFU, (c->spare[AMP_SPARE_INDEV_PX] >> 8) & 0xFU);
    {
        uint32_t inj = c->spare[AMP_SPARE_INJECT];

        if (inj == 0U) {
            shell_print(sh, "  touch injection: pending");
        } else if ((inj & 0xF00U) == 0x100U) {
            shell_print(sh, "  touch injection: %u of 2 injected clicks reached the widget%s",
                        inj & 0xFFU, (inj & 0xFFU) == 2U ? "" : " — FAILED");
        } else {
            shell_print(sh, "  touch injection: bad verdict 0x%03x", inj);
        }
    }
    shell_print(sh, "  inject window: label PRESSED %u RELEASED %u, polls pressed %u",
                (c->spare[AMP_SPARE_TOUCH_EV] >> 22) & 0x3FFU,
                (c->spare[AMP_SPARE_TOUCH_EV] >> 12) & 0x3FFU,
                c->spare[AMP_SPARE_TOUCH_EV] & 0xFFFU);
    shell_print(sh, "  panel frame trace [stage|mode|cmd|errno]: 0x%08lx",
                (unsigned long)c->spare[AMP_SPARE_TRACE]);
    shell_print(sh, "  render buffers: %u B of the PSRAM slice", c->spare[AMP_SPARE_SLICE_USED]);
    shell_print(sh, "  display device: %s",
                c->spare[AMP_SPARE_DEV_READY] != 0U ? "ready" : "NOT ready");
    shell_print(sh,
                "  hit label event bitmap: 0x%x (PRESSED 1 RELEASED 2 CLICKED 4 LOST 8 SCROLL 16 "
                "GESTURE 32)",
                c->spare[AMP_SPARE_DEV_INIT]);
}

/* The responsiveness bench block (a separate fixed page: crumb_shm.h AMP_BENCH_*).
 * Rates are for the UI core's last 1 Hz window; the max figures are since boot.
 */
static void print_bench(const struct shell *sh) {
    const volatile struct amp_bench *b = (const volatile struct amp_bench *)AMP_BENCH_BASE;

    if (b->cell[AMP_BENCH_MAGIC_CELL] != AMP_BENCH_MAGIC) {
        shell_print(sh, "bench: not reporting (UI core never wrote the block)");
        return;
    }

    shell_print(sh,
                "bench window %u ms: panel %u fps (push avg %u us, last %u, max %u), renders "
                "%u regions/s",
                b->cell[AMP_BENCH_WINDOW_MS], b->cell[AMP_BENCH_FPS_PUSH],
                b->cell[AMP_BENCH_PUSH_US_AVG], b->cell[AMP_BENCH_PUSH_US_LAST],
                b->cell[AMP_BENCH_PUSH_US_MAX], b->cell[AMP_BENCH_FPS_ANIM]);
    shell_print(sh, "  since boot: %u pushes, %u merges (max %u us), transpose max %u us",
                b->cell[AMP_BENCH_PUSH_N], b->cell[AMP_BENCH_MERGE_N],
                b->cell[AMP_BENCH_MERGE_US_MAX], b->cell[AMP_BENCH_TRANSPOSE_US_MAX]);
    shell_print(sh, "  db backpressure: %u timeouts (%u overlap/tear, %u skip)",
                b->cell[AMP_BENCH_DB_TIMEOUT], b->cell[AMP_BENCH_DB_OVERLAP],
                b->cell[AMP_BENCH_DB_SKIP]);
    shell_print(sh, "  lv_task_handler: last %u us, max/1s %u us, n %u",
                b->cell[AMP_BENCH_LVTH_US_LAST], b->cell[AMP_BENCH_LVTH_US_MAX],
                b->cell[AMP_BENCH_LVTH_N]);
    shell_print(
        sh, "  touch: worst indev poll gap %u ms (last %u), worst event->poll latency %u ms",
        b->cell[AMP_BENCH_GAP_MAX_MS], b->cell[AMP_BENCH_LG1], b->cell[AMP_BENCH_LAT_MAX_MS]);
    shell_print(sh, "  pixels lag: screen move -> push complete, worst %u ms",
                b->cell[AMP_BENCH_LAG_MS]);
    shell_print(sh, "  recoveries: %u done (last err %d), request %u",
                b->cell[AMP_BENCH_RECOVER_DONE_N], (int)b->cell[AMP_BENCH_RECOVER_LAST_ERR],
                b->cell[AMP_BENCH_RECOVER_REQ]);
    shell_print(sh, "  pattern: req 0x%x (0xffffffff off, n=LVGL, 0x100+n=direct), last err %d",
                b->cell[AMP_BENCH_PAT], (int)b->cell[AMP_BENCH_PAT_ERR]);
    shell_print(sh, "  shadow readback 0x%x — must be wire-order colour twice (red 0x00f800f8)",
                b->cell[AMP_BENCH_PAT_RD]);
    shell_print(sh, "  pointer indevs: %u, first is bench: %s, read_cb polls %u",
                (b->cell[AMP_BENCH_INDEV_DIAG] >> 12) & 0xFU,
                (b->cell[AMP_BENCH_INDEV_DIAG] & (1U << 24)) != 0U ? "yes" : "NO",
                b->cell[AMP_BENCH_INDEV_DIAG] & 0xFFFU);
    {
        uint32_t res = b->cell[AMP_BENCH_ACT_RES];

        if (res == 0U) {
            shell_print(sh, "  actions: not run yet");
        } else {
            shell_print(
                sh, "  actions 0x%x: layer %s pomo %s stats %s clock %s (%s) fail 0x%x", res,
                (res & AMP_ACT_LAYER) ? "ok" : "FAIL", (res & AMP_ACT_POMO) ? "ok" : "FAIL",
                (res & AMP_ACT_STATS) ? "ok" : "FAIL", (res & AMP_ACT_CLOCK) ? "ok" : "FAIL",
                (res & AMP_ACT_DONE) ? "sequence ran" : "in progress", b->cell[AMP_BENCH_ACT_FAIL]);
        }
    }
}

/* Panel-desync diagnostic: the glass frozen while `crash` shows frames still
 * being pushed at speed is a panel-side fault, and a soft re-init + shadow
 * re-push should bring the image back within seconds (brief black flash).
 * If it does not, the frame content itself is suspect. Bench-only file.
 */
static int cmd_panelrecover(const struct shell *sh, size_t argc, char **argv) {
    volatile struct amp_bench *b = (volatile struct amp_bench *)AMP_BENCH_BASE;

    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    if (b->cell[AMP_BENCH_MAGIC_CELL] != AMP_BENCH_MAGIC) {
        shell_error(sh, "panelrecover: UI core not reporting — nothing to recover");
        return -ENOTCONN;
    }

    b->cell[AMP_BENCH_RECOVER_REQ]++;
    shell_print(sh,
                "panelrecover: request %u written — panel re-inits (black flash) and the "
                "shadow frame re-pushes within ~2 s",
                b->cell[AMP_BENCH_RECOVER_REQ]);
    return 0;
}

SHELL_CMD_REGISTER(panelrecover, NULL, "bench: force panel re-init + shadow re-push",
                   cmd_panelrecover);

/* Bus-vs-content discriminator: see AMP_BENCH_PAT in crumb_shm.h. The UI core
 * applies it within a second; watch the glass, not the console.
 */
static int cmd_benchpat(const struct shell *sh, size_t argc, char **argv) {
    static const struct {
        const char *name;
        uint32_t value;
    } pats[] = {
        {"off", 0xFFFFFFFF}, {"red", 0},        {"green", 1},      {"blue", 2},
        {"white", 3},        {"black", 4},      {"dred", 0x100},   {"dgreen", 0x101},
        {"dblue", 0x102},    {"dwhite", 0x103}, {"dblack", 0x104},
    };
    volatile struct amp_bench *b = (volatile struct amp_bench *)AMP_BENCH_BASE;

    if (argc < 2) {
        shell_print(sh, "usage: benchpat off|red|green|blue|white|black|d<same>");
        return -EINVAL;
    }
    if (b->cell[AMP_BENCH_MAGIC_CELL] != AMP_BENCH_MAGIC) {
        shell_error(sh, "benchpat: UI core not reporting");
        return -ENOTCONN;
    }

    for (size_t i = 0; i < ARRAY_SIZE(pats); i++) {
        if (strcmp(argv[1], pats[i].name) == 0) {
            b->cell[AMP_BENCH_PAT] = pats[i].value;
            shell_print(sh, "benchpat: %s -> 0x%x (glass is the readout; `benchpat off` to end)",
                        pats[i].name, pats[i].value);
            return 0;
        }
    }

    shell_error(sh, "benchpat: unknown pattern %s", argv[1]);
    return -EINVAL;
}

SHELL_CMD_REGISTER(benchpat, NULL, "bench: solid colour — n=LVGL route, d*=driver-direct",
                   cmd_benchpat);

/* Core 0's stack high-water marks (asset_store_bench.c publishes them): `used` is the
 * deepest the stack has ever been, and a stack that reached its limit shows as a
 * corrupt frame in whatever stack region is packed next to it.
 */
static void print_stacks(const struct shell *sh) {
    const volatile struct amp_bench *b = (const volatile struct amp_bench *)AMP_BENCH_BASE;

    if (b->cell[AMP_BENCH_STK_MAGIC] != AMP_STACK_MAGIC) {
        shell_print(sh, "stacks: not sampled");
        return;
    }

    for (unsigned int i = 0; i < AMP_BENCH_STK_N; i++) {
        uint32_t free = b->cell[AMP_BENCH_STK0_FREE + (2 * i)];

        shell_print(sh, "  stack 0x%08x: %u B never touched", b->cell[AMP_BENCH_STK0_STK + (2 * i)],
                    free);
    }

    shell_print(sh, "  interrupt stack: %u of %u B never touched", b->cell[AMP_BENCH_STK_ISR],
                b->cell[AMP_BENCH_STK_ISR_SZ]);
}

static int cmd_crash(const struct shell *sh, size_t argc, char **argv) {
    const volatile struct amp_crumb *crumbs = (const volatile struct amp_crumb *)AMP_CRUMB_BASE;

    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    print_crumb(sh, "core 0", &crumbs[0]);
    print_crumb(sh, "core 1 (UI)", &crumbs[1]);
    print_stage(sh);
    print_progress(sh, &crumbs[1]);
    print_bench(sh);
    print_stacks(sh);

    return 0;
}

SHELL_CMD_REGISTER(crash, NULL, "crash breadcrumb of both cores", cmd_crash);

#endif /* CONFIG_SHELL */

#endif /* CONFIG_ZMK_UI_REMOTE_CLIENT */

#endif /* CONFIG_ZMK_TAB1A_CRUMB */
