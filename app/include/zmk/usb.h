/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zmk/keys.h>
#include <zmk/hid.h>

enum zmk_usb_conn_state {
    ZMK_USB_CONN_NONE,
    ZMK_USB_CONN_POWERED,
    ZMK_USB_CONN_HID,
};

enum zmk_usb_status {
    ZMK_USB_STATUS_DISCONNECTED,
    ZMK_USB_STATUS_POWERED,
    ZMK_USB_STATUS_CONFIGURED,
    ZMK_USB_STATUS_SUSPENDED,
    ZMK_USB_STATUS_ERROR,
};

enum zmk_usb_status zmk_usb_get_status(void);
enum zmk_usb_conn_state zmk_usb_get_conn_state(void);
int zmk_usb_wakeup_request(void);

/*
 * Inline accessor used by display/backlight/activity code, so it must also
 * build in images with no USB device stack (CONFIG_ZMK_USB=n, e.g. a bench
 * image that frees the internal PHY's GPIO19/20 for the console UART):
 * without the guard the reference to usb.c's accessor fails to link.
 */
static inline bool zmk_usb_is_powered(void) {
    return IS_ENABLED(CONFIG_ZMK_USB) && zmk_usb_get_conn_state() != ZMK_USB_CONN_NONE;
}
bool zmk_usb_is_hid_ready(void);
