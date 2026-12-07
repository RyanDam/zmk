# APPCPU / AMP bring-up findings — a19 (second core, "LVGL on core 1")

Living doc. Plan + rationale:
[`docs/a19-tab1a-lvgl-second-core-plan.md`](../../docs/a19-tab1a-lvgl-second-core-plan.md);
acceptance gate: [`backlogs/a19-tab1a-lvgl-on-second-core.md`](../../backlogs/a19-tab1a-lvgl-on-second-core.md).
This file records what the silicon + tree actually do, phase by phase.

## State of the work (2026-12-06) — read this first

**LVGL renders AND takes touch on core 1, self-verified.** The UI image now builds
ZMK's product display stack (custom status + clock/pomodoro/stats/keymap pages,
boot splash) and proves it over the console with nobody watching the glass: the
bench walks every registered page (`zmk_display_screen_goto`, each stop confirmed
by `zmk_display_screen_current`), validates registry order with
`zmk_display_screen_find`, and injects two clicks through the real pointer chain —
verdict: **2 of 2 CLICKED on the widget**, bitmap `PRESSED|RELEASED|CLICKED`,
~2 flushes/s, driver trace healthy. Full chain, root causes and retracts below
(§LVGL on core 1 works). The 2026-12-05 state below is superseded only where it
says stage 2 is "not started".

**Reading the running system**: [`display-touch-responsiveness.md`](display-touch-responsiveness.md)
maps who owns display/touch/flash/PSRAM on each core, the full-frame + PIO +
poll-mode flush path behind the measured 1.4–2.3 fps, why touch input goes
unsampled (and sometimes unregistered) during a flush, and the ranked fix list.

## State of the work (2026-12-05) — read this first

**Proven on the bench.** Two Zephyr images boot independently and talk over the mbox
UI bus with no loss: 582/582 frames delivered, one PONG per PING, `rx_dropped 0` on
both sides, and core 1 — which has no console by design — is fully observable from
core 0's `ui status` through its shared-memory counters. A core-0 flash operation
parks core 1 and nothing corrupts (`ui restart` → `peer (boot 2)`, no crash records).

**Not started.** Stage 2 (LVGL + panel + touch on core 1). Today the host image is
built without LVGL and the UI image has the panel, touch, `spi2` and `kscan0`
`status = "disabled"`, so an AMP pair shows a black screen — by design, not a fault.

**All three gates before stage 2 are now closed.** PSRAM on core 1 works and is fast
enough (§Gates closed). The park budget that section measured — 6–31 s of core-1
parked time per boot — is now fixed rather than tuned: reads of a partition flagged
`read-window` are served as loads instead of taking the caches down
([`patches/0018`](patches/README.md)), which takes the same boot from 19,650 flash ops
/ 6,048 ms of bus to **3 ops / 9 ms** (§c06 closed, 2026-12-05). What is left before
LVGL runs on core 1 is stage 2's own work (DRAM re-split, then panel + touch, then
LVGL placement), plus two product decisions: whether the shipping build becomes an
AMP pair now or stays single-image until power is qualified, and how asset blobs reach
core 1.

**A hard limit found while trimming.** `./build.sh tab1a-amp` builds the host with
ZMK's USB device stack **off**, and that is not laziness: with `CONFIG_ZMK_USB=y` the
AMP host's `.dram0.bss` overflows `dram0_0_seg` by ~3816 B. Wired HID on an AMP host
means reclaiming that DRAM first, so anyone wiring stage 2 to a product-shaped host
starts by paying that bill.

**Live recipe** (the only one that reproduces a working pair; both need
`ESPRESSIF_TOOLCHAIN_PATH`):

```sh
./build.sh tab1a-amp          # -> firmware/tab1a-amp.bin @0x0 + tab1a-appcpu.bin @0xbb0000
./flash.sh tab1a-amp          # reads the APPCPU offset from cobantab1a-partitions.dtsi
./build.sh tab1a-amp-probe    # same pair + the P0.5 PSRAM probe on both images
```

Console is the host's USB-Serial-JTAG CDC (`303A:1001`, the same connector as
flashing): `bringup/tab1a-usj-bootlog.py` to capture across a reset (`--prime` pokes
an idle booted console without resetting), `bringup/tab1a-dongle-reset.py` for
reset/boot/download over the CH343 dongle's control lines. Commands: `ui status`,
`ui restart`, `ui ready`, `crash`, plus `settings` and `device list`.

**Trimmed 2026-12-04.** Everything bench-experimental that was superseded or unproven
is gone: the P0 doorbell tester (`app/src/tab1a/appcpu_p0.c`, `tab1a-appcpu-p0.*`,
`bringup/appcpu-hello/`), the `uart0` console variants and their five pin-pair
overlays, the console handed to core 1 (`tab1a-amp-usj-silent.conf`,
`tab1a-appcpu-usj.overlay`), the OpenOCD/GDB set, `a19-tab1a-appcpu-early.patch` and
the per-thread flash-op recorder. The sections below that name those files are
**historical**: what they measured still holds, the commands do not run.

## LVGL on core 1 works (2026-12-06) — chain, root causes, retracts

Built with `./build.sh tab1a-amp-ui` + `./flash.sh tab1a-amp` (paired fragments:
`bringup/tab1a-appcpu-display.conf`, `tab1a-appcpu-axs-force-pio.conf`,
`tab1a-appcpu-bench-indev.conf`, `tab1a-appcpu-mspi-pio-only.overlay`).

### Why the glass showed nothing while LVGL ran (closed)

1. The panel driver requests `MSPI_DMA` for every payload > 32 B, but the mspi
   driver's use of DMA is decided by the devicetree `dma-enabled` property —
   `xfer_mode` is validated, never honoured (`mspi_esp32.c` `transfer()`:
   `bool dma = config->dma_enabled`).
2. `CONFIG_MSPI_ESP32_PSRAM_DMA` is unreachable in the UI image (it depends on
   host-owned `CONFIG_ESP_SPIRAM`), so `dma_reachable()` refused PSRAM sources:
   each 307 KB flush tried a 300 KB internal-RAM bounce (`transfer_prepare_data`
   → `k_aligned_alloc`) inside the UI image's ~60 KB DRAM — ENOMEM, zero pixels
   ever sent, and the panel kept showing stale noise. A PIO-only overlay WITHOUT
   the matching driver flag was vacuous (`-ENOTSUP` refused every write — an
   earlier "PIO works" reading of it was wrong). The working combination is BOTH:
   no `dma-enabled` on the bus node AND `CONFIG_AXS15231B_FORCE_PIO=y`.
3. Latent driver bug on the same path: the pitched-flush route (`desc->pitch !=
   width`) did `k_malloc` of ~300 KB — impossible in the UI image; replaced with
   a static 8-line de-pitch band streamed as RAMWRC chunks.

### Touch: LVGL DOES rotate indev points — two claims retracted

`lv_display_rotate_point` runs inside `indev_pointer_proc` on EVERY read, using
`lv_display_get_rotation` (set from the panel node's `rotation = <90>` by
`app/src/display/main.c::display_setup_rotation`). Therefore an indev read_cb
feeds PHYSICAL portrait coordinates and LVGL composes the landscape logical point:
`logical = (479 - phys_y, phys_x)`. Bench map: raw_x 12..310 → phys_x 0..319,
raw_y 14..461 → phys_y 0..479. (The first pass — raw_y → phys_y 479..0 — had the
long axis mirrored; a bench finger caught it: horizontal registered flipped,
vertical right. The fix belongs in the phys_y formula, since on-screen
horizontal is logical_x = 479 − phys_y. Injection cannot catch a mirrored axis:
`bench_raw_at_logical` inverts the same map, so a self-consistent mirror still
"hits".)

- **Retract** "LVGL v9 indevs do not apply display rotation" (an earlier probe's
  reading): false, and it made the first bench map pre-rotate — every injected
  press landed ~1 px outside the target and clicks never closed.
- **Retract** "the product's `ui_helpers.c` indev carries the same latent
  rotation bug": its SW-route comment ("lv_indev rotates against
  `lv_display_get_rotation()` already") is correct — the SW route feeds raw and
  LVGL rotates, which matches this calibration. The wrong-coordinate behaviour
  seen earlier came from the `LV_Z_POINTER_FROM_CHOSEN_TOUCH` glue path, not
  ui_helpers. (No product bug to file for this; the glue-vs-ui_helpers overlap
  is still worth a look in stage 2.)

### Other measured facts

- **`k_msleep` on the UI image's sysworkq is unreliable**: `k_msleep(700)`
  measured 238 ms (`k_uptime_get` delta). Self-verification timing must come
  from an `lv_timer` on the LVGL thread — the same clock indev polls run against.
- **Ghost touch stream**: the AXS controller emits bursts of ABS pairs + KEY
  up/down reports with no finger (402 BTN_TOUCH downs in one untouched boot).
  Harmless to the verdict (only CLICKED counts) but it churns LVGL press state —
  a driver-layer item for stage 2 (filter by pressure/consistency).
- **Two pointer indevs do not coexist**: screen_mgr's `zmk_ui_indev_init()` plus
  a bench indev = interleaved PRESSED/PRESS_LOST dispatch, zero clicks. The UI
  image skips the product registration
  (`CONFIG_ZMK_TAB1A_APPCPU_SKIP_UI_INDEV`, bench Kconfig, default n — product
  .config never carries it; pad builds byte-identical after every change).
- **Assets stay host-owned**: `CONFIG_ZMK_ASSETS` off in the UI image —
  `assets.c` binds `chosen zephyr,flash-controller`, and main flash (MSPI) is
  core 0's, same ownership rule as PSRAM. `screen_mgr.c` now guards
  `zmk_assets_probe_early()` with `IS_ENABLED(CONFIG_ZMK_ASSETS)` so a
  no-assets image links (product: assets always on → no-op change).
- PSRAM slice usage: 1,974,272 B of the 2 MB (2×300 KB VDBs + 1 MB LVGL pool +
  300 KB driver rotation frame + glue); panel bus at native 40 MHz PIO.

### Self-verification (no human needed to prove it)

The report loop + `stamp_tick` in `app/src/ui_link/appcpu_psram.c` walk all four
pages and inject two clicks; the host's `crash` command prints the whole verdict:

```
screen cycle: last stop 3 of 4 | screens visited 0f, registry order ok 0f (clock,pomodoro,stats,keymap)
touch injection: 2 of 2 injected clicks reached the widget
inject window: label PRESSED 3 RELEASED 736, polls pressed 271
hit label event bitmap: 0x7 (PRESSED 1 RELEASED 2 CLICKED 4 ...)
panel frame trace [stage|mode|cmd|errno]: 0x03002c00
render buffers: 1974272 B of the PSRAM slice
```

## Gates closed (2026-12-04) — PSRAM, MMU, and the park budget

All three measured on the bench with `./build.sh tab1a-amp-probe` + `./flash.sh
tab1a-amp`. Instruments: `ui_psram` (P0.5 probe, `app/src/ui_link/psram_probe.c`),
`ui park` (barrier accounting, `flash_barrier.c`), `crash`. Every figure below came
from the console of the pair built from this tree — the probe's `psram:` lines are
core 1 speaking through `esp_rom_printf`, since it has no console of its own.

### G0 — PSRAM owned by core 1: **PASS**, and fast enough

| test | what it decides | measured |
|---|---|---|
| M1 translation | can core 1 address core 0's PSRAM at all | `M1 map OK (msync 0, mismatches 0)` — all 65536 words of a 256 KB slice, read through core 1's own MMU + cache |
| M2 coherence | does a core-1 read of memory core 0 changed come back stale | **no stale read, 3/3** (warm line, at boot and in the quiet state): warmed with `00000000`, core 0 wrote `c0ffee01`, core 1 read `c0ffee01` with no sync at all |
| M3 lifetime | does a **dirty** core-1 line survive a real core-0 flash op | core 1 stamps 512 words and leaves them dirty → core 0 runs a real `settings_save_one()` (so through the barrier, cache down, core 1 parked) → core 1's own view 0 bad, write-back, core 0 after invalidate 0 bad: `SURVIVED` |
| M4 bandwidth | can anything render here | 256 KB from core 1: **write 7076 µs, write-back 480 µs, read 4302 µs** → write 36 KB/ms, read 59 KB/ms. A 150 KB draw buffer fills in ~4 ms against a 40 ms frame budget |

So the ~72 KB internal pool is no longer the wall: LVGL's heap and two full
framebuffers fit in PSRAM on core 1, at a cost that fits inside a frame.

M2 deserves its caveat, because a "no stale read" result is easy to over-read.
`CONFIG_DCACHE=y` on both images, so the expected result was staleness; the observed
result is coherence, three times over, with the line proven warm. *Why* is not
established — the likeliest explanation is that the peer core's window to that page
is not cached, which would also explain M1 needing no invalidate and M3 working. It
is not worth resolving, because the rule it leaves behind is the safe one either
way: **the producer write-backs (`C2M`) before publishing, and the consumer
invalidates (`M2C`) before reading** — M4 prices that discipline at 480 µs per 256 KB,
which is nothing next to a 40 ms frame. Two things learned the hard way while
measuring it: `M2C` rejects `ESP_CACHE_MSYNC_FLAG_UNALIGNED` outright
(`modules/hal/espressif/components/esp_mm/esp_cache_msync.c:133`), so a msync call can
"run" and do nothing (error 258) — use the aligned form in both directions; and the
line size here is 16 B (`CONFIG_DCACHE_LINE_SIZE=16`), not the 32 B assumed
everywhere else.

### G1 — MMU discipline: **PASS structurally**

The dangerous failure mode is one core remapping the shared S3 flash MMU and
evicting the other core's mapping: a fault on the core you are not looking at. It is
now ruled out by construction rather than by discipline — `nm` on the UI image's ELF
finds **no** `esp_mmu_map`, `spi_flash_mmap`, `esp_init_psram` or
`esp_psram_smh_init`, so core 1 is not merely careful about remapping, it cannot.
On core 0 the mapping writers are one-shot: PSRAM at SoC init
(`zephyr/soc/espressif/esp32s3/soc.c:61-65`) and the peer image in the AMP loader
(`zephyr/soc/espressif/common/loader.c:278`). The one runtime-reachable remap call
site is `esp_flash_read_encrypted()` → `spi_flash_mmap()`
(`modules/hal/espressif/components/spi_flash/esp_flash_api.c:1275`), and it is dead
code here because flash encryption is off.

Invariant to keep: neither image may call an mmap API at runtime. If a future feature
wants `spi_flash_mmap()` (a big asset blob mapped lazily, say), it may only be called
on core 0, and only with core 1 parked.

### G2 — the park budget: measured, and it refutes the plan's fix

`ui park` times the same window from both sides: core 0 times pause→resume, core 1
times its own park loop. The two totals agree to 0.15% (6,048 vs 6,014 ms), which is
what confirms the park really is the whole operation rather than a handshake.

| boot | ops | core-0 bus busy | core 1 parked | worst single op |
|---|---|---|---|---|
| control | 19,650 | 6,048 ms | 6,014 ms | 7 ms |
| control, dirtier NVS | 27,932 | 31,234 ms | 31,185 ms | 10 ms |
| `+NVS_LOOKUP_CACHE` | 7,259 | 22,068 ms | 22,056 ms | 6 ms |
| `+ name cache` as well | 7,259 | 22,067 ms | 22,055 ms | 7 ms |

Per-op the budget is easy: 6–10 ms worst case, a quarter of a frame, so a
framebuffer on core 1 survives an op. What kills it is the total: 6 s, and up to 31 s
(~26% of the first two minutes of life), all of it at boot — which is precisely when
a UI has to come up. The count is also NVS-state dependent (19.6k vs 27.9k across
boots), so **any c06 measurement has to control for NVS state**; that is why the A/B
above re-ran the control last.

The plan's fix — `CONFIG_NVS_LOOKUP_CACHE` and `CONFIG_SETTINGS_NVS_NAME_CACHE` —
measures as a **regression**: op count falls 63%, and the time core 1 spends parked
rises 3.7×. The name cache on top of it changes nothing measurable (identical op
count, 1 ms apart). Neither belongs in a product config.

And the reason is visible in the source: the cost is not the number of NVS calls, it
is that **every** `flash_read()` takes the cache down — `flash_esp32_read()`
(`zephyr/drivers/flash/flash_esp32.c:370`) ends in `esp_flash_read()`, and every HAL
flash op is bracketed by `spi_flash_disable_interrupts_caches_and_other_cpu()`
(`modules/hal/espressif/components/spi_flash/cache_utils.c:108`). A knob that trades
many small reads for fewer large ones therefore makes the parked time worse, exactly
as measured. So c06's real fix is the read path, not the config: read through the
memory-mapped window (a memcpy from the DROM alias) instead of the cache-off path, so
a settings load costs zero bus-down time and core 1 never parks at all. That also
removes the last reason a stage-2 UI would stutter at boot, which makes it the
highest-value change on either side of this work. Its first measurement is small:
prove a window memcpy at the NVS partition's offset returns the same bytes as
`flash_read()` there.

(One correction to an earlier version of this file: it advised reproducing the storm
with `CONFIG_FLASH_STATISTICS`. That symbol does not exist in this Zephyr pin — there
is no `flash_stats` shell command to read. `ui park` is the instrument.)

## How AMP actually works here (source-verified, v4.5.0-18 pin)

- **Trigger:** `CONFIG_MBOX=y` (or IPM) in the PROCPU build →
  `CONFIG_SOC_ENABLE_APPCPU` (`zephyr/soc/espressif/common/Kconfig.amp`) →
  `SYS_INIT(esp_appcpu_init, POST_KERNEL)` in
  `zephyr/soc/espressif/esp32s3/esp32s3-mp.c` (compiled only when
  `!SOC_ESP32S3_APPCPU`, so the APPCPU image never self-loads).
- **Loader:** reads partition label `slot0_appcpu_partition` **at offset
  0x20**, expecting the ESP *load header* (magic `0xace637d3`) — **not** an
  ESP image (magic `0xE9` is explicitly rejected). No packaging step: the
  APPCPU linker (`soc/espressif/esp32s3/default_appcpu.ld`) emits
  `.mcuboot_header` (0x20 pad) + `.metadata` (the header, with entry +
  IRAM/DRAM/IROM/DROM VMA/LMA) at the front of `zephyr.bin`. IROM/DROM are
  flash-mapped for core 1 by `map_rom_segments(1, …)`.
- **Failure modes at boot:** empty/foreign partition → `abort()` on PROCPU
  ("Unknown or empty image detected") ⇒ **flash the appcpu image before or
  with** a PROCPU image built with MBOX on. Region sanity is enforced
  against `esp_ptr_in_iram/dram`, so the Kconfig.amp region defaults
  (64 K IRAM / 64 K DRAM / 1 M IROM / 1 M DROM) are load-bearing.
- **Console:** Zephyr serial is PROCPU-only (upstream board docs); APPCPU
  output goes through the ROM path (`esp_rom_printf` → UART0), interleaving
  with the PROCPU console on the bench.
- **mbox:** one `mbox0` (FROM_CPU_INTR0/1 doorbell, `ipmmem0` 0x400 B);
  driver reports **max_channels = 1** and treats the channel id as a tag —
  the pair (proccpu tx=1/rx=0, appcpu tx=0/rx=1) is the upstream sample
  convention and works; payloads ≤ shm size, doorbell-only (`NULL`) is the
  safe shape.
- **Memory:** APPCPU dtsi = `esp32s3_appcpu.dtsi` (sram1 = 416 K AMP carve
  at 0x3fc88000) — our board file includes it; do NOT reuse the PROCPU
  dtsi. PSRAM is off on APPCPU for P0; the PSRAM/linker carve is P2 work.

## P0 — boot + doorbell (kill gate)

*Historical: the `appcpu-hello/` image and `tab1a-appcpu-p0.{conf,overlay}` it used were
removed 2026-12-04; the stage-1 bus now proves the same round trip, and `&amp_stage`
covers early-boot position. The findings under this heading are what mattered.*

Build from workspace root (`zmk/`):

```sh
# 1. APPCPU hello image
sh -c 'source .venv/bin/activate 2>/dev/null; \
       export ESPRESSIF_TOOLCHAIN_PATH="${ESPRESSIF_TOOLCHAIN_PATH:-/opt/espressif/tools}" \
              ZEPHYR_TOOLCHAIN_VARIANT=cross-compile CROSS_COMPILE=xtensa-esp32s3-elf-; \
       TH="$ESPRESSIF_TOOLCHAIN_PATH/xtensa-esp32s3-elf/bin"; \
       export PATH="$TH:$HOME/.local/bin:$PATH"; \
       west build -b cobantab1a/esp32s3/appcpu -p always -d build/appcpu-hello \
         esp-port/bringup/appcpu-hello -- -DTOOLCHAIN_HOME="$TH"'
xxd -o 0x20 -l 8 build/appcpu-hello/zephyr/zephyr.bin   # expect d3 37 e6 ac at 0x20

# 2. PROCPU image (bench variant: MBOX + tester module + partition)
sh zmk/esp-port/build_cobantab1a.sh \
  -C esp-port/bringup/tab1a-appcpu-p0.conf \
  -O esp-port/bringup/tab1a-appcpu-p0.overlay

# 3. Flash appcpu FIRST (avoids the empty-partition abort boot-loop):
./flash.sh --file zmk/build/appcpu-hello/zephyr/zephyr.bin --offset 0xbb0000 --no-reset
./flash.sh tab1a            # PROCPU image (combined 0x0 layout), resets into app
```

Watch (P1 header UART0, per the bench runbook conventions):

```
apcp0: ready (rx 0, tx 1) — waiting for APPCPU pings     ← PROCPU
apc0: hello from APPCPU (cobantab1a/esp32s3/appcpu)      ← core 1 alive (ROM path)
apc0: PING 1 sent
apcp0: PING 1 from APPCPU on channel 0                   ← appcpu→proccpu IRQ OK
apc0: PONG 1 from PROCPU on channel 1                    ← proccpu→appcpu IRQ OK
(then every 2 s)
```

**Kill gate:** the four lines above on tab-01 glass. Failure → record under
Results, keep the single-core shape, upstream-watch (hal SMP series + a
future Zephyr S3 SMP); P1+ stays dead until it passes.

### Results

_(bench pending)_

| Date | Tab | Build | Result | Notes |
|---|---|---|---|---|

## Gotchas (cumulative)
- **A `dt_spec` node needs the driver built, not just `status = "okay"`.** Referencing
  `DT_NODELABEL(wdt0)` on esp32c3 (node okay, `CONFIG_WDT_ESP32` not set — the hello
  builds) fails to link with `undefined reference to __device_dts_ord_NN`, and
  `DEVICE_DT_GET_OR_NULL` does not help: it keys on node existence. Any optional-device
  helper must guard on the driver symbol as well (`behavior_reset.c`'s download-mode
  reboot). Found by building `./build.sh all`, which the AMP work had never run.
- **Listener and init signatures are load-bearing, not cosmetic.** ZMK's dispatcher
  (`app/src/event_manager.c`) switches on a listener's `int` return: returning anything
  but `ZMK_EV_EVENT_BUBBLE` stops that event reaching later subscribers. Installing a
  `void` handler (the `-Wincompatible-pointer-types` the AMP listeners produced) leaks a
  garbage register value, so key events could randomly fail to reach the keymap. Same
  trap for `SYS_INIT`, whose return value Zephyr treats as an error code.

- Loader abort on an empty `image-0-appcpu` partition loops PROCPU boot —
  if the tab goes dark after a P0 build, the appcpu image is missing or at
  the wrong offset (0xbb0000, must match the overlay/board-dts pair, and must
  stay 64K-aligned: see "Core 1 never answers the UI bus" below).
- `build/cobantab1a` artifacts from a P0 build are **not** the product
  image (MBOX partition differs — slot1 shrunk); rebuild default before
  shipping anything from it.
- `esp_rom_printf` output appears only after the ROM has set up UART0;
  nothing before the banner.
- The archived P0 doorbell-only PROCPU conf no longer links after 0013
  (`esp_amp_pause/resume_appcpu` need `CONFIG_ZMK_UI_REMOTE`): rebuild P0
  with the P1+ shapes instead — the doorbell path is the same mbox.
- A build dir previously configured with `-O tab1a-amp.overlay` keeps it in
  the CMake cache: rebuilding the P0 hello shape in the same dir links
  against the AMP fabric invisibly. Delete the dir (or pass `-p auto`) when
  switching shapes; `appcpu-hello/CMakeLists.txt` now carries
  `flash_barrier.c` so both cache states link either way.

## Implementation status — P1–P4 stage 1 (code complete, bench pending)

Everything below builds green as of 2026-12-03 (see `bringup/archive/a19-verify-matrix.sh`
for the regression sweep); none of it is flashed yet — first bench is the user's.

**Deviation from the plan (documented, deliberate):** the P2 blitter-server
phase merged into P3/P4 — the final shape is "full UI behind
`CONFIG_ZMK_UI_REMOTE`", and a separate frame-protocol stage would have been
throwaway code. The P4 landing is staged so the bench can stop at stage 1:

* **Stage 1 (now):** panel + LVGL stay on PROCPU; the UI bus carries
  heartbeat, state mirror, log relay, fault relay and the UP relays. The UI
  image is a real ZMK app on core 1 with all devices off.
* **Stage 2 (next):** panel nodes move to the appcpu dts/overlay, LVGL heap +
  VDB into PSRAM (the four hand-mapped pieces under "PSRAM" below), the client
  drops `CONFIG_ZMK_DISPLAY`, and the screens switch their reads to
  `zmk/ui_state_remote.h` mirror accessors. The fallback if PSRAM-on-core-1
  fails on bench is the P2-style frame server (unchanged from plan R-risk
  handling).

**Module:** `app/src/ui_link/` — `protocol.h` (v2: message-per-doorbell,
`[type][len][payload]` ≤ 500 B in the mbox driver's own 512 B halves),
`transport.c` (ISR→k_msgq→sysworkq RX; spinlock+bounded-EBUSY TX; stats),
`client.c` (READY/heartbeat/watchdog, `ui restart` = reload+reboot the UI
image + zero the stale busy flag; log+fault sinks; shell), `server.c`
(pong, log backend→`UI_T_U_LOG` via the standard formatter, fatal relay +
park), `state_client.c` (publishers + UP relay application), `state_server.c`
(mirror + event echo + UP senders). Public seams: `zmk/ui_link.h`,
`zmk/ui_state_remote.h` (UP senders resolve to native calls in non-server
builds — one code path in the screens).

**Build/flash entry points (workspace root):**

```
./build.sh tab1a-amp     # APPCPU UI image + PROCPU AMP image (pristine)
./flash.sh tab1a-amp     # appcpu image @ the dtsi-derived offset FIRST, then procpu @ 0x0
```

Under the hood: `zmk/esp-port/build_cobantab1a_appcpu.sh -A app` with the
shadow `ZMK_CONFIG=esp-port/bringup/tab1a-appcpu-config` (the product shield
conf would enable every PROCPU stack on the UI core — the shadow keeps the
shield's overlay/keymap with an EMPTY conf), `-O tab1a-amp.overlay` +
`-O tab1a-appcpu-drivers-off.overlay` + `-M -DSHIELD=cobantab1a`. The fabric
is an **opt-in overlay**, not board dts: the DT preprocessor cannot see
autoconf.h, so self-gating is impossible and a dtsi include would dirty the
product dts. The AMP images link at `build/cobantab1a-appcpu/zephyr/zmk.bin`
and `build/cobantab1a-amp/zephyr/zmk.bin`.

**Memory contract (measured, pinned in the board `Kconfig.defconfig`):**
`ESP_APPCPU_IRAM_SIZE=0x8000` + `ESP_APPCPU_DRAM_SIZE=0xA000` — the window is
IRAM+DRAM together (`default.ld` carves one pool out of PROCPU DRAM; the
APPCPU linker sizes `dram0_1_seg` as IRAM+DRAM), so this is a 72K pool. The
first full-app stage-1 image needed a bump past the inherited 32K, and the
first bench boot needed the PROCPU side fixed (see "First boot of the pair"
below: at 0xC000 the PROCPU image no longer fit with the PSRAM driver, and
stage-1 PROCPU does not use PSRAM, so PSRAM is off there and 0xA000 fits with
~4.9K spare). Only `CONFIG_MBOX` builds pay the carve-out; product
`.config`/dts untouched — matrix-verified. Measured: APPCPU stage-1 image
`dram0_1_seg` 65512/73728 (88.9%), PROCPU AMP image (PSRAM off, display stack
still on) `dram0_0_seg` 302304/307200 (98.4% — 4.9K spare). Both images must
be rebuilt together whenever these numbers move — they share the carve-out.

**Flash-op barrier (implemented; bench-checkable):** esp-port/patches/0013
rewires `SPI_FLASH_PAUSE_OTHERS()` (the HAL seam around every flash
operation, cache-still-up) to `esp_amp_pause/resume_appcpu()` when
`CONFIG_SOC_ENABLE_APPCPU`; the strong definitions + the parked IRAM ISR
live in `app/src/ui_link/flash_barrier.c` (handshake in shm0 @ 0x3fce5400,
core-1 INTLEVEL-3 park on FROM_CPU_INTR2 — above the mbox doorbell, which
keeps the doorbell masked while core 1 parks). The patch cannot regress
single-image builds: the macros stay empty without `CONFIG_SOC_ENABLE_APPCPU`
(matrix re-verifies product + pad12b). Bench check: connect BLE on the AMP
pair (profile save → erase/write), the UI image must survive; without the
barrier that would take core 1 down.

**Bench order (one session):**
1. `./build.sh tab1a-amp && ./flash.sh tab1a-amp` (order enforced by the script).
2. Expect: product-shaped boot on procpu (display works as today), `ui status`
   shows `server: alive` within ~1 s, `apc|`-prefixed log lines streaming,
   `ui restart` bounces the UI image without touching BLE/HID.
3. Connect a BLE profile (settings save) → `ui status` still `server: alive`
   → the flash barrier works.
4. P0.5 probe (stage-2 go/no-go): `./build.sh tab1a-amp-probe &&
   ./flash.sh tab1a-amp` — same pair + `CONFIG_ZMK_TAB1A_PSRAM_PROBE`.
   Expect the UI core to print `psram: PATTERN OK map on core 1 (msync 0,
   mismatches 0)` (UART/ROM + relayed log) within ~3 s. Then `ui_psram w`
   on the host shell → `psram: saw marker N` on core 1 within one 10 s
   tick; `ui_psram r` dumps both sides' counters. Outcomes: pattern OK +
   msync 0 + markers seen = green light for stage 2 (LVGL heap/VDB in
   PSRAM, shared S3 MMU + per-core msync); silence = core-1 fault (the fatal
   relay/watchdog log the reason); mismatch or msync error = cache
   attributes need fixing first (record the numbers).

**Open before stage 2 is real (known, not forgotten):**
- ~~PSRAM visible + L1-cached + coherent-enough on core 1~~ → measured by
  the P0.5 probe above (`psram_probe.c`; the S3 MMU tables are per bus, not
  per core, and PSRAM BSS placement works today — `.ext_ram.bss` @
  0x3c080000 in the AMP map). Stage 2 just consumes the probe's answer:
  a `UI_T_U_PSRAM_ALLOC`-style slice service on the client heap if green.
- ~~Flash-op barrier~~ → implemented (see above); bench-verify with a
  settings save.
- ~~Tile-labeling split~~ done: `zmk_display_binding_label/_color` moved to
  `app/src/display/tile_label.c` (LVGL-free, builds with the display stack
  off); the display-config round-trip is relayed (`UI_T_U_DISPLAY_CFG_SET`
  → `zmk_display_config_set()` on the client → re-broadcast) and the client
  keeps a local cache when `CONFIG_ZMK_DISPLAY_SCREEN_MGR` is off.
  Remaining for stage 2: screens' *reads* (pomo/stats/layer state) switch
  to the `zmk/ui_state_remote.h` mirror accessors, panel nodes move to the
  APPCPU overlay, and the anim streaming path.
- Anim asset streaming (client streams files → server caches in PSRAM).

## First boot of the stage-1 pair — the APPCPU/PROCPU DRAM alias (closed)

| Date | Tab | Build | Result | Notes |
|---|---|---|---|---|
| 2026-12-03 | tab-01 | stage-1 pair, pre-0014 (`0x8000 + 0xC000`) | **FAIL — boot loop** | silent `rst:0xc (RTC_SW_CPU_RST)` about every second |
| 2026-12-03 | tab-01 | stage-1 pair, post-0014 (`0x8000 + 0xA000`, PROCPU PSRAM off) | **boots** | `CB3A:CB1A` enumerates and stays; no reset loop over minutes; console not read yet (next section) |
| 2026-12-04 | tab-01 | USJ bench console (`0x0` + `0xba8000`) | **console live, core 1 silent** | `ui status` → `server: offline`, `tx ok/busy/dropped 1/9984/1248`, `rx ok 0`; boot log `amp: core 1 missed flash barrier`; GPIO43/44 leg proven dead (`esptool` there gets "No serial data received" while the chip is in the ROM loader) |
| 2026-12-04 | tab-01 | aligned APPCPU partition (`0x0` + `0xbb0000`, patch 0015) | **mapping fixed, core 1 still silent** | both XIP apertures now map exactly; pair boots; `ui status` unchanged (`server: offline`), core 1 in `_DoubleExceptionVector` with every fault PC inside IRAM → second, unrelated fault |

Symptom: the PROCPU image died about one second into boot, repeatedly, with
`rst:0xc (RTC_SW_CPU_RST)` (i.e. `abort()`) and no useful text. Bisect on
glass: the same crash with `CONFIG_ESP_SPIRAM=n` (PSRAM exonerated) and with
the P0 *hello* APPCPU image in place of the stage-1 image (so the APPCPU image
content is irrelevant — the fault is on the PROCPU side while loading it).

Root cause: `soc/espressif/esp32s3/memory.h` chooses the user DRAM ceiling with
`#ifdef CONFIG_ESP_SIMPLE_BOOT` **before** `#elif defined(CONFIG_SOC_ENABLE_APPCPU)`,
so a simple-boot AMP PROCPU build capped DRAM at the simple-boot shared-buffer
end (`0x3fce9704`) instead of the APPCPU contract value (`ipmmem0` @
`0x3fce5000`). PROCPU therefore linked 0x4704 bytes past the start of the
APPCPU SRAM pool, and `load_segment()`'s copy of the APPCPU IRAM image to
`0x403c1000…` wrote into PROCPU's own `.bss` (same physical blocks, IRAM view).
Proved with a canary: while copying, word `0x403c1f24` killed a marker at
`0x3fcd1f24` with the byte-identical image word from segment offset 0x3D24. The
corrupted object was `non_iram_int_disabled_flag` (`intc_esp32.c`), so the next
`esp_intr_noniram_disable()` saw "already disabled" and `abort()`-ed — hence a
silent RTC_SW_CPU_RST loop. Upstream only CI-builds MCUboot AMP, where the
`#elif` branch wins, so the bug is latent there.

Fix: carried patch `esp-port/patches/0014-esp32s3-amp-user-dram-end-priority`
(README row included) gives the APPCPU branch priority, matching the comment
above it. Both images then tile exactly — PROCPU `iram0_0_seg`/`dram0_0_seg`
end at `0x403c3000`/`0x3fcd3000`, the APPCPU pool begins there, and the IPC
nodes above `0x3fce5000` are outside both linkers.

Two consequences of the correct (smaller) PROCPU DRAM region: the display
stack can no longer live in the client image at all (`CONFIG_ZMK_DISPLAY=n` /
`CONFIG_LVGL=n` in `tab1a-amp-procpu.conf` — the product image alone already
wants more internal DRAM than the carved region leaves), so **the AMP bench
images keep the panel dark on purpose** (the UI image has `axs15231b`/`spi2`
off too): a dark screen after flashing an AMP image is not a boot failure, and
stage 2 is what hands the panel to core 1. Contract settled at
`DRAM 0xA000` (72K pool); the client then measures
`dram0_0_seg` 295448/307200 with PSRAM on.

## Bench console: reading the AMP pair without the USB PHY

*Historical commands: the `tab1a-amp-benchcon.conf`/`.overlay` pair and its pin-pair
overlays were removed 2026-12-04. What survives is the USJ shape
(`tab1a-amp-benchcon-usj.{conf,overlay}`), described in “State of the work” above.*

The AMP image's console was on the product choice (`usb_serial`, the
USB-Serial-JTAG CDC on GPIO19/20), and at the bench that path is unusable for
a bring-up: no prompt, no log relay — and the CH343's data pair is the
bench's known-dead segment (`tab1a-bench-runbook.md` §USB-TTL bench dongles:
both dongles pass all four strap/GND signals, both silent on data, the
discriminator never run).

Bench fragments (see `bringup/README.md` row): `-C esp-port/bringup/tab1a-amp-benchcon.conf`
(USB device stack off → GPIO19/20 free, Studio UART RPC transport off because
it binds the shield's CDC uart) + `-O esp-port/bringup/tab1a-amp-benchcon.overlay`
(disable `usb_serial`, point `zephyr,console`/`shell-uart` at `uart0`) + one
pin-pair overlay. **With the wiring this unit is on — CH343 on P1's
`TXD2`/`RXD2` = GPIO43/44, and GPIO19/20 being the USB-C D-/D+ plugged into
the Mac (`tab1a-hardware-map.md:43`) — the pair to use is
`-O esp-port/bringup/tab1a-amp-benchcon-4344.overlay`** (the board default
pins, which are also the ROM's UART download pins: one pair serves shell,
logs and `esptool`). The `19tx-44rx` / `20tx-44rx` / `19tx20rx` / `20tx19rx`
variants exist to bypass the historic `TXD2` suspect (
`tab1a-hardware-map.md:49`) and are only usable with the USB-C cable off the
host, because they drive a UART onto the pads the Mac is attached to.

```
cd zmk && BUILD_DIR_OVERRIDE=build/cobantab1a-amp-bcon sh esp-port/build_cobantab1a.sh \
  -C esp-port/bringup/tab1a-amp-procpu.conf -C esp-port/bringup/tab1a-amp-benchcon.conf \
  -O esp-port/bringup/tab1a-amp.overlay -O esp-port/bringup/tab1a-amp-benchcon.overlay \
  -O esp-port/bringup/tab1a-amp-benchcon-19tx-44rx.overlay
```

Measured while bringing this up (2026-12-03, tab-01, CH343 on P1):

- USB enumeration is the only state readout while the data pair is dead:
  `CB3A:CB1A` = app, `303A:1001` = ROM loader, neither = held in reset. A USB-off
  bench image deliberately shows **nothing** — absence is not a crash there.
- Through this CH343 the loader window is short: after the runbook's BOOT→EN
  sequence the `303A:1001` node appeared ~1 s later and was gone before
  esptool could claim it (three timings tried, including holding DTR; the
  runbook's "sits there until flashed" claim was measured on the CP2102 clip).
  Working alternatives on this board: the keymap's `&espboot` (Service layer
  pip 5 → bottom-right cell, `behavior_reset.c` two-stage entry) or the BOOT
  button held while tapping RST — both leave the loader up.
- `/dev/cu.usbmodem<...>` node names are shared in spirit between the tab's USJ
  and the dongle: the tab's ROM loader appeared as `/dev/cu.usbmodem83201`, so
  never assume a name — match on `VID:PID`.
- `CONFIG_ZMK_USB=n` needed one upstream-side guard: `zmk_usb_is_powered()` in
  `app/include/zmk/usb.h` referenced usb.c unconditionally, which every
  display/backlight/activity caller inherits (the a19 state client is one of
  them) → the inline now folds away under `IS_ENABLED(CONFIG_ZMK_USB)`.

### One console, two cores

The ESP32-S3 has a single internal USB PHY: the USB-Serial-JTAG peripheral and
the USB device (OTG) controller share the D+/D- pads, so exactly one image — and
within it, one of those two peripherals — can own the connector. Measured on
this unit:

| PROCPU | APPCPU | What the Mac sees |
|---|---|---|
| `usb_serial` driver **and** ZMK USB stack (product choice) | — | enumerates as the composite, 0 bytes ever read |
| `usb_serial` driver, ZMK USB off (`tab1a-amp-benchcon-usj.conf`) | — | the working bench console: logs, shell, `ui status` |
| `usb_serial` off, ZMK USB still on (`tab1a-amp-usj-silent.conf`, first version) | `usb_serial` on | nothing for core 1: core 0's device stack still holds the PHY |
| `usb_serial` off **and** ZMK USB off | `usb_serial` on | core 1's boot log and fatal dump — the point of the pairing |

Capture is `bringup/tab1a-usj-bootlog.py`: the CDC node disappears while the
chip resets, so a plain `cat` misses exactly the boot log worth reading. The
script pulses RTS (the built-in USB-JTAG maps RTS→EN), re-opens the node as it
comes back and keeps collecting across re-enumeration.

## Core 1 never answers the UI bus — first cause: APPCPU partition off the MMU page (closed; a second fault remains)

Symptom on the stage-1 pair: PROCPU boots, logs `amp: core 1 missed flash
barrier`, `ui status` says `server: offline` with `tx ok/busy/dropped`
counting up and `rx ok: 0` forever. The barrier cell in shared SRAM stayed
untouched (`req=1, ack=0xcf13992f` — the never-written sentinel), so core 1
ran none of its own code: it never got past its entry stub.

Over JTAG (built-in USB-JTAG on the USB-C cable,
`bringup/tab1a-amp-jtag-server.tcl`): core 1 sat at
`_DoubleExceptionVector+3` (`0x403c33c3`), `exccause=0` (IllegalInstruction),
`depc=0x403c3888` = `__appcpu_start`, and its IRAM read back byte-identical
to `zmk.bin` — image copy, load header and entry address were all correct.
Stepping `__appcpu_start` showed it dies at `callx8 a8` with
`a8 = 0x43e0410c` = `arch_bss_zero()`, the **first XIP fetch** the image
makes (everything before it is IRAM/ROM).

Decisive evidence was the flash MMU table, not the CPU: `mdw 0x600c5000 512`
(`DR_REG_MMU_TABLE`; entry id = `(vaddr & SOC_MMU_VADDR_MASK) / page`) showed
the two appcpu apertures mapped one 64K page low —

| aperture | vaddr | entry | entry pointed at | image actually at |
|---|---|---|---|---|
| APPCPU IROM | `0x43e00000` | 480 | flash `0xbb0000` | `0xbb8000` |
| APPCPU DROM | `0x3de10000` | 481 | flash `0xbc0000` | `0xbc8000` |

Mechanism: `esp_appcpu_image_load()` maps IROM/DROM at
`fa_offset + <seg>_flash_offset`, and the flash MMU addresses XIP in whole
`CONFIG_MMU_PAGE_SIZE` (64K) pages. `mmu_hal_map_region()` asserts alignment
with `HAL_ASSERT`, which is compiled out, so `mmu_ll_format_paddr()` truncated
the address down to the page below. The partition — `image-0-appcpu` at
`0xba8000` — was 32K off the boundary. Nothing in the boot log hints at it:
IRAM/DRAM are copied rather than mapped so they load correctly, and the
loader's segment log prints the *pre-truncation* `paddr=`.

Fixed by putting the partition on the boundary and making the rule loud:

- `app/boards/others/cobantab1a/cobantab1a-partitions.dtsi`: `image-0-appcpu`
  → `0xbb0000` (2016K, still ends exactly at `assets`), and `slot1`
  3936K → 3904K: the old size ended at `0xbb8000`, so slot1 also overlapped
  the appcpu partition's first 32K.
- `esp-port/patches/0015-esp32s3-amp-appcpu-xip-alignment.patch`: the loader
  aborts and names the alignment rule instead of mapping garbage.
- `esp-port/build_cobantab1a_appcpu.sh`: checks the partition offset against
  `CONFIG_MMU_PAGE_SIZE` from the built tree and fails the build.

Verified on tab-01 (2026-12-04, pair at `0x0` + `0xbb0000`): the loader's two
apertures now land exactly —

| aperture | entry | entry points at | image is at |
|---|---|---|---|
| APPCPU IROM `0x43e00000` | 480 | flash `0xbc0000` | `0xbc0000` |
| APPCPU DROM `0x3de10000` | 481 | flash `0xbd0000` | `0xbd0000` |

and the pair runs (console, shell, BLE, `ui status` all live), **but core 1 still
does not answer**: `ui status` stays `server: offline` / `rx ok: 0` while `tx`
counts up. So the misalignment was real and is gone; it was not the whole
story. What the bench then showed about the remaining fault:

- Barrier cells (`mdw 0x3fce5400 4`): `req` increments with the client's
  250 ms loop, `ack` stays `0xcf13992f` (never written) → core 1 runs none of
  its own code, and `skip=1` rules out the release race (it boots past the
  wait by design).
- Core 1 sits at `_DoubleExceptionVector+3` with `exccause=0`
  (IllegalInstruction), `epc1=0x403c42e7`, `depc=0x403c42a4`, `a1=0` — all of
  them inside **IRAM** (`iram0_1_seg`), i.e. this is no longer an unfetchable
  XIP address. Stepping is inconclusive from a hand-restored state (see the
  `PS.EXCM` note below), so this needs the image's own fault decoder.
- `EXTMEM`'s MMU-fault record (`mdw 0x600c011c 8`: `cache_mmu_fault_content`,
  `cache_mmu_fault_vaddr`) reads 0 → the hardware did not reject an MMU entry,
  which is consistent with the table being correct now.

Next read is core 1's own `>>> Zephyr fatal error` dump, via the
one-console-owner pairing described in the next section.

### JTAG notes worth keeping (core 1, ESP32-S3, OpenOCD 0.12.0-esp32-20260831)

- `mdw` of a flash-mapped aperture returns `bad00bad` on **both** cores, even
  core 0's live `.text` at `0x42000000`: the debug read does not go through
  the flash cache. Never conclude "not mapped" from such a read — read the MMU
  table instead.
- Hardware breakpoints (`bp <addr> 3 hw`) armed after `targets esp32s3.cpu1`
  still land on cpu0's list and never fire on cpu1; single-stepping works. A
  chip reset also resets the debug controller and drops armed breakpoints, so
  re-entering the entry stub by hand is how to re-run it.
- Restoring state by hand to re-enter an Xtensa windowed prologue: `PS.EXCM`
  is **bit 4**, so `ps=0x1f` leaves EXCM set and `entry a1,32` itself faults
  (illegal in exception mode) — use `ps=0x0f` with `windowbase=0
  windowstart=1`. That artifact produced one false "the `entry` is illegal"
  reading before it was spotted.
- `set_reg {ar1 ...}` works; the bare `reg a1 <val>` form silently does not
  stick.
- GDB (:3333) only ever binds cpu0 here (`esp32 smp on`, `smp_gdb`,
  `hwthread` all failed to give a second inferior), so register and MMU reads
  on core 1 go through the telnet server (:4444) under `targets esp32s3.cpu1`.

## Stage 1 bus proven — framing, counters, and a boot-time flash storm (2026-12-04)

The bench pair (procpu `build/cobantab1a-amp-usj` + appcpu `build/cobantab1a-appcpu-quiet`)
now proves the UI bus in both directions over the USB-Serial-JTAG console:

```
core 0 (host, console)          core 1 (UI, no console — shm counters only)
server: online                  rx isr == procpu tx ok  (582 == 582)
ping attempted/accepted 56/56   tx ok == procpu rx ok    (56 == 56, one PONG per PING)
procpu rx isr/ok 57/57          rx_dropped 0
```

### Root cause of "sends succeed, nothing arrives"

`ui_send` declared a 3-byte header but the driver's `data_size` argument was never
used: the ESP32 `mbox` driver reports **the whole configured window as every
message's `size`** (`zephyr/drivers/mbox/mbox_esp32.c` — `msg.size =
mbox->fifo[rx].max` — with `mbox_esp32_message_callback(..., msg->size, NULL)`).
So the receiver saw a frame whose length byte was read from an all-zero payload
word and validated it against `UI_MSG_MAX`, rejecting everything that was not
padding. Two consequences, both now enforced in code:

- the length field is 16 bits (`UI_FRAME_HDR = 3`, `len = size - 3`) because the
  log relay sends 499-byte frames, which a `uint8_t` length cannot describe;
- validation uses the driver's `size` as the bound (`size >= UI_FRAME_HDR &&
  size - UI_FRAME_HDR <= UI_MSG_MAX`), never a fixed size.

The same mismatch had silently truncated the two largest publishers: a 512-byte
`buf[UI_MSG_MAX]` cannot hold `UI_MSG_MAX + UI_FRAME_HDR`, so `publish_keymap_layers`
and `publish_battery` were overflowing it by three bytes.

### The peer core's counters, and why they were needed

Only one image has a console, so liveness and drop counters for the UI core live in
shared uncached DRAM (`amp_link@3fce5640`, `&ipmmem0 0x60`, two 48-byte `struct
ui_link_slot`), published by the peer and read by `ui status` as `peer (boot N) …`.
The raw 12-word dump that settled whether the two images agree on the struct layout
was removed once confirmed, together with the rest of `ui status`'s formatting, because
the shell thread was measured at **84% of 2048** and an overflow there takes the only
console in the pair with it (`CONFIG_SHELL_STACK_SIZE=4096`, now 40%).

### A core-0 flash op parks core 1 — measured, and what it costs

Patch 0013 routes `SPI_FLASH_PAUSE/RESUME_OTHERS()` to `esp_amp_pause_appcpu()`
(`app/src/ui_link/flash_barrier.c`), so every core-0 flash op — including NVS/settings —
parks core 1 in IRAM. Frames sent while the peer is parked are refused by design (that
is the barrier working, not a bug), so the client now resyncs after each completed op:
`esp_amp_resume_appcpu()` bumps `resync` in the barrier block, `ping_fn` sees it and
submits a work item that calls `zmk_ui_state_client_resync()`.

`ui status` counts who starts flash ops (`flash ops by <thread>: N`), and that
instrumentation found the session's real worm:

```
flash ops by main: 18816     # at 20 s, then frozen: one-shot, not a loop
```

`main()`'s `settings_subsys_init()`/`settings_load()` issues ~19k cache-disabling flash
reads at boot. It is one-shot, but it means core 0 is unreachable **and** core 1 parked
for roughly the first 20 seconds of life — which is what looked like a wedged console in
every earlier run (the USJ peripheral stays enumerated while the CPU is busy, so the
symptom is silence with the device present). It also explains the 120-frame
`tx_dropped` burst previously attributed to the 60-second autosave. For stage 2 this is
the number to beat: a settings load that parks the UI core for 20 s is not acceptable
under a running LVGL.

### Two stack budgets that were already over

- `sysworkq` (state publishing + the new resync work): 76% of 2048 → **overflowed** once
  resync walked the keymap; now `CONFIG_SYSTEM_WORKQUEUE_STACK_SIZE=4096`, measured 64%.
- `ui_send`'s frame buffer is a single core-wide array under `tx_lock` instead of a
  `UI_FRAME_MAX` stack local, so no caller pays 503 bytes of stack to send.

### Bench-console notes (measured, this rig)

- The AMP bench image's console **is** the USB-Serial-JTAG CDC, VID:PID `303A:1001` —
  identical to the ROM bootloader's. The CH343 dongle's data pair is dead, so reads and
  writes both go through the USJ: `esp-port/bringup/tab1a-usj-bootlog.py` (supports
  `--prime`, to poke a long-idle console without resetting) with
  `esp-port/bringup/tab1a-dongle-reset.py` for reset/boot/download control.
- Control lines on this clip, measured: **DTR = EN** (asserted holds the chip in reset),
  **RTS = BOOT**; assert BOOT, pulse EN for a reset, hold BOOT while pulsing EN for
  download mode. The bench runbook's table had these two swapped.

## c06 closed (2026-12-05) — reads served from a driver read window

The fix is [`patches/0018-drivers-flash-esp32-read-window`](patches/README.md): a
partition opts in with a new `read-window` boolean on both partition bindings, the
driver maps it once in `flash_esp32_init()` — before any second core exists on the
image — and `flash_esp32_read()` serves a fully-contained read of it with a
`memcpy` under the same lock the MSPI path takes. Coban Tab flags
`&storage_partition` in
`app/boards/others/cobantab1a/cobantab1a_esp32s3_procpu_zmk.dts`, host image only.
Nothing maps at run time: there is deliberately no map API in the driver, which is
what keeps the G1 rule structural rather than a convention.

### The storm, measured away

Same bench pair (`./build.sh tab1a-amp-probe`), same instrument (`ui park`), NVS
content spanning a 300-save churn:

| | ops | core-0 bus busy | core 1 parked | worst op |
|---|---|---|---|---|
| control (2026-12-04) | 19,650 | 6,048 ms | 6,014 ms | 7 ms |
| control, dirtier NVS | 27,932 | 31,234 ms | 31,185 ms | 10 ms |
| **read window** | **3** | **9 ms** | **9 ms** | **3 ms** |

Three ops remain (9 ms, 3 ms worst) and were not identified; what matters is that the
settings load no longer contributes to them. Core-1 parked time tracks core-0 busy to
the millisecond, as it always has. A 64 KB read of the settings partition: 13 ms
through the old path, 0 ms as loads, content identical (`ui_psram w`, FNV match
`67ccbe72`). The writes a settings save still costs are unchanged and still park
the peer — that is correct, and the churn test measures it: 300 saves = 606 ops,
2,062 ms busy, 2,061 ms parked, 50 ms worst.

### Why the window is safe to read from

- **No MMU entry is stolen from the running image.** `ui_psram m` asks the MMU where
  the image's *own* rodata lives (`spi_flash_cache2phys`), reads that offset back
  through the driver, and compares: `xip round trip @0x8ab40: MATCH`. An aperture
  taken from the image would fail there, not inside the settings parser.
- **No stale line problem.** Erase and write both become visible through the window
  without any extra invalidation (`ui_psram c`, after warming the line first), and a
  value written immediately before a reset reads back after it — twice
  (`settings write` → `kernel reboot cold` → `settings read`, and again through a
  300-save compaction: `c0de012b` correct before and after a cold reboot).
- **Fallbacks that actually fall back.** Flash encryption on (`esp_efuse_is_flash_encryption_enabled()`),
  a read not fully inside a window, a failed map, `CONFIG_MCUBOOT`, or no
  `CONFIG_MMU_PAGE_SIZE` → the old path, with a `LOG_WRN` naming the partition that
  got no window.
- **The UI image cannot edit the MMU table.** Its ELF has no `esp_mmu_map` and no
  window symbols at all; its devicetree flags nothing. Verified with `nm` on all
  three images (product host 3 window symbols, AMP host 3, appcpu 0).
- **The shipping build is covered.** The product `cobantab1a` image has no MCUboot,
  so it gets the window too, and `firmware/tab1a.bin` was flashed and booted on the
  bench (enumerates as `Coban Tab 1A`, `idVendor 52026 / idProduct 51994`).
- **Room for stage 2.** Mapping assets the same way is affordable: after the settings
  window, `esp_mmu_map_get_max_consecutive_free_block_size` reports a 10,027,008 B
  run and `spi_flash_mmap_get_free_pages` 153 pages.

### Bench findings that change how these numbers are read

Worth more than the fix itself, because each one produced a wrong conclusion before
it was caught:

- **A prompt is not service.** The shell thread prints its prompt ~0.75 s after a
  reset whatever the settings path costs, because `main()` (priority
  `CONFIG_MAIN_THREAD_PRIORITY=0`, the top preemptive priority) runs the load on its
  own thread. Only a *command being answered* measures what c06 costs. Instrument:
  `bringup/tab1a-boot-to-shell.py`, which reports both and refuses to report at all
  unless it observes the reset and a boot marker in fresh output.
- **The console can be wedged, and it looks exactly like firmware.** Repeated opens
  plus resets leave a boot that prints boot log and `<wrn>` lines, whose two cores
  sit in `arch_cpu_idle` under JTAG, and which never answers input. A chip reset
  does not clear it; forcing the USB device to re-enumerate (download mode → boot, or
  a replug) does. Any timing taken through it is bench state, not firmware
  behaviour — this is why the control's *service* time is deliberately not in the
  table above: the measurement was lost to this, and re-running it needs the clip
  below working.
- **The clip's EN actuation is intermittent**, and `tab1a-dongle-reset.py boot`
  reports the levels it drove, not whether the chip moved. It failed outright partway
  through this session (a lone `boot`, then a `download`+`boot` pair, both producing
  nothing but the previous boot's pending chunk). Treat `reset observed: False` from
  the instrument as "the actuator did nothing".
- **JTAG and the console are the same USB device**, so OpenOCD and a console capture
  cannot run at the same time; and the old `openocd-esp32` v0.11 resets both cores on
  `init`, so it shows the state *it* created, not the one you attached to. Both
  cores in `arch_cpu_idle` is the useful signal it does give: a silent console is not
  a dead board.
- `tab1a-usj-bootlog.py` stops 5 s after the last byte unless told otherwise, and only
  sends its scheduled commands after the first console byte — the combination ended
  two staged captures early and looked like a hung shell. See the corrected recipe in
  [`bringup/README.md`](bringup/README.md).

### Open, small

- `ui status` after a long, busy boot (231 s uptime, 4,743 frames sent) reported
  `peer (boot 1): rx ... 4743/4727/16/0` — 16 frames dropped on the UI core, which
  stage 1 measured as zero. Suspect frames that arrived while core 1 was parked
  during the churn's writes. Not chased: re-check `peer ... dropped` after a quiet
  boot with the fix, and see whether the counter moves at all.
- `ui_psram m` reports boot header, app slot, assets, settings *and* scratch as mapped
  in both the HAL and `esp_mm` views, and the probe's own `esp_mmu_map` of the scratch
  page comes back `ESP_ERR_INVALID_STATE` with a usable VA (already mapped —
  `esp_mmu_map.c:588`). The driver maps three pages at 0xfb0000, so something else
  maps the rest (`bootloader_mmap()` and the AMP loader's own reads are the
  candidates). Not chased: the safety question it raises — did the window take an
  entry the image needs — is answered by the XIP round trip, and no map diagnostic
  should be trusted to answer it.

## WP1 step 1 (2026-12-05) — the internal-SRAM budget, measured

Instrument: [`bringup/tab1a-sram-budget.py`](bringup/tab1a-sram-budget.py). No arguments
reports the AMP pair; it folds an image's `iram0_*` and `dram0_*` regions onto their
physical addresses and prints the one figure the linker summary hides, plus the symbols
inside that block. No build flags, and it works on the ELF of a build that failed to link,
which is how step 2's shortfall gets priced.

### One pool, proven three ways

The ESP32-S3 linker script fills internal SRAM **from one end**: an image's `.iram0.*`
goes in first and its `.dram0.*` continues immediately after — the same bytes, named
through the other bus.

- **Linker script.** `build/*/zephyr/linker.cmd` carries a NOLOAD `.dram0.dummy` whose
  entire body is
  `. = ORIGIN(dram0_0_seg) + (MAX(_iram_end, 0x40378000) - 0x40378000);` —
  it advances the data-bus location counter by exactly what IRAM consumed, making IRAM
  usage a reservation in DRAM space. Anchor 0x40378000 ↔ 0x3fc88000, the 0x6f0000 bus
  offset the whole SoC layer assumes.
- **ELF placement.** appcpu `.iram0.text` ends at 0x403c7a30; `.dram0.data` starts at
  0x3fcd7a40 = that minus 0x6f0000. No other model produces that arithmetic.
- **Arithmetic.** The `Region Info` summary is not a budget: the appcpu image reports
  `iram0_1_seg 19,008/72 KB` *and* `dram0_1_seg 58,384/72 KB` — 75.4 KiB "used" inside a
  72 KiB block, because both region lengths are the whole aliased block.

So `%age Used` prices nothing, and **`iram0_*` headroom is not free memory** — those are
the bytes `.dram0.*` already reached. Each image has one number: the gap from the top of
what was placed to the top of the block. The helper reproduces the linker's own
`dram0_*_seg` free space to the byte on all three images.

### The budget

Measured 2026-12-05 from the `tab1a-amp-probe` tree with patch 0018 applied.
**Provenance caveat:** both AMP images are *probe* builds — `CONFIG_ZMK_TAB1A_PSRAM_PROBE`
and `CONFIG_ZMK_TAB1A_CRUMB` are on, so their figures include bench-only shell commands and
the breadcrumb handler. The probe's 256 KB slice is a PSRAM symbol (verified: it never
appears in the internal-block layout), so it does not consume internal SRAM, but its code
does. Every internal-SRAM figure here is therefore slightly **conservative** — the shipping
shape has a little more room, and stage 2 spends it on real drivers rather than on probes.
A non-probe AMP baseline has not been built; the error is worth a few KiB at most and it
does not change which lever wins.

| image | block | size | placed | **free** |
|---|---|---|---|---|
| product `cobantab1a` (single image) | `iram0_0`+`dram0_0` @0x3fc84000 | 405 KiB | 338.0 KiB | **69,340 B** |
| AMP host (core 0) | same, minus the AMP carve | 316 KiB | 310.5 KiB | **5,672 B** |
| AMP `appcpu` (core 1) | `iram0_1`+`dram0_1` @0x3fcd3000 | 72 KiB | 58.4 KiB | **15,344 B** |

Two consequences for how stage 2 should be sequenced:

- **AMP costs core 0 89 KiB, not 72.** The 72 KiB APPCPU block plus 17,424 B of shared
  communication memory (`ipmmem0` 0x400 + `shm0` 0x4000 + `ipm0` 8 + `mbox0` 8,
  `esp32s3_common.dtsi:145-168`). That is the entire difference between the product
  image's 67.7 KiB free and the AMP host's 5.5 KiB, and it is paid whether or not LVGL
  ever moves — which is the strongest argument yet for keeping the shipping build
  single-image until power is qualified.
- **Core 1's 15 KiB is smaller than it looks and bigger than it sounds.** Smaller: LVGL
  plus three drivers will not fit, so the framebuffer and decode buffers must be PSRAM
  from the first line. Bigger: **18,436 B of core 1's 58 KiB is stage-1 state of mine** —
  `keymap` and `keymap_next` (`app/src/ui_link/state_server.c:34-35`), two copies of
  `struct ui_keymap_state` = 512 tiles × 18 B (a 16-byte label plus colour and visible,
  `protocol.h:98-107`) + 2. A quarter of the block, double-buffered, mostly label text.
  Dropping the second copy alone buys more than the host could ever hand over.

### Who holds internal SRAM today

core 0 (AMP host; 298,129 of 317,888 B attributed to symbols):

| bytes | symbol | section |
|---|---|---|
| 65,620 | `kheap__system_heap` | `.dram0.noinit` (`CONFIG_HEAP_MEM_POOL_SIZE`) |
| 28,672 | `dynamic_macros` | `.dram0.bss` |
| 16,384 | `staging_mem` | `.dram0.bss` |
| 8,192 | `_k_thread_stack_studio_rpc_thread` | `.dram0.noinit` |
| 8,024 | `dma_config_0` | **`.dram0.data`** |
| 4,096 each | `bt_stack`, `sys_work_q_stack`, `shell_uart_stack`, `z_main_stack`, `upload_wq_stack` | `.dram0.noinit` |

core 1 (appcpu; 54,308 of 58,404 B attributed): `keymap` 9,218, `keymap_next` 9,218,
`kheap__system_heap` 4,164, `z_main_stack` 4,096, `sys_work_q_stack` 2,048,
`z_interrupt_stacks` 2,048.

`dma_config_0` is 8,024 B of initialized **data**, and it is *not* a relocation
candidate: it is `struct dma_esp32_config`, which embeds `dma_channel[DMA_MAX_CHANNEL × 2]`
and each channel embeds `desc_list[CONFIG_DMA_ESP32_MAX_DESCRIPTOR_NUM]`
(`zephyr/drivers/dma/dma_esp32_gdma.c:129-162`) — GDMA descriptors that must sit in
internal, cache-line-aligned RAM. So the only knob is the descriptor count (64 here) or the
channel count, and those govern whether a big transfer like a 307 KB panel frame can be
chained at all. Recorded so nobody spends a cycle trying to move it to PSRAM: it is
internal by requirement, and the lever in it is small and risky.

The realistic host levers are therefore the pure-state ones: `kheap__system_heap`
(65,620 B, `CONFIG_HEAP_MEM_POOL_SIZE` — PSRAM-capable), `dynamic_macros` (28,672 B) and
`staging_mem` (16,384 B), plus the stack sizes.

### Step 2 finding: what the UI image has to own that the product gets free

Building LVGL + panel + touch on core 1 needed five config/devicetree values that the
product image picks up from `zmk-config`'s `cobantab1a.conf` — and the UI image reads no
shield conf at all (the shadow `ZMK_CONFIG` keeps overlay/keymap and empties the conf, by
stage-1 design). Each one fails in a different way, and only one of them warns:

| what | product gets it from | what happens on the UI image without it |
|---|---|---|
| `CONFIG_LV_Z_BITS_PER_PIXEL=16` | `zmk-config/.../cobantab1a.conf:102` | Zephyr's LVGL glue takes its `LV_COLOR_FORMAT_DEFAULT` branch and **fails to compile** (`lvgl.c:52`); the pinned LVGL does not define that macro |
| `CONFIG_AXS15231B=y` | shield conf | **silently no driver**: the symbol has `depends on DT_HAS_…_ENABLED` but no `default y`, so an okay node does not build it. Link then dies on an undefined `__device_dts_ord_*` |
| `CONFIG_AXS15231B_TOUCH=y` + `CONFIG_I2C=y` + `CONFIG_INPUT=y` | shield conf | the one Kconfig warning in this whole stack: *"AXS15231B_TOUCH … was assigned the value 'y' but got the value 'n'. Check these unsatisfied dependencies: I2C (=n), INPUT (=n)"* |
| `CONFIG_PWM=y` | shield conf | the panel's backlight is `pwms = <&ledc0>`, and the driver guards `.backlight = PWM_DT_SPEC_GET(...)` on node **existence** (`AXS_HAS_BACKLIGHT`, `axs15231b.c:44`), not on `CONFIG_PWM` — so the driver compiles and the link fails on `ledc0`'s missing device |
| `chosen { zephyr,display = <&axs15231b>; }` | PROCPU board file (never in the APPCPU board file) | Zephyr's LVGL glue and ZMK's `unblank_display_cb` both `DEVICE_DT_GET(DT_CHOSEN(zephyr_display))`: enabling the panel node alone links with an undefined `__device_dts_ord_*` |

Worth more than the list is its shape: **three of the five fail only at link time** (the two
drivers and the chosen node), one fails at compile time (the pixel format), and the worst
one is silent — with `I2C`/`INPUT` off the touch driver simply is not built, so the image
links, boots and has no touch. The way to read an opaque `__device_dts_ord_N` is to ask what
the referencing object needs (`nm` the driver's `.obj`, or read its `DEVICE_DT_GET` sites)
rather than trying to decode ordinal N. Two of the five (`AXS15231B`, `AXS15231B_TOUCH`) are
also the DT-gated-promptless class stage 1 already documented for the device-guard overlay:
their Kconfig exists only when the node exists, which is why the guard disables devices in
the devicetree rather than in a conf.

### Step 2, measured: core 1 cannot hold the renderer at the block it has, and the gap is not a rounding error

All three variants built with the drivers genuinely on (the config gates that had to be
found first are in the section above), at the current 72 KiB block:

| variant | what is in it | `dram0_1_seg` verdict |
|---|---|---|
| a | LVGL + panel + touch | overflowed by **42,288 B** |
| b | a + ZMK's screen layer | overflowed by **46,424 B** → the screen layer is **4,136 B** |
| c | a, block grown to 128 KiB so it links | fits `dram0_1_seg`; fails only on the orphan below |

Variant c is the variant that makes the shortfall readable, and its section sizes are
**byte-identical to variant a's** (compared in both `zephyr_pre0.map` files) — growing the
region moved nothing but the ceiling, which is the behaviour a block boundary should have:

| output section | bytes | what it is |
|---|---|---|
| `.dram0.bss` | 62,088 | driver + LVGL + protocol state |
| `.dram0.dummy` | 26,028 | the **aliased IRAM reservation**: `.iram0.text` (25,024) + `.iram0.vectors` (1,024) charged into the data view, exactly as step 1 proved |
| `.dram0.noinit` | 16,280 | `rx_stage` (2,016) + stacks and uninitialised state |
| `.dram0.data` | 11,116 | initialized data |
| | **115,512** | 73,728 block + 41,784, against `ld`'s 42,288 → 504 B of alignment, so the arithmetic closes |

Stage 1's UI image placed 58,384 B, so **LVGL + panel + touch costs 57,128 B of internal
SRAM**, and ZMK's screens another 4,136 B. Those are the numbers WP2/WP3 size against.

Listing the largest BSS-sized contributors in the same map (the first is **not** part of
`.dram0.bss` — it is the orphan `ld` parked in `IDT_LIST`, which is why it shows up with
its own output-section header):

| bytes | symbol | note |
|---|---|---|
| 307,200 | `.ext_ram.bss` = `axs_rotate_frame` | **orphaned** — the next section; this is what `IDT_LIST` was reporting |
| 30,720 | `.bss.buf0_0` | LVGL's draw buffer: single (no `buf1_0`), and **internal**, where the product's equivalents are PSRAM |
| 9,218 ×2 | `.bss.keymap`, `.bss.keymap_next` | the protocol-maximum mirror, lever (b) |
| 2,016 | `.bss.rx_stage` | mbox receive staging |

The two obvious levers together — draw buffer to PSRAM (30,720) plus the mirror sized from
real geometry (15,552) — are **46,272 B**, more than the 42,288 B shortfall. So the gap can
close without the host surrendering anything, which is the only way it could have closed at
all: the host has 5,672 B to give.

**And one number in this table cannot fit in internal SRAM at any split: 307,200 B.**

### Step 2 finding: core 1's image has no PSRAM, so PSRAM-destined buffers land in internal SRAM

Variant a (and every variant until PSRAM was placed) also reported
`region 'IDT_LIST' overflowed by 299032 bytes`. That is not a second shortage: `IDT_LIST` is
where `ld.bfd` parks orphaned input sections — accompanied by the warning
`orphan section '.ext_ram.bss' from ...axs15231b.c.obj being placed in section '.ext_ram.bss'`.
A 300 KB PSRAM-destined buffer had nowhere to go, and the toolchain said so in the least
obvious way possible. The buffer is the panel driver's software-rotation frame:

```c
app/module/drivers/display/axs15231b.c:481
static uint16_t axs_rotate_frame[AXS_WIDTH * AXS_HEIGHT] Z_GENERIC_SECTION(.ext_ram.bss)
    __aligned(4);
```

320 × 480 × 2 = 307,200 B exactly — 300 KB on a chip with 512 KB of internal SRAM total, of
which the pair has already allocated 316 KiB to core 0 and 72 KiB to core 1. **No re-split
can hold it**, so this buffer is what makes PSRAM placement on the UI image mandatory rather
than a nice optimization. It sits under `#if AXS_ROTATION_SW`
(`AXS_ROTATION != 0 && !AXS_ROTATION_HW`, `axs15231b.c:59`), so there is a second way to make
it disappear — run the panel at its native orientation — but that is a physical UI decision,
not a config knob, and the driver's own comment records why the frame is whole-frame rather
than streamed: 60-chunk streaming with CS re-asserted "painted scattered pixel runs" on this
panel, so the transpose has to fill one buffer and issue one `RAMWR`.

Why the buffer has a home on one image and not the other — `CONFIG_ESP_SPIRAM` state, read from the
three built `.config` files:

| image | `CONFIG_ESP_SPIRAM` | consequence |
|---|---|---|
| product `cobantab1a` | `=y` (+ `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`) | LVGL's two 307,200 B buffers really are PSRAM symbols: `readelf` puts `buf0_0`/`buf1_0` at `0x3c1d6000`/`0x3c18b000`, in `.ext_ram.data` |
| AMP host | `=y` | PSRAM up on core 0 — which is what M1–M4 probed |
| AMP appcpu | **absent** | no `.ext_ram.*` regions in its `linker.cmd` at all, so `.ext_ram.bss` is unmatched |

This corrects something step 1's budget table let me imply and my own plan then wrote down:
"the product's two 307,200 B LVGL buffers are already PSRAM symbols — precedent for placing
core 1's buffers in PSRAM" is true of the **product image** and useless as precedent for the
**UI image**, because that image does not build PSRAM support. G0's PASS still stands for
what it actually tested — core 1 can *address, read and write* core 0's PSRAM through its own
MMU/cache, coherently and across a flash barrier — but the software path for putting core 1's
buffers there does not exist yet. It is a work package, not a Kconfig-free move:

- enabling `CONFIG_ESP_SPIRAM` (+ `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`) on the
  appcpu image gives the regions and makes existing `.ext_ram.bss` placements land;
- the one open risk is whether that symbol also makes core 1 **initialize** a PSRAM
  controller core 0 already owns. On S3 the bring-up is not in a `SYS_INIT` in
  `esp_psram.c` (the only `SYS_INIT` there is P4-specific), which suggests a bootloader-era
  init the app only maps, but that is inference. The test is cheap and unambiguous: build the
  UI image with `CONFIG_ESP_SPIRAM=y` and read its own boot log for PSRAM activity, then run
  the M1–M3 probe from core 1. M1–M4 already showed the mapping alone is sufficient for use,
  which is the shape AMP needs: core 0 owns the controller, core 1 owns only the mapping.
- `CONFIG_ESP_SPIRAM_BSS_RELOC_LIBS_AND_OBJS` can relocate a named object's whole `.bss` to
  PSRAM without touching source. The product leaves it empty; for the UI image it is a lever
  worth pricing deliberately rather than reflexively — PSRAM reads measured 59 KB/ms, so a
  structure touched per frame is a bad candidate and a rotate buffer touched once per flush
  is a good one.

### WP1b solved with ZERO patches — and my "two patches" conclusion was wrong

I wrote earlier that WP1b needed two carried patches: PSRAM *regions* for the secondary
image, and *mapping-only* bring-up so `esp_init_psram()` would not run there. **Both halves
are retracted.** The mechanism turned out to be simpler and more closed than "needs a knob",
and once it was visible the work became one linker section in our own repo.

**Why the secondary image cannot have PSRAM the usual way (three facts, each checked):**

| evidence | consequence |
|---|---|
| `zephyr/soc/espressif/common/CMakeLists.txt:147-155` picks the linker script: `CONFIG_SOC_ESP32_APPCPU_TARGET` → `esp32s3/default_appcpu.ld` | the two images are linked by **two different hand-written scripts**; nothing is concatenated |
| `esp32s3/default_appcpu.ld` `MEMORY` = `mcuboot_hdr, metadata, FLASH, iram0_1_seg, dram0_1_seg, irom0_1_seg, drom0_1_seg` (+ `IDT_LIST`) — no external region, **not even a dead `#ifdef`**; `ext_dram_seg`/`procpu_ext_dram_*` exist only in the host script under `#if defined(CONFIG_ESP_SPIRAM)` (`default.ld:40-45,103-108`) | `CONFIG_ESP_SPIRAM` has **zero effect** on the secondary image's memory map. This is why variant `d` orphaned sections even with the symbol set: the region is structurally absent, not disabled |
| `zephyr/soc/espressif/common/CMakeLists.txt:17-19`: `esp_psram.c` is compiled `if(NOT CONFIG_MCUBOOT AND NOT CONFIG_SOC_ESP32_APPCPU_TARGET)` | on the secondary image, `CONFIG_ESP_SPIRAM=y` would not even **link** — `soc.c:62`'s `esp_init_psram()` has no definition there. So the controller-hazard debate was moot: upstream closed that door before it opened |

**What works instead, with no RTOS patch:** a fixed-address `NOLOAD` section. A section
definition may name an absolute address without needing a `MEMORY` region, and the secondary
image's script *does* include Zephyr's snippet hook (`default_appcpu.ld:731` →
`#include <snippets-sections.ld>`), so a `zephyr_linker_sources(SECTIONS ...)` snippet from
our own app can claim the buffer families and put them at an address:

```ld
__appcpu_dram_loc = .;
.appcpu_ext_ram CONFIG_ZMK_TAB1A_APPCPU_PSRAM_VADDR (NOLOAD) :
{
    __appcpu_ext_ram_start = .;
    *(.ext_ram_noinit.*)  *(.ext_ram.bss*)
    KEEP(*(.lvgl_heap*))  KEEP(*(.lvgl_buf*))
    . = ALIGN(16);  __appcpu_ext_ram_end = .;
}
. = __appcpu_dram_loc;
```

`app/src/ui_link/linker/appcpu-psram.ld`, registered only under
`CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK` (`app/src/ui_link/CMakeLists.txt`), so no product or pad
path is affected. Two details that are easy to get wrong and are load-bearing:

- **The counter restore is mandatory.** In the host script `snippets-sections.ld` is included
  immediately before `.flash.rodata_end`, whose symbols *are* the DROM reservation size
  (`default.ld:1122-1132`); leaving the location counter in PSRAM would corrupt the primary
  image's rodata accounting. Same hook, same reason, secondary script.
- **The address is a contract, not a free choice.** `procpu_ext_dram_org = procpu_drom_org`
  (`default.ld:41`), i.e. PSRAM aliases the cached external-data window, and core 0 maps the
  chip as one contiguous block starting after its own reserved rodata. So the UI slice must
  sit **above** everything core 0 places in PSRAM and **below** the end of that mapping.
  Chosen: `0x3c200000` (+1.25 MiB) — core 0's AMP usage ends at `0x3c0b0000`, and the product
  image proves this window answers at least as far as `0x3c421000`.

**This also settles the bring-up-ownership question by construction:** the UI image does not
enable `CONFIG_ESP_SPIRAM` at all, so no second `esp_init_psram()` can exist; core 1 merely
dereferences addresses core 0 mapped, which is precisely what a19 P0.5 M1–M4 measured.
`app/src/ui_link/appcpu_psram.c` checks it at boot: it places a scratch buffer in the slice,
reads every 16 B word of it (a read of an unmapped range faults on core 1 and the fatal relay
reports it — and unlike a write, a read cannot damage the other core's data if the address is
wrong), does a write/read round trip on memory this file owns, and logs used/free bytes.

Measured effect on the link (variant `d`, tier b + screens, still the unfunded 72 KiB block):
`IDT_LIST` gone entirely, and the shortfall fell from an unplaceable 338 KB to **152 bytes**.

### Step 3b, implemented and measured: the mirror now follows the keymap — and the chunk protocol had a bug

The mirror is sized from `ZMK_KEYMAP_LEN` and `ZMK_KEYMAP_LAYERS_LEN` now
(`state_server.c`, with `BUILD_ASSERT`s that both fit the wire maxima), and the receive
path validates against those dimensions instead of the maxima. Both measurements agree with
the prediction:

| | before | after | delta |
|---|---|---|---|
| `keymap`, `keymap_next` (`nm`) | 0x2402 = 9,218 B each | 0x5a2 = 1,442 B each | predicted 5 × 16 × 18 + 2 = 1,442 ✓ |
| tier-a shortfall (`dram0_1_seg`) | 42,288 B | **26,736 B** | −15,552 ✓ |
| tier-b shortfall | 46,424 B | **30,872 B** | −15,552 ✓ |
| core 1 free, stage-1 image | 15,344 B | **30,896 B** | +15,552 ✓ |

Three independent views of the same 15,552 bytes, which is the kind of agreement worth
having before a number goes into a budget.

**Sizing it exposed a real bug in the chunked keymap protocol.** The wire header carried two
position fields, `origin` and `first_pos`, and the two sides disagreed about which one meant
"where this chunk lands":

- `state_client.c` set `origin = first` (the running position) and `first_pos = 0`;
- `state_server.c` copied to `tiles[layer][first_pos]`, i.e. always column 0, and bound-checked
  `first_pos + count` — a check that could never fail;
- the header comment documented `first_pos` as the start, so the *server* followed the
  comment and the *client* followed the field name.

With `UI_KEYMAP_TILE_CAP = 8` and the tab's 16 positions, every layer was sent as two chunks
and **both landed at position 0**: positions 0-7 ended up holding positions 8-15's labels,
and positions 8-15 were never written, so their tiles had `visible = 0`. Any keymap wider
than 8 positions was wrong — which the tab has been since stage 1, in a code path the bench
checks only by looking at the screen.

Fix: one field, `first_pos`, defined as "the keymap position of `tiles[0]`" (the redundant
`origin` is gone), the copy lands at it, and the bounds check compares
`first_pos + count` against **the mirror's own width**. `UI_KEYMAP_MAX_*` stay as the wire
format's ceiling, with `BUILD_ASSERT`s turning a keymap too big for the format into a build
error rather than silently dropped tiles.

### Step 3c measured: what a byte of host DRAM actually costs

The host is the tight side, so each candidate lever was built once with the pricing script
(`bringup/tab1a-price-host-dram.sh`), one knob at a time, and read with the budget tool:

| host variant | change | free at the top of the block | delta |
|---|---|---|---|
| `base` | as `./build.sh tab1a-amp-probe` builds it | 5,672 B | — |
| `macros8` | `CONFIG_ZMK_DYNAMIC_MACROS_COUNT` 16 → 8 | **20,232 B** | +14,560 |
| `heap32` | `CONFIG_HEAP_MEM_POOL_SIZE` 65536 → 32768 | 38,440 B | +32,768 |
| `slim` | both | 53,000 B | +47,328 |

`macros8` alone clears the 16 KiB margin. Between the two, it is also the safer *kind* of
change to price first: `dynamic_macros` is a fixed table, so its cost is known statically,
whereas the system heap is used by Bluetooth, settings and Studio, and whether 32 KiB is
enough is a peak-usage question answerable only on the bench (`kernel heap usage` with
`CONFIG_SYS_HEAP_RUNTIME_STATS`). Nothing here is applied to a shipped config: these are
price tags for a decision.

A detail worth keeping, because it is general: `macros8`'s true price is **14,560 B, not the
14,336 B** its headline symbol suggests. Diffing the two images' symbol tables shows the
same Kconfig also sizes four smaller arrays:

```
28,672 → 14,336  (-14,336)  dynamic_macros
   256 →    128  (   -128)  macro_names
    64 →     32  (    -32)  dirty_macro_indices
    64 →     32  (    -32)  dirty_name_indices
    64 →     32  (    -32)  zmk_dynamic_macro_step_length
```

So price a Kconfig by diffing symbols between two builds, never by reading one array's size.

### Instrument correction: `readelf` switches its size field to hex, and the budget tool was losing every big buffer

`tab1a-sram-budget.py` parsed symbol sizes with `(\d+)`. `readelf -W -s` prints a size in
decimal up to 99,999 and switches to `0x`-prefixed hex above it, so **every symbol of
100,000 bytes or more was silently skipped** — no error, just absent from the
"biggest holders" list. Found when the PSRAM report came back empty on the product image,
where `buf0_0` is 307,200 B. With the format fixed, the product's PSRAM placement is:

| bytes | symbol |
|---|---|
| 2,097,152 | `lvgl_heap_mem` (LVGL's pool, `CONFIG_LV_Z_MEM_POOL_SIZE`) |
| 307,200 | `axs_rotate_frame` (the panel driver's software-rotation frame) |
| 307,200 | `buf0_0` and, separately, `buf1_0` — LVGL's two draw buffers |

Three things follow. Every internal-SRAM figure in this file is unaffected (the largest
internal holder is `kheap__system_heap` at 65,620 B, below the threshold), so no earlier
number needs re-deriving. The product already puts the rotation frame in PSRAM, so core 1
needing it is not a new cost — only a new *home* for it. And PSRAM placement for the panel
buffer is not a stage-2 invention: it is the shape the working product image already uses.

### WP1's funding question, settled: the deficit was never money, it was placement

`bringup/tab1a-wp1-endstate.sh` builds the pair in the shape stage 2 would run — UI image
with renderer + panel + screens + the PSRAM fragments, host with the same block carve and the
priced DRAM shed (`CONFIG_HEAP_MEM_POOL_SIZE=32768`, `CONFIG_ZMK_DYNAMIC_MACROS_COUNT=8`) — at
the split the renderer needs (a 92 KiB UI block, `0x8000` IRAM + `0xF000` DRAM):

```
cobantab1a-wp1-host        ** FREE AT THE TOP OF THE BLOCK: 32520 B (31.8 KiB) **
cobantab1a-wp1-appcpu      no image — NOT A BUDGET: orphaned input section (IDT_LIST)
```

So at the split core 1 requires, **core 0 keeps 31.8 KiB free — twice the exit margin.** The
host's 5,672 B was not a wall; it was the price of not having asked for the block yet. What
still fails is core 1's link, and it fails on *placement*, not capacity: 338 KB of buffers
with no region to go to.

That is the whole state of WP1 in one line: **the money is there, the mapping is not.**
WP1b (two patches: PSRAM regions for the secondary image, mapping-only bring-up) is the only
thing between here and a core 1 that can hold LVGL.

### Step 4 run (2026-12-05, board back on USB): the pair is stable, and the dark screen is by design

The ESP32-S3's USB-JTAG (`303A:1001`) came back, so the bench commands ran over USB-C with no
clip. Pair currently on the chip, uptime 9,575 s (2.66 h):

```
server: online
tx ok/busy/dropped: 195289/117915/0
rx isr/ok/dropped/stale: 1933/1933/0/0
ping attempted/accepted: 1915/1915
peer (boot 1): rx isr/ok/dropped/stale: 195289/195244/45/0
core 0: no crash recorded
core 1 (UI): no crash recorded
core 1 boot stage 7 (about to run z_prep_c)
```

Read line by line, because two of these numbers look like faults and are not:

- **0 dropped on the client's TX and 0 stale anywhere**, with pings accepted 1:1, over
  ~195k messages and 2.66 hours — that is the endurance number this WP wanted, and it is the
  same bus that patch 0018 was written to protect.
- **The server's `rx_dropped: 45` is a policy, not a loss.** Source: when the RX message queue
  is full, the ISR *discards the oldest frame* (`transport.c:146-157`, with the comment "what
  travels here is state that the next frame supersedes, so the stale frame is the worthless
  one"), never the newest. It grows during bursts (16 → 30 → 45 across `ui ready` runs) and
  the newest frame always lands. `ui ready` sent 95 messages and the server's RX count rose to
  exactly match the client's TX count.
- **`core 1 boot stage 7 (about to run z_prep_c)` with "no crash recorded"** is the whole
  explanation of the dark screen: core 1 booted, reached the application stage, and has no LVGL
  to run. Stage 1 removed the display from core 0 and WP2/WP3 have not put it on core 1 yet, so
  **neither image drives the panel** — `./build.sh tab1a-amp*` says as much in its own last
  line ("screen stays dark"). It is not a regression; a lit screen here would mean the split
  had not taken effect.

`ui ready` → "state re-published" is the changed code path (chunked keymap), and it runs clean;
what it still cannot prove is stated in the next paragraph and has not changed.

**What this run still cannot show:** the keymap chunking fix is not observable on the stage-1
pair. Neither image renders, and `ui status` reports bus counters rather than tile contents.
The fix is proven by construction (one field, destination `first_pos`, bounds against the
array) and by the two independent memory measurements, and it becomes visible when the UI image
renders all 16 positions. The gap worth closing first is a `native_sim` unit test over
`zmk_ui_state_server_rx` (feed two chunks with `first_pos` 0 and 8, assert both ranges land) —
it needs the `x86_64-zephyr-elf` SDK, which this machine does not have installed, and that
missing coverage is exactly why the bug survived: no test, no screen, and a bounds check that
could never fail.

Caveat on provenance: the chip was not reflashed for this run, so it validates the image as of
the last flash (`firmware/tab1a-amp.bin`), not necessarily the formatted tree. Re-running
`./flash.sh tab1a-amp` and repeating the sequence closes that if it matters.

### Cheapest lever, measured: core 1's state mirror is sized by protocol maxima

> Kept as the analysis that led to it; **the implementation, its measurements and the
> protocol bug it exposed are in §"Step 3b, implemented and measured" above.**

`keymap` and `keymap_next` are 0x2402 = 9,218 B each (`nm`, above). The struct is
`tiles[UI_KEYMAP_MAX_LAYERS][UI_KEYMAP_MAX_POS]` + 2 flags = 16 × 32 × 18 B + 2 — a tile
being `label[16] + color + visible`, packed (`protocol.h:98-107`). So the mirror is
provisioned for **512 tiles**, while the tab's keymap is **5 layers × 16 positions = 80
tiles** (`cobantab1a.keymap`, counted: `base_layer`, `layer1`…`layer3`, `service_layer`,
16 bindings each; `physical_layout0` has 16 keys).

Sized from the real geometry — which ZMK already exposes as `ZMK_KEYMAP_LAYERS_LEN` and
`ZMK_KEYMAP_LEN` (`app/include/zmk/keymap.h:24`), and which both images agree on because
both build with `-DSHIELD=cobantab1a` — each buffer becomes 80 × 18 + 2 = **1,442 B**:
**15,552 B recovered across the two buffers**, which is more than core 1's entire current
free space (15,344 B) and more than the host could ever hand over (5,672 B max).

One companion change is mandatory, not optional: the receive path validates chunk
indices against the *protocol maxima* (`state_server.c:206` and `:209`, plus the accessor
guard at `:85`). Shrink the
arrays and leave those checks alone and an out-of-range chunk from the host writes past
the end of `.bss`. The checks have to compare against the arrays' own dimensions;
`UI_KEYMAP_MAX_*` stay as the wire format's upper bound, which is a different thing from
this image's allocation. And the commit path is `keymap = keymap_next`
(`state_server.c:202`) — a 9,216 B struct copy per keymap change, which shrinks with it.

## Stage 2 outcome: LVGL runs and flushes on core 1 — the blocker was one interrupt

Same pair, same instruments, one added bench fragment
(`bringup/tab1a-appcpu-mspi-poll.conf`: `CONFIG_MSPI_ESP32_INTERRUPT=n`). Two samples 25 s
apart, from the host's `crash` command reading the UI core's shared-memory report:

```
core 1 progress: report  6, lvgl tick 27031, display yes, screen children 2
  flushes to the panel: 25
core 1 progress: report 13, lvgl tick 62032, display yes, screen children 2
  flushes to the panel: 60
  render buffers: 1667072 B of the PSRAM slice
  display device: ready, init said 0
  its bus device: init said 0
```

That is the goal's acceptance line: the panel and its MSPI bus both init **0** on core 1,
LVGL is initialized (`tick` advancing at wall rate), the UI tree exists (`children`), and
`FLUSH_FINISH` fires repeatedly — frames built by this core's renderer reaching the panel
driver over this core's bus, through 1.67 MB of link-time-addressed PSRAM, with no fault and
no crash on either core. The stamp label the UI image draws itself (`core1 <s> s f<frames>`,
via `lv_async_call`/`lv_timer` so it runs on LVGL's own thread) makes the glass itself carry
the evidence.

### Why interrupt mode timed out: two independent faults, both consistent with 116

- **Event theft.** The transfer-completion wait is `mspi_esp32.c:640`
  (`k_sem_take(&data->xfer_sem, …)`); the only poster is `mspi_esp32_isr` (`:604`, `:613`).
  But the PROCPU image *also* initializes this controller: `build/cobantab1a-amp/zephyr/zephyr.dts`
  keeps `spi2` okay (the product shield overlay enables it; `tab1a-amp.overlay` never
  disabled it) and `build/cobantab1a-amp/zephyr/.config` has `CONFIG_MSPI_ESP32=y` +
  `INTERRUPT=y`. The ESP32-S3 interrupt matrix is **per-CPU rows of the same source**: both
  images `esp_intr_alloc` source 21 into their own row (`intc_esp32.c:568` routes to the
  *running* core), so a completed transfer is signalled to both cores, and whichever ISR
  runs first reads-and-clears the shared status — core 0's ISR gives core 0's semaphore,
  core 1's waiter starves, `-ETIMEDOUT`. Poll mode removes core 1 from that race entirely.
- **ACPPU indexing bug, latent regardless.** On an image where `CONFIG_SMP=n` but the core
  id is 1, `intc_esp32.c` indexes per-CPU arrays sized `CONFIG_MP_MAX_NUM_CPUS=1` with
  `cpu=1`: `non_iram_int_mask[cpu]` (`:627`, `:630`) writes out of bounds, and
  `intr_has_handler` reads `_sw_isr_table[intr*1 + 1]` — the *neighbour* vector — while
  connect and dispatch use `[intr]` (`:233`). So even without theft, an APPCPU IRQ
  allocation does not wire the handler the way dispatch expects. Fixing interrupt mode on
  core 1 needs both: disable `&spi2` (and `&i2c0`, `&ledc0`, and GDMA use) in the **host**
  image's overlay so only core 1 owns them, and repair the intc indexing for core-id > 0
  images.

### Touch on core 1: same theft, same class of fix (2026-12-05, user-confirmed render)

With the panel rendering on core 1 the user reported **touch dead**. The mechanism was the
one the spi2 case had already taught — `i2c0` was okay and initialized on **both** images
(`build/cobantab1a-amp/zephyr/zephyr.dts`: `i2c0 status=okay children=[axs15231b_touch]`,
host `.config` `CONFIG_I2C=y`), so core 0's `i2c_esp32_init` had allocated the bus's
interrupt into core 0's matrix row (`i2c_esp32.c:1237-1242`) and every core-1 touch read
starved on `cmd_sem` (`:466`).

### A panel wedge no counter can see: stale GRAM survives hard resets (bench, 2026-12-05)

The user's photo: status bar and footer crisp, middle = tile-shaped noise — and that UI
**cannot be produced by the current image** (the UI image compiles neither the custom
status screen nor the clock: `STATUS_SCREEN_CUSTOM is not set`, `ZMK_ASSETS is not set`).
So the glass was showing GRAM from an old firmware era while core 1's counters kept
climbing (flush 245→275 across 12 s, touch events flowing). Conclusion: the panel
controller stopped consuming frames at some point, and every later boot's init
(`SWRESET → SLPOUT → vendor table → …`) completed **at the MSPI level, to a deaf
controller** — `init said 0` does not mean the panel obeyed, only that the bus
transaction finished.

The trap: `axs15231b.c:379` — the JC3248W535 on cobantab1a has **no reset GPIO wired**;
reset is SWRESET-only, and RTS-based hard resets (esptool, flash.sh) reset the MCU but
not the panel. Once its QSPI engine wedges, software cannot recover it — nothing short of
a **full power cycle** can. Instrument lesson: a render/flush counter proves the render
pipeline, never the glass; the glass needs something stale content cannot imitate —
added a full-screen colour heartbeat (bg flip black/blue/red/green every second) for
exactly that distinction.

Precision the user's question forced: **the touch device itself is polled** — `k_timer`
every `AXS_TOUCH_POLL_PERIOD_MS` on a private workqueue, no interrupt property anywhere in
its DT node (`app/module/drivers/input/axs15231b_touch.c:326-327`). What died was one layer
under that: **every poll is an I2C transaction, and this fork's `i2c_esp32` completes each
transaction by interrupt** (`i2c_esp32.c:466` takes `cmd_sem`; `:1076/:1114/:1153` give it in
`i2c_esp32_isr`). So the stolen event was the *bus controller's*, and a polled device still
starved because its transfers never completed. Polled-vs-IRQ describes the device protocol,
not the transport — worth remembering when reasoning about the next peripheral.

Fix = the ownership rule, now a fragment: `bringup/tab1a-amp-procpu-periph-off.overlay`
disables `spi2`, `i2c0`, `ledc0` **in the host image only**, used solely by the stage-2
`tab1a-amp-ui` builder. Plan §"Touch stays with the UI core" was already the design
(`docs/a19-tab1a-lvgl-second-core-plan.md:127`) — the host was simply still initializing
the UI core's controllers until now. Bench after the fix:

```
touch: ready, init said 0; its i2c bus said 0; events seen 0
```

Final bench (after the overlay): the chain is proven to its end, not just to the driver —
`crash` on the host shows, with a finger on the glass,

```
touch: events 153 -> LVGL indevs 1, point 463,295, widget presses 5
```

driver events → exactly one LVGL indev (the chosen-touch glue's) → the indev's point
tracking a real coordinate → `LV_EVENT_PRESSED` counted by an event cb on the screen and a
label. The stamp echoes all of it (`core1 <s> s f<frames> t<x>,<y> p<presses>`).

`init said 0` is the proof that matters: the touch driver's init performs I2C traffic, and
it completed on core 1 without poll mode — the interrupt reaches core 1 properly (mbox had
already proven core-1 delivery works; the theft, not delivery, was the whole story). The
UI image also stamps the last touch coordinates on the glass (`t<x>,<y>`) and counts
broadcast input events (`INPUT_CALLBACK_DEFINE`), so "glass dead" vs "events flow" is
distinguishable from the console alone. Note MSPI could go back to interrupt mode with
this overlay in place — poll mode's remaining justification is the intc indexing bug.

### Ownership ground rules this run established (do not relearn the hard way)

- GDMA channels are a **static devicetree assignment with zero cross-image arbitration**
  (`dma_esp32_gdma.c:864,876`; per-image bookkeeping wiped at `:1391-1400`; `dma_config()`
  hard-resets the hardware channel at `:722`). The two images' `dmas = <&dma 0>, <&dma 1>`
  are the *same hardware channels* with private ledgers. Only one image may ever drive a
  GDMA channel; today that holds because only the UI image does MSPI transfers.
- LEDC and I2C are the same story: both images initialize the same controller
  (`i2c_esp32.c:1237` allocates the bus ISR on the running core), benign today only because
  the host never touches them.
- The only in-tree precedent for per-core interrupt ownership is the **mbox/IPM driver**
  (`mbox_esp32.c:257-296`: allocates the `FROM_CPU_INTR*` source matching the running
  core) — the model any future "core 1 owns peripheral X" patch should follow.
- The APPCPU boot stage "interrupt matrix cleared" is **not** the culprit: `soc_appcpu.c:90-96`
  clears only core 1's rows, once, before `z_prep_c()`; later driver allocations are written
  after it and nothing rewrites them (`esp32s3-mp.c` never touches the matrix).

Poll mode is a bench instrument, not the shipping shape: core 1 spins for the full duration
of every transfer, which is fine at 1.4 fps but not the design. The two fixes above are the
WP2 entry, and `tab1a-appcpu-mspi-poll.conf` documents what it isolates.



`./build.sh tab1a-amp-ui` + `./flash.sh tab1a-amp`, read over USB-JTAG. Two questions got
answered, in the opposite order to what I expected.

**PSRAM placement on the secondary image works — proven on the device, not just in a map.**
The UI image's own check walks the whole slice (`psram-link`, reported through shm below):
1,667,072 B placed by the linker, every 16-byte word read across it, plus a 4 KiB write/read
round trip on a buffer this file owns, **zero mismatches**. Together with M1–M4 (which used a
runtime-published VA) this closes WP1b: core 1 reaches link-time-addressed PSRAM, and the
fixed-address slice needed no RTOS patch.

**LVGL is not running, and it is not a memory problem.** The same report says:

```
core 1 progress: report 7, lvgl tick 0, display none, screen children 0
  render buffers: 1667072 B of the PSRAM slice
  display device: NOT ready, init said 116
```

`lvgl_init` (`zephyr/modules/lvgl/lvgl.c:380`) checks `device_is_ready()` on the chosen display
*before* `lv_init()`, and returns `-ENODEV` if it fails — so LVGL was never initialized, which
is why `lv_tick_get()` is 0 and there is no display object. The reason the device is not ready
is in `dev->state->init_res`: **116 = `-ETIMEDOUT`**, i.e. the panel driver's own init
timed out on core 1 while the same driver works in the single-image build. `core 1 progress`
shows the loop still reporting and `crash` shows no fault, so this is a driver waiting for an
event that never arrives, not a crash and not a hang of the core.

That reorders the plan's assumptions: **the renderer's blocker is peripheral ownership on the
secondary image, not memory.** Both candidate mechanisms are ordinary AMP hazards and neither
was previously measured here: the transfer-completion interrupt not being delivered to core 1,
or the two images' independent DMA allocators claiming the same hardware channel. Traced in the
next section.

### Two instrumentation lessons, both paid for in lost bench cycles

- **A check of a memory region must run before anything touches that region.** My slice check
  was `SYS_INIT(…, APPLICATION, 90)` — and `CONFIG_LV_Z_INIT_PRIORITY` is also 90, with LVGL
  initializing its pool *inside the slice*. So LVGL touched the region first and my report said
  nothing about what happened there. The check now runs at `POST_KERNEL/05`, so a bad address
  is attributed to it (faulting address in the crash record) instead of looking like a stop
  inside someone else's init.
- **A core that writes the other core's slot reads back silence and calls it a hang.** The
  breadcrumb page has one slot per core (`crumbs[0]` PROCPU, `crumbs[1]` UI, `crumb.S` has
  always picked its own), and my first version wrote `AMP_CRUMB_BASE` — slot 0 — from core 1,
  while the host prints slot 1. Every symptom of "my init never ran", with the init in fact
  running fine. The owning slot is now defined once (`AMP_CRUMB_SLOT` / `AMP_CRUMB_SLOT_ADDR`
  in `crumb_shm.h`) and `crumb.S` uses it too, because two spellings of the same choice is how
  this happened.
- Related, and worth keeping: with no console on core 1, **`dev->state->init_res` is the only
  place a driver's init error survives**, and `esp_rom_printf` is not a fallback — its uart0
  leg is dead on this board and it blocks once the FIFO has no reader, so a printf-based
  report stalls the very work queue it reports from.

### Collision to settle before WP2 puts drivers on core 1

The helper flags this by itself: on the APPCPU image, `.rtc.force_slow` (0x24 B, NOBITS)
and `.iram0.vectors` (0x400) both start at 0x3fcd3000 — **36 B of overlap**. The 36 bytes
are `s_sleep_sub_mode_ref_cnt`, the power-management sleep-mode reference count, placed at
`appcpu_dram_org` / `_image_ram_start`, which is also core 1's exception-vector base.

Stage 1 never took an exception on core 1, so it has never bitten. WP2 gives core 1 real
interrupts, drivers and a first real chance of faulting, and a core-1 fault would then
fetch a vector from bytes PM writes. Check it in isolation first: the APPCPU region list
has no `rtc_slow_seg`, so either that section should not be placed for an APPCPU image at
all, or the block's first 0x400 bytes must be reserved for vectors before anything else
lands there. This is the class of bug that reads as random memory corruption.

## Studio RPC on the AMP rig (2026-12-07) — a wired-USB host shape, and two Kconfig traps

Goal: test ZMK Studio's RPC against the AMP pair. Studio needs the USB
device stack (HID + the product's "ZMK Studio RPC" CDC on DWC2 OTG), which
every AMP host shape so far left off. The shape is now a bench target:
`./build.sh tab1a-amp-usb` + `./flash.sh tab1a-amp-usb` — the shadow-glass
pair with a host built from `tab1a-amp-usbon.conf` into its own dir, so the
console pair stays intact and separately flashable.

**Budget (measured, this host shape = macros8 + 32 K heap levers, 280 KB
region):** composite with BLE still on: `dram0_0_seg` 263032 B = 91.74%.
BLE off: 197952 B = 69.04% — **BLE costs 65080 B of `.dram0.bss`** and off
is a decision, not a necessity here (the stage-1 host without the levers
overflowed by ~3816 B; that measurement predates the levers). USB composite
FLASH cost: host image 609620 B.

**Trap 1 — `CONFIG_BT=n` is silently overruled.** The shield conf ships
`CONFIG_ZMK_BLE=y` and `ZMK_BLE` `select BT` (app/Kconfig:178): the fragment
looked effective and the generated `.config` said `CONFIG_BT=y` anyway. Kill
it at the backend (`CONFIG_ZMK_BLE=n`); the Studio BLE transport follows it
(`depends on ZMK_BLE`).

**Trap 2 — BLE-off silently kills the UI bus battery publisher.** ZMK gates
battery reporting only via `ZMK_BLE`'s `imply ZMK_BATTERY_REPORTING`
(app/Kconfig:187) — no other enabler on this board. BLE off ⇒ `battery.c`
leaves the build ⇒ `state_client.c`'s unconditional `zmk_battery_state_of_charge()`
call **fails the link**. Fixed two ways: the fragment enables battery
reporting explicitly (the glass renders that frame), and `publish_battery()`
now guards on `IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)` and sends the
format's own unknown-level value (0xFF, which the mirror already initializes
to) — a BLE-less host shape may exist again, and the bus must not decide
that for the linker.

Runtime, on the bench: composite enumerates as `CB3A:CB1A "Coban Tab 1A"` —
HID keyboard bound (`PrimaryUsagePage 1 / PrimaryUsage 6`) and the Studio
CDC at `/dev/cu.usbmodemC49E7E3B87A42`; the USJ console port is gone once
the device stack takes the pads (one port, one personality — §bench console
in reverse). Flashing this shape: attach at reset still lands in ROM (pads
revert), but a *running* app holding the CDC needs BOOT+RST first, exactly
like the product shape (runbook §b06, §Flashing a tab1a whose app already
owns the USB-C port). Post-session verdicts: reflash `tab1a-amp` and
`settings get` (NVS survives).
