/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI state replication: client publishes subsystem state down the
 * bus; the server keeps a local cache (and re-raises zmk events) so the
 * unmodified display code can read it through zmk/ui_state.h wrappers.
 */

#ifndef ZMK_UI_LINK_STATE_H
#define ZMK_UI_LINK_STATE_H

#include <zephyr/types.h>
#include <stdbool.h>

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_CLIENT)

/*
 * Publish everything the UI core needs to converge.
 *
 * `with_peer_state` adds the frames whose author is the UI core and that this core
 * only persists (theme, anim, clock and display config). Ask for them only when the
 * peer's own copy is known to be gone — at connect — because this core's mirror
 * lags a change the peer has just applied (it is updated by the peer's uplink
 * echo), and pushing a lagging mirror reverts that change on screen.
 */
void zmk_ui_state_client_resync(bool with_peer_state);

/* Publish just the wall clock. A Studio `setTime` has to land on the peer's
 * clock page before its next render, and the peer's clock is a mirror of this
 * core's, so waiting for the next resync would leave the old epoch on screen.
 * Returns 0 once the peer took the frame, negative if it was refused.
 */
int zmk_ui_state_client_publish_time(void);

/* Returns true if the message is a state/relay message. */
bool zmk_ui_state_client_rx(uint8_t type, const uint8_t *payload, uint16_t len);

/* The active asset mirrored up from the UI core (the anim engine lives there);
 * "" until the first anim config change or a settings restore. Read by the
 * assets subsystem so listAssets can report it on a core with no anim engine. */
const char *zmk_ui_state_client_active_asset(void);

#endif /* CONFIG_ZMK_UI_REMOTE_CLIENT */

#if IS_ENABLED(CONFIG_ZMK_UI_REMOTE_SERVER)

/* Returns true if the message is a state message (already mirrored). */
bool zmk_ui_state_server_rx(uint8_t type, const uint8_t *payload, uint16_t len);

#endif /* CONFIG_ZMK_UI_REMOTE_SERVER */

#endif /* ZMK_UI_LINK_STATE_H */
