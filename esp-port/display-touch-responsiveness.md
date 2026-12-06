# How display and touch work on the two cores — and why the screen feels unresponsive

Coban Tab 1a, AMP pair (a19 stage 2), 2026-12-06. Measured on the bench rig
running the `tab1a-amp-ui` build; every number below comes from a build log, a
`crash` console verdict, or a `.config`/source reference cited inline. Deep
history lives in [`appcpu-amp-findings.md`](appcpu-amp-findings.md); this file
is the map of the running system.

## 0. TL;DR

- **Everything you see and touch runs on core 1.** The UI image owns LVGL, the
  panel, the touch controller and the backlight. Core 0 runs the normal ZMK
  firmware and owns flash, PSRAM bring-up, USB/console and the mailbox "UI bus"
  (proven, but not yet a screen's data source).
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
| Mailbox UI bus (`ui_link`) | client (READY/POSITION/LAYER/KEYMAP/BATTERY/… proven 582/582 frames) | server; **screens do not consume it yet** — they build from core-1-local state |

Peripherals the UI core owns are **hard-disabled in the host's devicetree**
(`esp-port/bringup/tab1a-amp-procpu-periph-off.overlay`): on ESP32-S3 interrupt
sources route per core through a matrix both images would program, and whichever
ISR runs first consumes the one shared status register — bench-proven for the
panel's bus, so `i2c0`/`ledc0` exist in exactly one image.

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
small state frames) — but note it currently carries host state that **no screen
reads yet**; wiring it (and the host→core-1 assets seam) is stage-2 work.

## 6. What would make it feel fast, ranked

| # | change | expected effect | cost / risk |
|---|---|---|---|
| 1 | **Instrument the cycle first**: timestamps for render, rotate, and push into crumb cells | turns §2's "430–700 ms total" into a split; every decision below gets cheaper | one bench session |
| 2 | **Partial rendering** (`LV_Z_FULL_REFRESH=n`, small VDBs) so a button highlight draws and flushes its rect, not the screen | biggest perceived win — idle UI stops pushing 307 KB/s; flush shrinks with the dirty area | the driver's region path must be proven for *rotated* regions (strips exist: `axs_rotate_strip`, RAMWRC); small VDBs also free slice space |
| 3 | **DMA via an internal-SRAM staging band** — reuse the existing 8-line static band, GDMA each strip instead of PIO-feeding | removes the CPU-feeding bottleneck (the 5 MB/s ceiling), keeps the PSRAM rule intact | chunked transfers add per-chunk overhead; still poll mode until #4 |
| 4 | **Fix APPCPU interrupt delivery** (intc core-id indexing, findings §"Why interrupt mode timed out") then re-enable `CONFIG_MSPI_ESP32_INTERRUPT` | flush thread sleeps instead of spinning core 1; prerequisite for shipping shape | driver/board work, bench loop |
| 5 | **Queue touch transitions in the indev** (counted down/up pairs instead of a latched snapshot) | blind windows stop swallowing taps even at today's frame rate | small; also belongs in the product glue review |
| 6 | **Ghost-stream filtering in the AXS driver** (pressure/plausibility, the existing freeze/reset logic as anchor) | removes phantom press churn that eats real clicks | bench-observable; needs ghost replay data (already logged) |
| 7 | **Strip the bench instruments** (stamp repaint, cycle machine) for the final pair | stops the guaranteed 1 Hz full-frame flush | the current instruments are the self-verification harness — keep until the product AMP shape lands |
| 8 | **Shipping-architecture decision (WP2)**: either core 1 becomes DMA-native (give the UI image PSRAM/DMA reach) or core 1 renders and a **doorbell** tells core 0 (which owns PSRAM+DMA+IRQ) to flush the PSRAM-slice frame over its fast path | ~60 ms-class frames either way; the doorbell option reuses everything core 0 already has proven | mailbox carries a pointer, not pixels (300 KB over mbox is out); ownership split is WP2's call |

One honest caveat on shipping: the current shape (PIO, poll, full-refresh,
40 MHz) is **exactly as fast as proof-of-concept needs to be, and no faster** —
1.4–2.3 fps proves pixels move, not that the architecture is slow. The bus's
theoretical data phase is ~60 ms/frame at quad 1-1-4, so the headroom for
items 2–4 is real and already priced by the G0 numbers.

## 7. Reproducing the evidence

```sh
./build.sh tab1a-amp-ui && ./flash.sh tab1a-amp --port /dev/cu.usbmodem83101   # port re-enumerated 2026-12-06
cd zmk && .venv/bin/python esp-port/bringup/tab1a-usj-bootlog.py -w 2 -t 12 --prime -s "crash"
```

```
screen cycle: last stop 3 of 4 | screens visited 0f, registry order ok 0f
touch injection: 2 of 2 injected clicks reached the widget
hit label event bitmap: 0x7 (PRESSED|RELEASED|CLICKED)
panel frame trace [stage|mode|cmd|errno]: 0x03002c00   (healthy: stage 3, PIO, RAMWR, errno 0)
flushes to the panel: 100 → 135 in 25 s                (the 1.4–2.3 fps figure)
render buffers: 1974272 B of the PSRAM slice
core 0: no crash recorded · core 1 (UI): no crash recorded
```

Relevant code: `app/src/ui_link/appcpu_psram.c` (bench indev, map, injection),
`app/module/drivers/display/axs15231b.c` (rotation, PIO band, trace),
`app/module/drivers/input/axs15231b_touch.c` (10 ms scan, ghost/reset),
`zephyr/modules/lvgl/lvgl_display.c` (flush thread + blocking wait_cb),
`app/src/display/main.c` + `screen_mgr.c` (chosen display, rotation, workqueue),
`esp-port/bringup/README.md` (fragment table), `patches/0018-*` (read-window).
