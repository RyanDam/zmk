/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Bench asset-store driver: runs the real upload state machine — staging ring, the
 * upload work queue's erase/program/commit, the commit's CRC read-back and the GC —
 * with no Studio transport in front of it, so a fault in that path reaches a
 * console. Enabled only by bench fragments in esp-port/bringup: it writes and
 * erases the assets partition, so a product build must not carry it.
 *
 * Unlike a Studio session the chunks arrive at memory speed instead of wire speed,
 * which makes the staging ring drain later in the transfer than it does in a real
 * session: the work queue is busier, not less busy.
 *
 * Second half: a crash readout for a shape that faults with no console (the AMP
 * pair with the wired USB stack on owns the PHY, so nothing prints). The AMP
 * breadcrumb already survives in shm0, so each fault record is carried back through
 * the `error` string of one refused uploadBegin — the host answers those 13 ms
 * after its own reboot, which is the earliest a host-side fault can be reported.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/crc.h>
#include <zephyr/drivers/usb/udc.h>
#include <usb_dwc2_hw.h>
#include <zephyr/sys/sys_io.h>

#include <zmk/assets.h>

#include "../ui_link/crumb_shm.h"
#include "asset_upload.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define CHUNK 1024 /* the uploader's own wire chunk: bigger never arrives */
#define NAME "churn"

static uint8_t pattern[CHUNK];
static bool pattern_ready;

/* Crash readout: up to three lines per faulting core, the snapshot the dying core took
 * of itself, and the stack headroom it had, all carried one line per call in `error[48]`.
 */

#if IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)
static char crumb_line[16][48];
static int crumb_line_count;
static int crumb_line_next;
static bool crumb_scanned;

/* EXCCAUSE names, index = cause. This is the LX7 numbering — the one this silicon's own
 * panic handler prints (hal_espressif panic_arch.c:228-241) — not the generic Xtensa
 * list: there 3/4 are the prohibited accesses and 29 is unassigned, so a report read
 * with it names a fault that did not happen.
 */
static const char *cause_name(uint32_t cause) {
    static const char *const names[] = {
        "ILL",     "SYSCALL",    "IFETCHERR", "LDSTERR", "L1INT",      "ALLOCA",   "DIV0",
        "PCVALUE", "PRIVILEGED", "LDSTALIGN", "res10",   "res11",      "INSPDERR", "LDSTPIF",
        "INSPIF",  "LDSTPIFADR", "ITLBMISS",  "ITLBHIT", "IFETCHPRV",  "res19",    "IFETCHPROH",
        "res21",   "res22",      "res23",     "LDSTTLB", "LDSTTLBHIT", "LDSTPRIV", "res27",
        "LDPROH",  "STPROH",     "res30",     "res31",   "CP0DIS",     "CP1DIS",   "CP2DIS",
        "CP3DIS",  "CP4DIS",     "CP5DIS",    "CP6DIS",  "CP7DIS",
    };

    return cause < ARRAY_SIZE(names) ? names[cause] : "HIGH";
}

/* Which hook wrote the record: TRIPLE (crumb.S: the fault happened while handling a
 * fault, so a PC that jumped somewhere invalid), FATAL (the arch fatal path: a clean
 * first fault, registers are the exception's own) or RELAY (stamped for a peer).
 * Which one it is decides whether `epc` can be trusted as the faulting code.
 */
static char crumb_magic_char(uint32_t magic) {
    switch (magic) {
    case AMP_CRUMB_WHY_TRIPLE:
        return 'T';
    case AMP_CRUMB_WHY_FATAL:
        return 'F';
    case AMP_CRUMB_WHY_RELAY:
        return 'R';
    default:
        return '?';
    }
}

static int crumb_scan(void) {
    struct amp_crumb crumb;
    struct amp_fatal fatal;
    int n = 0;

    for (unsigned core = 0; core < 2; core++) {
        if (!zmk_tab1a_crumb_copy(core, &crumb)) {
            continue;
        }

        /* `dpc` outranks `excvaddr` when set: a second exception means the
         * first one's handler faulted, and its PC is the one that is new.
         */
        if (crumb.depc != 0) {
            snprintf(crumb_line[n], sizeof(crumb_line[n]), "c%u F%lu %s epc %08lx dpc %08lx", core,
                     (unsigned long)crumb.cause, cause_name(crumb.cause), (unsigned long)crumb.epc1,
                     (unsigned long)crumb.depc);
        } else {
            snprintf(crumb_line[n], sizeof(crumb_line[n]), "c%u F%lu %s epc %08lx exc %08lx", core,
                     (unsigned long)crumb.cause, cause_name(crumb.cause), (unsigned long)crumb.epc1,
                     (unsigned long)crumb.excvaddr);
        }

        n++;

        /* `a0` is the caller and `seq` says whether later faults overwrote this record;
         * `a2`/`a3` are the callee's first arguments, so one bad value among valid
         * pointers is a single overwritten spill slot and several are a failed fill.
         */
        snprintf(crumb_line[n], sizeof(crumb_line[n]), "c%u %c s%lu a0 %08lx a2 %08lx a3 %08lx",
                 core, crumb_magic_char(crumb.magic), (unsigned long)crumb.seq,
                 (unsigned long)crumb.a0, (unsigned long)crumb.a2, (unsigned long)crumb.a3);
        n++;

        snprintf(crumb_line[n], sizeof(crumb_line[n]), "c%u ps %08lx ws %08lx wb %08lx", core,
                 (unsigned long)crumb.ps, (unsigned long)crumb.windowstart,
                 (unsigned long)crumb.windowbase);
        n++;
    }

    /* Then the snapshot the dying core took of itself: the stack the thread owns plus the
     * bytes of it never written (`free` of 0 means no information when CONFIG_INIT_STACKS
     * is off), and two stack pointers — `fsp` is the faulting frame's, `sp0` the fatal
     * handler's, which is on the interrupt stack and so tells whether that stack had room
     * left. `op 1` means this core held the flash bus when it faulted.
     */
    if (zmk_tab1a_fatal_copy(&fatal)) {
        snprintf(crumb_line[n], sizeof(crumb_line[n]), "c%lu thr %08lx stk %08lx+%04lx free %04lx",
                 (unsigned long)fatal.core, (unsigned long)fatal.thread,
                 (unsigned long)fatal.stk_start, (unsigned long)fatal.stk_size,
                 (unsigned long)fatal.stk_free);
        n++;

        snprintf(crumb_line[n], sizeof(crumb_line[n]), "c%lu sp0 %08lx fsp %08lx op %lu",
                 (unsigned long)fatal.core, (unsigned long)fatal.live_sp,
                 (unsigned long)fatal.fault_sp, (unsigned long)fatal.in_op);
        n++;
    }

    /* And the headroom the stacks have had this boot: these cells live in shm0 and keep
     * the smallest figure seen, so a fault's record carries the pre-reset truth and a
     * clean boot still gets measured — the first uploadBegin of a boot refuses once per
     * line until the report drains, which is the harness crumb dump's job. Each line is
     * a stack's base address — nm in the ELF names it — with the bytes never touched;
     * `ffffffff` means this boot never sampled.
     */
    const volatile struct amp_bench *bench =
        (const volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;

    if (bench->cell[AMP_BENCH_STK_MAGIC] == AMP_STACK_MAGIC) {
        for (unsigned int i = 0; i < AMP_BENCH_STK_N && n < ARRAY_SIZE(crumb_line); i++) {
            snprintf(crumb_line[n], sizeof(crumb_line[n]), "stk %08lx free %08lx",
                     (unsigned long)bench->cell[AMP_BENCH_STK0_STK + (2 * i)],
                     (unsigned long)bench->cell[AMP_BENCH_STK0_FREE + (2 * i)]);
            n++;
        }

        if (n < ARRAY_SIZE(crumb_line)) {
            snprintf(crumb_line[n], sizeof(crumb_line[n]), "isr free %08lx of %08lx",
                     (unsigned long)bench->cell[AMP_BENCH_STK_ISR],
                     (unsigned long)bench->cell[AMP_BENCH_STK_ISR_SZ]);
            n++;
        }
    }

    return n;
}

/* A session that is open but not moving is the upload wedge itself: say which side
 * stopped. Three rotating lines, returned once each per refused uploadBegin while
 * `active`, so a host that keeps asking keeps getting fresh figures.
 */
#if IS_ENABLED(CONFIG_NET_BUF_POOL_USAGE)
/* The bulk-OUT requests the CDC-ACM class arms live in the class's own pool, not
 * udc_ep_pool: the pool that empties first is the one the wedge starved.
 */
static struct net_buf_pool *pool_find(const char *name) {
    STRUCT_SECTION_FOREACH(net_buf_pool, pool) {
        if (pool->name != NULL && strcmp(pool->name, name) == 0) {
            return pool;
        }
    }

    return NULL;
}

static int pool_avail(const char *name) {
    struct net_buf_pool *pool = pool_find(name);

    return pool != NULL ? (int)atomic_get(&pool->avail_count) : -1;
}

static unsigned int pool_count(const char *name) {
    struct net_buf_pool *pool = pool_find(name);

    return pool != NULL ? pool->pool_size : 0U;
}
#endif /* NET_BUF_POOL_USAGE */

struct tel_thread {
    const char *prefix;
    char state;
};

static void tel_note(const struct k_thread *thread, void *user_data) {
    struct tel_thread *rows = user_data;
    const char *name = k_thread_name_get((k_tid_t)thread);
    char state[8];

    if (name == NULL || k_thread_state_str((k_tid_t)thread, state, sizeof(state)) == NULL) {
        return;
    }

    for (unsigned int i = 0; rows[i].prefix != NULL; i++) {
        if (rows[i].state == 0 && strncmp(name, rows[i].prefix, strlen(rows[i].prefix)) == 0) {
            rows[i].state = state[0];
        }
    }
}

#if DT_NODE_EXISTS(DT_NODELABEL(usb_otg))
/* The controller as udc_dwc2 itself sees it: the driver's own register struct at the
 * DT node base. CDC-ACM bulk OUT is ep1 by class default (bulk IN 0x82, int IN 0x81).
 */
#define DWC2_REG ((volatile struct usb_dwc2_reg *)(uintptr_t)DT_REG_ADDR(DT_NODELABEL(usb_otg)))

/* Driver-private helper, linked from udc_common.c; declared here to keep bench code
 * out of the driver include paths.
 */
struct udc_ep_config *udc_get_ep_cfg(const struct device *dev, const uint8_t ep);
#endif

/* Last endpoint events recorded by udc_dwc2 (bringup/patches/udc-dwc2-bench-trace.patch);
 * zero-filled weak copy when the driver is unpatched.
 */
__weak volatile uint32_t zmk_udc_tr[24][4];
__weak volatile uint32_t zmk_udc_tr_head;
__weak volatile uint32_t zmk_udc_cnt[8];

/* Last sector flash ops (bringup/patches/esp32-flash-op-trace.patch). */
__weak volatile uint32_t zmk_fl_tr[16][4];
__weak volatile uint32_t zmk_fl_tr_head;

static const char *fl_tr_row(char *dst, size_t size, unsigned int age) {
    unsigned int idx = (zmk_fl_tr_head + 16U - 1U - age) % 16U;
    uint32_t tag = zmk_fl_tr[idx][0];

    snprintf(dst, size, "fl%02u %c%c %06x %5u %7uus", idx, (char)tag, (char)(tag >> 8),
             zmk_fl_tr[idx][1], zmk_fl_tr[idx][2], zmk_fl_tr[idx][3]);
    return dst;
}

extern struct k_thread studio_rpc_thread;
extern struct k_thread uart_transport_read_thread;

static char tel_state(const struct k_thread *thread) {
    char buf[8];

    if (k_thread_state_str((k_tid_t)thread, buf, sizeof(buf)) == NULL) {
        return '?';
    }

    return buf[0];
}

static const char *udc_tr_row(char *dst, size_t size, unsigned int age) {
    unsigned int idx = (zmk_udc_tr_head + 24U - 1U - age) % 24U;
    uint32_t tag = zmk_udc_tr[idx][0];
    char name[5];

    for (unsigned int i = 0; i < 4U; i++) {
        char ch = (char)(tag >> (8 * i));

        name[i] = (ch >= 32 && ch < 127) ? ch : '.';
    }
    name[4] = '\0';

    snprintf(dst, size, "%02u %s %08x %08x %08x", idx, name, zmk_udc_tr[idx][1], zmk_udc_tr[idx][2],
             zmk_udc_tr[idx][3]);
    return dst;
}

static const char *upl_line(void) {
    static char line[15][48];
    static unsigned int next = 0;
    uint32_t state, accepted, wrote, staged, space;
    int flush;

    zmk_asset_upload_bench_state(&state, &accepted, &wrote, &staged, &space, &flush);

    if ((state & 1U) == 0U) {
        next = 0;
        return NULL;
    }

    switch (next++) {
    case 0:
        snprintf(line[0], sizeof(line[0]), "upl st=%lu acc=%lu wrote=%lu", (unsigned long)state,
                 (unsigned long)accepted, (unsigned long)wrote);
        return line[0];
    case 1:
        snprintf(line[1], sizeof(line[1]), "stg=%lu space=%lu flush=%d", (unsigned long)staged,
                 (unsigned long)space, flush);
        return line[1];
    case 2:
#if IS_ENABLED(CONFIG_NET_BUF_POOL_USAGE)
        snprintf(line[2], sizeof(line[2]), "ep %d tx %d rx %d/%u", pool_avail("udc_ep_pool"),
                 pool_avail("cdc_acm_tx_pool_0"), pool_avail("cdc_acm_rx_pool_0"),
                 pool_count("cdc_acm_rx_pool_0"));
#else
        snprintf(line[2], sizeof(line[2]), "upl staged=%lu space=%lu", (unsigned long)staged,
                 (unsigned long)space);
#endif
        return line[2];
    case 3:
#if DT_NODE_EXISTS(DT_NODELABEL(usb_otg))
        snprintf(line[3], sizeof(line[3]), "e1 %08x %08x %08x",
                 (uint32_t)DWC2_REG->out_ep[1].doepctl, (uint32_t)DWC2_REG->out_ep[1].doepint,
                 (uint32_t)DWC2_REG->out_ep[1].doeptsiz);
#else
        snprintf(line[3], sizeof(line[3]), "no dwc2 node");
#endif
        return line[3];
    case 4:
#if DT_NODE_EXISTS(DT_NODELABEL(usb_otg))
    {
        struct udc_ep_config *cfg = udc_get_ep_cfg(DEVICE_DT_GET(DT_NODELABEL(usb_otg)), 0x01);

        if (cfg == NULL) {
            snprintf(line[4], sizeof(line[4]), "e1 cfg absent");
        } else {
            snprintf(line[4], sizeof(line[4]), "e1 emp=%d h=%d b=%d en=%d",
                     k_fifo_is_empty(&cfg->fifo), cfg->stat.halted, cfg->stat.busy,
                     cfg->stat.enabled);
        }
    }
#else
        snprintf(line[4], sizeof(line[4]), "no dwc2 node");
#endif
        return line[4];
    case 5:
#if DT_NODE_EXISTS(DT_NODELABEL(usb_otg))
        snprintf(line[5], sizeof(line[5]), "hw dctl=%08x gi=%08x da=%08x", (uint32_t)DWC2_REG->dctl,
                 (uint32_t)DWC2_REG->gintsts, (uint32_t)DWC2_REG->daint);
#else
        snprintf(line[5], sizeof(line[5]), "no dwc2 node");
#endif
        return line[5];
    case 6:
        return udc_tr_row(line[6], sizeof(line[6]), 0);
    case 7:
        return udc_tr_row(line[7], sizeof(line[7]), 1);
    case 8:
        return udc_tr_row(line[8], sizeof(line[8]), 2);
    case 9:
        return fl_tr_row(line[9], sizeof(line[9]), 0);
    case 10:
        return fl_tr_row(line[10], sizeof(line[10]), 1);
    case 11:
        snprintf(line[11], sizeof(line[11]), "c rf=%u od=%u ar=%u t=%us", zmk_udc_cnt[0],
                 zmk_udc_cnt[1], zmk_udc_cnt[3], zmk_udc_cnt[4]);
        return line[11];
    case 12:
        snprintf(line[12], sizeof(line[12]), "c en=%u cl=%u rd=%u", zmk_udc_cnt[2], zmk_udc_cnt[5],
                 zmk_udc_cnt[6]);
        return line[12];
    case 13: {
        struct tel_thread rows[4] = {{"rpcsrv", 0}, {"urx", 0}, {"sysworkq", 0}, {NULL, 0}};

        k_thread_foreach(tel_note, rows);
        snprintf(line[13], sizeof(line[13]), "T rpc=%c urx=%c wq=%c",
                 rows[0].state ? rows[0].state : '?', rows[1].state ? rows[1].state : '?',
                 rows[2].state ? rows[2].state : '?');
        return line[13];
    }
    default:
        next = 0;
        struct tel_thread rows[5] = {
            {"sysworkq", 0}, {"usbd", 0}, {"usb", 0}, {"uart", 0}, {NULL, 0}};

        k_thread_foreach(tel_note, rows);
        snprintf(line[14], sizeof(line[14]), "wq=%c usbd=%c dwc=%c rdt=%c",
                 rows[0].state ? rows[0].state : '?', rows[1].state ? rows[1].state : '?',
                 rows[2].state ? rows[2].state : '?', rows[3].state ? rows[3].state : '?');
        return line[14];
    }
}

/* Called from the uploader on every uploadBegin: hands back one line per call — fault
 * records if a core wrote them, otherwise this boot's stack headroom — so the whole
 * report arrives even though the carrier is 47 characters. Deliberately lazy (first
 * call, not boot): core 1's record can be relayed here after this core has already
 * started answering RPCs. Drained once per boot, then NULL: only a boot's first upload
 * walk can see refusals. An open-but-stuck session answers through upl_line() instead
 * of the plain session-open refusal.
 */
const char *zmk_asset_bench_crumb(void) {
    if (!crumb_scanned) {
        crumb_scanned = true;
        crumb_line_count = crumb_scan();
    }

    if (crumb_line_next >= crumb_line_count) {
        return upl_line();
    }

    return crumb_line[crumb_line_next++];
}

/* Core 0 samples: writing these cells from the UI core would publish the wrong stacks. */
#if !IS_ENABLED(CONFIG_SOC_ESP32S3_APPCPU)
/*
 * Stack high-water marks (AMP_BENCH_STK_* in crumb_shm.h). The walk reads the stacks
 * themselves, so a single sample reports the deepest point of the whole session — the
 * init pattern is destroyed once and never restored — which is what makes a slow
 * sampler useful rather than a risk of missing the event. Merging per stack address and
 * keeping the smallest figure per slot means the numbers survive the warm reboot that a
 * fault causes, so they describe the boot that crashed and not the one reporting. The
 * stacks in question (the decoder, the uploader, the interrupt stack) are packed against
 * each other in this image — the uploader's ends where the decoder's begins — so a frame
 * corrupted in one thread can be an overrun in another.
 */
#define STK_FILL 0xaaaaaaaaU
#define STK_ROWS AMP_BENCH_STK_N
#define STK_BENCH ((volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE)

extern char z_interrupt_stacks[]; /* kernel/init.c: this core's single interrupt stack */
#define STK_ISR_SIZE (CONFIG_MP_MAX_NUM_CPUS * CONFIG_ISR_STACK_SIZE)

static struct k_work_delayable stk_work;

struct stk_row {
    uint32_t free;
    uint32_t base;
};

static uint32_t stk_untouched(const volatile void *start, size_t size) {
    const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)start;
    uint32_t words = size / sizeof(uint32_t);
    uint32_t i = 0;

    while (i < words && w[i] == STK_FILL) {
        i++;
    }

    return i * sizeof(uint32_t);
}

/* The three tightest stacks of one pass, kept sorted so the last slot is the loosest. */
static void stk_note(const struct k_thread *thread, void *user_data) {
    struct stk_row *row = user_data;
    const volatile void *base = (const void *)(uintptr_t)thread->stack_info.start;
    size_t size = thread->stack_info.size;
    uint32_t free;
    uint32_t i;

    if (base == NULL || size < 64U || ((uintptr_t)base & (sizeof(uint32_t) - 1U)) != 0U) {
        return;
    }

    free = stk_untouched(base, size);

    for (i = 0; i < STK_ROWS; i++) {
        if (row[i].base == (uint32_t)(uintptr_t)base) {
            return;
        }

        if (row[i].base == 0U || free < row[i].free) {
            struct stk_row insert = {.free = free, .base = (uint32_t)(uintptr_t)base};
            uint32_t j;

            for (j = STK_ROWS - 1U; j > i; j--) {
                row[j] = row[j - 1];
            }

            row[i] = insert;
            return;
        }
    }
}

static void stk_merge(volatile struct amp_bench *b, const struct stk_row *rows) {
    for (uint32_t n = 0; n < STK_ROWS; n++) {
        for (uint32_t slot = 0; slot < STK_ROWS; slot++) {
            volatile uint32_t *cell_free = &b->cell[AMP_BENCH_STK0_FREE + (2 * slot)];
            volatile uint32_t *cell_base = &b->cell[AMP_BENCH_STK0_STK + (2 * slot)];

            if (rows[n].base == 0U) {
                break;
            }

            if (*cell_base == rows[n].base) {
                if (rows[n].free < *cell_free) {
                    *cell_free = rows[n].free;
                }

                break;
            }

            if (*cell_base == 0U || *cell_free > rows[n].free) {
                *cell_base = rows[n].base;
                *cell_free = rows[n].free;
                break;
            }
        }
    }
}

static void stk_work_fn(struct k_work *work) {
    struct stk_row rows[STK_ROWS] = {{0, 0}};
    volatile struct amp_bench *b = STK_BENCH;
    bool fresh = b->cell[AMP_BENCH_STK_MAGIC] != AMP_STACK_MAGIC;

    ARG_UNUSED(work);
    k_thread_foreach(stk_note, rows);

    if (fresh) {
        for (unsigned int i = 0; i < STK_ROWS; i++) {
            b->cell[AMP_BENCH_STK0_FREE + (2 * i)] = UINT32_MAX;
            b->cell[AMP_BENCH_STK0_STK + (2 * i)] = 0U;
        }

        b->cell[AMP_BENCH_STK_ISR] = UINT32_MAX;
        b->cell[AMP_BENCH_STK_ISR_SZ] = STK_ISR_SIZE;
    }

    stk_merge(b, rows);

    if (fresh || stk_untouched(z_interrupt_stacks, STK_ISR_SIZE) < b->cell[AMP_BENCH_STK_ISR]) {
        b->cell[AMP_BENCH_STK_ISR] = stk_untouched(z_interrupt_stacks, STK_ISR_SIZE);
    }

    if (fresh) {
        b->cell[AMP_BENCH_STK_MAGIC] = AMP_STACK_MAGIC; /* last: a reader never sees a row half
                                                         * written
                                                         */
    }

    k_work_schedule(&stk_work, K_MSEC(250));
}

static int stk_setup(void) {
    unsigned int key = irq_lock();

    /* kernel/init.c pattern-fills thread stacks only, so the interrupt stack needs a
     * known start: nothing else can be running on it while interrupts are masked here.
     */
    memset(z_interrupt_stacks, STK_FILL & 0xFF, STK_ISR_SIZE);
    irq_unlock(key);

    k_work_init_delayable(&stk_work, stk_work_fn);
    k_work_schedule(&stk_work, K_MSEC(250));

    return 0;
}

SYS_INIT(stk_setup, APPLICATION, 91);
#endif /* core 0 only */
#endif

static uint32_t payload_crc(uint32_t size) {
    uint32_t crc = 0;

    /* The uploader accumulates with crc32_ieee_update from 0, so the declared CRC
     * has to be accumulated the same way or every commit reports a mismatch.
     */
    for (uint32_t n = size / CHUNK; n > 0; n--) {
        crc = crc32_ieee_update(crc, pattern, CHUNK);
    }

    return crc;
}

static int cmd_store_churn(const struct shell *shell, int argc, char **argv) {
    const uint32_t kb = (argc > 1) ? strtoul(argv[1], NULL, 0) : 64;
    const int rounds = (argc > 2) ? (int)strtoul(argv[2], NULL, 0) : 1;
    const uint32_t size = kb * 1024;
    int64_t started;
    int64_t commit_ms, delete_ms;
    uint32_t crc, accepted = 0, free_bytes = 0;
    const char *err = NULL;
    bool committed = false, deleted = false;
    int ret;

    if (!pattern_ready) {
        for (size_t i = 0; i < sizeof(pattern); i++) {
            pattern[i] = (uint8_t)(i * 37 + 11);
        }

        pattern_ready = true;
    }

    if (size == 0 || (size % CHUNK) != 0) {
        shell_error(shell, "size must be a whole number of %u B chunks", (unsigned int)CHUNK);
        return -EINVAL;
    }

    crc = payload_crc(size);

    for (int round = 1; round <= rounds; round++) {
        ret = zmk_asset_upload_begin(NAME, size, crc, ZMK_ASSET_GIF, 15, &free_bytes, &err);

        if (ret != 0) {
            shell_error(shell, "round %d begin: %d (%s)", round, ret, err ? err : "-");
            return ret;
        }

        for (uint32_t seq = 0; seq * CHUNK < size; seq++) {
            ret = zmk_asset_upload_data(seq, pattern, CHUNK, &accepted, &err);

            if (ret != 0) {
                shell_error(shell, "round %d chunk %u: %d (%s)", round, seq, ret, err ? err : "-");
                (void)zmk_asset_upload_abort();
                return ret;
            }
        }

        started = k_uptime_get();
        ret = zmk_asset_upload_end(&free_bytes, &committed, &err);
        commit_ms = k_uptime_get() - started;

        started = k_uptime_get();
        (void)zmk_asset_store_delete(NAME, &deleted);
        delete_ms = k_uptime_get() - started;

        shell_print(shell,
                    "round %d: %u KiB ret=%d committed=%d err=%s commit=%lld ms "
                    "delete=%lld ms free=%u",
                    round, (unsigned int)kb, ret, committed, err ? err : "-", commit_ms, delete_ms,
                    free_bytes);

        if (ret != 0) {
            return ret;
        }
    }

    return 0;
}

SHELL_CMD_ARG_REGISTER(storechurn, NULL,
                       "Bench: synthetic asset through the uploader (<kb> <rounds>)",
                       cmd_store_churn, 1, 2);
