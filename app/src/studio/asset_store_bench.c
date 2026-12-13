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
#include <zephyr/kernel_structs.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/crc.h>
#include <zephyr/drivers/usb/udc.h>
#include <usb_dwc2_hw.h>
#include <zephyr/sys/sys_io.h>

#include <zmk/assets.h>
#include <zmk/studio/rpc.h>

#include "../ui_link/crumb_shm.h"
#include "asset_upload.h"
#if IS_ENABLED(CONFIG_SOC_ESP32S3)
#include <esp32s3/rom/rtc.h>
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define CHUNK 1024 /* the uploader's own wire chunk: bigger never arrives */
#define NAME "churn"

static uint8_t pattern[CHUNK];
static bool pattern_ready;

/* Crash readout: up to three lines per faulting core, the snapshot the dying core took
 * of itself, and the stack headroom it had, all carried one line per call in `error[48]`.
 */

#if IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)
static char crumb_line[64][64];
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
        "res21",   "res22",      "res23",     "LDSTTLB", "LDSTTLBHIT", "LDSTPRIV", "DBWPT",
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

#if IS_ENABLED(CONFIG_SOC_ESP32S3)
    /* Which reset ended the last boot, and what flash op was in flight when
     * it happened: paths that write no fault record (watchdogs, brown-out)
     * are otherwise indistinguishable from a yanked cable. One read owns the
     * beacon, so it is cleared here.
     */
    static const char *const causes[] = {
        [POWERON_RESET] = "power-on",           [RTC_SW_SYS_RESET] = "sw-sys",
        [DEEPSLEEP_RESET] = "deep-sleep",       [TG0WDT_SYS_RESET] = "tg0wdt",
        [TG1WDT_SYS_RESET] = "tg1wdt",          [RTCWDT_SYS_RESET] = "rtcwdt",
        [INTRUSION_RESET] = "intrusion",        [TG0WDT_CPU_RESET] = "tg0wdt-cpu",
        [RTC_SW_CPU_RESET] = "sw-cpu",          [RTCWDT_CPU_RESET] = "rtcwdt-cpu",
        [RTCWDT_BROWN_OUT_RESET] = "BROWN-OUT", [RTCWDT_RTC_RESET] = "rtcwdt-rtc",
        [TG1WDT_CPU_RESET] = "tg1wdt-cpu",      [SUPER_WDT_RESET] = "super-wdt",
        [GLITCH_RTC_RESET] = "glitch",          [EFUSE_RESET] = "efuse",
        [USB_UART_CHIP_RESET] = "usb-uart",     [USB_JTAG_CHIP_RESET] = "usb-jtag",
        [POWER_GLITCH_RESET] = "pwr-glitch",
    };
    volatile uint32_t *bcn = (volatile uint32_t *)(uintptr_t)AMP_FLS_BCN_BASE;
    int r0 = (int)rtc_get_reset_reason(0);
    const char *why =
        (r0 >= 0 && (size_t)r0 < ARRAY_SIZE(causes) && causes[r0] != NULL) ? causes[r0] : "unknown";
    uint32_t magic = bcn[AMP_FLS_BCN_COMMIT];

    snprintf(crumb_line[n], sizeof(crumb_line[n]), "rst0=%d %s rst1=%d", r0, why,
             (int)rtc_get_reset_reason(1));
    n++;

    if (magic == AMP_FLS_BCN_MAGIC) {
        snprintf(crumb_line[n], sizeof(crumb_line[n]), "bcn op=%lx addr=%08lx len=%04lx",
                 (unsigned long)bcn[AMP_FLS_BCN_OP], (unsigned long)bcn[AMP_FLS_BCN_ADDRW],
                 (unsigned long)bcn[AMP_FLS_BCN_LEN]);
        n++;
        snprintf(crumb_line[n], sizeof(crumb_line[n]), "bcn acc=%lu tick=%lu",
                 (unsigned long)bcn[AMP_FLS_BCN_ACC], (unsigned long)bcn[AMP_FLS_BCN_TICK]);
        n++;
        bcn[AMP_FLS_BCN_COMMIT] = 0;
    } else {
        snprintf(crumb_line[n], sizeof(crumb_line[n]), "bcn none (%08lx)", (unsigned long)magic);
        n++;
    }

    /* Barrier state survives the warm reset in shm0. r/a/l/s/m = req ack release
     * skip armed: `skip` counts ops that ran with core 1 unparked (either half
     * of the failure mode ends up there), and req/ack/release sitting unequal
     * across a crash says the peer was parked the moment core 0 died. Format is
     * terse because the carrier caps lines (~47 chars).
     */
#if DT_NODE_HAS_STATUS(DT_NODELABEL(amp_barrier), okay)
    volatile const uint32_t *bar =
        (volatile const uint32_t *)(uintptr_t)DT_REG_ADDR(DT_NODELABEL(amp_barrier));
    snprintf(crumb_line[n], sizeof(crumb_line[n]), "bar r%x a%x l%x s%x m%x", (unsigned)bar[0],
             (unsigned)bar[1], (unsigned)bar[2], (unsigned)bar[3], (unsigned)bar[4]);
    n++;
#endif
#endif

    /* Where the decoder's buffers actually are (rpc.c), next to the frame the
     * fault found: the offset between req and data.bytes doubles as the size of
     * the request struct on this thread's stack.
     */
    snprintf(crumb_line[n], sizeof(crumb_line[n]), "dec r%x d%x b%x", (unsigned)zmk_rpc_diag.req,
             (unsigned)zmk_rpc_diag.data, (unsigned)zmk_rpc_diag.buf);
    n++;
    snprintf(crumb_line[n], sizeof(crumb_line[n]), "dec c%x w%x", (unsigned)zmk_rpc_diag.count,
             (unsigned)zmk_rpc_diag.written);
    n++;
    snprintf(crumb_line[n], sizeof(crumb_line[n]), "upl d%x l%x q%x",
             (unsigned)zmk_rpc_diag.upl_data, (unsigned)zmk_rpc_diag.upl_len,
             (unsigned)zmk_rpc_diag.upl_seq);
    n++;
    if (((volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE)->cell[AMP_BENCH_RCB_MAGIC] ==
        AMP_RCB_LATCH) {
        volatile struct amp_bench *b = (volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;

        snprintf(crumb_line[n], sizeof(crumb_line[n]), "rcb e%x c%x mx%x by%x",
                 (unsigned)b->cell[AMP_BENCH_RCB_ENTRY], (unsigned)b->cell[AMP_BENCH_RCB_CALLS],
                 (unsigned)b->cell[AMP_BENCH_RCB_MAXCNT], (unsigned)b->cell[AMP_BENCH_RCB_TOTAL]);
        n++;

        /* Last four read_cb (buf, count) pairs, newest first: which buffer the
         * payload was being written into when the boot died.
         */
        {
            uint32_t last = b->cell[AMP_BENCH_RCB_ENTRY] - 1U;

            snprintf(crumb_line[n], sizeof(crumb_line[n]), "hr b%x %x %x %x",
                     (unsigned)b->cell[AMP_BENCH_RCB_HBUF + (last & 3U)],
                     (unsigned)b->cell[AMP_BENCH_RCB_HBUF + ((last - 1U) & 3U)],
                     (unsigned)b->cell[AMP_BENCH_RCB_HBUF + ((last - 2U) & 3U)],
                     (unsigned)b->cell[AMP_BENCH_RCB_HBUF + ((last - 3U) & 3U)]);
            n++;
            snprintf(crumb_line[n], sizeof(crumb_line[n]), "hr c%x %x %x %x",
                     (unsigned)b->cell[AMP_BENCH_RCB_HCNT + (last & 3U)],
                     (unsigned)b->cell[AMP_BENCH_RCB_HCNT + ((last - 1U) & 3U)],
                     (unsigned)b->cell[AMP_BENCH_RCB_HCNT + ((last - 2U) & 3U)],
                     (unsigned)b->cell[AMP_BENCH_RCB_HCNT + ((last - 3U) & 3U)]);
            n++;
            snprintf(crumb_line[n], sizeof(crumb_line[n]), "rcs cb%x st%x",
                     (unsigned)b->cell[AMP_BENCH_RCB_CB], (unsigned)b->cell[AMP_BENCH_RCB_ST]);
            n++;
        }
        snprintf(crumb_line[n], sizeof(crumb_line[n]), "upl d%x l%x a%x p%x",
                 (unsigned)b->cell[AMP_BENCH_UPL_BASE], (unsigned)b->cell[AMP_BENCH_UPL_BASE + 1],
                 (unsigned)b->cell[AMP_BENCH_UPL_BASE + 2],
                 (unsigned)b->cell[AMP_BENCH_UPL_BASE + 3]);
        n++;
        snprintf(crumb_line[n], sizeof(crumb_line[n]), "upl s%x v%x",
                 (unsigned)b->cell[AMP_BENCH_UPL_BASE + 4],
                 (unsigned)b->cell[AMP_BENCH_UPL_BASE + 5]);
        n++;
    }

    /* Stall-sentinel map: the upload/transport counters, then one word per
     * upload mover — thread_state<<24 | prio(byte)<<16 | name's first letters.
     */
    {
        volatile const struct amp_bench *b =
            (volatile const struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;

        if (b->cell[AMP_BENCH_PSCAN_MAGIC] == AMP_STALL_LATCH) {
            snprintf(crumb_line[n], sizeof(crumb_line[n]), "sta up%x st%x acc%x wr%x stg%x sp%x",
                     (unsigned)b->cell[AMP_BENCH_PSCAN_ANCHOR],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_RUNS],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_RUN0],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_RUN0 + 1U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_RUN0 + 2U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_RUN0 + 3U]);
            n++;

            snprintf(crumb_line[n], sizeof(crumb_line[n]), "stb rx%x tx%x fb%x fr%x to%x tk%x m%x",
                     (unsigned)b->cell[AMP_BENCH_PSCAN_RUN0 + 4U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_RUN0 + 5U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_RUN0 + 6U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_RUN0 + 7U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_RUN0 + 8U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_WIN],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 1U]);
            n++;

            for (unsigned int i = 0; i < 6U && n < ARRAY_SIZE(crumb_line); i++) {
                snprintf(crumb_line[n], sizeof(crumb_line[n]), "sth %u %x", i,
                         (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 2U + i]);
                n++;
            }

            snprintf(crumb_line[n], sizeof(crumb_line[n]), "stc cache%x head%x rx%x ok%x",
                     (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 8U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 9U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 10U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 11U]);
            n++;

            {
                unsigned fl = b->cell[AMP_BENCH_PSCAN_WIN + 13U];

                snprintf(crumb_line[n], sizeof(crumb_line[n]), "std rq%u in%u c%u h%u",
                         (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 12U], fl & 1U,
                         (fl >> 1U) & 1U, (fl >> 2U) & 1U);
                n++;
            }

            snprintf(crumb_line[n], sizeof(crumb_line[n]), "stf cur%x ptr%x tot%u q%u",
                     (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 14U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 15U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 16U],
                     (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + 17U]);
            n++;

            snprintf(crumb_line[n], sizeof(crumb_line[n]),
                     "stw beat%u st%u len%u frm%u",
                     (unsigned)(b->cell[AMP_BENCH_PSCAN_WIN + 18U] >> 8),
                     (unsigned)(b->cell[AMP_BENCH_PSCAN_WIN + 18U] & 0xffU),
                     (unsigned)(b->cell[AMP_BENCH_PSCAN_WIN + 19U] & 0xffffU),
                     (unsigned)(b->cell[AMP_BENCH_PSCAN_WIN + 19U] >> 16));
            n++;
        }
    }

    /* Payload mirrors at the fault, published by the fatal hook: the chunk it
     * searched, and each copy it found as (dst, src, len, dst-src). A run whose
     * delta is no function's copy is the one to explain; `k0` is the chunk
     * itself, intact, at its request-struct address.
     */
    {
        volatile const struct amp_bench *b =
            (volatile const struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;

        if (b->cell[AMP_BENCH_PSCAN_MAGIC] == AMP_PSCAN_LATCH) {
            unsigned int runs = b->cell[AMP_BENCH_PSCAN_RUNS];

            snprintf(crumb_line[n], sizeof(crumb_line[n]), "ps a%x n%x buf%x c%x wp%x",
                     (unsigned)b->cell[AMP_BENCH_PSCAN_ANCHOR], runs,
                     (unsigned)b->cell[AMP_BENCH_PSCAN_BUF], (unsigned)b->cell[AMP_BENCH_PSCAN_CNT],
                     (unsigned)b->cell[AMP_BENCH_WP_TEST]);
            n++;

            for (unsigned int r = 0;
                 r < runs && r < AMP_BENCH_PSCAN_MAX && n < ARRAY_SIZE(crumb_line); r++) {
                uint32_t dst = b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * r];
                uint32_t src = b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * r + 1U];

                snprintf(crumb_line[n], sizeof(crumb_line[n]), "ps%u d%x s%x l%x k%x", r,
                         (unsigned)dst, (unsigned)src,
                         (unsigned)b->cell[AMP_BENCH_PSCAN_RUN0 + 3U * r + 2U],
                         (unsigned)(dst - src));
                n++;
            }

            /* Raw words under the faulting SP, then the frame above it (frN):
             * together they map one poison run, and the host correlates them
             * against the uploaded file.
             */
            for (unsigned int w = 0; w < AMP_BENCH_PSCAN_WIN_N && n < ARRAY_SIZE(crumb_line);
                 w += 4) {
                snprintf(crumb_line[n], sizeof(crumb_line[n]), "pw%x %08x %08x %08x %08x", w / 4U,
                         (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + w],
                         (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + w + 1U],
                         (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + w + 2U],
                         (unsigned)b->cell[AMP_BENCH_PSCAN_WIN + w + 3U]);
                n++;
            }
        }
    }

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
        snprintf(crumb_line[n], sizeof(crumb_line[n]), "c%lu thr %08lx stk %08lx+%04lx",
                 (unsigned long)fatal.core, (unsigned long)fatal.thread,
                 (unsigned long)fatal.stk_start, (unsigned long)fatal.stk_size);
        n++;

        snprintf(crumb_line[n], sizeof(crumb_line[n]), "c%lu sp0 %08lx fsp %08lx op %lu free %04lx",
                 (unsigned long)fatal.core, (unsigned long)fatal.live_sp,
                 (unsigned long)fatal.fault_sp, (unsigned long)fatal.in_op,
                 (unsigned long)fatal.stk_free);
        n++;

        /* The interrupted frame as memory held it (crumb_shm.h: why slots beat
         * registers). deadbe0n = the word was outside internal SRAM.
         */
        for (unsigned int i = 0; i < ARRAY_SIZE(fatal.frame) && n < ARRAY_SIZE(crumb_line);
             i += 4) {
            snprintf(crumb_line[n], sizeof(crumb_line[n]), "fr%u %08lx %08lx %08lx %08lx", i / 4U,
                     (unsigned long)fatal.frame[i],
                     i + 1 < ARRAY_SIZE(fatal.frame) ? (unsigned long)fatal.frame[i + 1] : 0UL,
                     i + 2 < ARRAY_SIZE(fatal.frame) ? (unsigned long)fatal.frame[i + 2] : 0UL,
                     i + 3 < ARRAY_SIZE(fatal.frame) ? (unsigned long)fatal.frame[i + 3] : 0UL);
            n++;
        }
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

    /* The watchpoint hunt's own state, on every drain whether or not a fault is
     * pending: 0/0 = not armed this shm era, 10 = armed with the test pending,
     * 20 = the trap was taken and answered, A5 = proven end to end, 5757 = the
     * test store ran through untrapped. The second word is DBREAKC0 as written.
     */
    if (n < ARRAY_SIZE(crumb_line)) {
        snprintf(crumb_line[n], sizeof(crumb_line[n]), "wp %lx/%lx",
                 (unsigned long)bench->cell[AMP_BENCH_WP_TEST],
                 (unsigned long)bench->cell[AMP_BENCH_WP_CTL]);
        n++;
    }

    /* Every shm reader has run: consume the fault record's magic and both
     * crash slots, so a record is reportable exactly once — a stale valid
     * slot makes the next fatal hook take its early exit and the crash after
     * this drain would leave no evidence at all.
     */
    ((volatile struct amp_fatal *)(uintptr_t)AMP_FATAL_BASE)->magic = 0U;
    for (unsigned int core = 0; core < 2; core++) {
        ((volatile struct amp_crumb *)(uintptr_t)(AMP_CRUMB_BASE + core * AMP_CRUMB_SLOT_SIZE))
            ->magic = 0U;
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
 * report arrives even though the carrier is ~47 characters (nanopb caps the error
 * string; joined reports beyond it are silently truncated on the wire). The harness
 * drain serializes its handle (never leaves a timed-out read behind), which used to
 * interleave responses and mangle lines. Deliberately lazy (first call, not boot):
 * core 1's record can be relayed here after this core has already started answering
 * RPCs. Drained once per boot, then NULL: only a boot's first upload walk can see
 * refusals. An open-but-stuck session answers through upl_line() instead of the
 * plain session-open refusal.
 */
/* Snapshot of the ghost run's landing zone (hid.c's 32 B .bss object at
 * 0x3fcb58c0, pinned to this bench build — same pinning as WP0/1), taken
 * before the first upload round: boot-loaded artifact vs live writer.
 */
#if IS_ENABLED(CONFIG_ZMK_ASSET_BENCH_DBREAK)
static char wp_pre_note[8];
void wp_pre_snapshot(void);
#endif

const char *zmk_asset_bench_crumb(void) {
#if IS_ENABLED(CONFIG_ZMK_ASSET_BENCH_DBREAK)
    if (wp_pre_note[0] == 0) {
        wp_pre_snapshot();
    }
#endif
    if (!crumb_scanned) {
        crumb_scanned = true;
        crumb_line_count = crumb_scan();
    }

    if (crumb_line_next >= crumb_line_count) {
        const char *busy = upl_line();

        if (busy != NULL) {
            return busy;
        }

        /* Idle and drained: report the watchpoint hunt's state exactly once per
         * change, so the deferred self-test lands in some refusal but idle
         * uploadBegins stay accepted.
         */
#if IS_ENABLED(CONFIG_ZMK_ASSET_BENCH_DBREAK)
        static char wp_line[48];
        static uint32_t wp_reported = 0xDEADFFFFU;
        const volatile struct amp_bench *bench =
            (const volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;
        uint32_t now = bench->cell[AMP_BENCH_WP_TEST];

        if (now != wp_reported) {
            wp_reported = now;
            snprintf(wp_line, sizeof(wp_line), "wp %lx/%lx %s", (unsigned long)now,
                     (unsigned long)bench->cell[AMP_BENCH_WP_CTL], wp_pre_note);
            return wp_line;
        }
#endif
        return NULL;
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

#if IS_ENABLED(CONFIG_ZMK_ASSET_BENCH_DBREAK)
#include <xtensa/config/core-isa.h>
#include <xtensa_breadcrumb.h>

/* c10 ev58: the fatal frame always carries the same poisoned a4/a5 (0x400570f3/
 * 0x400570e8 — the ROM half of the map: boot-era leftovers read back through an
 * unwritten window-spill slot), and the mirror scan keeps finding the live chunk
 * twice: at resp_pool+0x16 and at 0x3fcb5890 (req_pool - 0x4000 + 0x1AA — a
 * one-STAGING_SIZE pointer wrap into kernel statics). Those two windows are now
 * the watchpoints: whichever store touches either faults with the copier's own
 * epc in the fatal record.
 */
#define WP0_TARGET 0x3fcb58c0U /* 64 B line holding the run start (resp_pool+0x16 - 0x3E56) */
#define WP1_TARGET 0x3fcb60c0U /* 64 B line holding the run end (8c0+808-1) */
#define WP_WINDOW_BITS 6       /* 64 B: the unit's maximum region (soc_caps.h) */
#define WP_CTL (0x80000000U /* trap stores */ | ((0x3FU << WP_WINDOW_BITS) & 0x3FU) /* span */)

static uintptr_t wp0_addr;
static uintptr_t wp1_addr;

void wp_pre_snapshot(void) {
    const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)0x3fcb58c0U;
    int nonempty = 0;

    for (int i = 0; i < 32; i++) {
        if (p[i] != 0U) {
            nonempty = 1;
            break;
        }
    }

    snprintf(wp_pre_note, sizeof(wp_pre_note), "z%d%02x", nonempty, p[0]);
}

static uintptr_t bench_wp_arm(void) {
    volatile struct amp_bench *b = (volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;
    uint32_t intenable, readback;

    wp0_addr = WP0_TARGET;
    wp1_addr = WP1_TARGET;

    /* Encoding per hal/espressif xt_utils.h: bit31 = store, bit30 = load,
     * bits[5:0] = the region mask; the window is power-of-two and aligned.
     */
    __asm__ volatile("wsr %0, dbreaka0\n\twsr %1, dbreakc0\n\tdsync\n" ::"r"((uint32_t)wp0_addr),
                     "r"((uint32_t)WP_CTL)
                     : "memory");
    __asm__ volatile("wsr %0, dbreaka1\n\twsr %1, dbreakc1\n\tdsync\n" ::"r"((uint32_t)wp1_addr),
                     "r"((uint32_t)WP_CTL)
                     : "memory");
    __asm__ volatile("rsr %0, intenable" : "=r"(intenable));
    intenable |= 1U << XCHAL_DEBUGLEVEL;
    __asm__ volatile("wsr %0, intenable\n\tdsync\n" ::"r"(intenable) : "memory");

    /* Publish proof the CSRs actually took the write, not just that we wrote. */
    __asm__ volatile("rsr %0, dbreakc0" : "=r"(readback));
    b->cell[AMP_BENCH_WP_CTL] = readback;

    return wp0_addr;
}

void *xtensa_int6_c(void *);

/* A debug watchpoint takes the level-6 vector; this handler is what should be
 * there, see bench_dbg6_install.
 */
static void *bench_dbg6_c(void *interrupted_stack) {
    volatile struct amp_bench *b = (volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;

    if (b->cell[AMP_BENCH_WP_TEST] == 0x10U) {
        b->cell[AMP_BENCH_WP_TEST] = 0x20U;

        /* Disarm so the RETI'd store completes this time: the boot survives and
         * carries the proof — the hunt re-arms right after.
         */
        uint32_t off = 0U;

        __asm__ volatile("wsr %0, dbreakc0\n\twsr %0, dbreakc1\n\tdsync\n" ::"r"(off) : "memory");

        return interrupted_stack;
    }

    const _xtensa_irq_bsa_t *bsa = (const void *)(uintptr_t) * (int **)interrupted_stack;

    xtensa_fatal_breadcrumb(bsa, 27); /* EXCCAUSE 27 is unassigned: our watchpoint tag */
    k_panic();

    return interrupted_stack;
}

/* The slot is l32r'd through the D-cache — the cache the patching store goes
 * through too — so a fetch takes the old or the new handler whole. Swapping
 * VECBASE onto a copied table (even IRAM, even with matching CSR readback)
 * wedges this core within seconds of boot: the copy is published, the copy is
 * complete, and exceptions taken from it die — do not retry the swap.
 */
static int bench_dbg6_install(void) {
    uint32_t vecbase;
    volatile uint32_t *words;
    int patched = 0;

    __asm__ volatile("rsr %0, vecbase" : "=r"(vecbase));
    words = (volatile uint32_t *)(uintptr_t)(vecbase & ~0x3FFU);

    for (unsigned int i = 0; i < 1024U / sizeof(words[0]); i++) {
        if (words[i] == (uint32_t)(uintptr_t)xtensa_int6_c) {
            words[i] = (uint32_t)(uintptr_t)bench_dbg6_c;
            patched++;
        }
    }

    __asm__ volatile("memw\n" ::: "memory");

    return patched;
}

/* Arming waits for a work seconds past boot, never init: the BSS zeroer stores
 * through both watch windows on every boot, and a trap taken before the RPC core is
 * up answers no host at all. From the work the sequence is install-first, so even a
 * stray immediate trap reaches dbg6, and if anything still wedges the core the host
 * has already drained the pre-armed state.
 */
static struct k_work_delayable wp_test_work;

static void wp_test_fn(struct k_work *work) {
    volatile struct amp_bench *b = (volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;
    int patched;

    ARG_UNUSED(work);

    patched = bench_dbg6_install();

    if (patched != 1) {
        b->cell[AMP_BENCH_WP_TEST] = 0x0505U; /* vector literal not found: not armed */
        return;
    }

    bench_wp_arm();

    b->cell[AMP_BENCH_WP_TEST] = 0x10U;

    /* Chain working, this store traps: dbg6 answers 0x20 and the boot lives. */
    *(volatile uint8_t *)(wp0_addr + 8U) = 0U;

    if (b->cell[AMP_BENCH_WP_TEST] == 0x20U) {
        bench_wp_arm(); /* dbg6 disarmed the traps for the retry: put them back */
        b->cell[AMP_BENCH_WP_TEST] = AMP_BENCH_WP_TESTED;
    } else {
        b->cell[AMP_BENCH_WP_TEST] = 0x5757U; /* "WW": store ran through untrapped */
        LOG_WRN("watchpoint self-test did not fault");
    }
}

static int bench_wp_setup(void) {
    volatile struct amp_bench *b = (volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;

    if (b->cell[AMP_BENCH_WP_TEST] == 0U) {
        k_work_init_delayable(&wp_test_work, wp_test_fn);
        k_work_schedule(&wp_test_work, K_SECONDS(8));
    } else if (b->cell[AMP_BENCH_WP_TEST] != 0x0505U) {
        /* A warm reboot's second boot: the hunt already proved itself, re-arm
         * silently — the BSS zeroer ran long before this init.
         */
        if (bench_dbg6_install() == 1) {
            bench_wp_arm();
        }
    }

    return 0;
}

SYS_INIT(bench_wp_setup, APPLICATION, 92);
#endif
#endif /* core 0 only */
#endif

#if IS_ENABLED(CONFIG_ZMK_ASSET_BENCH_STALLWDT)
/* An upload stops in one of a few places — bytes stop arriving, the decoder
 * stops consuming, the uploader stops writing — and from the wire every one
 * looks identical, because the wire is what stopped. Which participant is
 * PENDING and which is RUNNING says where; the panic forces the one reset
 * that keeps shm, so a fresh boot's RPC can carry the answer back.
 */
static struct k_timer stall_timer;
static uint32_t stall_seen_accepted;
static uint32_t stall_seen_frames;
static uint32_t stall_stuck_ticks;

static const char *const stall_names[] = {
    "studio_rpc_thread", "uart_transport_read_thread", "asset_upload", "usbd", "sysworkq", "idle"};
static uint32_t stall_words[ARRAY_SIZE(stall_names)];
static uint32_t stall_found;
static unsigned stall_total;
static unsigned stall_queued;
static struct k_thread *stall_rpc_obj;

static void stall_probe(const struct k_thread *thread, void *user_data) {
    const char *name = k_thread_name_get((k_tid_t)thread);

    stall_total++;
    if ((thread->base.thread_state & _THREAD_QUEUED) != 0U) {
        stall_queued++;
    }

    if (name == NULL) {
        return;
    }

    for (unsigned int i = 0; i < ARRAY_SIZE(stall_names); i++) {
        if (strcmp(name, stall_names[i]) == 0) {
            if (i == 0U) {
                stall_rpc_obj = (struct k_thread *)thread;
            }
            /* thread_state byte, the signed priority as stored, then the
             * name's first two letters for a self-check: one cell per mover. */
            stall_words[i] = ((uint32_t)thread->base.thread_state << 24) |
                             ((uint32_t)(uint8_t)thread->base.prio << 16) |
                             ((uint32_t)(uint8_t)name[0] << 8) | (uint8_t)name[1];
            stall_found |= BIT(i);
            return;
        }
    }
}

static void stall_timer_fn(struct k_timer *timer) {
    uint32_t state, accepted, wrote, staged, space;
    int flush_busy;

    zmk_asset_upload_bench_state(&state, &accepted, &wrote, &staged, &space, &flush_busy);

    volatile struct amp_bench *bench = (volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;
    uint32_t frames = bench->cell[AMP_BENCH_RCB_ENTRY];

    /* Moving, closed, or ending (a commit legitimately freezes the counters):
     * not a stall, reset the clock. */
    if (accepted != stall_seen_accepted || frames != stall_seen_frames || (state & 3U) != 1U) {
        stall_seen_accepted = accepted;
        stall_seen_frames = frames;
        stall_stuck_ticks = 0;
        return;
    }

    if (++stall_stuck_ticks < 8) {
        return;
    }

    stall_found = 0;
    stall_total = 0;
    stall_queued = 0;
    memset(stall_words, 0, sizeof(stall_words));
    k_thread_foreach(stall_probe, NULL);

    /* The payload-mirror cell block, claimed as the stall map (the fatal
     * hook's scan skips while this magic is up). */
    bench->cell[AMP_BENCH_PSCAN_MAGIC] = AMP_STALL_LATCH;
    bench->cell[AMP_BENCH_PSCAN_ANCHOR] = (uint32_t)k_uptime_get_32();
    bench->cell[AMP_BENCH_PSCAN_RUNS] = state;
    bench->cell[AMP_BENCH_PSCAN_RUN0] = accepted;
    bench->cell[AMP_BENCH_PSCAN_RUN0 + 1U] = wrote;
    bench->cell[AMP_BENCH_PSCAN_RUN0 + 2U] = staged;
    bench->cell[AMP_BENCH_PSCAN_RUN0 + 3U] = space;
    bench->cell[AMP_BENCH_PSCAN_RUN0 + 4U] = ring_buf_size_get(zmk_rpc_get_rx_buf());
    bench->cell[AMP_BENCH_PSCAN_RUN0 + 5U] = ring_buf_size_get(zmk_rpc_get_tx_buf());
    bench->cell[AMP_BENCH_PSCAN_RUN0 + 6U] = (uint32_t)(flush_busy != 0);
    bench->cell[AMP_BENCH_PSCAN_RUN0 + 7U] = frames;
    bench->cell[AMP_BENCH_PSCAN_RUN0 + 8U] = bench->cell[AMP_BENCH_RCB_TOTAL];
    bench->cell[AMP_BENCH_PSCAN_WIN] = stall_stuck_ticks;
    bench->cell[AMP_BENCH_PSCAN_WIN + 1U] = stall_found;

    for (unsigned int i = 0; i < ARRAY_SIZE(stall_words); i++) {
        bench->cell[AMP_BENCH_PSCAN_WIN + 2U + i] = stall_words[i];
    }

    /* A stuck response in the TX ring with nothing running means the transfer
     * never made it out: the transport counters say which hand dropped it
     * (producer kicked? callback entered? fill refused?), and the IN-EP
     * registers say whether the controller ever held it.
     */
    extern volatile uint32_t zmk_rpc_wit_rxbytes;
    extern volatile uint32_t zmk_rpc_wit_frames_ok;

    bench->cell[AMP_BENCH_PSCAN_WIN + 10U] = zmk_rpc_wit_rxbytes;
    bench->cell[AMP_BENCH_PSCAN_WIN + 11U] = zmk_rpc_wit_frames_ok;

    /* The scheduler's own view of the wedged thread. cache is who the next
     * swap runs; head is the real ready-queue front. flags: bit0 the RPC
     * thread is genuinely linked in the runq, bit1 cache==rpc, bit2 head==rpc.
     * head==rpc but cache!=rpc => a stale cache skipped the swap; rpc linked
     * but neither => the reschedule that should have picked it never fired;
     * rpc not linked despite the QUEUED bit => the enqueue is inconsistent. */
    sys_dlist_t *const runq = &_kernel.ready_q.runq;
    struct k_thread *const cache = _kernel.ready_q.cache;
    struct k_thread *head = NULL;
    sys_dnode_t *n = runq->head;
    unsigned runq_len = 0;
    unsigned flags = 0;

    while (n != (sys_dnode_t *)runq && runq_len < 64U) {
        struct k_thread *t = CONTAINER_OF(n, struct k_thread, base.qnode_dlist);

        runq_len++;
        if (t == stall_rpc_obj) {
            flags |= BIT(0);
        }
        if (head == NULL) {
            head = t;
        }
        n = n->next;
    }

    if (cache == stall_rpc_obj) {
        flags |= BIT(1);
    }
    if (head == stall_rpc_obj) {
        flags |= BIT(2);
    }

    bench->cell[AMP_BENCH_PSCAN_WIN + 8U] = (uint32_t)(uintptr_t)cache;
    bench->cell[AMP_BENCH_PSCAN_WIN + 9U] = (uint32_t)(uintptr_t)head;
    bench->cell[AMP_BENCH_PSCAN_WIN + 12U] = runq_len;
    bench->cell[AMP_BENCH_PSCAN_WIN + 13U] = flags;

    /* The 6-name probe above has a blind spot: threads it does not name (the
     * LED workers, the ui_link log relay, ESP-IDF tasks) are invisible, and a
     * preempted spinner reads state 0 — indistinguishable from idle. Capture
     * who the timer ISR actually interrupted, and how many threads sit in a run
     * queue, to tell a hidden starver from a scheduler that will not dispatch a
     * thread it has already marked queued. */
    const struct k_thread *const cur = k_current_get();
    const char *const cur_name = k_thread_name_get((k_tid_t)cur);
    uint32_t cur_word = ((uint32_t)cur->base.thread_state << 24) |
                        ((uint32_t)(uint8_t)cur->base.prio << 16);

    if (cur_name != NULL) {
        cur_word |= ((uint32_t)(uint8_t)cur_name[0] << 8) | (uint8_t)cur_name[1];
    }

    bench->cell[AMP_BENCH_PSCAN_WIN + 14U] = cur_word;
    bench->cell[AMP_BENCH_PSCAN_WIN + 15U] = (uint32_t)(uintptr_t)cur;
    bench->cell[AMP_BENCH_PSCAN_WIN + 16U] = stall_total;
    bench->cell[AMP_BENCH_PSCAN_WIN + 17U] = stall_queued;

    /* Where the RPC thread itself is: a frozen beat with a stage says it is
     * stuck inside that phase; an advancing beat says it is spinning. */
    extern volatile uint32_t zmk_rpc_wit_beat;
    extern volatile uint32_t zmk_rpc_wit_stage;
    extern volatile uint32_t zmk_rpc_wit_len;
    extern volatile uint32_t zmk_rpc_wit_framing;

    bench->cell[AMP_BENCH_PSCAN_WIN + 18U] =
        (zmk_rpc_wit_beat << 8) | (zmk_rpc_wit_stage & 0xffU);
    bench->cell[AMP_BENCH_PSCAN_WIN + 19U] =
        (zmk_rpc_wit_framing << 16) | (zmk_rpc_wit_len & 0xffffU);

    k_panic();
}

static int stall_watch_setup(void) {
    k_timer_init(&stall_timer, stall_timer_fn, NULL);
    k_timer_start(&stall_timer, K_MSEC(1000), K_MSEC(1000));
    return 0;
}

SYS_INIT(stall_watch_setup, APPLICATION, 93);
#endif /* CONFIG_ZMK_ASSET_BENCH_STALLWDT */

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
