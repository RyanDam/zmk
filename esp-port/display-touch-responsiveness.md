# How display and touch work on the two cores — and why the screen feels unresponsive

Coban Tab 1a, AMP pair (a19 stage 2), 2026-12-06. Measured on the bench rig
running the `tab1a-amp-ui` build; every number below comes from a build log, a
`crash` console verdict, or a `.config`/source reference cited inline. Deep
history lives in [`appcpu-amp-findings.md`](appcpu-amp-findings.md); this file
is the map of the running system.

**§§0–6 describe the system as it was measured first; §7 records the fix that
was then built and bench-verified** (shadow framebuffer + partial rendering +
async push + a leaner PIO feed, and later panel-paced screen sweeps, §7.7):
**22–23 fps sustained, taps never lost, touch never blocked by a push** —
glass-verified, after the shadow route shipped with a bug that kept it invisible
on the glass for a day (§7.6 — read it before trusting any display metric).
Read §7 for the current state of the code.

## 0. TL;DR

- **Everything you see and touch runs on core 1 — in the stage-2 shape this doc
  measures (`tab1a-amp-ui` / `tab1a-amp-shadow`).** The UI image owns LVGL, the
  panel, the touch controller and the backlight. (Touch on **core 0** is correct
  for two other shapes: the product single-image build, and the stage-1
  `tab1a-amp` pair where the UI image had no drivers at all.) Core 0 runs the
  normal ZMK firmware and owns flash, PSRAM bring-up, USB/console and the
  mailbox "UI bus" — which is now the screens' data source: they render from
  its mirror and send their actions back over it.
- **The screen feels slow because every update is a whole-screen job.** LVGL is
  in full-refresh mode with two full framebuffers: any change — a button
  highlight, one digit of the clock — redraws all 153,600 pixels and pushes all
  **307,200 bytes** over the panel bus.
- **The bus runs in the slowest legal mode, on purpose.** GDMA cannot read
  core 1's PSRAM framebuffers (the PSRAM driver belongs to core 0), so the panel
  runs with **no DMA, no interrupt**: a thread feed-then-spin the 40 MHz bus by
  hand. Measured end-to-end result: **1.4–2.3 full frames per second**.
- **While a frame is being pushed, LVGL is blind.** The flush blocks LVGL's
  display thread on a semaphore, so touch is not sampled for 430–700 ms at a
  time. A tap whose press *and* release fall inside one blind window is never
  seen at all — that is the "sometimes it does nothing" half of the feeling;
  the "responds half a second later" half is the flush queue itself.
- The product single-image build is not affected (core 0 owns PSRAM there, so
  DMA + interrupt mode work, ~60 ms/frame). The bench shape trades that speed
  for proving LVGL can live on core 1 at all.
- **Fixed and measured (§7):** LVGL now renders partial regions into a PSRAM
  *shadow framebuffer*, the flush returns in ≤5 ms (a CPU merge, no bus), one
  proven full-frame RAMWR streams asynchronously on a low-priority queue, the
  bench indev queues transitions instead of latching them, and the PIO feed got
  leaner (`patches/0019`). Sustained **22–23 fps** under continuous animation,
  worst **event→poll latency 0 ms**, both injected clicks landing mid-push,
  steady indev poll gap **~40 ms** (was a 396 ms worst case with taps lost).

## 1. Who owns what today

Two independent Zephyr images, flashed as a pair (`./flash.sh tab1a-amp`:
APPCPU UI image into the `image-0-appcpu` partition first, then the PROCPU host
image at `0x0` — an MBOX-enabled host refuses to boot against an empty appcpu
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
| Mailbox UI bus (`ui_link`) | client (READY/POSITION/LAYER/KEYMAP/BATTERY/… proven 582/582 frames) | server; the screens render from its mirror (pips, clock, pomodoro, stats) and send their actions back up — the loop self-verifies (`crash` → `actions 0x8f`) |

Peripherals the UI core owns are **hard-disabled in the host's devicetree**
(`esp-port/bringup/tab1a-amp-procpu-periph-off.overlay`): on ESP32-S3 interrupt
sources route per core through a matrix both images would program, and whichever
ISR runs first consumes the one shared status register — bench-proven for the
panel's bus, so `i2c0`/`ledc0` exist in exactly one image. That split is stage 2:
the stage-1 `tab1a-amp` pair passes this overlay to neither image (core 1 has no
drivers there, so the host keeps panel + touch), and in the product single-image
build core 0 owns all of it.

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
    V1 --> M2
    H1 <-. "mbox frames" .-> M5
```

The bus fact matters everywhere: `CONFIG_SOC_MEMSPI_CORE_CLK_SHARED_WITH_PSRAM=y`
— flash, PSRAM **and the panel** are users of the same SPI0/MSPI controller. The
panel does not have a private bus; every panel byte arbitrates against every
flash XIP and PSRAM cache miss on both cores.

## 2. A frame's journey (core 1 only)

LVGL configuration that shapes everything: `CONFIG_LV_Z_FULL_REFRESH=y`,
`CONFIG_LV_DEF_REFR_PERIOD=33`, `CONFIG_LV_Z_FLUSH_THREAD=y` (prio 6, 3 KB
stack), pool `CONFIG_LV_Z_MEM_POOL_SIZE=1048576`. The ZMK display workqueue is
a dedicated **cooperative-priority (-2)** thread ticking `lv_timer_handler`
every 10 ms (`CONFIG_ZMK_DISPLAY_TICK_PERIOD_MS=10`).

```mermaid
flowchart LR
    A["1 · LVGL renders<br/>full-refresh: EVERY widget redraws<br/>→ VDB in PSRAM slice, 300 KB"] --> B["2 · hand-off<br/>flush_cb signals flush thread<br/>and returns immediately"]
    B --> C["3 · LVGL blocks<br/>flush_complete semaphore<br/>→ render loop AND indev polling stop here"]
    C --> D["4 · driver software-rotates<br/>landscape frame → portrait<br/>300 KB rotate frame in PSRAM"]
    D --> E["5 · PIO push @40 MHz<br/>CS held, 64-byte FIFO pieces<br/>CPU-fed, poll-spin, no DMA, no IRQ"]
    E --> F["6 · panel RAMWR<br/>320×480 glass lights up"]
```

Why each stage is heavier than it looks:

1. **Full refresh by configuration.** With two full-size VDBs, LVGL redraws the
   whole screen on any invalidation; the flush size is always 307,200 B, never
   the dirty rectangle.
2. **Rotation is software, twice over.** The glass is portrait, the UI is
   landscape (`rotation = <90>`). LVGL renders landscape; `axs15231b.c` rotates
   into `axs_rotate_frame` (PSRAM, 300 KB) strip by strip. Pixel writes at
   ~36 KB/ms and reads at ~59 KB/ms (findings §G0/M4) put this pass at ~15–20 ms.
3. **The push is the slow one by design.** The mspi driver decides DMA from the
   devicetree `dma-enabled` property; the bench overlay deletes it, and
   `CONFIG_AXS15231B_FORCE_PIO=y` makes the driver request `MSPI_PIO` to match
   (the pair is load-bearing — one without the other is ENOMEM or `-ENOTSUP`,
   findings §"Why the glass showed nothing"). And `CONFIG_MSPI_ESP32_INTERRUPT=n`:
   the panel interrupt never reaches core 1 (the APPCPU boot code clears its
   interrupt-matrix rows), so every transfer is **poll-spun** — the flush thread
   burns a core for the whole transfer. A CPU-fed FIFO moves ≈5 MB/s at quad
   1-1-4, i.e. ≈60 ms of bus time per frame *at best*; the measured full cycle
   is 430–700 ms, so feeding, rotation, rendering and bus arbitration against
   the other cores' flash/PSRAM traffic dominate. The per-phase split is not
   instrumented yet (see §6, item 1).
4. **The bench adds a guaranteed flush per second.** The debug stamp label
   ("core1 f…", gray) repaints on a 1 s `lv_timer` → a full-frame cycle every
   second even at idle. This is instrumentation, not product behaviour.

The PSRAM slice holding it all: 2 × ~300 KB VDBs + 1 MB LVGL pool + 300 KB
rotate frame + glue = **1,974,272 B of 2,097,152 B**.

## 3. A tap's journey (core 1 only)

There is no INT line to the digitizer, so the touch driver **polls i2c0 every
10 ms** on its own workqueue (`axs15231b_touch.c`, `AXS_TOUCH_POLL_PERIOD_MS=10`;
the controller's engine is ~50 Hz; a soft-reset watchdog handles stream
freezes). Each poll emits Zephyr input events (`ABS_X/ABS_Y` + `BTN_TOUCH`).

The bench build keeps exactly **one** pointer indev: `screen_mgr`'s product
`zmk_ui_indev_init()` is gated off (`CONFIG_ZMK_TAB1A_APPCPU_SKIP_UI_INDEV`,
bench-only Kconfig, default n) because two pointer indevs on one display
interleave PRESSED/PRESS_LOST and no click ever closes. The bench indev's
read_cb returns a *latched* state (last raw pair + down flag) that an input
callback writes immediately:

| space | axes | who maps |
|---|---|---|
| raw digitizer | portrait, dead zones: x 12..310, y 14..461 | — |
| physical portrait | x 0..319, y 0..479 | `bench_indev_read` linear map |
| logical landscape | x 0..479, y 0..319 | LVGL `lv_display_rotate_point` (ROT_90) on **every** read: `logical = (479 − phys_y, phys_x)` |

Two consequences you have already felt, both fixed as of the current build:
the long-axis direction was mirrored (fixed; horizontal on-screen is
`479 − phys_y`, so the fix belonged in the `phys_y` formula), and ghost touch
bursts are real — the controller streams phantom ABS/KEY reports with no
finger (402 phantom `BTN_TOUCH` downs in one untouched boot), which churns
LVGL's press state and is a driver-layer TODO.

## 4. Why it feels unresponsive — the budget

```mermaid
sequenceDiagram
    participant F as finger
    participant T as touch driver, core 1
    participant L as latch (raw state)
    participant V as LVGL display thread prio -2
    participant S as flush thread prio 6
    participant B as MSPI 40 MHz, no DMA, poll mode
    F->>T: contact (engine ~50 Hz)
    T->>L: input events every 10 ms
    V->>L: indev read every ~33 ms
    Note over V: hit-test, style change, full-screen re-render → VDB
    V->>S: 307,200-byte frame handed off
    Note over V: from here LVGL BLOCKS on flush_complete:<br/>no rendering, no indev reads, 430–700 ms
    S->>B: rotate to portrait frame, then FIFO-fed write, CS held
    B-->>S: done
    S-->>V: semaphore — LVGL finally samples touch again
    Note over L,V: taps whose press+release complete inside the blind window<br/>leave no trace in the latch → the tap is silently lost
```

| stage | cost / cadence | evidence |
|---|---|---|
| digitizer → input event | ≤10 ms | `AXS_TOUCH_POLL_PERIOD_MS=10` |
| event → LVGL sees it | ≤~33 ms *when not blocked* | `LV_DEF_REFR_PERIOD=33`; observed poll bursts ~10 ms apart between blocks |
| widget responds (draw) | full-screen re-render into PSRAM VDB | `LV_Z_FULL_REFRESH=y` |
| flush queue + transfer | **430–700 ms** | measured 1.4–2.3 flushes/s (`crash` → "flushes to the panel" advancing) |
| indev visibility during flush | **none — the thread is blocked** | `lvgl_wait_cb` → `k_sem_take(&flush_complete, K_FOREVER)` (`zephyr/modules/lvgl/lvgl_display.c`) |

So the honest tap-to-pixel numbers today: a tap that lands in a lucky window
responds in roughly **0.5–1.5 s** (its own event is processed, then must wait
behind a serialized full-frame queue of 1.4–2.3 fps), and a tap inside a blind
window **does not register at all**. That is precisely "not responsive,
sometimes dead". The 1 Hz bench stamp guarantees a full frame is always in
flight, which makes both effects worse than a quiet UI would show — deliberate
while the bench needs flush evidence.

For contrast, the product single-image build has `CONFIG_ESP_SPIRAM=y` +
`CONFIG_MSPI_DMA=y` + interrupt mode (the PSRAM-GDMA reachability rule passes
there), where `screen_mgr.c` prices a full frame at ~61 ms — about an order of
magnitude better than the bench pair's ~430–700 ms.

## 5. How core 0 can steal core 1's frames

All three big memory peripherals share SPI0/MSPI, so core 0's work touches the
display path in two distinct ways:

- **Cache-down parking (fixed for reads).** Every legacy `esp_flash_read()`
  suspends the flash cache on *both* cores — core 1 cannot fetch instructions
  and freezes mid-render. Bench control before the fix: **19,650 flash ops /
  6,048 ms parked per boot** (27,932 / 31,234 ms on dirty NVS) — ~26 % of the
  first two minutes, exactly when a UI boots. `patches/0018-drivers-flash-esp32-read-window`
  serves reads of partitions flagged `read-window` from a static MMU mapping:
  the same boot is **3 ops / 9 ms**. Writes/erases still park (worst single op
  measured 6–10 ms, about a quarter of a frame — survivable); the UI image
  itself has no flash driver, so all writes are core 0's, and settings churn
  during the first minute shows up on the glass as short freezes.
- **Bus arbitration (per-byte, always).** During a panel flush the bus is held
  in pieces with CS asserted; every PSRAM cache miss from either core's working
  set (VDBs, LVGL pool, rotate frame are all PSRAM) arbitrates against the
  panel's FIFO refills. This is a silent tax inside the 430–700 ms cycle; the
  product build pays it too, just with DMA feeding.

The mailbox UI bus itself costs nothing measurable (heartbeat PING/PONG plus
small state frames). It now feeds the screens — they render from its mirror —
and carries their actions back to the host; the assets seam (host→core-1
images) is the part still open.

## 6. What would make it feel fast, ranked

| # | change | expected effect | cost / risk |
|---|---|---|---|
| 1 | ✅ **done (§7): instrument the cycle.** Per-step prices (rotate, merge, push, indev gap, event latency) in the `amp_bench` shared cells, printed by `crash` | turned §2's "430–700 ms total" into a split; every decision below got cheaper | one bench session |
| 2 | ✅ **done (§7): partial rendering** — but *into a shadow framebuffer*, not as flushed regions: the panel ignores RASET, so partial flushes cannot shrink the transfer, only the render. `LV_Z_PARTIAL_REFRESH` + 25 % VDBs + driver-side region placement | idle UI renders tiny regions; flush cost ≤4.5 ms | needed the shadow route (§7); VDB pair also freed 450 KB of the slice |
| 3 | ✅ **partly done (§7): feed cost cut at the source.** A DMA staging band was not needed first: `patches/0019` strips the per-piece reconfiguration from the data-register path — push 70→37–44 ms. A GDMA staging band remains possible for the rest | removed most of the CPU-feeding bottleneck (the 5 MB/s ceiling) | chunked transfers add per-chunk overhead; still poll mode until #4 |
| 4 | open: **fix APPCPU interrupt delivery** (intc core-id indexing, findings §"Why interrupt mode timed out") then re-enable `CONFIG_MSPI_ESP32_INTERRUPT` | flush thread sleeps instead of spinning core 1; prerequisite for shipping shape | driver/board work, bench loop |
| 5 | ✅ **done (§7): queue touch transitions in the indev** (counted down/up pairs instead of a latched snapshot) | blind windows stop swallowing taps even at today's frame rate | small; also belongs in the product glue review |
| 6 | **Ghost-stream filtering in the AXS driver** (pressure/plausibility, the existing freeze/reset logic as anchor) | removes phantom press churn that eats real clicks | bench-observable; needs ghost replay data (already logged) |
| 7 | ✅ **done differently: the active instruments went opt-in.** Stamp overlay, screen cycle, click injection and the action self-verify live behind `CONFIG_ZMK_TAB1A_APPCPU_BENCH_STAMP` (default n; `tab1a-appcpu-bench-machine.conf` re-arms them), and the one-shot measuring tools (P0.5/WP1 probes, bisect ladder, estimator scripts) are deleted with their findings kept | a bench image is a touchable device, not a click simulator | the passive instruments (`crash`, `benchpat`, `panelrecover`, frame cells) stay in every bench build |
| 8 | **Shipping-architecture decision (WP2)**: either core 1 becomes DMA-native (give the UI image PSRAM/DMA reach) or core 1 renders and a **doorbell** tells core 0 (which owns PSRAM+DMA+IRQ) to flush the PSRAM-slice frame over its fast path | ~60 ms-class frames either way; the doorbell option reuses everything core 0 already has proven | mailbox carries a pointer, not pixels (300 KB over mbox is out); ownership split is WP2's call |

One honest caveat on shipping: the current shape (PIO, poll, full-refresh,
40 MHz) is **exactly as fast as proof-of-concept needs to be, and no faster** —
1.4–2.3 fps proves pixels move, not that the architecture is slow. The bus's
theoretical data phase is ~60 ms/frame at quad 1-1-4, so the headroom for
items 2–4 is real and already priced by the G0 numbers.

## 7. The fix, as built and bench-verified (2026-12-06)

Target: ≥16 fps on the glass and rendering that never blocks touch. Both hit,
on the `tab1a-amp-shadow` build; the numbers below are `crash` output from the
bench's own 1 Hz window reporter (`bench window … / since boot … / touch: …`
lines — cells defined in `app/src/ui_link/crumb_shm.h`, printed by
`app/src/ui_link/crumb.c`).

### 7.1 What changed, four pieces

1. **Shadow framebuffer in the panel driver** (`CONFIG_AXS15231B_SHADOW_FB`,
   `axs15231b.c`). The panel ignores RASET (bench-proven: it only ever accepts
   a full-width stream from row 0), so partial rendering **cannot shrink the
   transfer** — but it can shrink the *render*. LVGL runs partial; each dirty
   region is transposed by the flush thread into the existing 300 KB portrait
   PSRAM frame (`axs_rotate_frame`, now doubling as the shadow) using exactly
   the mapping the proven full-frame transpose uses, so pixels and taps cannot
   drift. Nothing goes onto the bus from the flush path: it returns after a
   ≤4.5 ms CPU merge.
2. **Asynchronous push.** When LVGL marks the frame complete
   (`desc->frame_incomplete == false`), a dedicated work queue
   (`axs_push`, preempt prio 8 — *below* the touch queue's 7, so a push can
   never starve touch) streams the one proven frame shape: **CASET full-width,
   then** a single RAMWR, CS held, the same transaction the full-refresh route
   always used. (It shipped without the CASET — that omission is §7.6, the
   whole reason the route displayed nothing for a day. A bare RAMWR streams
   cleanly into nowhere: the write pointer never re-arms, errno stays 0.) A dirty-flag loop coalesces pushes (merge during push → one more
   push, never a queue of stale frames), and a bus mutex orders pushes against
   commands (blanking, recovery — which also waits an in-flight push out and
   re-pushes the shadow after wake/recovery, since SLPIN may drop GRAM).
   Tearing is accepted: a push can stream while the next merge lands — mixing
   two instants for one frame, refreshed by design on the next push.
3. **Transition-queue indev** (`appcpu_psram.c`). The bench indev now holds a
   counted press slot and a release slot, each timestamped, instead of a
   latched snapshot: a tap that begins and ends inside one indev-poll window
   survives it (press held until its release is seen, so drags stay drags).
   Ghost releases (the phantom stream, §3) are dropped when nothing was pressed.
4. **Leaner PIO feed** (`patches/0019-drivers-mspi-esp32-lean-pio-tx-feed`,
   zephyr driver, ours to upstream). A frame is 4,800 pieces of 64 bytes on
   this path (no GDMA in the UI image — see 7.4); the generic loop re-ran a
   full per-piece reconfiguration that cost ~4× the piece's own 3.2 µs of bus.
   The TX-only stream programs only what changes per piece and polls the
   transfer deadline with a register read. Push alone: 70 ms → 37–44 ms
   (~6.5 MB/s); RX, DMA and the pads are untouched.

The bench itself grew the measurements the plan asked for: per-step cells
(push count/last/max/avg, merge count/max, transpose, fps, indev-gap max/last,
event→poll latency, move→push lag), and an **animation phase** (a 33 ms label
move ≈ 30 invalidations/s, forever, with click rounds injected on top of it)
— because a still screen proves the panel is quiet, not that it is fast.

### 7.2 Measured, same animation load throughout

| build (pair flashed) | panel fps | push time | flush-path cost in LVGL's lane | touch blind window | taps |
|---|---|---|---|---|---|
| before: full-refresh, generic feed, latched indev | 1 (idle content) | **69.5 ms** avg, 180 max — *plus a 59 ms rotate, all blocking* | rotate+push serialized: 430–700 ms windows (old bench) | worst **396 ms**, taps inside it lost | — |
| full-refresh + lean feed (§7.1-4 only) | **8** | 37.6 ms + 59 ms rotate | still serialized | worst 331 ms, last 112 ms | 2/2 |
| **shadow route (all four)** | **22–23 sustained** (renders 25 regions/s) | 44.7 ms avg, async — *off the render path* | **≤4.5 ms** (merge only) | worst 411 ms (first screen render, once), **steady 39–40 ms** | 2/2 landing mid-push, worst event→poll latency **0 ms** — **glass-verified only after §7.6** |

Per-step steady-state prices on the final build: full-frame push 44.7 ms
(288 KB at ~6.5 MB/s, CPU-fed quad 1-1-4 @40 MHz), region merge ≤4.5 ms
(PSRAM writes ~35 MB/s), transpose unused (only the boot frame uses the
full-frame path), first-frame push 468 ms (render burst contention, once).
PSRAM slice: **1,513,472 B of 2,097,152 B** — the 25 % VDB pair replaced the
two full VDBs and freed ~460 KB.

### 7.3 One frame, before and after

```mermaid
gantt
    title BEFORE — one frame blocks everything (measured: 59 ms rotate + 70 ms push, serialized)
    dateFormat X
    axisFormat %L ms
    section LVGL thread prio -2
    full-screen render            :0, 60
    blocked on flush_complete     :crit, 60, 200
    touch not sampled (indev idle):crit, 60, 200
    section flush thread prio 6
    rotate 300 KB into PSRAM      :60, 119
    PIO push, generic feed 70 ms  :119, 189
```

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

The tap-to-pixel budget after: digitizer ≤10 ms + indev ≤40 ms steady (and
queued transitions mean longer gaps only delay, never drop) + region render
(single-digit ms) + merge ≤4.5 ms + pixels visible within one push ≤45 ms —
**~60–110 ms typical, worst bounded by a full-screen re-render (~410 ms,
presses preserved through it)**. The objective "rendering doesn't block touch
handling" holds as measured: worst event→poll latency during sustained
animation is 0 ms, and injected clicks during push streams land 2/2.

### 7.4 Ruled out on the way (evidence, not preference)

- **GDMA feeding.** `dma_reachable()` refuses PSRAM in the UI image
  (`MSPI_ESP32_PSRAM_DMA` depends on the host-owned `ESP_SPIRAM`), and the host
  image already runs GDMA (`CONFIG_MSPI_DMA=y` there); channel allocation is a
  per-image software bitmap with no hardware ownership bit — two allocators,
  one channel pool. Not on a bench where the board is the instrument.
- **Partial flushes to the glass.** RASET is ignored (bench-proven); the only
  legal stream is full-width from row 0. The shadow route keeps that exact
  shape and moves the saving to the render side.
- **LVGL matrix rotation (`LV_DRAW_TRANSFORM_USE_MATRIX`)** as a way to flush
  physical rectangles directly: unproven on this glass (the driver header
  records corruption from partial-window attempts), and it rotates *rendering*
  into portrait VDBs without changing the transfer constraint.

### 7.5 Open edges

- Worst-case ~410 ms indev gap is the **first full-screen render** (cooperative
  LVGL thread, ~30 regions at 25 % VDBs); later screen changes measured lower.
  Bounding it means render-chunking — LVGL returns to its timer loop between
  dirty areas, so a smaller `LV_DEF_REFR_PERIOD`-driven area split or a
  yield hook is the next lever.
- Ghost-stream filtering (§6 #6) — the transition queue already drops ghost
  *releases*; ghost *presses* still reach LVGL.
- The push is still CPU-fed at ~6.5 MB/s of a ~20 MB/s bus; the remaining
  headroom is in per-piece hardware gaps, and #4 (interrupt delivery) would let
  the push thread sleep between pieces.
- The shadow route is bench-gated (`CONFIG_AXS15231B_SHADOW_FB=n` default):
  the product full-refresh path keeps its proven shape — the single-image
  product build was not re-measured here (it has DMA + IRQ), but pads' `uf2`
  hashes are byte-identical and the product tab1a image builds clean with
  0019 applied (its panel path runs on GDMA, which 0019 does not touch).

## 7.6 The case of the invisible 23 fps (incident, same day)

Everything above was **console truth for a day before it was glass truth.** The
shadow route pushed 22–23 fps, touch stayed responsive, injection passed — and
the panel showed full-RGB static snow, from the first frame of every boot,
unchanged by power cycles. Verdict: two of my bugs, both in new code, hardware
fine.

**Timeline:** shadow builds reported healthy fps until the user asked why the
"screen froze" — really snow. A reflash-era experiment (fractional 26 MHz clock,
never valid: 240 MHz admits integer dividers only — recorded by the bisect
fragments since retired)
and a wrong "the panel is hurt" hypothesis burned the afternoon until
`benchpat dred` — painting solid red directly into the shadow and pushing it —
still produced static from **readback-verified** red bytes. That exonerated
PSRAM/feed/clock/lanes and forced the right question, which every earlier test
had skipped: **what transaction does the proven path send that mine doesn't?**

**Bug 1 (the invisible frames):** the full-refresh route re-arms the window
before every frame — `CASET 0..319` then `RAMWR`; its own comment says the
window sets the row wrap. My `axs_push_handler` sent `RAMWR` alone, believing
the "proven full-width stream" applied — it had only ever been proven *with*
its CASET, through the other function. Without a re-armed pointer every stream
lands past the end of GRAM: errno 0, healthy stats, a panel displaying its
power-on contents (random = the photographed snow) forever. Commands *appearing*
to work proved nothing: a powered AXS15231B scans and displays GRAM snow with
zero accepted commands.

**Bug 2 (red that painted blue):** after the CASET fix, direct paint displayed
— but blue. The frame chain carries LVGL's `RGB565_SWAPPED` (wire-order)
pixels; my bench constants were plain 565, so `0xF800` went out byte-reversed
and decoded (correctly!) as dark blue. The merge path was innocent; the bench
instrument was lying. Both fixes verified on the glass: solid red, then the
UI, then — user's words — "more responsive".

**Why console telemetry could not see this:** every metric measured the ESP's
side of the bus. `errno 0` means the *controller* completed; nothing read the
panel, and readback of the shadow proves the bytes only *before* they leave.
The instruments that cracked it are permanent now: `benchpat d<color>` (paint
+ push, LVGL parked, wire-order values), the shadow readback cell, and
`panelrecover`.

**Rules this bench now carries:**
- No display claim goes in a doc until a human has seen it on the glass;
  fps-without-eyewitness is a hypothesis.
- A new push path must reproduce the *proven transaction byte-for-byte*
  (window command included), not the design sketch of it.
- Power-cycling "didn't fix it" does not indict hardware — code re-runs
  identically after every power cycle; try a *shape* control first
  (`tab1a-amp-ui` vs `tab1a-amp-shadow` off the same tree did in one build
  what four theories could not).

Known minor left open: the crumb `spare[]` array is 15 cells while
`AMP_SPARE_INDEV_DIAG` is 15 (pre-existing committed; spills into the unused
third crumb slot — flagged, not touched, mid-incident).

## 7.7 Screen sweeps need frame pacing (2026-12-07, commit `40c251d6`)

A page swipe rendered as a jump: page A, then page B, no slide — while taps
stayed crisp. The cause was §7's own async push: the synchronous route had
paced LVGL implicitly (the flush blocked until the panel was done), and once
flushes returned after a ≤4.5 ms merge, LVGL rendered the 250 ms transition
~4× faster than the 45 ms full-frame stream. The shadow is one buffer, so each
newer position overwrote one the pusher had not read yet. Measured with the
frame cells: **7 full-frame pushes per transition, ~6 band merges each, ~2
legible positions** — and no cross-core transfer was involved at all (the host
image carries no display/LVGL config whatsoever; paging lives entirely on
core 1).

Fix in `axs15231b.c`: the flush lane accumulates each frame's area and, when a
frame covers ≥3/4 of the screen, waits for the pusher to exit its loop idle
(`push_idle`, bounded 120 ms) before returning — so full-screen motion is paced
by the panel. Smaller flushes stay fully async: the largest widget sits 15×
under the threshold, so taps, pips and the dots keep the ≤4.5 ms path.
Glass-verified with a finger: swipes slide, taps unchanged.

## 8. Reproducing the evidence

```sh
./build.sh tab1a-amp-shadow && ./flash.sh tab1a-amp --port /dev/cu.usbmodem83101
# before-state pair:  ./build.sh tab1a-amp-ui   (same bench, full-refresh + sync push)
# GLASS FIRST: power-cycle the board, swipe a page by hand (it slides, §7.7),
# then tap a tile (the screens act over the bus, §1), then
#   benchpat dred    -> solid red (not blue: wire-order 565; not snow: CASET re-arms)
#   benchpat off     -> bench resumes; the numbers below finally mean photons
cd zmk && .venv/bin/python esp-port/bringup/tab1a-usj-bootlog.py -w 2 -t 14 --prime -s "crash" -s "crash"
```

The default bench image is passive (touch it, don't simulate it). The
screen-cycle / injection lines below need the bench machine re-armed with
`esp-port/bringup/tab1a-appcpu-bench-machine.conf` (extra conf for the UI
image — recipe: `bringup/README.md`); with the machine on, `crash` also prints
the action-loop verdict (`actions 0x8f: …`).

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

Relevant code: `app/src/ui_link/appcpu_psram.c` (bench indev, transition queue,
animation load, stats windows), `app/src/ui_link/crumb_shm.h` (`amp_bench` cells)
+ `crumb.c` (the `crash` printers), `app/module/drivers/display/axs15231b.c`
(shadow merge, async push, stats, trace), `app/module/include/zmk/axs15231b_stats.h`,
`app/module/drivers/input/axs15231b_touch.c` (10 ms scan, ghost/reset),
`zephyr/modules/lvgl/lvgl_display.c` (flush thread + blocking wait_cb),
`app/src/display/main.c` + `screen_mgr.c` (chosen display, rotation, workqueue),
`esp-port/bringup/README.md` (fragment table), `esp-port/bringup/tab1a-appcpu-shadow.conf`
(partial route), `patches/0018-*` (read-window), `patches/0019-*` (lean PIO feed).
