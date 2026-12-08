/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Shared math for the AMP asset aperture: the flash MMU maps whole
 * CONFIG_MMU_PAGE_SIZE pages from a page-aligned physical address, and the
 * `assets` partition starts mid-page (0xda8000), so the mapping covers the
 * aligned envelope and the reader's view is offset by the leading remainder.
 * Both images must agree on these numbers, so they live here rather than in
 * either caller.
 */

#ifndef ZMK_APP_SRC_ASSETS_XIP_H
#define ZMK_APP_SRC_ASSETS_XIP_H

#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>

#define ASSETS_XIP_NODE DT_NODELABEL(assets_partition)

#define ASSETS_XIP_PART_ADDR ((uint32_t)DT_REG_ADDR(ASSETS_XIP_NODE))
#define ASSETS_XIP_PART_SIZE ((uint32_t)DT_REG_SIZE(ASSETS_XIP_NODE))
#define ASSETS_XIP_PAGE      ((uint32_t)CONFIG_MMU_PAGE_SIZE)
#define ASSETS_XIP_VBASE     ((uint32_t)CONFIG_ZMK_ASSETS_XIP_VADDR)

#define ASSETS_XIP_MAP_PADDR ROUND_DOWN(ASSETS_XIP_PART_ADDR, ASSETS_XIP_PAGE)
#define ASSETS_XIP_MAP_END   ROUND_UP(ASSETS_XIP_PART_ADDR + ASSETS_XIP_PART_SIZE, ASSETS_XIP_PAGE)
#define ASSETS_XIP_MAP_LEN   (ASSETS_XIP_MAP_END - ASSETS_XIP_MAP_PADDR)
#define ASSETS_XIP_DELTA     (ASSETS_XIP_PART_ADDR - ASSETS_XIP_MAP_PADDR)

/* Where a reader on the peer core finds offset 0 of the partition. */
#define ASSETS_XIP_VIEW (ASSETS_XIP_VBASE + ASSETS_XIP_DELTA)

#endif /* ZMK_APP_SRC_ASSETS_XIP_H */
