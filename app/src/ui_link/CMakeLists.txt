# Copyright (c) 2026 The ZMK Contributors
# SPDX-License-Identifier: MIT

target_sources_ifdef(CONFIG_ZMK_UI_REMOTE app PRIVATE transport.c client.c server.c flash_barrier.c)
target_sources_ifdef(CONFIG_ZMK_UI_REMOTE_CLIENT app PRIVATE state_client.c)
target_sources_ifdef(CONFIG_ZMK_STUDIO_RPC_UI_TUNNEL app PRIVATE rpc_tunnel.c)
target_sources_ifdef(CONFIG_ZMK_UI_REMOTE_RPC_SERVER app PRIVATE ui_rpc_server.c)
# The subsystem handlers compiled into the UI image: the screens and the theme
# (state lives here) plus the anim half of `assets` — activate + background,
# which need the art and the players that live here. The store itself (list,
# upload, delete, GC) stays on the host core, which owns the flash.
target_sources_ifdef(CONFIG_ZMK_UI_REMOTE_RPC_SERVER app PRIVATE
                     ../studio/screen_subsystem.c ../studio/theme_subsystem.c
                     ../studio/assets_subsystem.c)

# The subsystem-handler tables the tunneled requests dispatch through.
# These are the self-contained copies of the studio linker fragments:
# the appcpu linker script lacks iterable_sections.h, so the stock
# files there would emit an unexpanded macro (see the .ld comments).
if(CONFIG_ZMK_UI_REMOTE_RPC_SERVER)
  zephyr_linker_sources(DATA_SECTIONS rpc_server_ram_sections.ld)
  zephyr_linker_sources(SECTIONS rpc_server_rom_sections.ld)
endif()
target_sources_ifdef(CONFIG_ZMK_TAB1A_CRUMB app PRIVATE crumb.c crumb.S)

# The breadcrumb overrides arch-internal Xtensa hooks, whose headers are not on
# the application include path.
if(CONFIG_ZMK_TAB1A_CRUMB)
  target_include_directories(app PRIVATE ${ZEPHYR_BASE}/arch/xtensa/include)
endif()
target_sources_ifdef(CONFIG_ZMK_UI_REMOTE_SERVER app PRIVATE state_server.c)

# Fixed-address PSRAM placement for the UI image. The snippet has to be
# registered before the linker-snippet files are flushed, which app CMakeLists are.
if(CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK)
  target_sources(app PRIVATE appcpu_psram.c)
  zephyr_linker_sources(SECTIONS linker/appcpu-psram.ld)
endif()
