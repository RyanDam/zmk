# Copyright (c) 2024 The ZMK Contributors
# SPDX-License-Identifier: MIT

zephyr_linker_sources(DATA_SECTIONS ../../include/linker/zmk-rpc-subsystems.ld)
zephyr_linker_sources(SECTIONS ../../include/linker/zmk-rpc-subsystem-handlers.ld)
zephyr_linker_sources(SECTIONS ../../include/linker/zmk-rpc-subsystem-settings-reset.ld)
zephyr_linker_sources(SECTIONS ../../include/linker/zmk-rpc-event-mappers.ld)
zephyr_linker_sources(SECTIONS ../../include/linker/zmk-rpc-transport.ld)

target_sources(app PRIVATE msg_framing.c)
target_sources(app PRIVATE rpc.c)
target_sources(app PRIVATE core.c)
target_sources(app PRIVATE behavior_subsystem.c)
target_sources(app PRIVATE core_subsystem.c)
target_sources(app PRIVATE keymap_subsystem.c)
target_sources(app PRIVATE sensor_subsystem.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_TRANSPORT_UART app PRIVATE uart_rpc_transport.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_TRANSPORT_BLE app PRIVATE gatt_rpc_transport.c)
target_sources_ifdef(CONFIG_ZMK_BEHAVIOR_DYNAMIC_MACRO app PRIVATE macro_subsystem.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_TOUCHPAD app PRIVATE touchpad_subsystem.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_SETTINGS app PRIVATE settings_subsystem.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_SCREEN app PRIVATE screen_subsystem.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_THEME app PRIVATE theme_subsystem.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_STATS app PRIVATE stats_subsystem.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_POMO app PRIVATE pomo_subsystem.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_ASSETS app PRIVATE assets_subsystem.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_ASSET_UPLOAD app PRIVATE asset_upload.c gif_validate.c)
target_sources_ifdef(CONFIG_ZMK_ASSET_STORE_BENCH app PRIVATE asset_store_bench.c)
# Bench wedge telemetry reads DWC2 registers through the driver's own struct.
target_include_directories_ifdef(CONFIG_ZMK_ASSET_STORE_BENCH app PRIVATE
                                     ${ZEPHYR_BASE}/drivers/usb/common)
