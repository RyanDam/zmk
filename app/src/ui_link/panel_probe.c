/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * a19 bench probe, HOST image only: paint a solid-red box on the panel from core 0.
 *
 * Why: the AMP pair has never had a user-confirmed frame (the last "render"
 * confirmation was retracted — it was stale GRAM from the product firmware). Core 1's
 * counters prove renders and flushes, but the glass shows noise. The remaining
 * discriminator is the core, not the driver or the panel: the same wires, controller
 * and protocol driven by core 0. If the box appears (even flickering between the two
 * cores' output), panel + wiring + protocol are fine and the failure is specific to
 * core 1 driving SPI2. If it does not appear on a powered-cycle panel, the panel link
 * itself is broken under AMP and core 1 never had a chance.
 *
 * Deliberately NOT the axs driver: the driver is compiled only into the UI image, and
 * a probe that shares the suspect's code cannot clear it. This speaks the protocol
 * itself, mirroring `axs15231b.c`'s frame format exactly (one frame = one CS
 * assertion: [opcode][0x00][cmd][0x00] then payload; commands PIO/single-line, pixels
 * DMA/quad — a split or misphased frame is precisely how "noise" gets painted).
 *
 * Bench only: gated by CONFIG_ZMK_TAB1A_PANEL_PROBE, enabled nowhere but
 * esp-port/bringup/tab1a-amp-panel-probe.conf, host-only by construction (the UI core
 * has no shell).
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/mspi.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>

#include <string.h>

#define PANEL_NODE DT_NODELABEL(axs15231b)

BUILD_ASSERT(DT_NODE_HAS_STATUS(PANEL_NODE, okay), "probe needs the panel node enabled");

static const struct device *const probe_bus = DEVICE_DT_GET(DT_PARENT(PANEL_NODE));

/* Opcode/commands and the frame shape taken from app/module/drivers/display/axs15231b.c */
#define OP_WRITE_CMD 0x02U
#define OP_WRITE_COLOR 0x32U
#define CMD_SWRESET 0x01U
#define CMD_SLPOUT 0x11U
#define CMD_CASET 0x2AU
#define CMD_RASET 0x2BU
#define CMD_COLMOD 0x3AU
#define CMD_RAMWR 0x2CU
#define CMD_DISPON 0x29U

/* The panel's own window in portrait native order (same MADCTL=0 assumption the
 * driver runs with; a 100x100 box at x 0..99, y 100..199 is unmistakable either way).
 */
#define BOX_X0 0U
#define BOX_X1 99U
#define BOX_Y0 100U
#define BOX_Y1 199U
#define BOX_PIXELS ((BOX_X1 - BOX_X0 + 1U) * (BOX_Y1 - BOX_Y0 + 1U))

static uint16_t box_fill[BOX_PIXELS];

static int probe_dev_config(const struct device *bus, struct mspi_dev_id *id,
                            enum mspi_io_mode io_mode) {
    struct mspi_dev_cfg dev_cfg = {
        .ce_num = DT_REG_ADDR(PANEL_NODE),
        .freq = DT_PROP(PANEL_NODE, mspi_max_frequency),
        .io_mode = io_mode,
        .data_rate = MSPI_DATA_RATE_SINGLE,
        .cpp = (enum mspi_cpp_mode)DT_ENUM_IDX_OR(PANEL_NODE, mspi_cpp_mode, MSPI_CPP_MODE_3),
        .endian = MSPI_XFER_BIG_ENDIAN,
        .ce_polarity = MSPI_CE_ACTIVE_LOW,
    };

    *id = (struct mspi_dev_id){.dev_idx = DT_REG_ADDR(PANEL_NODE)};

    return mspi_dev_config(bus, id, MSPI_DEVICE_CONFIG_ALL, &dev_cfg);
}

static int probe_frame(const struct device *bus, struct mspi_dev_id *id, uint8_t opcode,
                       uint8_t cmd, const void *payload, size_t payload_len,
                       enum mspi_io_mode io_mode) {
    struct mspi_xfer_packet packet = {
        .dir = MSPI_TX,
        .cmd = (uint32_t)opcode << 8,
        .address = (uint32_t)cmd << 8,
        .num_bytes = (uint32_t)payload_len,
        .data_buf = (uint8_t *)payload,
    };
    struct mspi_xfer xfer = {
        .xfer_mode = payload_len > 32U ? MSPI_DMA : MSPI_PIO,
        .cmd_length = 2,
        .addr_length = 2,
        .hold_ce = false,
        .packets = &packet,
        .num_packet = 1,
        .timeout = (uint32_t)((2ULL * payload_len * 8ULL * 1000ULL) /
                              MAX(DT_PROP(PANEL_NODE, mspi_max_frequency), 1U)) +
                   50U,
    };
    int err = probe_dev_config(bus, id, io_mode);

    if (err != 0) {
        return err;
    }

    return mspi_transceive(bus, id, &xfer);
}

static int cmd_probe_panel(const struct shell *sh, size_t argc, char **argv) {
    struct mspi_dev_id id;
    int err;

    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    for (size_t i = 0; i < BOX_PIXELS; i++) {
        box_fill[i] = 0xF800U; /* RGB565 red, big-endian byte order on the wire */
    }

    shell_print(sh, "panel-probe: bus %s ready %d, painting a 100x100 red box 3x", probe_bus->name,
                device_is_ready(probe_bus));

    err = probe_frame(probe_bus, &id, OP_WRITE_CMD, CMD_SWRESET, NULL, 0, MSPI_IO_MODE_SINGLE);
    if (err != 0) {
        shell_error(sh, "SWRESET: %d", err);
        return err;
    }
    k_msleep(120);

    err = probe_frame(probe_bus, &id, OP_WRITE_CMD, CMD_SLPOUT, NULL, 0, MSPI_IO_MODE_SINGLE);
    if (err != 0) {
        shell_error(sh, "SLPOUT: %d", err);
        return err;
    }
    k_msleep(120);

    const uint8_t caseset[4] = {BOX_X0 >> 8, BOX_X0 & 0xFF, BOX_X1 >> 8, BOX_X1 & 0xFF};
    const uint8_t raset[4] = {BOX_Y0 >> 8, BOX_Y0 & 0xFF, BOX_Y1 >> 8, BOX_Y1 & 0xFF};
    const uint8_t colmod = 0x55U; /* RGB565 */

    err = probe_frame(probe_bus, &id, OP_WRITE_CMD, CMD_CASET, caseset, sizeof(caseset),
			  MSPI_IO_MODE_SINGLE) ?:
	    probe_frame(probe_bus, &id, OP_WRITE_CMD, CMD_RASET, raset, sizeof(raset),
			MSPI_IO_MODE_SINGLE) ?:
	    probe_frame(probe_bus, &id, OP_WRITE_CMD, CMD_COLMOD, &colmod, sizeof(colmod),
			MSPI_IO_MODE_SINGLE);
    if (err != 0) {
        shell_error(sh, "window/colour setup: %d", err);
        return err;
    }

    for (int pass = 0; pass < 3; pass++) {
        /* The UI core keeps flushing its own frames: re-paint so the box survives
         * between them, and so contention itself becomes the visible signal.
         */
        err = probe_frame(probe_bus, &id, OP_WRITE_COLOR, CMD_RAMWR, box_fill, sizeof(box_fill),
                          MSPI_IO_MODE_QUAD_1_1_4);
        if (err != 0) {
            shell_error(sh, "RAMWR pass %d: %d", pass, err);
            return err;
        }
        k_msleep(300);
    }

    (void)probe_frame(probe_bus, &id, OP_WRITE_CMD, CMD_DISPON, NULL, 0, MSPI_IO_MODE_SINGLE);

    shell_print(sh, "panel-probe: frames accepted by the controller — watch the glass");
    return 0;
}

SHELL_CMD_REGISTER(axs_probe, NULL, "host-driven red box on the AXS panel (bench)",
                   cmd_probe_panel);
