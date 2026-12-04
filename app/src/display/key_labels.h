/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Keycode -> short label tables shared by keymap_screen.c (renders the
 * tiles) and the a19 UI bus client (publishes the same labels to the UI
 * image on the other core). Header-only so both sides are byte-identical
 * by construction; `static inline`/`static const` keep it warning-free
 * for includers that use only part of it.
 *
 * `zmk_ui_key_*` naming; the behavior-device table is exposed through
 * zmk_ui_key_dev_label() instead of the raw array.
 */

#pragma once

#include <stdint.h>
#include <string.h>

#include <zephyr/sys/util.h>

#include <dt-bindings/zmk/hid_usage.h>
#include <dt-bindings/zmk/hid_usage_pages.h>

#define ICON_LEFT "\xEF\x81\xA0"  /* f060 arrow-left        */
#define ICON_RIGHT "\xEF\x81\xA1" /* f061 arrow-right       */
#define ICON_UP "\xEF\x81\xA2"    /* f062 arrow-up          */
#define ICON_DOWN "\xEF\x81\xA3"  /* f063 arrow-down        */
#define ICON_MUTE "\xEF\x9A\xA9"  /* f6a9 volume-mute       */
#define ICON_CARET_DOWN                                                                            \
    "\xEF\x83\x97" /* f0d7 caret-down: transparent key                                             \
                    * (pad10a: {CB_ICON_CARET_DOWN, KC_TRNS}) */

/* Device-name strings are the behavior nodes' devicetree names, i.e. what
 * zmk_behavior_get_binding() matches; composites, bt, outputs and macros are
 * special-cased in binding_label(). Unknown behaviors show a truncated device
 * name: verbose rather than wrong. */
static const struct {
    const char *dev;
    const char *fmt; /* %u = param1 */
} zmk_ui_key_dev_labels[] = {
    {"momentary_layer", "MO %u"},
    {"to_layer", "TO %u"},
    {"toggle_layer", "TG %u"},
    {"key_toggle", "KT %u"},
    {"transparent", ICON_CARET_DOWN}, /* inherits the layer below (pad10a
                                       * caret-down, owner pass 5) */
    {"key_repeat", "REPT"},
    {"caps_word", "CAPSW"},
    {"macro", "MAC %u"},
    {"backlight", "BL %u"},
    {"rgb_underglow", "RGB %u"},
    {"ext_power", "PWR"},
    {"soft_off", "SOFF"},
    {"studio_unlock", "STUD"},
    {"bootload", "BOOT"},
    {"sysreset", "RST"},
    {"mouse_key_press", "MBTN"},
    {"mouse_move", "MS"},
    {"mouse_scroll", "WHL"},
    {"enc_key_press", "ENC"},
    {"gresc", "GESC"},
};

/* Short on-glass labels for every binding a cell can carry. ASCII renders in
 * barlow; icons are FontAwesome5 codepoints through barlow_24's `fallback` =
 * lv_font_tab1a_icons_24, with glyph ids mirroring pad10a's CB_ICON_* so both
 * screens speak one icon language. Unmapped usages render as "?U4C" hex — a
 * visible TODO, not a silent "?". Usage IDs follow the HID Usage Tables. */
static const struct {
    uint16_t usage;
    const char *label;
} zmk_ui_key_usage_labels[] = {
    {0x28, "ENT"},         {0x29, "ESC"},     {0x2A, "BSP"},     {0x2B, "TAB"},
    {0x2C, "SPC"},         {0x2D, "-"},       {0x2E, "="},       {0x2F, "["},
    {0x30, "]"},           {0x31, "\\"},      {0x32, "#"}, /* NONUS_HASH */
    {0x33, ";"},           {0x34, "'"},       {0x35, "`"},       {0x36, ","},
    {0x37, "."},           {0x38, "/"},       {0x39, "CAPS"},    {0x46, "PRT"},
    {0x47, "SCR"},         {0x48, "PAU"},     {0x49, "INS"},     {0x4A, "HOME"},
    {0x4B, "Pg " ICON_UP}, {0x4C, "DEL"},     {0x4D, "END"},     {0x4E, "Pg " ICON_DOWN},
    {0x4F, ICON_RIGHT},    {0x50, ICON_LEFT}, {0x51, ICON_DOWN}, {0x52, ICON_UP},
    {0x53, "NML"}, /* NUM_LOCK */
    {0x54, "K/"},          {0x55, "K*"},      {0x56, "K-"},      {0x57, "K+"},
    {0x58, "KENT"},        {0x59, "K1"},      {0x5A, "K2"},      {0x5B, "K3"},
    {0x5C, "K4"},          {0x5D, "K5"},      {0x5E, "K6"},      {0x5F, "K7"},
    {0x60, "K8"},          {0x61, "K9"},      {0x62, "K0"},      {0x63, "K."},
    {0x64, "|"}, /* NONUS_BACKSLASH */
    {0x65, "APP"},         {0x67, "K="},
};

static inline const char *zmk_ui_key_usage_label(uint16_t usage) {
    for (size_t i = 0; i < ARRAY_SIZE(zmk_ui_key_usage_labels); i++) {
        if (zmk_ui_key_usage_labels[i].usage == usage) {
            return zmk_ui_key_usage_labels[i].label;
        }
    }
    return NULL;
}

/* "CSAG"-style prefix from the &kp param2 / mod-tap modifier flags (zmk/keys.h
 * mod bits, L/R collapsed: the tile shows intent, not which thumb). */
static inline void zmk_ui_key_mods_prefix(char *p, size_t n, uint32_t mods) {
    size_t len = 0;

    if (mods & 0x11) {
        p[len++] = 'C'; /* LCTL|RCTL */
    }
    if (mods & 0x22) {
        p[len++] = 'S'; /* LSFT|RSFT */
    }
    if (mods & 0x44) {
        p[len++] = 'A'; /* LALT|RALT */
    }
    if (mods & 0x88) {
        p[len++] = 'G'; /* LGUI|RGUI */
    }
    p[len < n ? len : n - 1] = '\0';
}

#define ICON_VOL_DOWN "\xEF\x80\xA7" /* f027 volume-down       */
#define ICON_VOL_UP "\xEF\x80\xA8"   /* f028 volume-up         */
#define ICON_PREV "\xEF\x81\x8A"     /* f04a backward          */
#define ICON_PLAY "\xEF\x81\x8B"     /* f04b play              */
#define ICON_PAUSE "\xEF\x81\x8C"    /* f04c pause             */
#define ICON_STOP "\xEF\x81\x8D"     /* f04d stop              */
#define ICON_NEXT "\xEF\x81\x8E"     /* f04e forward           */
/* Full ZMK keycode ((page << 16) | usage) -> shortest honest label. */
static inline void zmk_ui_keycode_base(char *base, size_t n, uint32_t keycode) {
    uint8_t page = ZMK_HID_USAGE_PAGE(keycode); /* the page field is 8 bits wide */
    uint16_t usage = ZMK_HID_USAGE_ID(keycode);

    if (page == HID_USAGE_KEY) {
        if (usage >= HID_USAGE_KEY_KEYBOARD_A && usage <= HID_USAGE_KEY_KEYBOARD_Z) {
            snprintk(base, n, "%c", (char)('A' + (usage - HID_USAGE_KEY_KEYBOARD_A)));
        } else if (usage >= 0x1E && usage <= 0x27) { /* 1..9,0 (HID usages) */
            snprintk(base, n, "%c", usage == 0x27 ? '0' : (char)('1' + (usage - 0x1E)));
        } else if (usage >= 0x3A && usage <= 0x45) { /* F1..F12 */
            snprintk(base, n, "F%u", (unsigned int)(usage - 0x3A + 1));
        } else if (usage >= 0x68 && usage <= 0x73) { /* F13..F24 */
            snprintk(base, n, "F%u", (unsigned int)(usage - 0x68 + 13));
        } else if (usage >= 0xE0 && usage <= 0xE7) { /* mods: LCTL..LGUI, RCTL..RGUI */
            static const char *const mod_usage[8] = {"LC", "LS", "LA", "LG",
                                                     "RC", "RS", "RA", "RG"};
            snprintk(base, n, "%s", mod_usage[usage - 0xE0]);
        } else {
            const char *sparse = zmk_ui_key_usage_label(usage);

            if (sparse != NULL) {
                strcpy(base, sparse);
            } else {
                snprintk(base, n, "?U%02X", usage);
            }
        }
    } else if (page == HID_USAGE_CONSUMER) {
        switch (usage) {
        case HID_USAGE_CONSUMER_PLAY_PAUSE:
            strcpy(base, ICON_PLAY);
            break;
        case HID_USAGE_CONSUMER_SCAN_NEXT_TRACK:
            strcpy(base, ICON_NEXT);
            break;
        case HID_USAGE_CONSUMER_SCAN_PREVIOUS_TRACK:
            strcpy(base, ICON_PREV);
            break;
        case HID_USAGE_CONSUMER_STOP:
            strcpy(base, ICON_STOP);
            break;
        case HID_USAGE_CONSUMER_MUTE:
            strcpy(base, ICON_MUTE);
            break;
        case HID_USAGE_CONSUMER_VOLUME_INCREMENT:
            strcpy(base, ICON_VOL_UP);
            break;
        case HID_USAGE_CONSUMER_VOLUME_DECREMENT:
            strcpy(base, ICON_VOL_DOWN);
            break;
        case HID_USAGE_CONSUMER_RECORD:
            strcpy(base, "REC");
            break;
        case HID_USAGE_CONSUMER_FAST_FORWARD:
            strcpy(base, "FF");
            break;
        case HID_USAGE_CONSUMER_REWIND:
            strcpy(base, "REW");
            break;
        case HID_USAGE_CONSUMER_STOP_EJECT:
            strcpy(base, "EJT");
            break;
        case HID_USAGE_CONSUMER_DISPLAY_BRIGHTNESS_INCREMENT:
            strcpy(base, "BRT+");
            break;
        case HID_USAGE_CONSUMER_DISPLAY_BRIGHTNESS_DECREMENT:
            strcpy(base, "BRT-");
            break;
        default:
            snprintk(base, n, "?C%02X", usage);
            break;
        }
    } else if (page == HID_USAGE_GD) {
        switch (usage) {
        case HID_USAGE_GD_SYSTEM_POWER_DOWN:
            strcpy(base, "PWR");
            break;
        case HID_USAGE_GD_SYSTEM_SLEEP:
            strcpy(base, "SLP");
            break;
        case HID_USAGE_GD_SYSTEM_WAKE_UP:
            strcpy(base, "WAKE");
            break;
        default:
            snprintk(base, n, "?G%02X", usage);
            break;
        }
    } else {
        snprintk(base, n, "?%X.%02X", (unsigned int)page, usage);
    }
}

static inline int zmk_ui_key_is_mod(uint32_t keycode) {
    return ZMK_HID_USAGE_PAGE(keycode) == HID_USAGE_KEY && (keycode & 0xFF) >= 0xE0 &&
           (keycode & 0xFF) <= 0xE7;
}

/* Lookup helpers (shared). */
static inline const char *zmk_ui_key_dev_label(const char *dev, unsigned int *fmt_param) {
    for (size_t i = 0; i < ARRAY_SIZE(zmk_ui_key_dev_labels); i++) {
        if (strcmp(dev, zmk_ui_key_dev_labels[i].dev) == 0) {
            *fmt_param = 1;
            return zmk_ui_key_dev_labels[i].fmt;
        }
    }
    *fmt_param = 0;
    return NULL;
}
