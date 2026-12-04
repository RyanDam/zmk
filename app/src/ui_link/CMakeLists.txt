# Copyright (c) 2026 The ZMK Contributors
# SPDX-License-Identifier: MIT

target_sources_ifdef(CONFIG_ZMK_UI_REMOTE app PRIVATE transport.c client.c server.c flash_barrier.c)
target_sources_ifdef(CONFIG_ZMK_UI_REMOTE_CLIENT app PRIVATE state_client.c)
target_sources_ifdef(CONFIG_ZMK_TAB1A_PSRAM_PROBE app PRIVATE psram_probe.c)
target_sources_ifdef(CONFIG_ZMK_TAB1A_CRUMB app PRIVATE crumb.c crumb.S)

# The breadcrumb overrides arch-internal Xtensa hooks, whose headers are not on
# the application include path.
if(CONFIG_ZMK_TAB1A_CRUMB)
  target_include_directories(app PRIVATE ${ZEPHYR_BASE}/arch/xtensa/include)
endif()
target_sources_ifdef(CONFIG_ZMK_UI_REMOTE_SERVER app PRIVATE state_server.c)
