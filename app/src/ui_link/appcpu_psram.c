/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * a19 bench check, running on the UI core: is the fixed-address PSRAM slice real, is
 * LVGL alive here, and does the UI image carry and navigate the PRODUCT screen set?
 *
 * The link only proves `ld` put something at an address. This proves a core-1 access to that
 * address is answered, which a link map cannot show: the window is mapped by the primary image,
 * so a slice outside its mapping faults here rather than linking wrong. Read-mostly on purpose
 * — the slice overlaps nothing this image owns, so writing beyond our own scratch could damage
 * the other core's data if the address is wrong, and a test that can corrupt the thing it is
 * measuring proves nothing.
 *
 * The bench self-verifies without anyone watching the glass:
 *   screen cycle — the report loop walks every registered screen (zmk_display_screen_goto)
 *     and reports index, total and widget count per stop; a screen that failed to build shows
 *     as a missing/zero stop.
 *   touch injection — the bench indev's raw state is driven to the hit label's coordinates,
 *     pressed twice, and the CLICKED handler's counter proves the full chain
 *     (indev read -> coordinate map -> LVGL hit-test -> event callback -> label repaint).
 *
 * What each cell proves when it advances, as read by `crash` on the host core:
 *   `lvgl tick`  — LVGL's tick is running, i.e. its OS layer is live on this core
 *   `display`    — a display device exists
 *   `children`   — widgets on the active screen: the UI tree got built here
 *   `flushes`    — frames that reached the panel driver from this core
 *   `trace`      — the panel driver's last frame: stage|xfer_mode|cmd|errno
 *
 * Reported through shared memory rather than printed: this image has no console of its own (the
 * tab's uart0 leg is dead), and the ROM's printf blocks there once the FIFO has no reader, so a
 * printf-based report would stall this core's work queue and report nothing. See the cell layout
 * in crumb_shm.h.
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/input/input.h>
#include <zephyr/drivers/display.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include <lvgl.h>

#include <zmk/display/screens.h>
#include <zmk/display/clock_screen.h>
#include <zmk/ui_state_remote.h>

#include "crumb_shm.h"

#if IS_ENABLED(CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK)
#include <zmk/axs15231b_stats.h>
#include <zmk/axs15231b_recovery.h>
#endif

extern char __appcpu_ext_ram_start[];
extern char __appcpu_ext_ram_end[];

static const uintptr_t slice_base = CONFIG_ZMK_TAB1A_APPCPU_PSRAM_VADDR;
static const size_t slice_size = CONFIG_ZMK_TAB1A_APPCPU_PSRAM_SIZE;

/* Ours alone: placed by the snippet into the same slice, so it both proves the write path and
 * cannot belong to anyone else. */
static uint32_t scratch[1024] __aligned(16) Z_GENERIC_SECTION(.ext_ram.bss);

BUILD_ASSERT(ARRAY_SIZE(scratch) * sizeof(uint32_t) <= 4096, "scratch is a probe, not a pool");

/* This image's own slot on the shared breadcrumb page: crumb.S picks the slot the same way
 * (crumb_shm.h), because a core that writes the other core's slot reads back silence and
 * calls it a hang. `AMP_CRUMB_BASE` is a fixed address by design (crumb.S cannot read
 * devicetree) and crumb.c BUILD_ASSERTs it against the devicetree node. Without the
 * breadcrumb fabric there is no shared page to write, so the report simply stops — a bench
 * absence, never a fault.
 */
static volatile struct amp_crumb *const ui_crumb =
    (volatile struct amp_crumb *)(uintptr_t)AMP_CRUMB_SLOT_ADDR;

static void report(unsigned int cell, uint32_t value) {
    if (!IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)) {
        return;
    }

    ui_crumb->spare[cell] = value;
}

static uint32_t reported(unsigned int cell) {
    if (!IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)) {
        return 0;
    }

    return ui_crumb->spare[cell];
}

/* Responsiveness bench block (see crumb_shm.h AMP_BENCH_*): a separate fixed
 * page so the crumb slot's spare[] stays what it was designed to be. */
static volatile struct amp_bench *const bench_cells =
    (volatile struct amp_bench *)(uintptr_t)AMP_BENCH_BASE;

static void bcell(unsigned int i, uint32_t value) {
    if (IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)) {
        bench_cells->cell[i] = value;
    }
}

/* A failed placement is not a mystery: the value says which check, not just "something broke". */
#define SLICE_BAD_BASE 0xe0000001U    /* placed where the Kconfig did not say */
#define SLICE_BAD_OVERLAP 0xe0000002U /* buffers do not fit the configured slice */

static int slice_check(void) {
    uintptr_t start = (uintptr_t)__appcpu_ext_ram_start;
    uintptr_t end = (uintptr_t)__appcpu_ext_ram_end;
    uintptr_t limit = slice_base + slice_size;
    size_t words = 0, mismatches = 0;
    volatile const uint32_t *p;

    if (start != slice_base) {
        report(AMP_SPARE_SLICE_USED, SLICE_BAD_BASE);
        return -EINVAL;
    }

    if (end > limit) {
        report(AMP_SPARE_SLICE_USED, SLICE_BAD_OVERLAP);
        return -ENOMEM;
    }

    /* Read the whole slice, including the unused tail: an unmapped range faults here, and the
     * fatal relay leaves the faulting address behind for `crash`. Reading cannot corrupt the
     * other core, so this stays a safe test even when the address is wrong. */
    for (p = (volatile const uint32_t *)start; (uintptr_t)p < end; p += 4) {
        if ((*p & 0U) != 0U) {
            mismatches++; /* the value means nothing this early; only a fault matters */
        }
        words++;
    }

    for (size_t i = 0; i < ARRAY_SIZE(scratch); i++) {
        scratch[i] = 0x5a5a0000U + i;
    }
    for (size_t i = 0; i < ARRAY_SIZE(scratch); i++) {
        if (scratch[i] != 0x5a5a0000U + i) {
            mismatches++;
        }
    }

    if (mismatches != 0U) {
        report(AMP_SPARE_SLICE_USED, (uint32_t)mismatches << 16);
        return -EIO;
    }

    report(AMP_SPARE_SLICE_USED, (uint32_t)(end - start));

    return 0;
}

#if DT_HAS_CHOSEN(zephyr_display)
/* The panel this image is supposed to drive. Its init runs at POST_KERNEL; if that failed,
 * `lvgl_init` refuses to initialise LVGL at all ("Display device is not ready"), which looks
 * from outside like a memory problem. `state.init_res` is the only place the driver's own
 * error code survives, since this image has no console to log it to.
 */
static const struct device *const disp_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static const struct device *const bus_dev = DEVICE_DT_GET(DT_PARENT(DT_CHOSEN(zephyr_display)));
#endif

#if DT_HAS_CHOSEN(zephyr_touch)
/* Touch evidence on this core: the driver's I2C transfers must complete HERE, on the bus
 * core 0 must stay off (see bringup/tab1a-amp-procpu-periph-off.overlay), and every event
 * counts here. The counter answers "the glass is dead" vs "events flow but the screen
 * ignores them" without anyone watching the glass.
 */
static volatile uint32_t input_events;
static volatile uint32_t press_count; /* touch-downs, straight off the input bus */

/* Raw state the bench indev reads. The real driver writes these through the input
 * callback; the injection phase writes them directly — same variables, same read path,
 * so everything downstream of the controller is the production code path.
 */
static volatile int32_t bench_raw_cur_x;
static volatile int32_t bench_raw_cur_y;
static volatile bool bench_raw_down;

/* Transitions, not a latch. The latch lost every press that began and ended
 * inside one LVGL poll window — and with the panel busy, windows were hundreds
 * of ms. One press slot and one release slot, each timestamped, survive any
 * window; a press is held until its release is seen, so drags stay drags.
 */
static volatile bool q_down_pending;
static volatile bool q_up_pending;
static volatile bool q_presented;
static volatile uint32_t q_down_cyc;

/* Poll cadence as LVGL sees it: the worst gap between read_cb calls is the
 * touch-blind window, whatever its cause (render burst, blocked flush path). */
static uint32_t bench_last_read_cyc;
static volatile uint32_t bench_gap_max_ms;
static volatile uint32_t bench_gap_last_ms;
static volatile uint32_t bench_lat_max_ms;

static void bench_raw_input_cb(struct input_event *evt, void *user_data) {
    ARG_UNUSED(user_data);

    if (evt->type == INPUT_EV_ABS) {
        if (evt->code == INPUT_ABS_X) {
            bench_raw_cur_x = evt->value;
        } else if (evt->code == INPUT_ABS_Y) {
            bench_raw_cur_y = evt->value;
        }
    } else if (evt->type == INPUT_EV_KEY && evt->code == INPUT_BTN_TOUCH) {
        if (evt->value != 0) {
            press_count++;
            if (!q_down_pending && !q_presented) {
                q_down_cyc = k_cycle_get_32();
                q_down_pending = true;
            }
        } else {
            q_up_pending = true;
        }
        bench_raw_down = evt->value != 0;
    }
    input_events++;
}

INPUT_CALLBACK_DEFINE(NULL, bench_raw_input_cb, NULL);

/* The bench pointer: LVGL rotates every indev point by the display rotation
 * (lv_display_rotate_point; ROT_90 here, set from the panel's `rotation = <90>`
 * in app/src/display/main.c), so read_cb feeds PHYSICAL portrait coordinates
 * and LVGL maps them to the landscape logical space: logical = (479 - phys_y,
 * phys_x). Raw digitizer space is portrait with small dead zones, calibrated
 * on this unit by pressing the four corners + bottom center with the RAW
 * values visible and settled by a finger on the glass: raw_x 12..310 ->
 * phys_x 0..319, raw_y 14..461 -> phys_y 0..479 (an early pass had the long
 * axis mirrored — horizontal registered flipped; note the flip lives here,
 * in the phys_y formula, because on-screen horizontal is logical_x = 479 -
 * phys_y, not the phys_x line).
 */
static volatile uint32_t bench_read_calls;     /* read_cb invocations — LVGL polling proof */
static volatile uint32_t inject_polls_pressed; /* read_cb polls seen PRESSED during injection */
static volatile uint32_t inject_polls_total;
static volatile int32_t bench_last_lx, bench_last_ly; /* what read_cb handed LVGL */

/* The controller streams 'finger up' reports without a finger: every ghost
 * KEY(0) clears bench_raw_down and every ghost ABS pair overwrites the
 * coordinates, so an injection written into the raw state is erased within one
 * poll. The injected press gets its own channel - read_cb prefers it while
 * active; the production read path is untouched.
 */
static volatile bool inject_active;
static volatile bool inject_down;
static volatile int32_t inject_rx, inject_ry;

static bool bench_consume_transition(uint32_t now) {
    if (q_down_pending) {
        uint32_t lat = k_cyc_to_ms_floor32(now - q_down_cyc);

        q_down_pending = false;
        q_presented = true;
        if (lat > bench_lat_max_ms) {
            bench_lat_max_ms = lat;
        }
        return true;
    }

    if (q_presented) {
        if (q_up_pending) {
            q_up_pending = false;
            q_presented = false;
            return false;
        }
        return true; /* finger still down: hold the press */
    }

    q_up_pending = false; /* a release nobody pressed for (boot/ghost): drop it */
    return false;
}

static void bench_indev_read(lv_indev_t *indev, lv_indev_data_t *data) {
    ARG_UNUSED(indev);

    int32_t raw_x = inject_active ? inject_rx : bench_raw_cur_x;
    int32_t raw_y = inject_active ? inject_ry : bench_raw_cur_y;

    int32_t phys_x = (raw_x - 12) * 319 / 298;
    int32_t phys_y = (raw_y - 14) * 479 / 447;

    uint32_t now = k_cycle_get_32();

    if (bench_last_read_cyc != 0U) {
        uint32_t gap = k_cyc_to_ms_floor32(now - bench_last_read_cyc);

        if (gap > bench_gap_max_ms) {
            bench_gap_max_ms = gap;
        }
        bench_gap_last_ms = gap;
    }
    bench_last_read_cyc = now;

    bench_read_calls++;
    bench_last_lx = phys_x;
    bench_last_ly = phys_y;

    bool pressed;

    if (inject_active) {
        pressed = inject_down;
        inject_polls_total++;
        if (inject_down) {
            inject_polls_pressed++;
        }
    } else {
        pressed = bench_consume_transition(now);
    }

    data->point.x = (lv_coord_t)CLAMP(phys_x, 0, 319);
    data->point.y = (lv_coord_t)CLAMP(phys_y, 0, 479);
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

/* Inverse of bench_indev_read, for injecting a click at a logical point. */
/* Inverse of bench_indev_read's map (including its direction), so an injected
 * press lands where the forward map says it does — which is the point: the
 * injection exercises the same mapping a finger goes through.
 */
static void bench_raw_at_logical(int lx, int ly) {
    bench_raw_cur_y = 14 + ((479 - lx) * 447 / 479);
    bench_raw_cur_x = ly * 298 / 319 + 12;
}
#endif /* DT_HAS_CHOSEN(zephyr_touch) */

static volatile uint32_t flush_count; /* bumped from LVGL's render thread, read here: the
                                       * one word this file lets other threads write */

static void count_flush(lv_event_t *e) {
    (void)e;
    flush_count++;
}

static void lvgl_report(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(report_work, lvgl_report);

/* Panel-desync diagnostic (a19 responsiveness): the glass can sit frozen while
 * these cells show 23 fps — frames pushed fine, panel not latching them (a
 * stray in-band byte decodes as a command; errno stays 0). The host's
 * `panelrecover` bumps a request cell; here we re-init the panel and re-push
 * the shadow. The image returning proves the fault is panel-side, not content;
 * it not returning moves suspicion back onto the shadow/push path.
 */
static void recover_repaint(void *user_data) {
    lv_display_t *d = lv_display_get_default();

    ARG_UNUSED(user_data);
    if (d != NULL) {
        /* Full re-render, not just a shadow re-push: if the glass still shows
         * noise afterwards, the pixels were wrong before the bus too.
         */
        lv_obj_invalidate(lv_display_get_screen_active(d));
        lv_obj_invalidate(lv_layer_top());
    }
}

static void panel_recover_work(struct k_work *work) {
    int err = zmk_axs15231b_recover(disp_dev, false);

    ARG_UNUSED(work);
    bcell(AMP_BENCH_RECOVER_DONE_N, bench_cells->cell[AMP_BENCH_RECOVER_DONE_N] + 1U);
    bcell(AMP_BENCH_RECOVER_LAST_ERR, (uint32_t)err);
    (void)lv_async_call(recover_repaint, NULL);
}
K_WORK_DEFINE(panel_recover_work_item, panel_recover_work);

static void panel_recover_poll(void) {
    static uint32_t seen_req;

    if (!IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)) {
        return;
    }

    if (bench_cells->cell[AMP_BENCH_RECOVER_REQ] != seen_req) {
        seen_req = bench_cells->cell[AMP_BENCH_RECOVER_REQ];
        k_work_submit(&panel_recover_work_item);
    }
}

/* A live stamp and a clickable label on LVGL's TOP layer — top survives screen
 * switches, so the glass always carries evidence and the injection target always
 * exists. A number ticking there is a frame that was built, flushed and pushed
 * over the panel bus by this core; the hit label counting is the touch chain.
 *
 * Created via lv_async_call so it runs on LVGL's own thread — LVGL tolerates
 * calls from exactly one thread, and this image has two worth of threads.
 */
static lv_obj_t *stamp_label;
static lv_obj_t *hit_button;
static volatile uint32_t hit_count;

/* Where the chain breaks, seen from the widget side: bits accumulate for every
 * LVGL event the hit label receives — PRESSED 1, RELEASED 2, CLICKED 4,
 * PRESS_LOST 8, PRESS_KEEP_ON 16, GESTURE 32. 0 = the hit-test never reached
 * the label (geometry); 1|2 without 4 = the CLICKED wiring; 1|8 = press lost
 * (a scroll or another object grabbed it).
 */
static volatile uint32_t label_events;

#define LBL_EV_PRESSED 1U
#define LBL_EV_RELEASED 2U
#define LBL_EV_CLICKED 4U
#define LBL_EV_PRESS_LOST 8U
#define LBL_EV_SCROLL 16U
#define LBL_EV_GESTURE 32U

static void hit_clicked(lv_event_t *e) {
    hit_count++;
    label_events |= LBL_EV_CLICKED;
    lv_label_set_text_fmt(hit_button, "touch %u", hit_count);
}

static volatile uint32_t label_press_events; /* PRESSED count: per-event, not saturating */
static volatile uint32_t label_release_events;

static void hit_event_probe(lv_event_t *e) {
    switch (lv_event_get_code(e)) {
    case LV_EVENT_PRESSED:
        label_events |= LBL_EV_PRESSED;
        label_press_events++;
        break;
    case LV_EVENT_RELEASED:
        label_events |= LBL_EV_RELEASED;
        label_release_events++;
        break;
    case LV_EVENT_PRESS_LOST:
        label_events |= LBL_EV_PRESS_LOST;
        break;
    case LV_EVENT_SCROLL_BEGIN:
        label_events |= LBL_EV_SCROLL;
        break;
    case LV_EVENT_GESTURE:
        label_events |= LBL_EV_GESTURE;
        break;
    default:
        break;
    }
}

/* Timing comes from LVGL's own timer (the same clock the indev is polled
 * against): the system work queue here returned a k_msleep(700) after 238 ms,
 * so sleep-based windows prove nothing about what the indev saw.
 */
enum bench_phase {
    BENCH_CYCLE,
    BENCH_INJECT_PRE,
    BENCH_INJECT_PRESS,
    BENCH_INJECT_RELEASE,
    BENCH_INJECT_DONE,
    BENCH_ACTION,
    BENCH_ACTION_WAIT,
    BENCH_ANIM,
    BENCH_DONE,
};

/* Action-loop self-verify (runs once, between injection rounds and the load
 * animation): each step sends one semantic UI command UP and waits for the
 * host's echo in the DOWN mirror — the exact core1->core0->core1 path the
 * screens live on. A green cell proves the whole chain, so a screen action
 * silently doing nothing cannot pass as healthy. Every send recomputes from
 * the mirror, so retries and re-runs stay correct; every step restores what
 * it changed.
 */
#define ACT_FAIL(step, observed, expected)                                                         \
    (((step) << 24) | (((observed) & 0xFFFFU) << 8) | ((expected) & 0xFFU))
#define ACT_WAIT_TICKS 8U /* 1 s ticks: a round trip is ms; 8 s means it is gone */

static uint32_t act_bits;
static uint32_t act_step;
static uint32_t act_expected;
static bool act_sent;
static struct zmk_stats_config act_stats_restore;
static struct ui_d_clock_cfg act_clock_restore;

/* mirror value of the step's asserted field, encoded as a u32 */
static uint32_t act_poll(void) {
    switch (act_step) {
    case 0U:
        return zmk_ui_remote_highest_layer_active();
    case 1U:
        return zmk_ui_remote_pomo_running() ? 1U : 0U;
    case 2U:
        return zmk_ui_remote_stats_config_get()->metric_ids[0];
    default: {
        struct ui_d_clock_cfg cc;

        return zmk_ui_remote_clock_cfg(&cc) ? cc.layout : 0xFFU;
    }
    }
}

static bool act_ready(void) {
    struct ui_d_clock_cfg cc;

    switch (act_step) {
    case 0U:
        return zmk_ui_remote_keymap_layers() >= 2U;
    case 3U:
        return zmk_ui_remote_clock_cfg(&cc);
    default:
        return true;
    }
}

static void act_send(void) {
    switch (act_step) {
    case 0U: {
        uint8_t cur = zmk_ui_remote_highest_layer_active();
        uint8_t target = ((unsigned int)cur + 1U < zmk_ui_remote_keymap_layers()) ? cur + 1 : 1;

        act_expected = target;
        zmk_ui_remote_send_layer_to(target);
        break;
    }
    case 1U: {
        bool was = zmk_ui_remote_pomo_running();

        act_expected = was ? 0U : 1U;
        zmk_ui_remote_send_pomo_cmd(was ? UI_POMO_CANCEL : UI_POMO_START);
        break;
    }
    case 2U: {
        struct zmk_stats_config next = *zmk_ui_remote_stats_config_get();

        act_stats_restore = next;
        act_expected = (next.metric_ids[0] % (ZMK_STATS_ID_COUNT - 1U)) + 1U;
        next.metric_ids[0] = (uint8_t)act_expected;
        zmk_ui_remote_stats_config_set(&next);
        break;
    }
    default: {
        struct ui_d_clock_cfg cc;

        if (!zmk_ui_remote_clock_cfg(&cc)) {
            return;
        }
        act_clock_restore = cc;
        act_expected = (cc.layout + 1U) % ZMK_DISPLAY_CLOCK_LAYOUT_COUNT;
        cc.layout = (uint8_t)act_expected;
        zmk_ui_remote_send_clock_cfg_set(&cc);
        break;
    }
    }
    act_sent = true;
}

static void act_restore(void) {
    switch (act_step) {
    case 0U:
        zmk_ui_remote_send_layer_to(0);
        break;
    case 1U:
        if (zmk_ui_remote_pomo_running()) {
            zmk_ui_remote_send_pomo_cmd(UI_POMO_CANCEL);
        }
        break;
    case 2U:
        zmk_ui_remote_stats_config_set(&act_stats_restore);
        break;
    default:
        zmk_ui_remote_send_clock_cfg_set(&act_clock_restore);
        break;
    }
}

static void act_finish_step(bool ok) {
    if (ok) {
        act_bits |= BIT(act_step);
    } else {
        /* No LOG here: the UI core has no console. The cells below are the
         * log — `crash` prints the verdict and this encoding.
         */
        uint32_t observed = act_poll();

        bcell(AMP_BENCH_ACT_FAIL, ACT_FAIL(act_step, observed, act_expected));
    }
    if (act_sent) {
        act_restore();
        act_sent = false;
    }
    bcell(AMP_BENCH_ACT_RES, act_bits);
    act_step++;
}

/* Animation phase: the pipeline can only be priced under continuous content
 * change — a still screen proves the panel is quiet, not that it is fast. A
 * 33 ms LVGL timer moves the stamp label so LVGL invalidates ~30 times/s;
 * push-rate (fps) then rides the frame path, and the injection rounds repeat
 * on top of it: a click that lands mid-push is the responsiveness verdict. */
#define BENCH_ANIM_MS 10000U
static uint32_t anim_started_ms;
static volatile bool anim_on;

static void anim_tick(lv_timer_t *timer) {
    static uint32_t anim_frame;
    static int32_t drift;

    ARG_UNUSED(timer);
    if (!anim_on) {
        return;
    }

    anim_frame++;
    drift = (int32_t)(anim_frame % 320U) - 160;
    lv_label_set_text_fmt(stamp_label, "anim %u f%u p%u", anim_frame % 1000U, flush_count,
                          (unsigned)press_count);
    lv_obj_set_style_translate_x(stamp_label, drift, 0);
}

static enum bench_phase phase = BENCH_CYCLE;
static uint32_t phase_ticks;
static uint32_t screen_i;
static uint32_t hits_before;
static uint32_t press_i;
static uint32_t cycle_id_bits; /* [3:0] goto landed on i, [11:8] find(name) rank ok */

/* Bus-vs-content discriminator for a glass that shows noise even cold. Cell
 * AMP_BENCH_PAT: 0xffffffff off; 0..4 = solid colour through the full LVGL
 * route (render -> merge -> push); 0x100..0x104 = the same colour painted
 * straight into the driver's shadow and pushed, LVGL parked so the shadow
 * stays pure. Noise under the direct paint is bus or panel; clean direct
 * with noisy LVGL route is the render/merge path. Runs on the LVGL thread
 * (from the stamp timer), so touching LVGL objects here is legal.
 */
#define AMP_PAT_OFF 0xFFFFFFFFU
#define AMP_PAT_DIRECT 0x100U

/* Wire-order RGB565: the frame chain carries LVGL's RGB565_SWAPPED emission
 * (pre-byte-swapped), so a plain 565 value here arrives channel-mangled.
 * Swapped: red 0xF800 -> 0x00F8, green 0x07E0 -> 0xE007, blue 0x001F -> 0xF800. */
static const uint16_t pat565[] = {0x00F8, 0xE007, 0xF800, 0xFFFF, 0x0000};
static const uint32_t pathex[] = {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF, 0x000000};
static lv_obj_t *pat_overlay;
static uint32_t pat_active = AMP_PAT_OFF;

static void pat_restore(void) {
    lv_display_t *d = lv_display_get_default();

    if (pat_overlay != NULL) {
        lv_obj_delete(pat_overlay);
        pat_overlay = NULL;
    }
    pat_active = AMP_PAT_OFF;
    anim_on = phase == BENCH_ANIM;
    if (d != NULL) {
        /* The shadow holds pattern pixels: force a full re-render to replace them. */
        lv_obj_invalidate(lv_display_get_screen_active(d));
        lv_obj_invalidate(lv_layer_top());
    }
}

static void bench_pat_tick(void) {
    uint32_t want = AMP_PAT_OFF;

    if (IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)) {
        want = bench_cells->cell[AMP_BENCH_PAT];
    }

    if ((want < ARRAY_SIZE(pat565)) ||
        ((want >= AMP_PAT_DIRECT) && (want < AMP_PAT_DIRECT + ARRAY_SIZE(pat565)))) {
        /* valid request */
    } else {
        want = AMP_PAT_OFF;
    }

    if (want == AMP_PAT_OFF) {
        if (pat_active != AMP_PAT_OFF) {
            pat_restore();
        }
        return;
    }

    /* Pattern owns the glass: park the load generator so nothing merges over it. */
    anim_on = false;
    pat_active = want;

    if (want >= AMP_PAT_DIRECT) {
        uint32_t rd = 0;
#if IS_ENABLED(CONFIG_AXS15231B_SHADOW_FB)
        int err = zmk_axs15231b_bench_pattern(disp_dev, pat565[want - AMP_PAT_DIRECT], &rd);
#else
        int err = -ENOTSUP; /* pattern paint needs the shadow frame */
#endif

        if (IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)) {
            bcell(AMP_BENCH_PAT_ERR, (uint32_t)err);
            bcell(AMP_BENCH_PAT_RD, rd);
        }
        if (pat_overlay != NULL) {
            lv_obj_delete(pat_overlay);
            pat_overlay = NULL;
        }
        return;
    }

    if (pat_overlay == NULL) {
        pat_overlay = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(pat_overlay);
        lv_obj_set_size(pat_overlay, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_opa(pat_overlay, LV_OPA_COVER, 0);
    }
    lv_obj_set_style_bg_color(pat_overlay, lv_color_hex(pathex[want]), 0);
    lv_obj_move_foreground(pat_overlay);
}

static void bench_step(void) {
    uint32_t total = (uint32_t)zmk_display_screen_count();

    if (total == 0U) {
        return; /* screen manager not initialised yet — retry next tick */
    }

    phase_ticks++;

    switch (phase) {
    case BENCH_CYCLE:
        if (screen_i >= total) {
            phase = BENCH_INJECT_PRE;
            phase_ticks = 0;
            break;
        }
        if (phase_ticks == 1U) {
            zmk_display_screen_goto((int)screen_i);
        }
        if (phase_ticks >= 3U) {
            lv_display_t *d = lv_display_get_default();
            lv_obj_t *scr = d != NULL ? lv_display_get_screen_active(d) : NULL;

            uint32_t kids = scr != NULL ? lv_obj_get_child_count(scr) : 0U;

            report(AMP_SPARE_CHILDREN, kids);
            if (zmk_display_screen_current() == (int)screen_i) {
                cycle_id_bits |= 1U << screen_i;
            }
            {
                static const char *const rank_names[] = {"clock", "pomodoro", "stats", "keymap"};

                for (uint32_t r = 0U; r < ARRAY_SIZE(rank_names); r++) {
                    if (zmk_display_screen_find(rank_names[r]) == (int)r) {
                        cycle_id_bits |= 1U << (8U + r);
                    }
                }
            }
            report(AMP_SPARE_INDEV_PX, cycle_id_bits);
            report(AMP_SPARE_CYCLE, (screen_i << 8) | total);
            screen_i++;
            phase_ticks = 0;
        }
        break;

    case BENCH_INJECT_PRE:
        /* A ghost may have left LVGL believing a finger is down; the injected
         * press would then read as a drag, and a drag never fires CLICKED.
         */
        hits_before = hit_count;
        press_i = 0;
        inject_active = false;
        if (phase_ticks >= 3U) {
            phase = BENCH_INJECT_PRESS;
            phase_ticks = 0;
        }
        break;

    case BENCH_INJECT_PRESS:
        if (phase_ticks == 1U) {
            /* The hit label sits at BOTTOM_MID with pad; (240, 272) is its
             * centre in the logical 480x320 space.
             */
            bench_raw_at_logical(240, 272);
            inject_rx = bench_raw_cur_x;
            inject_ry = bench_raw_cur_y;
            inject_down = true;
            inject_active = true;
        }
        if (phase_ticks >= 3U) {
            inject_down = false; /* active stays: release must land on the point */
            phase = BENCH_INJECT_RELEASE;
            phase_ticks = 0;
        }
        break;

    case BENCH_INJECT_RELEASE:
        if (phase_ticks >= 3U) {
            report(AMP_SPARE_TOUCH_EV, ((uint32_t)(label_press_events & 0x3FFU) << 22) |
                                           ((uint32_t)(label_release_events & 0x3FFU) << 12) |
                                           (inject_polls_pressed & 0xFFFU));
            inject_active = false;
            press_i++;
            phase = press_i < 2U ? BENCH_INJECT_PRESS : BENCH_INJECT_DONE;
            phase_ticks = 0;
        }
        break;

    case BENCH_INJECT_DONE:
        /* verdict = 0x100 | clicks landed; a cell of 0 stays "never completed"
         * so a clean zero-land result cannot read as "still pending".
         */
        report(AMP_SPARE_INJECT, 0x100U | (hit_count - hits_before));
        act_step = 0U;
        phase = BENCH_ACTION;
        phase_ticks = 0;
        break;

    case BENCH_ACTION:
        if (act_step >= 4U) {
            act_bits |= AMP_ACT_DONE;
            bcell(AMP_BENCH_ACT_RES, act_bits);
            anim_on = true; /* load + injection rounds resume; actions never repeat */
            anim_started_ms = k_uptime_get_32();
            phase = BENCH_ANIM;
            phase_ticks = 0;
            break;
        }
        if (!act_ready()) {
            if (phase_ticks >= ACT_WAIT_TICKS) {
                act_expected = 0U; /* mirror never arrived at all */
                act_finish_step(false);
            }
            break;
        }
        act_send();
        phase = BENCH_ACTION_WAIT;
        phase_ticks = 0;
        break;

    case BENCH_ACTION_WAIT: {
        bool settled = false;

        if (act_poll() == act_expected) {
            act_finish_step(true);
            settled = true;
        } else if (phase_ticks >= ACT_WAIT_TICKS) {
            act_finish_step(false);
            settled = true;
        }
        if (settled) {
            phase = BENCH_ACTION;
            phase_ticks = 0;
        }
        break;
    }

    case BENCH_ANIM:
        /* Steady load forever; every ~10 s slip in a click round to re-prove
         * taps land mid-animation, then return to load.
         */
        if (k_uptime_get_32() - anim_started_ms > BENCH_ANIM_MS) {
            phase = BENCH_INJECT_PRE;
            phase_ticks = 0;
        }
        break;

    case BENCH_DONE:
        break;
    }
}

static volatile uint32_t stamp_move_ms;

/* 1 Hz on the LVGL thread, with the stamp: copy the panel driver's frame-path
 * prices into the shared bench cells and compute per-window rates. µs sums
 * wrap; plain u32 diffs are wrap-safe. A window's lag cell is the age of the
 * bench's last screen move when a push completed after it — animation-to-
 * pixels, ± one in-flight frame. */
static void bench_stats_tick(void) {
    static uint32_t last_ms;
    static uint32_t last_push_n;
    static uint32_t last_push_us_sum;
    static uint32_t last_merge_n;

    uint32_t now = k_uptime_get_32();
    uint32_t window = now - last_ms;
    uint32_t dn = zmk_axs_stats.push_n - last_push_n;
    uint32_t dus = zmk_axs_stats.push_us_sum - last_push_us_sum;
    uint32_t dmerge = zmk_axs_stats.merge_n - last_merge_n;

    bcell(AMP_BENCH_MAGIC_CELL, AMP_BENCH_MAGIC);
    bcell(AMP_BENCH_PUSH_N, zmk_axs_stats.push_n);
    bcell(AMP_BENCH_PUSH_US_LAST, zmk_axs_stats.push_us_last);
    bcell(AMP_BENCH_PUSH_US_MAX, zmk_axs_stats.push_us_max);
    bcell(AMP_BENCH_PUSH_US_SUM, zmk_axs_stats.push_us_sum);
    bcell(AMP_BENCH_FPS_PUSH, window > 0U ? (dn * 1000U) / window : 0U);
    bcell(AMP_BENCH_FPS_ANIM, window > 0U ? (dmerge * 1000U) / window : 0U);
    bcell(AMP_BENCH_PUSH_US_AVG, dn > 0U ? dus / dn : 0U);
    bcell(AMP_BENCH_WINDOW_MS, window);
    bcell(AMP_BENCH_MERGE_N, zmk_axs_stats.merge_n);
    bcell(AMP_BENCH_MERGE_US_MAX, zmk_axs_stats.merge_us_max);
    bcell(AMP_BENCH_TRANSPOSE_US_MAX, zmk_axs_stats.transpose_us_max);
    bcell(AMP_BENCH_GAP_MAX_MS, bench_gap_max_ms);
    bcell(AMP_BENCH_LG1, bench_gap_last_ms);
    bcell(AMP_BENCH_LAT_MAX_MS, bench_lat_max_ms);

    if (stamp_move_ms != 0U && pat_active == AMP_PAT_OFF &&
        zmk_axs_stats.push_done_ms > stamp_move_ms) {
        uint32_t lag = zmk_axs_stats.push_done_ms - stamp_move_ms;

        /* A push completing before the first post-move render even queued reads
         * as an enormous negative wrap; nothing real takes more than seconds. */
        if (lag < 10000U && lag > bench_cells->cell[AMP_BENCH_LAG_MS]) {
            bcell(AMP_BENCH_LAG_MS, lag);
        }
    }

    last_ms = now;
    last_push_n = zmk_axs_stats.push_n;
    last_push_us_sum = zmk_axs_stats.push_us_sum;
    last_merge_n = zmk_axs_stats.merge_n;
}

static void stamp_tick(lv_timer_t *timer) {
    static bool head_start_done;
    static uint32_t head_start_ticks;
    lv_point_t pt = {0xFFFF, 0xFFFF};
    lv_indev_t *indev = lv_indev_get_next(NULL);

    panel_recover_poll();
    bench_pat_tick();

    if (pat_active != AMP_PAT_OFF) {
        if (IS_ENABLED(CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK)) {
            bench_stats_tick();
        }
        return; /* pattern owns the glass: stamp and phase machine stay out of it */
    }

    if (IS_ENABLED(CONFIG_ZMK_TAB1A_APPCPU_BENCH_STAMP)) {
        while (indev != NULL) {
            if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
                lv_indev_get_point(indev, &pt);
                break;
            }
            indev = lv_indev_get_next(indev);
        }

        lv_label_set_text_fmt(stamp_label, "core1 f%u t%u,%u p%u", flush_count, (unsigned)pt.x,
                              (unsigned)pt.y, (unsigned)press_count);
        stamp_move_ms = k_uptime_get_32();
    }

    if (IS_ENABLED(CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK)) {
        bench_stats_tick();
    }

    if (!IS_ENABLED(CONFIG_ZMK_TAB1A_APPCPU_BENCH_STAMP)) {
        return; /* real device: the screens own the glass, no phase machine */
    }

    if (!head_start_done) {
        if (++head_start_ticks < 4U) {
            return; /* let the display settle before the first goto */
        }
        head_start_done = true;
    }

    bench_step();
}

static void stamp_make(void *user_data) {
    lv_obj_t *top = lv_layer_top();

    if (stamp_label != NULL) {
        return;
    }

    if (IS_ENABLED(CONFIG_ZMK_TAB1A_APPCPU_BENCH_STAMP)) {
        stamp_label = lv_label_create(top);
        lv_label_set_text(stamp_label, "core1 f0");
        /* Explicit gray: the theme default is near-black and this image's screens
         * paint a black background, which made the bench overlay invisible.
         */
        lv_obj_set_style_text_color(stamp_label, lv_color_hex(0x9CA3AF), 0);
        lv_obj_align(stamp_label, LV_ALIGN_TOP_RIGHT, -4, 4);

        hit_button = lv_label_create(top);
        lv_label_set_text(hit_button, "touch 0");
        lv_obj_set_style_text_color(hit_button, lv_color_hex(0x9CA3AF), 0);
        lv_obj_add_flag(hit_button, LV_OBJ_FLAG_CLICKABLE);
        /* Generous hit pad so "did the click land" is never a target-size question;
         * faint outline so the clickable extent is visible on the glass.
         */
        lv_obj_set_style_pad_all(hit_button, 20, 0);
        lv_obj_set_style_border_width(hit_button, 1, 0);
        lv_obj_set_style_border_color(hit_button, lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(hit_button, LV_ALIGN_BOTTOM_MID, 0, -24);
        lv_obj_add_event_cb(hit_button, hit_clicked, LV_EVENT_CLICKED, NULL);
        lv_obj_add_event_cb(hit_button, hit_event_probe, LV_EVENT_PRESSED, NULL);
        lv_obj_add_event_cb(hit_button, hit_event_probe, LV_EVENT_RELEASED, NULL);
        lv_obj_add_event_cb(hit_button, hit_event_probe, LV_EVENT_PRESS_LOST, NULL);
        lv_obj_add_event_cb(hit_button, hit_event_probe, LV_EVENT_SCROLL_BEGIN, NULL);
        lv_obj_add_event_cb(hit_button, hit_event_probe, LV_EVENT_GESTURE, NULL);

        lv_timer_create(anim_tick, 33, NULL);
    }

    lv_timer_create(stamp_tick, 1000, NULL);

#if DT_HAS_CHOSEN(zephyr_touch)
    {
        lv_indev_t *indev = lv_indev_create();

        if (indev != NULL) {
            lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
            lv_indev_set_read_cb(indev, bench_indev_read);
        }
    }
#endif
}

static bool flush_cb_added;

static void lvgl_report(struct k_work *work) {
    lv_display_t *disp;

    report(AMP_SPARE_PROGRESS, AMP_PROGRESS_MAGIC);
    report(AMP_SPARE_REPORTS, reported(AMP_SPARE_REPORTS) + 1U);
    report(AMP_SPARE_LV_TICK, lv_tick_get());

    disp = lv_display_get_default();

#if DT_HAS_CHOSEN(zephyr_display)
    /* Register once, and here rather than at init: LVGL creates the display object only
     * inside lvgl_init, after this work's first possible run. A display event is the only
     * flush signal LVGL exposes publicly, and FLUSH_FINISH fires after the flush callback
     * returned — so a nonzero count is a frame that reached the panel driver, not merely a
     * render attempt.
     */
    if (disp != NULL && !flush_cb_added) {
        flush_cb_added = true;
        lv_display_add_event_cb(disp, count_flush, LV_EVENT_FLUSH_FINISH, NULL);
        lv_async_call(stamp_make, NULL);
    }

    report(AMP_SPARE_DEV_READY, device_is_ready(disp_dev) ? 1U : 0U);
    report(AMP_SPARE_DEV_INIT, disp_dev->state->init_res);

#if IS_ENABLED(CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK)
    /* Panel driver's last frame: [stage:8][xfer_mode:8][cmd:8][errno:8]; stage 3 =
     * frame entered (a healthy stream), 1/2 = which call failed.
     */
    extern uint32_t zmk_axs_trace;

    report(AMP_SPARE_TRACE, zmk_axs_trace);
#endif
#endif

    report(AMP_SPARE_DISP, disp != NULL ? 1U : 0U);
    if (disp != NULL) {
        lv_obj_t *screen = lv_display_get_screen_active(disp);

        report(AMP_SPARE_CHILDREN, screen != NULL ? lv_obj_get_child_count(screen) : 0U);
    }
    report(AMP_SPARE_FLUSHES, flush_count);

#if DT_HAS_CHOSEN(zephyr_touch)
    /* what read_cb handed LVGL, not what LVGL stored — the split point of the
     * bug: (last_lx, last_ly) are mine, INDEV_PX is LVGL's stored point.
     */
    report(AMP_SPARE_TOUCH_EV, ((uint32_t)(uint16_t)bench_last_ly << 16) | (uint16_t)bench_last_lx);
    report(AMP_SPARE_PRESSES, press_count);

    {
        lv_indev_t *indev = lv_indev_get_next(NULL);
        uint32_t ptr_count = 0;
        uint32_t diag = MIN(bench_read_calls, 0xFFFU); /* read_cb poll count (mod 4096) */

        while (indev != NULL) {
            if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
                ptr_count++;
                if (ptr_count == 1U) {
                    if (lv_indev_get_read_cb(indev) == bench_indev_read) {
                        diag |= 1U << 24;
                    }
                }
            }
            indev = lv_indev_get_next(indev);
        }
        diag |= (ptr_count & 0xFU) << 12;
        report(AMP_SPARE_INDEV_DIAG, diag);
    }
#endif

    /* The init cell (a proven 0) carries the hit label's event bitmap. */
    report(AMP_SPARE_DEV_INIT, label_events);

    k_work_schedule(&report_work, K_SECONDS(5));
}

static int ui_core_check(void) {
    /* Announce presence first: a magic here with no `slice` value means the check started and
     * faulted partway, which is a different answer from never having run at all.
     */
    report(AMP_SPARE_PROGRESS, AMP_PROGRESS_MAGIC);

    /* Shared memory survives a reset; a max-style cell would otherwise carry
     * the previous image's (or an old firmware's) worst case into this run.
     */
    if (IS_ENABLED(CONFIG_ZMK_TAB1A_CRUMB)) {
        for (unsigned int i = 0; i < ARRAY_SIZE(bench_cells->cell); i++) {
            bench_cells->cell[i] = 0U;
        }
        /* Pattern off must be the post-reset value too: 0 is a valid request
         * (red via the LVGL route) and must not self-arm from stale shm.
         */
        bench_cells->cell[AMP_BENCH_PAT] = 0xFFFFFFFFU;
    }

    /* Deliberately not returned: an error from SYS_INIT panics the core, which would replace a
     * verdict with a second mystery. The code lands in the `slice` cell instead.
     */
    (void)slice_check();

    k_work_schedule(&report_work, K_SECONDS(2));

    return 0;
}

/* Must run before anything touches the slice, so a bad address is attributed to this check
 * (with the faulting address in the crash record) rather than showing up as a core stopped
 * inside someone else's init: LVGL's own init is APPLICATION/CONFIG_LV_Z_INIT_PRIORITY (90)
 * and it initialises the heap pool that lives in this slice. */
SYS_INIT(ui_core_check, POST_KERNEL, 05);
