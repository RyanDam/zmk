/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * RPC subsystem table for the UI image. Same section as
 * include/linker/zmk-rpc-subsystems.ld, but self-contained: the
 * ESP32-S3 appcpu linker script never pulls in iterable_sections.h,
 * so ITERABLE_SECTION_RAM would reach the linker unexpanded. Including
 * the header here (it is guarded) works on every SoC's script.
 */

#include <zephyr/linker/iterable_sections.h>

ITERABLE_SECTION_RAM(zmk_rpc_subsystem, 4)
