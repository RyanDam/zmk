/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI state replication (a19): client publishes subsystem state down the
 * bus; the server keeps a local cache (and re-raises zmk events) so the
 * unmodified display code can read it through zmk/ui_state.h wrappers.
 */

#ifndef ZMK_UI_LINK_STATE_H
#define ZMK_UI_LINK_STATE_H

#include <zephyr/types.h>
#include <stdbool.h>

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_CLIENT)

/* Re-publish everything the server needs (boot, server (re)sync, shell). */
void zmk_ui_state_client_resync(void);
#define zmk_ui_state_client_resend() zmk_ui_state_client_resync()

/* Returns true if the message is a state/relay message. */
bool zmk_ui_state_client_rx(uint8_t type, const uint8_t *payload, uint16_t len);

#endif /* CONFIG_ZMK_UI_REMOTE_CLIENT */

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_SERVER)

/* Returns true if the message is a state message (already mirrored). */
bool zmk_ui_state_server_rx(uint8_t type, const uint8_t *payload, uint16_t len);

#endif /* CONFIG_ZMK_UI_REMOTE_SERVER */

#endif /* ZMK_UI_LINK_STATE_H */
