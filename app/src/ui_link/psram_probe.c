/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * a19 P0.5 bench probe: can the UI core (APPCPU) *own* PSRAM?
 *
 * Stage 2 puts LVGL's heap and two full-resolution draw buffers in PSRAM, on
 * core 1. Internal RAM cannot hold them (the whole core-1 pool is 72K), so
 * every stage-2 design question reduces to this one. Three things have to be
 * true, and each is a separate measurement:
 *
 *   M1 translation — core 1 can read AND write the PSRAM window that core 0's
 *      image mapped (measured: 0 mismatches over 256 KB), which is also the
 *      evidence that the two cores share one MMU table on this part.
 *   M2 cache discipline — does core 1's cache serve a stale line after core 0
 *      changed it? A framebuffer is written by one core and read by the other,
 *      so a probe that never warms the line proves nothing: an uncached line
 *      reads through either way. (Warm it, then read with the wrong flags, and
 *      nothing is proven either: M2C rejects ESP_CACHE_MSYNC_FLAG_UNALIGNED
 *      outright and returns ESP_ERR_INVALID_ARG, so a msync that "ran" may have
 *      done nothing. Measured on this part: line size is 16 B, and no stale
 *      read appeared — so keep the sync, it is cheap, and do not assume it is
 *      unnecessary because it looked unnecessary once.)
 *   M3 lifetime — a core-0 flash op takes the MSPI bus and this core's cache
 *      down while core 1 is parked. A dirty PSRAM line that does not survive
 *      that window cannot hold a frame.
 *   M4 worth — the rate a renderer can actually get here, in KB/ms, since
 *      "reachable" and "usable for a 150 KB draw buffer per frame" are not the
 *      same claim.
 *
 * M5 and M6 (host side, `ui_psram m` / `w` / `c`) answer a different question
 * and it belongs here because the slice doubles as their scratch buffer: can a
 * flash READ be served from the memory-mapped window instead of the cache-off
 * path? That is [`c06`](../../../../../backlogs/c06-settings-load-flash-storm.md):
 * every read currently takes the caches down, which is the whole boot storm. The
 * lookup is `spi_flash_phys2cache()`, which only *queries* the MMU table (NULL
 * when unmapped) so probing it cannot evict the peer core's mappings — see G1.
 * M6 then asks what a mapping actually costs and whether it can be trusted:
 * `w` compares a window load against `flash_read()` on the settings partition,
 * `c` checks the window stays coherent across an erase and a write (on the
 * coredump partition, the one range this probe may destroy).
 *
 * M3 goes through a real settings save, not a synthetic read: the op has to run
 * through the flash barrier, because the parking is the thing under test.
 *
 * Layout: PROCPU links one slice straight into PSRAM (`.ext_ram.bss`) and
 * publishes its VA in shm0 (uncached internal SRAM). Words are partitioned
 * between the two cores' ownership so neither can corrupt the other's evidence.
 *
 * A core-1 fault here kills only the UI image (fatal relay + client watchdog
 * bounce), and the breadcrumb records where (`crash`), so the host core keeps
 * its console throughout.
 *
 * Bench flow (`ui_psram` on the host shell; `psram:` lines come from core 1):
 *   boot      -> map test, then core 1 stamps its own region in PSRAM
 *   ui_psram  -> verdict on every stage measured so far
 *   ui_psram p -> poison a core-1-owned word; shows the stale-vs-fresh read
 *   ui_psram b -> time write / write-back / read over the whole slice
 *   ui_psram f -> full M3 run: stamp dirty, real settings save, verify after
 *   ui_psram m -> which flash ranges the MMU already maps (query only)
 *   ui_psram w -> settings window vs flash_read: content, then cost of each
 *   ui_psram c -> window coherence across erase/write (erases coredump only)
 *   ui_psram n -> 300 saves, enough to force NVS compaction
 * The read back through the window is the shell's own: `settings read <key>`,
 * `settings list`.
 */

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/shell/shell.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/logging/log.h>
#include <string.h>

#include <esp_attr.h>
#include <esp_cache.h>
#include <esp_mmu_map.h>
#include <esp_rom_sys.h>
#include <spi_flash_mmap.h>

#include <zephyr/settings/settings.h>

#include "protocol.h"
#include "transport.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* 256 KB: two 150 KB draw buffers' worth, so the bandwidth and survival numbers
 * are measured at the size stage 2 actually uses, not a convenient fraction.
 */
#define PROBE_LEN 262144 /* bytes; cache-line multiple, MMU-page friendly   */
#define PROBE_WORDS (PROBE_LEN / 4)

/* Word ownership. The marker and heartbeat live inside the slice so the
 * cross-core exchange happens through PSRAM itself, not only through shm0.
 */
#define W_MARKER 5
#define W_TICK 6
#define W_POISON 100
#define DIRTY_FIRST 4096
#define DIRTY_WORDS 512
#define DIRTY_BYTES (DIRTY_WORDS * 4)
#define CACHE_LINE 32

/* The key both the M3 flash op and the read-back/churn tests write, so the
 * round trip goes through the same NVS item every time.
 */
#define PROBE_SETTINGS_KEY "zmk/ui_psram_probe"

struct psram_probe_shm {
    volatile uint32_t magic;
    uint32_t va;
    uint32_t len;
    volatile uint32_t seq_core0;   /* PROCPU marker written (see W_MARKER)   */
    volatile uint32_t marker;      /* PROCPU marker value                    */
    volatile int32_t result_core1; /* 0 pending, +1 map ok, else -mismatches */
    volatile uint32_t ticks_core1; /* core-1 heartbeat                       */
    /* M2: was a stale read observed, and did invalidating fix it?            */
    volatile uint32_t poison_pre;    /* PROCPU: fill core 1's line, then poison */
    volatile uint32_t poison_pre1;   /* APPCPU: line is now cached here         */
    volatile uint32_t poison_req;    /* PROCPU: poison stamped, bump           */
    volatile uint32_t poison_val;    /* PROCPU: value written                  */
    volatile uint32_t poison_stale;  /* APPCPU: read with no invalidate       */
    volatile uint32_t poison_cached; /* APPCPU: what it had cached beforehand */
    volatile uint32_t poison_fresh;  /* APPCPU: read after aligned M2C        */
    /* M3: a dirty core-1 line across a real PROCPU flash op                  */
    volatile uint32_t dirty_req;       /* PROCPU: please stamp a dirty line      */
    volatile uint32_t dirty_stamp;     /* both: the sequence being tested        */
    volatile uint32_t dirty_seq1;      /* APPCPU: stamped (still dirty)          */
    volatile uint32_t flash_req;       /* PROCPU: flash op done, write it back   */
    volatile uint32_t flash_seq1;      /* APPCPU: written back                   */
    volatile uint32_t dirty_core1_bad; /* APPCPU mismatches vs its own cache */
    volatile uint32_t dirty_core0_bad; /* PROCPU mismatches vs PSRAM         */
    volatile uint32_t park_ms_max;     /* APPCPU: worst single flash park, ms    */
    volatile uint32_t stage;           /* how far core 1 got before any silence  */
    /* M4: what PSRAM is actually worth to a renderer on this core            */
    volatile uint32_t bw_req;     /* PROCPU: please time the slice          */
    volatile uint32_t bw_w_us;    /* APPCPU: volatile stores into PROBE_LEN */
    volatile uint32_t bw_sync_us; /* APPCPU: write-back of the same         */
    volatile uint32_t bw_r_us;    /* APPCPU: read-sum over the same         */
};

/* Its own node in shm0 (tab1a-amp.overlay), so this instrument cannot grow into
 * the barrier block the way it did when the two shared one slot.
 */
#define PROBE_MAGIC 0x51a5905au
#define PROBE_NODE DT_NODELABEL(amp_probe)
#define PROBE_SHM ((struct psram_probe_shm *)DT_REG_ADDR(PROBE_NODE))

_Static_assert(sizeof(struct psram_probe_shm) <= 0x80, "probe block overruns its shm0 slot");

static inline void memw(void) { __asm__ volatile("memw" ::: "memory"); }

/* Per-core cycle counter (240 MHz on this SoC): usable from a work item and
 * free of any call into flash-mapped code.
 */
static inline uint32_t probe_ticks(void) {
    uint32_t v;

    __asm__ volatile("rsr.ccount %0" : "=r"(v));
    return v;
}

/* Only ever called on a 32-byte-aligned address with a multiple of 32 bytes:
 * M2C (invalidate) has no unaligned form, and using the aligned form for both
 * directions keeps one rule instead of two.
 */
static int to_mem(void *p, size_t n) { return esp_cache_msync(p, n, ESP_CACHE_MSYNC_FLAG_DIR_C2M); }

static int to_cache(void *p, size_t n) {
    return esp_cache_msync(p, n, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
}

static inline bool is_protocol_word(uint32_t i) {
    return i == W_MARKER || i == W_TICK || i == W_POISON ||
           (i >= DIRTY_FIRST && i < DIRTY_FIRST + DIRTY_WORDS);
}

static inline uint32_t pattern_word(uint32_t i) { return 0x5a5a0000u ^ i; }

/* Sequence-stamped so a reader can tell which round it is looking at: a
 * pattern that matches an older round would look like a pass.
 */
static inline uint32_t dirty_word(uint32_t i, uint32_t seq) {
    return 0xd1ab0000u ^ i ^ (seq * 0x9e3779b9u);
}

/* Verifies [first, first+n) against `expect`; returns the mismatch count. */
static uint32_t verify(volatile uint32_t *w, uint32_t first, uint32_t n, uint32_t seq) {
    uint32_t bad = 0;

    for (uint32_t i = first; i < first + n; i++) {
        uint32_t want = (seq == UINT32_MAX) ? pattern_word(i) : dirty_word(i, seq);

        if (is_protocol_word(i)) {
            continue;
        }
        if (w[i] != want) {
            bad++;
        }
    }

    return bad;
}

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_CLIENT)

/* The slice itself, linked straight into PSRAM (see the `.ext_ram.data`
 * output section in soc/espressif/esp32s3/default.ld).
 */
static
    __attribute__((section(".ext_ram.bss"), aligned(CACHE_LINE))) uint32_t probe_slice[PROBE_WORDS];

static void slice_poison(uint32_t seq) {
    volatile uint32_t *w = (volatile uint32_t *)probe_slice;

    w[W_POISON] = 0xc0ffee00u + seq;
    to_mem((void *)&w[W_POISON & ~(CACHE_LINE / 4 - 1)], CACHE_LINE);
}

static int psram_probe_client_init(void) {
    struct psram_probe_shm *p = PROBE_SHM;

    for (uint32_t i = 0; i < PROBE_WORDS; i++) {
        probe_slice[i] = is_protocol_word(i) ? 0u : pattern_word(i);
    }

    int err = to_mem(probe_slice, PROBE_LEN);

    p->va = (uint32_t)probe_slice;
    p->len = PROBE_LEN;
    p->seq_core0 = 0;
    p->marker = 0;
    p->ticks_core1 = 0;
    p->result_core1 = 0;
    p->poison_req = 0;
    p->poison_val = 0;
    p->poison_pre = 0;
    p->poison_pre1 = 0;
    p->poison_cached = 0;
    p->poison_stale = 0;
    p->poison_fresh = 0;
    p->dirty_req = 0;
    p->dirty_stamp = 0;
    p->dirty_seq1 = 0;
    p->flash_req = 0;
    p->flash_seq1 = 0;
    p->dirty_core1_bad = 0;
    p->dirty_core0_bad = 0;
    p->park_ms_max = 0;
    p->stage = 0;
    p->bw_req = 0;
    p->bw_w_us = 0;
    p->bw_sync_us = 0;
    p->bw_r_us = 0;
    memw();
    p->magic = PROBE_MAGIC; /* publish last */
    memw();

    LOG_INF("psram probe: slice @0x%08x (%d B, msync %d)", p->va, PROBE_LEN, err);

    return 0;
}

SYS_INIT(psram_probe_client_init, APPLICATION, 60);

/* A real flash op, through the flash barrier: an NVS write is the op core 1
 * will actually have to survive, including the erase-if-full path.
 */
static int trigger_flash_op(const struct shell *shell, struct psram_probe_shm *p) {
    int err;
    uint32_t v = k_uptime_get_32();

    err = settings_save_one(PROBE_SETTINGS_KEY, &v, sizeof(v));
    shell_print(shell, "settings save -> %d (value 0x%08x)", err, v);

    (void)p;
    return err;
}

/* --- M6: is a flash read already a memcpy, once something maps the range? ---
 *
 * The c06 storm is read-shaped, so the fix is to serve reads of a mapped range
 * out of the flash cache window instead of the cache-off path. `m` asks what the
 * MMU maps, `w` compares the driver's window path against its cache-off path on
 * the settings partition, and `c` checks the window stays coherent across an
 * erase and a write. The settings window is the driver's own (the `read-window`
 * partition property) so that the probe measures what ships; the only mapping
 * made here is the scratch page, and it is made at APPLICATION 50 because
 * esp_mmu_map() edits the MMU table with the caches frozen — that stalls the
 * peer core on its next cache access rather than parking it, so a mapping
 * belongs where no peer is live yet.
 */
#define WIN_PAGE 0x10000 /* CONFIG_MMU_PAGE_SIZE: the MMU addresses 64K pages */

struct flash_window {
    const char *what;
    uint32_t off; /* page-aligned flash offset */
    uint32_t len;
    void *va;
    int err;
};

/* The coherence test has to write where it may destroy: coredump is scratch by
 * contract (no backend enabled), and rounding its start down to a page covers
 * no other partition.
 */
static struct flash_window wins[] = {
    {"scratch", ROUND_DOWN(DT_REG_ADDR(DT_NODELABEL(coredump_partition)), WIN_PAGE), WIN_PAGE, NULL,
     -ENOTSUP},
};

/* esp_err_to_name() is not in this port's link set, so the bench log has to
 * decode esp_err codes itself: esp_err.h here numbers them positively, ESP_FAIL
 * excepted.
 */
static const char *esp_err_str(int err) {
    static char buf[12];

    switch (err) {
    case ESP_OK:
        return "OK";
    case ESP_FAIL:
        return "FAIL";
    case ESP_ERR_NO_MEM:
        return "NO_MEM";
    case ESP_ERR_INVALID_ARG:
        return "INVALID_ARG";
    case ESP_ERR_INVALID_STATE:
        return "INVALID_STATE";
    case ESP_ERR_INVALID_SIZE:
        return "INVALID_SIZE";
    case ESP_ERR_NOT_FOUND:
        return "NOT_FOUND";
    default:
        snprintf(buf, sizeof(buf), "%d", err);
        return buf;
    }
}

static int flash_window_map(struct flash_window *w) {
    void *va = NULL;

    w->err = esp_mmu_map(w->off, w->len, MMU_TARGET_FLASH0,
                         MMU_MEM_CAP_READ | MMU_MEM_CAP_32BIT | MMU_MEM_CAP_8BIT, 0, &va);
    w->va = va;
    printk("psram: M6 map %-8s 0x%07x+0x%x -> %s %p\n", w->what, w->off, w->len,
           esp_err_str(w->err), va);

    return w->err;
}

static int flash_window_init(void) {
    for (size_t i = 0; i < ARRAY_SIZE(wins); i++) {
        flash_window_map(&wins[i]);
    }

    return 0;
}

SYS_INIT(flash_window_init, APPLICATION, 50);

static const uint8_t *window_of(const struct shell *sh, struct flash_window *w) {
    if (w->va == NULL) {
        shell_error(sh, "%s window unavailable: esp_mmu_map -> %s", w->what, esp_err_str(w->err));
        return NULL;
    }

    if (w->err != 0) {
        /* Someone else already mapped the range; esp_mmu_map_virt still hands
         * back that aperture, which is all a read-only probe needs from it.
         */
        shell_warn(sh, "  %s: esp_mmu_map -> %s, reading through the existing aperture", w->what,
                   esp_err_str(w->err));
    }

    return (const uint8_t *)w->va;
}

static uint32_t fnv(const uint8_t *b, size_t len) {
    uint32_t sum = 2166136261u;

    for (size_t i = 0; i < len; i++) {
        sum = (sum ^ b[i]) * 16777619u;
    }

    return sum;
}

static int cmd_psram(const struct shell *sh, size_t argc, char **argv) {
    struct psram_probe_shm *p = PROBE_SHM;

    if (p->magic != PROBE_MAGIC) {
        shell_error(sh, "probe not initialised");
        return -EINVAL;
    }

    volatile uint32_t *w = (volatile uint32_t *)p->va;
    const char *arg = argc > 1 ? argv[1] : "";

    if (strcmp(arg, "p") == 0) {
        uint32_t seq = ++p->poison_pre;

        memw();
        /* Core 1 has to have the line in its cache BEFORE the write: an
         * uncached line reads through and would look coherent either way.
         */
        for (int i = 0; i < 60 && p->poison_pre1 != seq; i++) {
            k_msleep(50);
        }
        if (p->poison_pre1 != seq) {
            shell_error(sh, "core 1 did not warm the line (stage %u)", p->stage);
            return -ETIMEDOUT;
        }

        p->poison_val = 0xc0ffee00u + seq;
        memw();
        slice_poison(seq);
        p->poison_req = seq;
        memw();
        shell_print(sh, "line warmed with %08x, poisoned with %08x (req %u)", p->poison_cached,
                    p->poison_val, seq);
        return 0;
    }

    if (strcmp(arg, "b") == 0) {
        p->bw_req++;
        memw();
        shell_print(sh, "bandwidth requested (answers within one 2 s cycle)");
        return 0;
    }

    if (strcmp(arg, "m") == 0) {
        /* c06 premise: can a flash read be served as a plain load, or must the
         * caches come down? Query the MMU table (never remap) and, where a
         * window exists, check it actually agrees with flash_read().
         */
        static const char xip_tag[] = "c06-xip-roundtrip"; /* lands in DROM */
        static const struct {
            const char *what;
            size_t off;
        } spots[] = {
            {"boot header", 0x0},
            {"app slot", 0x20000},
            {"assets", DT_REG_ADDR(DT_NODELABEL(assets_partition))},
            {"settings", DT_REG_ADDR(DT_NODELABEL(storage_partition))},
            {"scratch", ROUND_DOWN(DT_REG_ADDR(DT_NODELABEL(coredump_partition)), WIN_PAGE)},
        };
        const struct flash_area *fa;
        int err = flash_area_open(PARTITION_ID(storage_partition), &fa);
        size_t phys;
        size_t room = 0;
        int ferr;
        char back[sizeof(xip_tag)];

        if (err != 0) {
            shell_error(sh, "no settings partition (%d)", err);
            return -ENOTSUP;
        }

        shell_print(sh, "M5 flash map, both views (query only, never remaps):");
        for (size_t i = 0; i < ARRAY_SIZE(spots); i++) {
            const void *va = spi_flash_phys2cache(spots[i].off, SPI_FLASH_MMAP_DATA);
            mmu_mem_caps_t caps = 0;
            int soft = esp_mmu_paddr_find_caps(spots[i].off, &caps);

            shell_print(sh, "  %-11s 0x%07x  hal:%-6s  esp_mm:%s", spots[i].what,
                        (unsigned int)spots[i].off, va ? "mapped" : "free",
                        soft == ESP_OK ? "mapped" : "free");
        }
        shell_print(sh, "  probe map: %s 0x%07x -> %s %p", wins[0].what, wins[0].off,
                    esp_err_str(wins[0].err), wins[0].va);

        /* Budget, because stage 2 wants to map asset blobs too. */
        ferr = esp_mmu_map_get_max_consecutive_free_block_size(MMU_MEM_CAP_READ, MMU_TARGET_FLASH0,
                                                               &room);
        shell_print(sh, "  mmu room: %s max run %zu B; hal free pages %u", esp_err_str(ferr), room,
                    (unsigned int)spi_flash_mmap_get_free_pages(SPI_FLASH_MMAP_DATA));

        /* XIP round trip: ask the MMU where this core's own rodata lives, read
         * that offset through the driver, compare. A read window that took an
         * entry the running image needs fails here, not inside the settings
         * parser.
         */
        phys = spi_flash_cache2phys(xip_tag);
        if (phys == SPI_FLASH_CACHE2PHYS_FAIL) {
            shell_warn(sh, "  xip round trip: rodata is not cache-mapped");
        } else {
            err = flash_read(fa->fa_dev, (off_t)phys, back, sizeof(back));
            shell_print(sh, "  xip round trip @0x%07x: %s (err %d)", (unsigned int)phys,
                        err == 0 && memcmp(back, xip_tag, sizeof(back)) == 0 ? "MATCH" : "MISMATCH",
                        err);
        }
        flash_area_close(fa);
        return 0;
    }

    if (strcmp(arg, "w") == 0) {
        const struct flash_area *fa;
        const uint8_t *win;
        const size_t len = 65536; /* bigger than the 32K D-cache: both passes miss */
        int err = flash_area_open(PARTITION_ID(storage_partition), &fa);
        const off_t unwindowed = DT_REG_ADDR(DT_NODELABEL(assets_partition));
        int64_t t0, t_mspi, t_win;
        uint32_t sum_a, sum_b;

        if (err != 0) {
            shell_error(sh, "no settings partition (%d)", err);
            return -ENOTSUP;
        }

        win = (const uint8_t *)spi_flash_phys2cache(fa->fa_off, SPI_FLASH_MMAP_DATA);
        shell_print(sh, "  settings 0x%07x -> %s", (unsigned int)fa->fa_off,
                    win != NULL ? "mapped" : "NOT mapped");
        for (size_t i = 0; i < ARRAY_SIZE(wins); i++) {
            shell_print(sh, "  %-9s 0x%07x+0x%x -> %s %p", wins[i].what, wins[i].off, wins[i].len,
                        esp_err_str(wins[i].err), wins[i].va);
        }

        if (win == NULL) {
            flash_area_close(fa);
            shell_error(sh, "  -> no window: `read-window` is missing on the settings partition");
            return -ENOTSUP;
        }

        /* The driver serves flash_read() from the window now, so this is the two
         * read paths of one driver against each other, not two drivers.
         */
        err = flash_read(fa->fa_dev, fa->fa_off, probe_slice, len);
        sum_a = fnv((const uint8_t *)probe_slice, len);
        sum_b = fnv(win, len);

        /* The cache-off cost is measured where no window exists. */
        t0 = k_uptime_get();
        (void)flash_read(fa->fa_dev, unwindowed, probe_slice, len);
        t_mspi = k_uptime_get() - t0;

        t0 = k_uptime_get();
        (void)fnv(win, len);
        t_win = k_uptime_get() - t0;
        flash_area_close(fa);

        shell_print(sh, "  %zu B: cache-off read %lld ms | window load %lld ms (err %d)", len,
                    t_mspi, t_win, err);
        shell_print(sh, "  content %s (driver read %08x window %08x)",
                    sum_a == sum_b ? "MATCH" : "MISMATCH", sum_a, sum_b);
        return sum_a == sum_b ? 0 : -EIO;
    }

    if (strcmp(arg, "c") == 0) {
        struct flash_window *w = &wins[0]; /* scratch: the only range we may destroy */
        const struct flash_area *fa;
        const uint8_t *at;
        uint8_t expect_ff[64];
        uint8_t pat[64];
        const size_t len = sizeof(pat);
        int err = flash_area_open(PARTITION_ID(coredump_partition), &fa);
        bool after_erase, after_write;

        if (err != 0) {
            shell_error(sh, "no scratch partition (%d)", err);
            return -ENOTSUP;
        }

        if (window_of(sh, w) == NULL || fa->fa_size < len) {
            flash_area_close(fa);
            return -ENOTSUP;
        }
        at = (const uint8_t *)w->va + (fa->fa_off - w->off);

        memset(expect_ff, 0xff, len);
        for (size_t i = 0; i < len; i++) {
            pat[i] = (uint8_t)(0xa0 + i);
        }

        /* Warm the line on the content that is there, then change it underneath:
         * if the flash write path leaves the window's line alone, that is the
         * staleness a shipped read-from-window fix would have to invalidate away.
         */
        (void)fnv(at, len);
        err = flash_erase(fa->fa_dev, fa->fa_off, fa->fa_size);
        after_erase = err == 0 && memcmp(at, expect_ff, len) == 0;

        (void)fnv(at, len);
        err = flash_write(fa->fa_dev, fa->fa_off, pat, len);
        after_write = err == 0 && memcmp(at, pat, len) == 0;

        /* Distinguish a stale window from a write that never landed. */
        (void)flash_read(fa->fa_dev, fa->fa_off, probe_slice, len);
        shell_print(sh, "  write landed in flash: %s",
                    err == 0 && memcmp(probe_slice, pat, len) == 0 ? "yes" : "no");
        shell_print(sh, "  erase visible through the window: %s", after_erase ? "yes" : "STALE");
        shell_print(sh, "  write visible through the window: %s", after_write ? "yes" : "STALE");
        shell_print(
            sh, "  -> %s",
            after_erase && after_write
                ? "window tracks flash: no extra invalidation needed on writes"
                : "window goes stale: a read-from-window fix must invalidate the range itself");

        err = flash_erase(fa->fa_dev, fa->fa_off, fa->fa_size); /* leave it scratch-clean */
        shell_print(sh, "  scratch re-erased -> %d", err);
        flash_area_close(fa);
        return 0;
    }

    if (strcmp(arg, "n") == 0) {
        /* Enough small saves to rotate NVS sectors: compaction moves live items
         * and erases the old sector, and every later read of that key still has
         * to come back through the window with the newest value.
         */
        const uint32_t rounds = 300;
        int done = 0;

        for (uint32_t i = 0; i < rounds; i++) {
            uint32_t v = 0xc0de0000u + i;
            int err = settings_save_one(PROBE_SETTINGS_KEY, &v, sizeof(v));

            if (err != 0) {
                shell_error(sh, "save %u -> %d", i, err);
                return err;
            }
            done++;
        }

        shell_print(sh, "churned %d saves, last value 0x%08x", done, 0xc0de0000u + done - 1);
        return 0;
    }

    if (strcmp(arg, "f") == 0) {
        int err;
        struct ui_flash_ops before;
        struct ui_flash_ops after;
        bool have_stats = zmk_ui_flash_barrier_stats(&before);
        uint32_t seq = ++p->dirty_req;

        p->dirty_stamp = seq;
        memw();

        /* core 1 stamps a dirty line and leaves it dirty: that is the state a
         * framebuffer is in when core 0 decides to save settings.
         */
        for (int i = 0; i < 100 && p->dirty_seq1 != seq; i++) {
            k_msleep(50);
        }
        if (p->dirty_seq1 != seq) {
            shell_error(sh, "core 1 did not stamp (stage %u) — no dirty line to test", p->stage);
            return -ETIMEDOUT;
        }

        err = trigger_flash_op(sh, p);

        uint32_t fseq = ++p->flash_req;

        memw();
        for (int i = 0; i < 100 && p->flash_seq1 != fseq; i++) {
            k_msleep(50);
        }

        to_cache((void *)&w[DIRTY_FIRST], DIRTY_BYTES);
        p->dirty_core0_bad = verify(w, DIRTY_FIRST, DIRTY_WORDS, seq);

        if (have_stats) {
            (void)zmk_ui_flash_barrier_stats(&after);
            shell_print(sh, "barrier: ops %u->%u, this core %u->%u ms, core 1 parked max %u ms",
                        before.ops, after.ops, before.op_ms_total, after.op_ms_total,
                        after.parked_ms_max);
        }

        shell_print(sh, "M3 dirty %u words: core1 saw %u bad, core0 after invalidate %u bad (%s)",
                    DIRTY_WORDS, p->dirty_core1_bad, p->dirty_core0_bad,
                    p->dirty_core0_bad == 0 ? "SURVIVED" : "LOST");
        (void)err;
        return 0;
    }

    to_cache((void *)w, 64); /* refresh the header words */

    shell_print(sh, "stage %u  map: result %d, ticks %u", p->stage, p->result_core1,
                p->ticks_core1);
    shell_print(sh, "M2 warm %08x -> poisoned %08x: core1 read %08x no-sync, %08x after M2C",
                p->poison_cached, p->poison_val, p->poison_stale, p->poison_fresh);
    if (p->poison_req != 0) {
        bool warm_ok = p->poison_cached != p->poison_val;
        bool stale_ok = p->poison_stale == p->poison_cached;
        bool fresh_ok = p->poison_fresh == p->poison_val;

        if (!warm_ok) {
            shell_warn(sh, "     -> warm read equals poison: the line was never warmed");
        } else if (stale_ok) {
            shell_print(sh, "     -> STALE READ (PSRAM is cached on core 1: sync is mandatory)%s",
                        fresh_ok ? ", and M2C clears it" : " and M2C FAILED to clear it");
        } else {
            shell_print(sh, "     -> read-through with the line warm: no stale value seen");
        }
    }
    shell_print(sh, "M3 dirty: req %u stamped %u seen1 %u, core1 bad %u, core0 bad %u, park %u ms",
                p->dirty_req, p->dirty_stamp, p->dirty_seq1, p->dirty_core1_bad, p->dirty_core0_bad,
                p->park_ms_max);
    if (p->bw_w_us != 0) {
        /* Bytes per millisecond, then what a 150 KB draw buffer costs at that
         * rate: the stage-2 go/no-go in one line.
         */
        uint32_t w_bps = (uint32_t)((uint64_t)PROBE_LEN * 1000u / p->bw_w_us);
        uint32_t r_bps = p->bw_r_us ? (uint32_t)((uint64_t)PROBE_LEN * 1000u / p->bw_r_us) : 0;

        shell_print(sh, "M4 core-1 PSRAM: write %u us, writeback %u us, read %u us for %d B",
                    p->bw_w_us, p->bw_sync_us, p->bw_r_us, PROBE_LEN);
        shell_print(sh, "     -> write %u KB/ms, read %u KB/ms; a 150K draw buffer = %u ms",
                    w_bps / 1024u, r_bps / 1024u, w_bps ? (150u * 1024u) / w_bps : 0);
    }
    shell_print(sh, "marker %u seq %u", p->marker, p->seq_core0);

    return 0;
}

SHELL_CMD_REGISTER(ui_psram, NULL, "a19 P0.5 probe: p|b|f psram, m|w|c flash window", cmd_psram);

#endif /* CONFIG_ZMK_UI_REMOTE_CLIENT */

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_SERVER)

static uint32_t seen_seq;
static uint32_t seen_pre;
static uint32_t seen_poison;
static uint32_t seen_bw;
static uint32_t seen_dirty;
static uint32_t seen_flash;

static void probe_check(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(probe_work, probe_check);

/* Writes the dirty region and leaves it DIRTY on purpose — the caller decides
 * when (or whether) it reaches PSRAM.
 */
static void stamp_dirty(volatile uint32_t *w, uint32_t seq) {
    for (uint32_t i = 0; i < DIRTY_WORDS; i++) {
        w[DIRTY_FIRST + i] = dirty_word(DIRTY_FIRST + i, seq);
    }

    memw();
    PROBE_SHM->dirty_seq1 = seq;
    memw();
}

static void probe_check(struct k_work *work) {
    struct psram_probe_shm *p = PROBE_SHM;

    if (p->magic != PROBE_MAGIC) {
        esp_rom_printf("psram: no slice published by procpu\n");
        return;
    }

    volatile uint32_t *w = (volatile uint32_t *)p->va;

    if (p->stage == 0) {
        /* M1: read what the other core wrote, through THIS core's cache. */
        int err = to_cache((void *)w, PROBE_LEN);
        uint32_t bad = verify(w, 0, PROBE_WORDS, UINT32_MAX);

        p->result_core1 = (bad == 0) ? 1 : -(int32_t)bad;
        memw();
        esp_rom_printf("psram: M1 map %s (msync %d, mismatches %u)\n", bad == 0 ? "OK" : "WRONG",
                       err, bad);

        /* Prime M3: stamp a line and write it back so a later compare against
         * PSRAM has something to compare to.
         */
        stamp_dirty(w, 0);
        to_mem((void *)&w[DIRTY_FIRST], DIRTY_BYTES);
        p->stage = 1;
        memw();
        esp_rom_printf("psram: M1 done, dirty region primed\n");
    }

    /* M2 step 1: warm the line by reading it, so a later read that misses the
     * other core's write is evidence about the cache rather than about a miss.
     */
    if (p->poison_pre != seen_pre) {
        seen_pre = p->poison_pre;
        p->poison_cached = w[W_POISON];
        memw();
        p->poison_pre1 = p->poison_pre;
        memw();
        esp_rom_printf("psram: M2 warmed with %08x\n", p->poison_cached);
    }

    /* M2 step 2: core 0 has since overwritten that word. Read it with no
     * invalidate first: if the cached value comes back, PSRAM is cached here
     * and every stage-2 exchange will need an explicit sync.
     */
    if (p->poison_req != seen_poison) {
        seen_poison = p->poison_req;
        p->poison_stale = w[W_POISON];
        memw();

        uint32_t line = W_POISON & ~(CACHE_LINE / 4 - 1);

        to_cache((void *)&w[line], CACHE_LINE);
        p->poison_fresh = w[W_POISON];
        memw();
        esp_rom_printf("psram: M2 stale %08x fresh %08x wanted %08x\n", p->poison_stale,
                       p->poison_fresh, p->poison_val);
        p->stage = 2;
        memw();
    }

    /* M3 step 1: leave a dirty line for the flash op to hit. */
    if (p->dirty_req != seen_dirty) {
        seen_dirty = p->dirty_req;
        stamp_dirty(w, p->dirty_stamp);
        esp_rom_printf("psram: M3 stamped seq %u (still dirty)\n", p->dirty_stamp);
    }

    /* M3 step 2: a PROCPU flash op has completed. Compare our own view before
     * touching the cache — that is whether the line survived — then write it
     * back so the PROCPU can check what is physically in PSRAM.
     */
    if (p->flash_req != seen_flash) {
        seen_flash = p->flash_req;
        p->dirty_core1_bad = verify(w, DIRTY_FIRST, DIRTY_WORDS, p->dirty_stamp);
        memw();

        struct ui_flash_ops f;

        if (zmk_ui_flash_barrier_stats(&f)) {
            p->park_ms_max = f.parked_ms_max;
            memw();
        }

        int err = to_mem((void *)&w[DIRTY_FIRST], DIRTY_BYTES);

        p->flash_seq1 = p->flash_req;
        memw();
        esp_rom_printf("psram: M3 after flash op: own view %u bad, wrote back (%d)\n",
                       p->dirty_core1_bad, err);
        p->stage = 3;
        memw();
    }

    /* M4: time this core's own PSRAM throughput — the number that says whether a
     * renderer can live here at all. Volatile stores (no cache help assumed),
     * the write-back that a flush would pay, and a read sum.
     */
    if (p->bw_req != seen_bw) {
        static uint32_t fill;
        uint32_t t0, t1, t2, t3, sum = 0;
        uint32_t per_us = esp_rom_get_cpu_ticks_per_us();

        seen_bw = p->bw_req;
        if (per_us == 0) {
            per_us = 1;
        }

        t0 = probe_ticks();
        for (uint32_t i = 0; i < PROBE_WORDS; i++) {
            w[i] = 0xb0b10000u + (++fill);
        }
        t1 = probe_ticks();
        (void)to_mem((void *)w, PROBE_LEN);
        t2 = probe_ticks();
        for (uint32_t i = 0; i < PROBE_WORDS; i++) {
            sum += w[i];
        }
        t3 = probe_ticks();

        p->bw_w_us = (t1 - t0) / per_us;
        p->bw_sync_us = (t2 - t1) / per_us;
        p->bw_r_us = (t3 - t2) / per_us;
        memw();
        esp_rom_printf("psram: M4 %d B: write %u us, writeback %u us, read %u us (sum %08x)\n",
                       PROBE_LEN, p->bw_w_us, p->bw_sync_us, p->bw_r_us, sum);
    }

    /* core0 -> core1 marker, carried in PSRAM rather than shm0. */
    if (p->seq_core0 != seen_seq) {
        seen_seq = p->seq_core0;
        uint32_t line = W_MARKER & ~(CACHE_LINE / 4 - 1);

        to_cache((void *)&w[line], CACHE_LINE);
        esp_rom_printf("psram: saw marker %u (seq %u) tick %u\n", w[W_MARKER], seen_seq,
                       p->ticks_core1);
    }

    /* core1 -> core0 heartbeat, inside the slice. */
    w[W_TICK] = ++p->ticks_core1;
    to_mem((void *)&w[W_TICK & ~(CACHE_LINE / 4 - 1)], CACHE_LINE);

    k_work_reschedule(&probe_work, K_SECONDS(2));
}

static int psram_probe_server_init(void) {
    PROBE_SHM->result_core1 = 0;
    PROBE_SHM->stage = 0;
    memw();
    k_work_reschedule(&probe_work, K_SECONDS(3));
    return 0;
}

SYS_INIT(psram_probe_server_init, APPLICATION, 60);

#endif /* CONFIG_ZMK_UI_REMOTE_SERVER */
