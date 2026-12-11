# How display and touch work on the two cores — and why the screen felt unresponsive

Coban Tab 1a, AMP pair (a19 stage 2). Every number below comes from a build
log, a `crash` console verdict, or a `.config`/source reference cited inline.
Deeper history: [`appcpu-amp-findings.md`](appcpu-amp-findings.md); this file
is the map of the running system.

**§§0–6 describe the shape as first measured; §7 records the fix that was
then built and bench-verified** (shadow framebuffer + partial rendering +
async push + a leaner PIO feed, then panel-paced sweeps, §7.7): **22–23 fps
sustained, taps never lost, touch never blocked by a push** — glass-verified.
Read §7 for the current state of the code; §7.6 before trusting any display
metric.

## 0. TL;DR

- **Everything you see and touch runs on core 1 — in the stage-2 shapes
  (`tab1a-amp-ui` / `tab1a-amp-shadow`).** The UI image owns LVGL, the panel,
  the touch controller, the backlight. (Touch on **core 0** is correct for
  two other shapes: the product single-image build, and the stage-1
  `tab1a-amp` pair.) Core 0 runs normal ZMK and owns flash, PSRAM bring-up,
  USB/console and the mailbox "UI bus" — the screens render from its mirror
  and send actions back over it.
- **The original slowness was a whole-screen job per update:** full-refresh
  mode redraws all 153,600 px on any change and pushes **307,200 B** per
  frame over a bus running in its slowest legal mode — GDMA cannot read core
  1's PSRAM framebuffers (the PSRAM driver belongs to core 0), so the panel
  ran **no DMA, no interrupt**, CPU-fed: **1.4–2.3 fps**, and LVGL blocked
  (touch unsampled) for 430–700 ms per push. Taps inside a blind window were
  lost outright.
- **The product single-image build never had this** (core 0 owns PSRAM there,
  DMA + interrupt mode work, ~60 ms/frame). The bench shape traded that speed
  for proving LVGL can live on core 1 at all.
- **§7 fixed it and it is measured:** partial rendering into a PSRAM *shadow
  framebuffer*, flush returns in ≤5 ms (a CPU merge, no bus), one proven
  full-frame RAMWR streams asynchronously on a low-priority queue, the bench
  indev queues transitions, and the PIO feed got leaner (`patches/0019`):
  sustained **22–23 fps**, worst event→poll latency **0 ms**, steady indev gap
  **~40 ms**, both injected clicks landing mid-push.
- **§9 tried three tiers to push swipes further; the glass and the memory map
  rejected two.** The double-buffered shadow (Tier 3) *caused* the tearing/jumping
  (alternating merge frames under LVGL PARTIAL leave stale regions). The GDMA-fed
  push (Tier 2) re-tested clean on the single-buffer shape — no hang under
  periodic full-screen load, push ~27 ms vs PIO ~37 ms — but the GDMA path costs
  **~9 KB of DRAM** (core-1 heap 9.6 → 0.5 KB) for a swipe that is render-bound
  anyway: **NO-GO**. What survived — single buffer + PIO + 10 ms refresh / `-O2` —
  is glass-verified stable. The circle renders in ~10 ms and *looks normal* at its
  10 Hz design rate; a full-screen swipe renders in **64–83 ms** — that render,
  not the bus, is the wall (§9.3, §9.6).

## 1. Who owns what today

Two independent Zephyr images, flashed as a pair (`./flash.sh tab1a-amp`:
APPCPU UI image into the `image-0-appcpu` partition first, then the PROCPU
host at `0x0` — an MBOX-enabled host refuses to boot against an empty appcpu
partition).

| Concern | core 0 (host, PROCPU) | core 1 (UI, APPCPU) |
|---|---|---|
| ZMK firmware (keymap, behaviors, USB HID) | yes | no |
| LVGL + `screen_mgr` (splash, clock, pomodoro, stats, keymap) | no | **yes** |
| Panel (`axs15231b`), backlight (`ledc0`) | disabled | **yes** |
| Touch (`axs15231b_touch@3b` on `i2c0`) | disabled | **yes** |
| Flash controller, NVS, settings | **yes** | no — `CONFIG_NVS/FLASH/SETTINGS` are not in the UI image at all |
| PSRAM bring-up (`CONFIG_ESP_SPIRAM=y`, 8 MB octal @80 MHz) | **yes** | no — core 1 uses a fixed 2 MB slice at `0x3c200000` with its own MMU mapping |
| Assets (`CONFIG_ZMK_ASSETS`) | yes | off (`assets.c` binds the flash controller, which is core 0's) |
| Console (USB-JTAG) | **yes** — core 1 prints nothing; its state is exported through shared cells read by `crash` | no |
| Mailbox UI bus (`ui_link`) | client (READY/POSITION/LAYER/KEYMAP/BATTERY/… proven 582/582 frames) | server; screens render from its mirror and send actions back up — the loop self-verifies (`crash` → `actions 0x8f`) |

Peripherals the UI core owns are **hard-disabled in the host's devicetree**
(`bringup/tab1a-amp-procpu-periph-off.overlay`): on ESP32-S3 interrupt sources
route per core through a matrix both images would program, and whichever ISR
runs first consumes the one shared status register — so `i2c0`/`ledc0`/`spi2`
exist in exactly one image (stage-2 builders only; stage 1 and the product
build keep them on core 0).

```mermaid
flowchart TB
    subgraph C0["core 0 — host image (PROCPU)"]
        H1["ZMK firmware<br/>keymap · behaviors · USB HID"]
        H2["settings · NVS · flash driver<br/>owns the flash controller"]
        H3["PSRAM bring-up<br/>8 MB octal @ 80 MHz"]
        H4["USB-JTAG console<br/>crash prints both cores"]
    end
    subgraph C1["core 1 — UI image (APPCPU)"]
        V1["LVGL v9 + screen_mgr<br/>clock · pomodoro · stats · keymap"]
        V2["display thread prio -2<br/>10 ms tick → lv_timer_handler"]
        V3["flush thread prio 6<br/>spins for the whole transfer"]
        V4["touch driver<br/>10 ms i2c poll, own workqueue"]
    end
    subgraph HW["shared silicon"]
        M1["SPI0 / MSPI bus @ 40 MHz<br/>flash ✚ PSRAM ✚ panel — one physical bus"]
        M2["PSRAM slice 2 MB @ 0x3c200000<br/>VDBs + 1 MB LVGL pool + rotate frame"]
        M3["AXS15231B glass<br/>320×480 portrait, logical 480×320"]
        M4["AXS touch @ i2c0 0x3b<br/>no INT line → must poll"]
        M5["mailbox — UI bus<br/>state messages, heartbeat"]
    end
    V1 --> V2 --> V3 --> M1 --> M3
    M4 --> V4 --> V1
    H2 --> M1
    H3 --> M2
    H1 <-. "mbox frames" .-> M5
```

The bus fact matters everywhere: `CONFIG_SOC_MEMSPI_CORE_CLK_SHARED_WITH_PSRAM=y`
— flash, PSRAM **and the panel** are users of the same SPI0/MSPI controller.
Every panel byte arbitrates against every flash XIP and PSRAM cache miss on
both cores.

## 2. A frame's journey (core 1 only) — the original shape, priced

Config that shaped it: `LV_Z_FULL_REFRESH=y` (with two full PSRAM VDBs every
invalidation redraws everything; flush size always 307,200 B, never a dirty
rect), `LV_DEF_REFR_PERIOD=33`, `LV_Z_FLUSH_THREAD=y` (prio 6), pool 1 MB;
ZMK's display workqueue is a **cooperative (-2)** thread ticking
`lv_timer_handler` every 10 ms.

Why each stage was heavier than it looks:

1. **Rotation is software, twice over.** Glass is portrait, UI landscape
   (`rotation = <90>`); the driver rotates landscape → `axs_rotate_frame`
   (PSRAM, 300 KB) strip by strip — ~15–20 ms at PSRAM's ~36 KB/ms writes /
   ~59 KB/ms reads.
2. **The CPU-fed push, by necessity.** The mspi driver decides DMA solely
   from the DT `dma-enabled` property; `dma_reachable()` refuses PSRAM in the
   UI image (`MSPI_ESP32_PSRAM_DMA` depends on host-owned `CONFIG_ESP_SPIRAM`),
   so the bench runs no `dma-enabled` **and** `CONFIG_AXS15231B_FORCE_PIO=y`
   together (the pair is load-bearing — one without the other is ENOMEM or
   `-ENOTSUP`). And with `CONFIG_MSPI_ESP32_INTERRUPT=n` the flush thread
   **poll-spins** the whole transfer (core 1 never gets the panel's
   completion interrupt — see `appcpu-amp-findings.md` §Peripheral
   ownership). A CPU-fed FIFO moves ≈5 MB/s at quad 1-1-4: ≈60 ms of pure bus
   time per frame at the theoretical best; measured full cycle was 430–700 ms
   (feeding + rotation + rendering + bus arbitration dominate; per-step split
   came with §7's cells).
3. **The bench guarantees a flush per second** (1 Hz debug stamp → full-frame
   cycle even at idle). Instrumentation, not product behaviour.

PSRAM slice holding it all: 2 × ~300 KB VDBs + 1 MB LVGL pool + 300 KB rotate
frame + glue = **1,974,272 B of 2,097,152 B** (before §7 shrank the VDBs).

## 3. A tap's journey (core 1 only)

No INT line to the digitizer, so the touch driver **polls i2c0 every 10 ms**
on its own workqueue (`axs15231b_touch.c`, `AXS_TOUCH_POLL_PERIOD_MS=10`;
controller engine ~50 Hz; soft-reset watchdog for stream freezes). Each poll
emits Zephyr input events (`ABS_X/ABS_Y` + `BTN_TOUCH`).

Exactly **one** pointer indev may exist: `screen_mgr`'s product
`zmk_ui_indev_init()` is gated off in bench builds
(`CONFIG_ZMK_TAB1A_APPCPU_SKIP_UI_INDEV`, default n) because two pointer
indevs interleave PRESSED/PRESS_LOST and no click ever closes. Coordinate
chain:

| space | axes | who maps |
|---|---|---|
| raw digitizer | portrait, dead zones: x 12..310, y 14..461 | — |
| physical portrait | x 0..319, y 0..479 | indev read linear map |
| logical landscape | x 0..479, y 0..319 | LVGL `lv_display_rotate_point` (ROT_90) on **every** read: `logical = (479 − phys_y, phys_x)` |

Two standing facts: a mirrored long axis is invisible to injection that
inverts the same map (only a real finger catches it — fixed, `479 − phys_y`),
and the controller streams **phantom ABS/KEY reports with no finger** (402
phantom `BTN_TOUCH` downs in one untouched boot) — driver-layer filtering is
open (§6 #6).

## 4. Why it felt unresponsive — the original budget

| stage | cost / cadence | evidence |
|---|---|---|
| digitizer → input event | ≤10 ms | `AXS_TOUCH_POLL_PERIOD_MS=10` |
| event → LVGL sees it | ≤~33 ms *when not blocked* | `LV_DEF_REFR_PERIOD=33` |
| widget responds (draw) | full-screen re-render into PSRAM VDB | `LV_Z_FULL_REFRESH=y` |
| flush queue + transfer | **430–700 ms** | measured 1.4–2.3 flushes/s (`crash`) |
| indev visibility during flush | **none — the thread is blocked** | `lvgl_wait_cb` → `k_sem_take(&flush_complete, K_FOREVER)` (`zephyr/modules/lvgl/lvgl_display.c`) |

The flush blocked LVGL's display thread on a semaphore, so touch was not
sampled for 430–700 ms at a time; **a tap whose press *and* release fall
inside one blind window is never seen at all** ("sometimes dead"), while the
serial full-frame queue produced the "responds half a second later" half —
~0.5–1.5 s tap-to-pixel in a lucky window. For contrast the product
single-image build (`CONFIG_ESP_SPIRAM=y` + `CONFIG_MSPI_DMA=y` + interrupts,
where the PSRAM-GDMA reachability rule passes) prices a full frame at ~61 ms
(`screen_mgr.c`). All of it is what §7 removed.

## 5. How core 0 can steal core 1's frames

All three big memory peripherals share SPI0/MSPI, so core 0's work touches
the display path two ways:

- **Cache-down parking (fixed for reads).** Every legacy `esp_flash_read()`
  suspends the flash cache on *both* cores — core 1 freezes mid-render.
  Pre-fix boot: **19,650 ops / 6,048 ms parked** (27,932 / 31,234 ms on dirty
  NVS). `patches/0018` (read window) → **3 ops / 9 ms**. Writes/erases still
  park (worst op 6–10 ms ≈ a quarter frame — survivable); all writes are
  core 0's (the UI image has no flash driver), so settings churn shows on the
  glass as short freezes. Details: `appcpu-amp-findings.md` §Flash-op
  barrier.
- **Bus arbitration (per-byte, always).** During a push, every PSRAM cache
  miss from either core arbitrates against the panel's FIFO refills — a
  silent tax inside the frame cycle; the product build pays it too.

The UI bus itself costs nothing measurable, and feeds the screens; the assets
seam (host→core-1 images) is the part still open.

## 6. Fix list — status

Done (all details and numbers in §7): 1 per-step instrumentation; 2 partial
rendering — *into a shadow framebuffer* (the panel ignores RASET, so partial
flushes cannot shrink the transfer, only the render); 3 leaner PIO feed
(`patches/0019`, push 70→44 ms — the DMA staging band wasn't needed first);
5 transition-queue indev; 7 instruments made opt-in (bench machine behind
`CONFIG_ZMK_TAB1A_APPCPU_BENCH_STAMP`, default n; passive instruments —
`crash`, `benchpat`, `panelrecover`, frame cells — stay in every bench build).

Open:

| # | change | notes |
|---|---|---|
| 4 | **fix APPCPU interrupt delivery** (intc core-id indexing, `appcpu-amp-findings.md` §Peripheral ownership), then re-enable `CONFIG_MSPI_ESP32_INTERRUPT` | flush/push threads sleep instead of spinning; prerequisite for a shipping shape |
| 6 | **ghost-stream filtering** in the AXS driver (pressure/plausibility; existing freeze/reset logic as anchor) | removes phantom press churn that eats real clicks |
| 8 | **shipping-architecture decision (WP2)**: core 1 becomes DMA-native, or core 1 renders and a **doorbell** asks core 0 (owner of PSRAM+DMA+IRQ) to flush the PSRAM-slice frame | ~60 ms-class frames either way; mailbox carries a pointer, not pixels |

Honest caveat that held: the PIO/poll/full-refresh shape was *exactly as fast
as proof-of-concept needed* — 1.4–2.3 fps proved pixels move, not that the
architecture is slow; the bus's ~60 ms/frame data phase priced the headroom
§7 spent.

## 7. The fix, as built and bench-verified

Target: ≥16 fps on glass and rendering that never blocks touch. Both hit on
the `tab1a-amp-shadow` build; numbers are `crash` output from the bench's own
1 Hz window reporter (cells in `app/src/ui_link/crumb_shm.h`, printed by
`crumb.c`).

### 7.1 What changed, four pieces

1. **Shadow framebuffer** (`CONFIG_AXS15231B_SHADOW_FB`, `axs15231b.c`). The
   panel accepts only a full-width stream from row 0 (RASET ignored,
   bench-proven), so partial rendering shrinks the *render*, not the
   transfer. LVGL runs partial; the flush thread transposes each dirty region
   into the existing 300 KB portrait PSRAM frame (`axs_rotate_frame`, now
   doubling as the shadow) using exactly the mapping the proven full-frame
   transpose uses — pixels and taps cannot drift. Nothing hits the bus from
   the flush path: it returns after a ≤4.5 ms CPU merge.
2. **Asynchronous push.** On a complete frame (`desc->frame_incomplete ==
   false`) a dedicated workq (`axs_push`, preempt prio 8 — *below* the touch
   queue's 7, so a push can never starve touch) streams the one proven
   transaction: **CASET full-width, then a single RAMWR**, CS held — same
   bytes the full-refresh route always used. (It shipped without the CASET —
   that omission is §7.6. A bare RAMWR streams cleanly into nowhere: the
   write pointer never re-arms, errno stays 0.) A dirty-flag loop coalesces
   pushes (merge during push → one more push, never a queue of stale
   frames); a bus mutex orders pushes against commands, and wake/recovery
   re-pushes the shadow (SLPIN may drop GRAM). Tearing accepted: a push can
   stream while the next merge lands — mixing two instants, refreshed by
   design on the next push.
3. **Transition-queue indev** (`appcpu_psram.c`): a counted press slot and a
   release slot, each timestamped, instead of a latched snapshot — a tap that
   begins and ends inside one indev window survives it (press held until its
   release is seen, so drags stay drags); ghost releases are dropped when
   nothing was pressed.
4. **Leaner PIO feed** (`patches/0019`, ours to upstream): a frame is 4,800
   pieces of 64 B; the generic loop re-ran a full per-piece reconfiguration
   costing ~4× the piece's own 3.2 µs of bus. A TX-only stream now programs
   only what changes per piece and deadline-polls with a register read.
   Push alone 70 → 37–44 ms (~6.5 MB/s); RX, DMA, pads untouched.

The bench grew the measurements: per-step cells (push count/last/max/avg,
merge, transpose, fps, indev-gap, event→poll latency, move→push lag) and an
**animation phase** (33 ms label move ≈ 30 invalidations/s forever, click
rounds on top) — a still screen proves the panel is quiet, not fast.

### 7.2 Measured, same animation load throughout

| build (pair flashed) | panel fps | push time | flush-path cost in LVGL's lane | touch blind window | taps |
|---|---|---|---|---|---|
| before: full-refresh, generic feed, latched indev | 1 (idle content) | **69.5 ms** avg, 180 max — *plus a 59 ms rotate, all blocking* | rotate+push serialized: 430–700 ms windows | worst **396 ms**, taps inside it lost | — |
| full-refresh + lean feed (§7.1-4 only) | **8** | 37.6 ms + 59 ms rotate | still serialized | worst 331 ms, last 112 ms | 2/2 |
| **shadow route (all four)** | **22–23 sustained** (renders 25 regions/s) | 44.7 ms avg, async — *off the render path* | **≤4.5 ms** (merge only) | worst 411 ms (first screen render, once), **steady 39–40 ms** | 2/2 landing mid-push, worst event→poll latency **0 ms** — **glass-verified only after §7.6** |

Steady-state prices on the final build: full-frame push 44.7 ms (288 KB at
~6.5 MB/s), region merge ≤4.5 ms (PSRAM writes ~35 MB/s), transpose unused
(boot frame only), first-frame push 468 ms (render-burst contention, once).
PSRAM slice: **1,513,472 B of 2,097,152 B** — the 25 % VDB pair freed ~460 KB.

### 7.3 One frame, after

```mermaid
gantt
    title AFTER — render, merge, push and touch pipeline (measured: 22–23 fps)
    dateFormat X
    axisFormat %L ms
    section LVGL thread prio -2
    render dirty regions          :0, 10
    merge ≤4.5 ms then continue   :10, 14
    indev poll (never long-blocked) :15, 16
    render next frame             :16, 26
    merge                         :26, 29
    indev poll                    :48, 49
    section push wq prio 8
    full-frame RAMWR 44.7 ms      :14, 59
    next frame (coalesced)        :59, 104
    section touch wq prio 7
    i2c poll — outranks any push  :6, 7
    i2c poll                      :16, 17
```

Tap-to-pixel after: digitizer ≤10 ms + indev ≤40 ms steady (queued
transitions mean longer gaps only delay, never drop) + single-digit-ms render
+ merge ≤4.5 ms + pixels within one push ≤45 ms — **~60–110 ms typical**,
worst bounded by a full-screen re-render (~410 ms, presses preserved through
it). "Rendering doesn't block touch handling" holds as measured: worst
event→poll latency under sustained animation 0 ms, injected clicks during
push streams 2/2.

### 7.4 Ruled out on the way (evidence, not preference)

- **GDMA feeding from core 1:** `dma_reachable()` refuses PSRAM in the UI
  image, and GDMA channel allocation is a per-image software bitmap with no
  hardware ownership bit — two allocators, one channel pool. Not on a bench
  where the board is the instrument.
- **Partial flushes to the glass:** RASET ignored; the only legal stream is
  full-width from row 0. The shadow route keeps that shape and moves the
  saving to the render side.
- **LVGL matrix rotation (`LV_DRAW_TRANSFORM_USE_MATRIX`)** to flush physical
  rectangles: unproven on this glass (driver header records corruption from
  partial-window attempts), and it changes rendering, not the transfer
  constraint.

### 7.5 Open edges

- The ~410 ms worst indev gap is the **first full-screen render** (cooperative
  LVGL thread, ~30 regions at 25 % VDBs); bounding it means render-chunking
  (area split or a yield hook).
- Ghost *presses* still reach LVGL (§6 #6); ghost releases are already dropped.
- The push is CPU-fed at ~6.5 MB/s of a ~20 MB/s bus; remaining headroom is
  per-piece hardware gaps, and #4 would let the push thread sleep between
  pieces.
- The shadow route is bench-gated (`CONFIG_AXS15231B_SHADOW_FB=n` default):
  the product full-refresh path keeps its proven GDMA shape (0019 does not
  touch DMA; pads' `uf2` hashes byte-identical, product tab1a builds clean).

### 7.6 Why console telemetry cannot be trusted (same-day incident)

Everything above was **console truth for a day before it was glass truth**:
the shadow route reported healthy 22–23 fps while the panel showed full-RGB
static snow from every boot. Two bugs in new code; hardware fine.

- **Invisible frames:** the full-refresh route re-arms the window — `CASET
  0..319` then `RAMWR`; the window sets the row wrap. The first async pusher
  sent `RAMWR` alone, believing "proven full-width stream" — it had only ever
  been proven *with* its CASET, in the other function. Every stream landed
  past the end of GRAM: errno 0, healthy stats, the panel displaying its
  power-on contents (random = the photographed snow) forever. Commands
  *appearing* to work proves nothing: a powered AXS15231B happily displays
  GRAM snow with zero accepted commands.
- **Red that painted blue:** after the CASET fix, bench paint displayed —
  blue. The frame chain carries LVGL's `RGB565_SWAPPED` (wire-order) pixels;
  the bench constants were plain 565, so `0xF800` went out byte-reversed and
  decoded (correctly) as dark blue. The merge path was innocent; the bench
  instrument was lying.

Every metric had measured the ESP's side of the bus: `errno 0` means the
*controller* completed; nothing read the panel, and shadow readback proves
bytes only *before* they leave. The instruments that cracked it are permanent:
`benchpat d<color>` (paint + push, LVGL parked, wire-order values), the
shadow readback cell, `panelrecover`. Also killed that day by a shape control
(`tab1a-amp-ui` vs `-shadow` off the same tree): a fractional 26 MHz clock
experiment (never valid — 240 MHz admits integer dividers only).

**Rules this bench now carries:**

- No display claim goes in a doc until a human has seen it on the glass;
  fps-without-eyewitness is a hypothesis.
- A new push path must reproduce the *proven transaction byte-for-byte*
  (window command included), not the design sketch of it.
- "Power-cycling didn't fix it" does not indict hardware — code re-runs
  identically after every power cycle; try a *shape* control first.

(Looked at, left alone: the crumb `spare[]` array is 15 cells while
`AMP_SPARE_INDEV_DIAG` is 15 — spills into the unused third slot, flagged.)

### 7.7 Screen sweeps need frame pacing

A page swipe rendered as a jump (page A, page B, no slide) while taps stayed
crisp. The synchronous route had paced LVGL implicitly (flush blocked until
the panel was done); with async pushes, LVGL rendered a 250 ms transition ~4×
faster than the 45 ms full-frame stream, and the shadow is one buffer — each
newer position overwrote one the pusher had not read yet. Measured via frame
cells: 7 full-frame pushes per transition, ~6 band merges each, ~2 legible
positions. (No cross-core transfer involved: paging lives entirely on core 1.)

Fix in `axs15231b.c`: the flush lane accumulates each frame's area; when a
frame covers ≥3/4 of the screen it waits for the pusher to exit loop-idle
(`push_idle`, bounded 120 ms) before returning — full-screen motion is paced
by the panel. Smaller flushes stay fully async (largest widget sits 15× under
the threshold; taps, pips, dots keep the ≤4.5 ms path). Glass-verified with a
finger: swipes slide, taps unchanged.

## 8. Reproducing the evidence

```sh
./build.sh tab1a-amp-shadow && ./flash.sh tab1a-amp --port /dev/cu.usbmodem83101
# before-state pair:  ./build.sh tab1a-amp-ui   (same bench, full-refresh + sync push)
# GLASS FIRST: power-cycle, swipe a page by hand (it slides, §7.7),
# tap a tile (actions flow over the bus, §1), then
#   benchpat dred    -> solid red (not blue: wire-order 565; not snow: CASET re-arms)
#   benchpat off     -> bench resumes; only now do the numbers below mean photons
cd zmk && .venv/bin/python esp-port/bringup/tab1a-usj-bootlog.py -w 2 -t 14 --prime -s "crash" -s "crash"
```

The default bench image is passive (touch it, don't simulate it).
Screen-cycle / injection lines need the bench machine re-armed with
`bringup/tab1a-appcpu-bench-machine.conf` (recipe: `bringup/README.md`).

```
screen cycle: last stop 3 of 4 | screens visited 0f, registry order ok 0f
touch injection: 2 of 2 injected clicks reached the widget    (repeats under animation)
bench window 1000 ms: panel 22 fps (push avg 44781 us, last 43906, max 468006), renders 25 regions/s
  since boot: 196 pushes, 297 merges (max 4468 us), transpose max 0 us
  touch: worst indev poll gap 411 ms (last 39), worst event->poll latency 0 ms
  pixels lag: screen move -> push complete, worst 0 ms
panel frame trace [stage|mode|cmd|errno]: 0x03002c00   (healthy: stage 3, PIO, RAMWR, errno 0)
render buffers: 1513472 B of the PSRAM slice
core 0: no crash recorded · core 1 (UI): no crash recorded
```

Relevant code: `app/src/ui_link/appcpu_psram.c` (bench indev, transition
queue, animation, stats windows), `app/src/ui_link/crumb_shm.h` + `crumb.c`
(the `crash` printers), `app/module/drivers/display/axs15231b.c` (shadow
merge, async push, pacing, stats, trace), `app/module/drivers/input/
axs15231b_touch.c` (10 ms scan, ghost/reset), `zephyr/modules/lvgl/
lvgl_display.c` (flush thread + blocking wait_cb), `app/src/display/main.c` +
`screen_mgr.c` (chosen display, rotation, workqueue), `bringup/README.md`
(fragments), `patches/0018-*` (read window), `patches/0019-*` (lean PIO feed).

## 9. Smooth swipes — the three tiers, and the glass verdict

§7 made static content fast (22–23 fps) and §7.7 paced full-frame motion so a
swipe *slides* instead of jumping. The three tiers below were an attempt to
overlap render, merge and push so the pusher is never waiting on the renderer.
**The glass has now ruled on all three** — every claim here is bench-measured,
none pending:

- **Tier 1 — config wins** (`bringup/tab1a-appcpu-dma.conf`):
  `CONFIG_LV_DEF_REFR_PERIOD` 33 → 10 ms and `CONFIG_SPEED_OPTIMIZATIONS=y` (the
  UI image otherwise builds `-Os`). **Kept** — safe under load. The hang below is
  the DMA transport, not this.
- **Tier 2 — GDMA-fed chunked push** (`build.sh` `AMP_PUSH_MODE=dma`): the tree's
  `dma-enabled` auto-selects `CONFIG_MSPI_DMA`/`CONFIG_DMA_ESP32`; the mspi driver
  streams a frame through GDMA in per-piece bounces with CS held between pieces.
  **Rejected — it hangs under load.** On a hard swipe the UI core froze solid:
  `lvgl tick`, touch `report` and `pushes` stopped together and stayed frozen
  13+ s while core 0 kept answering the console; no crash recorded; a reboot
  recovered it. PIO under the same load never froze (the `nodma` A/B swiped —
  with flicker — but stayed alive), so the hang is the DMA path, not the frame
  config. Leading mechanism: this build keeps `CONFIG_MSPI_ESP32_INTERRUPT=n`
  (the APPCPU intc core-id bug, §6 #4), so each GDMA piece completes on a *polled
  busy-wait* (`transfer_start_and_wait`, `mspi_esp32.c`) that holds the driver's
  `bus_lock` (K_FOREVER) at workqueue prio 8 — a piece whose done bit never sets
  spins the UI core. The computed ~172 ms per-piece timeout should bound it; a
  13+ s freeze says the deadline isn't firing or `transfer_reset` re-stalls.
  **Re-tested 2026-12-11 on the single-buffer shape (§9.6): the hang did not
  reproduce under periodic full-screen load, but the GDMA path costs ~9 KB of
  DRAM (heap 9.6 → 0.5 KB) for a ~10 ms push saving the render-bound swipe
  barely feels — NO-GO regardless of the hang.** PIO + Tier 1 stays shipped.
- **Tier 3 — double-buffered shadow** (`CONFIG_AXS15231B_DOUBLE_BUFFER`,
  `axs15231b.c`): two 300 KB PSRAM frames; the flush lane merges frame N+1 into
  the free frame while the pusher streams frame N, handing off via an atomic
  `db_ready_idx` (a CAS take, so a newer handoff is never dropped) with bounded
  backpressure (`axs_db_wait_free`, 120 ms deadline). **Rejected — it was the
  corruptor, not the fix.** Glass-proven: tearing + jumping on *any* motion
  (circle resize, swipe, layer button), on **both** PIO and DMA. The root cause
  is transport-independent: the double buffer alternates which frame the flush
  lane merges into, but LVGL runs PARTIAL and flushes only each frame's dirty
  regions, so the idle frame never receives the other buffer's changes and keeps
  stale pixels. The backpressure counters (`db_timeout`/`overlap`/`skip`) read
  0/0/0 over 182 pushes / 494 merges — the handoff logic was clean; the timeout
  theory was a dead end. Single buffer merges in place and is the coherent shape
  with partial rendering.

**The shape that survived: single buffer + PIO + Tier 1**, glass-verified stable
(no flicker, no freeze). Tier 3 is commented out in the tier conf, which makes
the `tab1a-amp-nodma` target (PIO transport) the single-buffer + Tier 1 shape —
reproduce with `./build.sh tab1a-amp-nodma && ./flash.sh tab1a-amp`. The PSRAM
slice stays widened to 2.5 MiB (`0x3c200000` + `0x280000` = `0x3c480000`, inside
core 0's 8 MiB window and clear of its external-RAM heap end `0x3c170000`) so
the single-buffer layout (~2.0 MiB) fits with room to spare.

### 9.1 The frame pipeline, as built

The panel ignores RASET (§7.4), so the only legal bus shape is one full-width
stream from row 0. The shadow route keeps that shape and moves the cost off the
bus: LVGL renders partial, the flush lane merges each region into the PSRAM
shadow (CPU only), and a low-priority work queue streams the one proven RAMWR.

```
┌─ LVGL thread (core 1) ──────────────────────────────────────┐
│  renders widgets into VDBs (partial, 2 × ~76 KB = 25%)      │
└──────────────────────────┬──────────────────────────────────┘
                           ▼  flush per dirty region
┌─ flush → axs15231b_write (core 1, LVGL thread) ────────────┐
│  CPU merge (+ 90° rotation) region → PSRAM shadow (300 KB)  │
│   · small region (widget)   → async, flush returns at once  │
│   · ≥¾-screen frame (slide) → paced: waits for its own push │
└──────────────────────────┬──────────────────────────────────┘
                           ▼  frame complete → request push
┌─ push workqueue, prio 8 (core 1) ───────────────────────────┐
│  CASET + RAMWR: full-width stream shadow → panel            │
│  MSPI @ 40 MHz, PIO lean · ~37–49 ms / full frame           │
└──────────────────────────┬──────────────────────────────────┘
                           ▼
                    AXS15231B panel displays
```

### 9.2 Bench numbers (measured — PIO + Tier 1, pomodoro circle animating)

| bench field | value | what it is |
|---|---|---|
| `panel N fps` | **5–10** | full-frame pushes/s to the panel |
| `push avg` | **38–49 ms** | mean PIO stream per frame (window) |
| `push last` | ~37 ms | most recent push |
| `push max` | **276 ms** | worst push since boot — an outlier, ~7× normal |
| `renders N regions/s` | **21–30** | region **merges/s** (counts `merge_n`; the label is a misnomer) |
| `merges (max)` | ~5 ms | worst single region merge |
| `transpose max` | 0 us | software rotate — boot frame only |

~3 merged regions per pushed frame. Transport reference: PIO ~37–49 ms (stable);
DMA ~27 ms (the hung build); the lean-pio patch measured 44 ms / 23 fps on the
lighter §7.2 load.

### 9.3 Where the frame time goes

The frame cycle is `1000 / fps` ≈ **100–200 ms**. The push is only part of it:

| stage | time | source |
|---|---|---|
| LVGL render (~3 regions) | **~10 ms** | **measured** — `lv_task_handler` max/1s (§9.6); the old ~45–150 ms was cycle − push − merge, which conflated the 10 Hz animation period with render |
| merge (~3 regions) | ~6–9 ms | merge max 5 ms |
| push (PIO full frame) | ~40–45 ms | measured |

For the circle the render is small (~10 ms) and the push is async — a widget
region does not pace — so nothing blocks, and the 5–10 fps is the animation's own
10 Hz rate, not a bottleneck. A full-screen swipe is the opposite case: §7.7
pacing makes the flush **wait for its own push**, so render, merge and push
serialize, and the render (**64–83 ms**, §9.6) is the bigger half. That is why a
transport-only fix (DMA's 27 ms push) would not have reached 16 fps — and why
§9.6 rules the transport out.

### 9.4 The fps reality — and why the circle still looks normal

The metric says 5–10 fps; the pomodoro circle **looks normal** on the glass.
Both are true: `panel fps` counts full-frame *pushes*, and every push is a
coherent full frame (no tearing), so gentle motion reads smooth well below the
old 16 fps proxy. The 16 fps target was a stand-in for "feels smooth" — the eyes
are the real bar, and for this content they are satisfied. **Fast swipes and
rapid motion are the cases that could still jank** at this rate (§9.5).

### 9.5 Open edges

- **Render is now measured** (it was the blind spot). `lv_task_handler` timing
  (§9.6) puts the circle's render at **~10 ms** — the old ~45–150 ms was
  cycle − push − merge, conflating the 10 Hz animation period with render. The
  real render wall is the full-screen swipe: **64–83 ms**, which caps the swipe
  and bounds every transport fix.
- **The 276 ms push outlier** — ~7× normal, most likely PSRAM contention or a
  core-0 flash-XIP stall. Rare, but it drags the average and would show as a
  visible hitch.
- **Fast swipes unverified.** The circle is the gentle case; a rapid page swipe
  has not been fps-measured on this shape.
- **The DMA hang was re-tested and the transport ruled out** (§9.6): on the
  single-buffer shape it did not reproduce under periodic full-screen load, but
  the ~9 KB DRAM cost and the render-bound swipe make DMA a NO-GO regardless. If
  the transport is ever re-opened, the first experiment stays
  `CONFIG_MSPI_ESP32_INTERRUPT=y` (push lane sleeps instead of busy-waiting).

### 9.6 The memory wall — DMA re-test, and why neither fix is cheap (2026-12-11)

The DMA transport was re-tested on the shipped single-buffer shape
(`./build.sh tab1a-amp-dma`: shadow + Tier 1 + `AMP_PUSH_MODE=dma`, piece=1024,
polled), with `lv_task_handler` instrumented and the load driven by scripted
`benchpat red`/`off` full-screen paints — **28 paced full-frame pushes over
~40 s**. No finger was available, so a *continuous* hard swipe — the exact
condition the §9 Tier 2 hang was seen in — could not be reproduced; the stress
is periodic, not a sustained drag.

**The transport works.** The trace held `0x03012c00` (DMA) throughout; the
full-frame push measured **~27 ms** vs PIO ~37 ms; core 1 never froze and no
crash was recorded. The hang did not reproduce under this load — *not cleared,
only not reproduced.*

**The cost is the wall.** The GDMA driver is not free on core 1:

| core 1 (APPCPU) | PIO build | DMA build |
|---|---|---|
| IRAM used | 28.6 KB | 29.7 KB |
| DRAM static | 82.4 KB | **91.5 KB (99.5%)** |
| libc heap free | 9.6 KB | **0.5 KB** |

~9 KB of DRAM for the GDMA path collapses the libc heap to 0.5 KB. It runs, but
with zero margin — any future heap user breaks it.

**Why there is no room to give.** The ESP32-S3's 512 KB SRAM is one physical
pool; the IRAM (0x4037xxxx) and DRAM (0x3fc8xxxx) ranges are two apertures onto
the *same* bytes (offset `0x6F0000`). Core 1's window is **92 KB**
(`iram0_1_seg` = `dram0_1_seg` = `0x17000`) and is **100% allocated**: 28.6 KB
IRAM code + 53.9 KB data (stacks ~25 KB, ZMK tables, buffers) + 9.6 KB heap. The
`.dram0.dummy` gap at the head of core 1's DRAM is *not* waste — it is the IRAM
code seen through the DRAM aperture; data is placed after it because the two
cannot overlap. Consequences:

- **FAST_MEM is blocked.** `LV_ATTRIBUTE_FAST_MEM_USE_IRAM` moves render code
  into IRAM, but IRAM shares the same full 92 KB pool — every KB of code added
  steals a KB from the data+heap pool. (And the Kconfig bool is a no-op in this
  Zephyr build anyway: the `-DLV_ATTRIBUTE_FAST_MEM=IRAM_ATTR` mapping lives only
  in LVGL's ESP-IDF cmake path (`env_support/cmake/esp.cmake`), not the Zephyr
  module, so it would need an explicit compile definition.)
- **DMA's 9 KB cannot be found** without shedding core-1 data: the stacks are
  hot, the `kheap` must stay internal for the bounce buffer, and the framebuffers
  are already in PSRAM.
- **Core 0 cannot donate** — it is ~94% DRAM-full itself (ZMK + USB + boot).

**Verdict: NO-GO on shipping DMA.** It works and is ~10 ms faster, but the swipe
is render-bound (64–83 ms render vs 27 ms push), so that is roughly +0.1–0.5 fps
for 9 KB of heap — a poor trade. **PIO + Tier 1 stays the shipped shape.** The
swipe win, if ever pursued, is render-side and SRAM-free: a cheaper transition
(the 250 ms full-screen MOVE composites both screens every frame), not a faster
bus.
