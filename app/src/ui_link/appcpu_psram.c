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

#include "crumb_shm.h"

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

static void bench_raw_input_cb(struct input_event *evt, void *user_data) {
    ARG_UNUSED(user_data);

    if (evt->type == INPUT_EV_ABS) {
        if (evt->code == INPUT_ABS_X) {
            bench_raw_cur_x = evt->value;
        } else if (evt->code == INPUT_ABS_Y) {
            bench_raw_cur_y = evt->value;
        }
    } else if (evt->type == INPUT_EV_KEY && evt->code == INPUT_BTN_TOUCH) {
        bench_raw_down = evt->value != 0;
        if (evt->value != 0) {
            press_count++;
        }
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

static void bench_indev_read(lv_indev_t *indev, lv_indev_data_t *data) {
    ARG_UNUSED(indev);

    int32_t raw_x = inject_active ? inject_rx : bench_raw_cur_x;
    int32_t raw_y = inject_active ? inject_ry : bench_raw_cur_y;

    int32_t phys_x = (raw_x - 12) * 319 / 298;
    int32_t phys_y = (raw_y - 14) * 479 / 447;

    bench_read_calls++;
    bench_last_lx = phys_x;
    bench_last_ly = phys_y;
    if (inject_active) {
        inject_polls_total++;
        if (inject_down) {
            inject_polls_pressed++;
        }
    }

    data->point.x = (lv_coord_t)CLAMP(phys_x, 0, 319);
    data->point.y = (lv_coord_t)CLAMP(phys_y, 0, 479);
    data->state = (inject_active ? inject_down : bench_raw_down) ? LV_INDEV_STATE_PRESSED
                                                                 : LV_INDEV_STATE_RELEASED;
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
 * PRESS_LOST 8, SCROLL_BEGIN 16, GESTURE 32. 0 = the hit-test never reached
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
    BENCH_DONE,
};

static enum bench_phase phase = BENCH_CYCLE;
static uint32_t phase_ticks;
static uint32_t screen_i;
static uint32_t hits_before;
static uint32_t press_i;
static uint32_t cycle_id_bits; /* [3:0] goto landed on i, [11:8] find(name) rank ok */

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
        phase = BENCH_DONE;
        break;

    case BENCH_DONE:
        break;
    }
}

static void stamp_tick(lv_timer_t *timer) {
    static bool head_start_done;
    static uint32_t head_start_ticks;
    lv_point_t pt = {0xFFFF, 0xFFFF};
    lv_indev_t *indev = lv_indev_get_next(NULL);

    while (indev != NULL) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            lv_indev_get_point(indev, &pt);
            break;
        }
        indev = lv_indev_get_next(indev);
    }

    lv_label_set_text_fmt(stamp_label, "core1 f%u t%u,%u p%u", flush_count, (unsigned)pt.x,
                          (unsigned)pt.y, (unsigned)press_count);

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
                lv_point_t pt;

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
