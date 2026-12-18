/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Host-core half of the Studio RPC tunnel: the subsystem handlers whose
 * state lives on the UI image (screen, theme) are answered there, over
 * the mailbox. Locking, wall-clock mirroring and the wire face to Studio
 * stay on this core.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#include <proto/zmk/studio.pb.h>

#include "protocol.h"

/* Which tunneled requests persist state on the UI core and must be gated
 * against the host's lock state before they are forwarded. The host gates
 * with this (rpc_tunnel.c); the UI image checks its handler table's SECURED
 * registrations against it at boot (ui_rpc_server.c), so drift fails loudly
 * instead of exposing a persisting handler on a locked device. Keep in step
 * with the ZMK_STUDIO_RPC_HANDLER_SECURED registrations in
 * src/studio/{screen,theme,assets}_subsystem.c.
 */
static inline bool ui_tunnel_request_secured(uint8_t subsystem, uint8_t choice) {
    if (subsystem == zmk_studio_Request_screen_tag) {
        return choice == zmk_screen_Request_set_display_config_tag ||
               choice == zmk_screen_Request_set_clock_config_tag ||
               /* AMP only: set_time is registered UNSECURED because the
                * single-image handler is transient (zmk_time_sync, no
                * persist), but the tunnel answers it locally via
                * mirror_set_time(), which persists the epoch to settings.
                * A persisting write is gated like every other one
                * (screen_subsystem.c: "anything persisted is SECURED"). */
               choice == zmk_screen_Request_set_time_tag;
    }
    if (subsystem == zmk_studio_Request_theme_tag) {
        return choice == zmk_theme_Request_set_theme_tag;
    }
    return subsystem == zmk_studio_Request_assets_tag &&
           (choice == zmk_assets_Request_activate_asset_tag ||
            choice == zmk_assets_Request_set_background_tag);
}

/* The assets choices the tunnel forwards (the anim face; the store itself
 * stays on the host). The UI image's boot-time gate check needs this: the
 * SECURED store handlers it also registers (delete_asset) are legitimately
 * not on the gate list, because they are never forwarded.
 */
static inline bool ui_tunnel_assets_forwarded(uint8_t choice) {
    return choice == zmk_assets_Request_activate_asset_tag ||
           choice == zmk_assets_Request_get_background_tag ||
           choice == zmk_assets_Request_set_background_tag;
}

bool zmk_ui_link_rpc_tunnel_handle(const zmk_studio_Request *req);
void zmk_ui_link_rpc_tunnel_rx(const uint8_t *payload, uint16_t len);

/* UI-image half: entry for a forwarded UI_T_D_RPC frame (raw
 * zmk.studio.Request bytes); the reply/notification leaves as
 * UI_T_U_RPC from inside. */
void zmk_ui_link_rpc_server_rx(const uint8_t *payload, uint16_t len);

/* Host's copy of the Studio-synced wall clock (mirrored so a pair
 * reboot re-publishes a real epoch instead of the sim default). False
 * until a set_time or a restore from settings happened. */
bool zmk_ui_link_rpc_tunnel_time_snapshot(struct ui_d_time_sync *out);
