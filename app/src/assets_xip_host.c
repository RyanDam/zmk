/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Install the UI core's read window onto the asset partition (see
 * CONFIG_ZMK_ASSETS_XIP_HOST). The UI image has no flash driver, so instead of
 * letting it near MSPI this core maps the partition into the peer's own flash
 * MMU table — the same thing the appcpu loader does for the peer's IROM/DROM,
 * and the same per-core mapping esp_mm does for a shared buffer.
 *
 * The MMU entries are rewritten with the external-memory cache frozen — esp_mm's
 * own sequence on this SoC (esp_cache_utils.c:95). Freezing stalls the peer on
 * its next cache access instead of faulting it, so the peer needs no parking,
 * and the whole frozen span has to be IRAM because the caller's next instruction
 * lives in flash. Everything between the freeze and the unfreeze is therefore
 * IRAM and free of flash-mapped literals (no logging, no strings).
 */

#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <esp_attr.h>
#include <esp_rom_sys.h>

#include <hal/cache_hal.h>
#include <hal/cache_ll.h>
#include <hal/mmu_hal.h>
#include <esp_private/esp_cache_private.h>

#include <zmk/assets.h>
#include <zmk/events/assets_changed.h>

#include "assets_xip.h"
#include "ui_link/transport.h"

LOG_MODULE_REGISTER(zmk_assets_xip, CONFIG_ZMK_LOG_LEVEL);

/* The peer's flash-mapped data aperture is SOC_DROM_LOW..SOC_DROM_HIGH, and the
 * appcpu image's own DROM reservation starts at the top of it, so the aperture
 * has to end below that. MMU_TARGET_FLASH0 maps whole pages from an aligned
 * physical address, so the virtual base must be page-aligned too.
 */
BUILD_ASSERT(ASSETS_XIP_VBASE % ASSETS_XIP_PAGE == 0);
BUILD_ASSERT(ASSETS_XIP_VBASE >= 0x3C000000);
BUILD_ASSERT(ASSETS_XIP_VBASE + ASSETS_XIP_MAP_LEN <= 0x3DE00000);

#define PEER_CORE MMU_TABLE_CORE1 /* the MMU table belongs to core 1 (see loader.c) */

static bool aperture_mapped;

/* Each step below runs with this core's external-memory cache frozen, so they
 * are IRAM-only and free of flash-mapped data (no format strings, no log calls).
 */
static void IRAM_ATTR map_aperture(void) {
    uint32_t mapped = 0;
    cache_bus_mask_t bus;

    mmu_hal_map_region(PEER_CORE, MMU_TARGET_FLASH0, ASSETS_XIP_VBASE, ASSETS_XIP_MAP_PADDR,
                       ASSETS_XIP_MAP_LEN, &mapped);

    /* esp_mm's sequence: the L1 bus that serves the new window has to be enabled
     * for the peer core too, or its fetches into it never reach the cache.
     */
    bus = cache_ll_l1_get_bus(0, ASSETS_XIP_VBASE, ASSETS_XIP_MAP_LEN);
    cache_ll_l1_enable_bus(0, bus);
    cache_ll_l1_enable_bus(PEER_CORE, bus);

    /* Drop whatever this core may have cached for the window before the peer
     * reads through it (the peer has never touched the window: it stays offline
     * until the note below).
     */
    esp_cache_sync_ops_enter_critical_section();
    cache_hal_invalidate_addr(ASSETS_XIP_VBASE, ASSETS_XIP_MAP_LEN);
    esp_cache_sync_ops_exit_critical_section();
}

/* One function, forced into IRAM (noinline + section): a plain section attribute
 * does not stop inlining, and a span that ends up in its flash-resident caller
 * fetches the instruction after the freeze from a cache that has stopped serving.
 *
 * Freeze, not the flash-write suspend path: that is what esp_mm uses for a
 * runtime remap (esp_cache_utils.c:95), it stalls the peer rather than faulting
 * it, and parking would take the pause lock under esp_mm's spinlock — the order
 * the flash path uses inverted.
 */
static void FORCE_IRAM_ATTR window_install(void) {
    esp_cache_freeze_caches_disable_interrupts();
    map_aperture();
    esp_cache_unfreeze_caches_enable_interrupts();
}

/* Proof the entries landed, read back from the peer's table rather than from
 * what the map call claims it did. Cache must be up: called outside the window.
 */
static bool aperture_verified(void) {
    uint32_t paddr = 0;
    mmu_target_t target = 0; /* mmu_target_t has no "none" enumerator */

    if (!mmu_hal_vaddr_to_paddr(PEER_CORE, ASSETS_XIP_VBASE, &paddr, &target)) {
        return false;
    }

    return paddr == ASSETS_XIP_MAP_PADDR && target == MMU_TARGET_FLASH0;
}

bool zmk_assets_xip_installed(uint32_t *vaddr, uint32_t *paddr, uint32_t *len) {
    if (vaddr != NULL) {
        *vaddr = aperture_mapped ? ASSETS_XIP_VBASE : 0;
    }
    if (paddr != NULL) {
        *paddr = aperture_mapped ? ASSETS_XIP_MAP_PADDR : 0;
    }
    if (len != NULL) {
        *len = aperture_mapped ? ASSETS_XIP_MAP_LEN : 0;
    }

    return aperture_mapped;
}

static int assets_xip_host_install(void) {
    if (aperture_mapped) {
        return 0; /* mapped once; a commit never moves the window */
    }

    /* mmu_hal_map_region() asserts its arguments, and an assert taken with the
     * external cache down reaches a flash-mapped __assert_func: the board goes
     * silent instead of reporting. Ask the same questions first, with the cache
     * still up, so a wrong range costs a log line.
     */
    if (!mmu_hal_check_valid_ext_vaddr_region(PEER_CORE, ASSETS_XIP_VBASE, ASSETS_XIP_MAP_LEN,
                                             MMU_VADDR_DATA)) {
        LOG_ERR("assets: 0x%x+%u is not a usable window on core %d", (uint32_t)ASSETS_XIP_VBASE,
                (uint32_t)ASSETS_XIP_MAP_LEN, PEER_CORE);
        return -EINVAL;
    }

    window_install();

    if (!aperture_verified()) {
        /* Not a log line: the failure has to reach the console even when the log
         * backend is what stopped working.
         */
        esp_rom_printf("xip: no window at 0x%x in core %d's table\n", ASSETS_XIP_VBASE, PEER_CORE);
        return -EIO;
    }

    aperture_mapped = true;
    LOG_INF("assets: partition @0x%x (%u KiB) mapped for core %d at 0x%x (%u pages)",
            (uint32_t)ASSETS_XIP_MAP_PADDR, (uint32_t)ASSETS_XIP_MAP_LEN / 1024, PEER_CORE,
            (uint32_t)ASSETS_XIP_VBASE, (uint32_t)(ASSETS_XIP_MAP_LEN / ASSETS_XIP_PAGE));

    /* The peer must not read the aperture before this: the store stays offline
     * there until the note arrives, and a lost frame is healed by the resync
     * that follows the peer's READY.
     */
    raise_zmk_assets_changed((struct zmk_assets_changed){.reason = ZMK_ASSETS_CHANGED});

    return 0;
}

/* Between the two: the AMP image, and with it the peer's MMU table, is created at
 * CONFIG_KERNEL_INIT_PRIORITY_DEFAULT by esp_appcpu_init; device drivers arm
 * their ISRs at CONFIG_KERNEL_INIT_PRIORITY_DEVICE. The frozen window belongs in
 * the gap — an ISR taken inside it never returns, and the USB device controller
 * is exactly such a driver.
 *
 * Nothing else may sit in the gap either, hence the assertion: if the two
 * priorities ever converge, the window has to move into the AMP loader itself.
 */
BUILD_ASSERT(CONFIG_KERNEL_INIT_PRIORITY_DEFAULT < 45 &&
             45 < CONFIG_KERNEL_INIT_PRIORITY_DEVICE,
             "no quiescent POST_KERNEL slot for the asset aperture");

SYS_INIT(assets_xip_host_install, POST_KERNEL, 45);
