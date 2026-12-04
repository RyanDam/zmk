/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * UI bus public seams (a19). Single-core builds see empty macros.
 */

#ifndef ZMK_UI_LINK_H
#define ZMK_UI_LINK_H

#if defined(CONFIG_ZMK_UI_REMOTE_CLIENT)

/* PROCPU client: call once after settings are loaded; sends READY and
 * starts the heartbeat. Safe to call before transport init (defers).
 */
void zmk_ui_client_boot(void);

#else /* !CONFIG_ZMK_UI_REMOTE_CLIENT */

#define zmk_ui_client_boot() (void)0

#endif

#endif /* ZMK_UI_LINK_H */
