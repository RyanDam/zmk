/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Wire format of the UI bus. Both images of the AMP pair compile
 * this header; the enums must never be reordered without bumping
 * UI_BUS_VERSION.
 */

#ifndef ZMK_UI_LINK_PROTOCOL_H
#define ZMK_UI_LINK_PROTOCOL_H

#include <zephyr/types.h>
#include <zephyr/sys/util.h>
#include <stdbool.h>
#include <stddef.h>

#define UI_BUS_VERSION                                                                             \
    5U /* v5: RPC tunnel frames + theme persist pair (stats layout, clock cfg in v4) */

/* Frame type 0 is reserved: an all-zero (never written) frame must be
 * rejected, not dispatched as a message. */
#define UI_MSG_INVALID 0x00U

/*
 * A message frame is [type][len16][payload], sent as ONE mbox message:
 * the driver memcpys the payload into the peer's own buffer and raises the
 * interrupt. The length is carried here, in the frame, because the esp32
 * mbox driver reports its whole receive buffer (512 B) as the size of every
 * message: it has no length of its own to give, so nothing else on the wire
 * says where a frame ends. Two bytes rather than one because the log relay
 * fills a frame (UI_MSG_MAX is 500), which a single byte would silently
 * truncate. The receiver copies the frame into a FIFO in the mbox ISR and
 * dispatches it on the system workqueue.
 */
#define UI_MSG_MAX 500U
#define UI_FRAME_HDR 3U /* type, then length little-endian */
#define UI_FRAME_MAX (UI_MSG_MAX + UI_FRAME_HDR)

/*
 * Message directions. D* travel PROCPU -> APPCPU, U* travel
 * APPCPU -> PROCPU. The type namespace is shared; each endpoint rejects
 * types not meant for its direction.
 */
enum ui_msg_type {
    /* heartbeat: client pings down, server pongs up */
    UI_T_D_PING = 0x01, /* {} */
    UI_T_U_PONG = 0x02, /* {} */

    /* D: client -> server (state) */
    UI_T_D_READY = 0x10,          /* struct ui_d_ready */
    UI_T_D_POSITION = 0x11,       /* struct ui_d_position */
    UI_T_D_LAYER = 0x12,          /* struct ui_d_layer */
    UI_T_D_KEYMAP = 0x13,         /* struct ui_d_keymap + tiles */
    UI_T_D_MACRO_TEXT = 0x14,     /* struct ui_d_macro_text */
    UI_T_D_MACRO_COUNT = 0x15,    /* {u8 count} */
    UI_T_D_POMO_SNAP = 0x16,      /* struct ui_d_pomo_snap */
    UI_T_D_POMO_CFG = 0x17,       /* struct ui_d_pomo_cfg */
    UI_T_D_STATS_SNAP = 0x18,     /* struct ui_d_stats_snap */
    UI_T_D_STATS_CFG = 0x19,      /* struct ui_d_stats_cfg */
    UI_T_D_TIME_SYNC = 0x1A,      /* struct ui_d_time_sync */
    UI_T_D_DISPLAY_CFG = 0x1B,    /* struct ui_d_display_cfg */
    UI_T_D_ASSETS_CHANGED = 0x1C, /* {u8 generation} */
    UI_T_D_BATTERY = 0x1D,        /* struct ui_d_battery */
    UI_T_D_CLOCK_CFG = 0x1E,      /* struct ui_d_clock_cfg */
    UI_T_D_RPC = 0x1F,            /* raw zmk.studio.Request bytes (screen/theme tunnel) */
    UI_T_D_THEME = 0x20,          /* struct ui_d_theme (host -> server: restore persisted) */
    UI_T_D_ANIM = 0x21,           /* struct ui_d_anim_cfg (host -> server: restore persisted) */

    /* U: server -> client (commands, relays) */
    UI_T_U_READY = 0x40,           /* {u32 bus_ver} */
    UI_T_U_POSITION = 0x41,        /* struct ui_u_position */
    UI_T_U_LAYER_TO = 0x42,        /* {u8 layer_index} */
    UI_T_U_POMO_CMD = 0x43,        /* struct ui_u_pomo_cmd */
    UI_T_U_DISPLAY_CFG_SET = 0x44, /* struct ui_d_display_cfg (persist this) */
    UI_T_U_LOG = 0x45,             /* {char level, char text[]} */
    UI_T_U_FAULT = 0x46,           /* struct ui_u_fault */
    UI_T_U_SCREEN_CHANGED = 0x47,  /* struct ui_u_screen_changed */
    UI_T_U_STATS_CFG_SET = 0x48,   /* struct ui_d_stats_cfg (persist this) */
    UI_T_U_CLOCK_CFG_SET = 0x49,   /* struct ui_d_clock_cfg (persist this) */
    UI_T_U_RPC = 0x4A,             /* raw zmk.studio.Response bytes (replies + events) */
    UI_T_U_THEME_SET = 0x4B,       /* struct ui_d_theme (persist this) */
    UI_T_U_ANIM_SET = 0x4C,        /* struct ui_d_anim_cfg (persist this) */
};

struct ui_d_ready {
    uint32_t bus_ver;
    uint32_t zephyr_ver;
} __packed;

struct ui_d_position {
    uint32_t position;
    uint8_t state; /* enum zmk_position_state_changed */
} __packed;

struct ui_d_layer {
    uint8_t layer; /* layer INDEX */
    uint8_t state; /* enum zmk_layer_state_changed */
} __packed;

/*
 * Keymap replication as a render view, not raw bindings: the client
 * (which owns the real keymap) pre-formats each tile label exactly the
 * way keymap_screen.c would, so the server needs no behavior-device
 * knowledge. One message carries up to UI_KEYMAP_TILE_CAP tiles of one
 * layer, covering keymap positions [first_pos, first_pos + count); a final
 * ready=1 message commits the frame.
 *
 * UI_KEYMAP_MAX_* bound the WIRE FORMAT, not any image's allocation: a chunk
 * header field is a uint8_t and a server's tile array must be dimensioned by
 * something fixed. The server dimensions its mirror from the keymap it
 * compiles (state_server.c) and validates incoming indices against that, so
 * a board with a small keymap does not pay for the largest keymap the format
 * can describe — and a bounds check can never pass against a size bigger than
 * the array it guards.
 */
#define UI_KEYMAP_MAX_POS 32U
#define UI_KEYMAP_MAX_LAYERS 16U
#define UI_TILE_LABEL_MAX 16U
#define UI_KEYMAP_TILE_CAP 8U

struct ui_keymap_tile {
    char label[UI_TILE_LABEL_MAX];
    uint8_t color; /* enum ui_tile_color */
    uint8_t visible;
} __packed;

struct ui_d_keymap {
    uint8_t layer;     /* layer INDEX; 0xFF = commit */
    uint8_t first_pos; /* keymap position of tiles[0]; tiles[] is a contiguous run */
    uint8_t count;     /* tiles in this message, <= UI_KEYMAP_TILE_CAP */
    uint8_t ready;     /* 1 = snapshot complete, redraw */
    struct ui_keymap_tile tiles[];
} __packed;

#define UI_MACRO_MAX 16U
#define UI_MACRO_TEXT_MAX 64U

struct ui_d_macro_text {
    uint8_t macro; /* ordinal */
    char text[UI_MACRO_TEXT_MAX];
} __packed;

/* Moment-in-time pomodoro snapshot (mirrors zmk_pomo_status fields the
 * screen renders; remaining is derived so the server needs no timers).
 */
struct ui_d_pomo_snap {
    uint8_t state;   /* enum zmk_pomo_state */
    uint8_t set_idx; /* 1-based */
    uint8_t sets;
    uint8_t paused;
    uint16_t phase_total_s;
    int64_t remaining_ms;
} __packed;

struct ui_d_pomo_cfg {
    uint8_t sets;
    uint8_t noti_mode;
    uint16_t work_s;
    uint16_t rest_s;
} __packed;

#define UI_STATS_MAX 17U /* count of enum zmk_stats_id (NONE..GPU_POWER) */

struct ui_d_stats_snap {
    uint16_t value[UI_STATS_MAX];
    uint16_t max_value[UI_STATS_MAX];
    uint8_t unit_id[UI_STATS_MAX];
    uint8_t valid[UI_STATS_MAX]; /* bit0 = ever updated, bit1 = stale */
} __packed;

struct ui_d_battery {
    uint8_t level; /* percent, 0xFF = unknown */
    uint8_t charging;
} __packed;

#define UI_STATS_SLOTS 8U

struct ui_d_stats_cfg {
    uint8_t layout;                     /* enum zmk_stats_layout */
    uint8_t metric_ids[UI_STATS_SLOTS]; /* enum zmk_stats_id per slot */
} __packed;

/*
 * Clock page config: field-for-field mirror of
 * struct zmk_display_clock_config (all uint8_t, stable ids).
 */
struct ui_d_clock_cfg {
    uint8_t layout;
    uint8_t clock_style;
    uint8_t calendar_style;
    uint8_t hour_format;
    uint8_t hour_indicator;
    uint8_t date_format;
    uint8_t date_visibility;
} __packed;

struct ui_d_time_sync {
    uint32_t epoch_s;  /* CLOCK_REALTIME seconds at sync */
    int64_t uptime_ms; /* k_uptime_get() at sync */
} __packed;

/*
 * Theme blob for the persist pair: the UI image owns the live theme
 * (LVGL colors) but not settings storage, so its changes travel up for
 * the host to save, and the saved copy travels down at resync. Five
 * slots x RGB888, proto order: background, text_primary, text_secondary,
 * accent, inactive — packed 0xRRGGBB, the same order the Studio proto
 * and the settings blob use.
 */
struct ui_d_theme {
    uint8_t rgb[15];
} __packed;

/*
 * Animation state. The UI core owns it — it has the art and the players —
 * but not the settings store, so a change travels up to be saved and the
 * saved copy travels down on every resync, exactly like the theme.
 * `active` is a bare asset name (empty = the store's own default).
 */
#define UI_ANIM_NAME_MAX 16 /* == ZMK_ASSET_NAME_MAX (guarded in state_server.c) */

struct ui_d_anim_cfg {
    char active[UI_ANIM_NAME_MAX];
    uint8_t bg_enabled;
    uint8_t tint_opa;
} __packed;

/*
 * Display config, fixed on the wire so both images agree regardless of
 * their local struct padding. Field-compatible with
 * struct zmk_display_config today; keep in sync (see ui_state.c
 * UI_ASSERT_LAYOUT guards).
 */
struct ui_d_display_cfg {
    uint8_t brightness_pct;
    uint8_t dim_pct;
    uint32_t dim_timeout_ms;
    uint32_t blank_timeout_ms;
} __packed;

struct ui_u_position {
    uint32_t position;
    uint8_t state;
    int64_t timestamp;
} __packed;

struct ui_u_pomo_cmd {
    uint8_t op; /* enum ui_pomo_op */
} __packed;

enum ui_pomo_op {
    UI_POMO_START = 0,
    UI_POMO_PAUSE = 1,
    UI_POMO_RESUME = 2,
    UI_POMO_CANCEL = 3,
};

struct ui_u_screen_changed {
    int32_t index;
    char name[16];
} __packed;

struct ui_u_fault {
    uint32_t code; /* arch fatal reason */
    uint32_t pc;
} __packed;

/* Tile colors keymap_screen can draw; index into the server palette. */
enum ui_tile_color {
    UI_TILE_OFF = 0,
    UI_TILE_KEY,
    UI_TILE_LAYER,
    UI_TILE_MOD,
    UI_TILE_MACRO,
    UI_TILE_SPECIAL,
    UI_TILE_ACTIVE,
};

#endif /* ZMK_UI_LINK_PROTOCOL_H */
