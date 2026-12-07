/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * RPC handler and event-mapper tables for the UI image. Same sections
 * as include/linker/zmk-rpc-subsystem-handlers.ld and
 * zmk-rpc-event-mappers.ld, but self-contained for the ESP32-S3 appcpu
 * linker script, which never includes iterable_sections.h.
 */

#include <zephyr/linker/iterable_sections.h>

ITERABLE_SECTION_ROM(zmk_rpc_subsystem_handler, 4)
ITERABLE_SECTION_ROM(zmk_rpc_event_mapper, 4)
