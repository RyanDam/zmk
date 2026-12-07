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
