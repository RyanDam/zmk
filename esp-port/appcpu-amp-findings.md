# APPCPU / AMP bring-up findings — a19 (second core, "LVGL on core 1")

Living doc. Plan + rationale:
[`docs/a19-tab1a-lvgl-second-core-plan.md`](../../docs/a19-tab1a-lvgl-second-core-plan.md);
acceptance gate: [`backlogs/a19-tab1a-lvgl-on-second-core.md`](../../backlogs/a19-tab1a-lvgl-on-second-core.md).
This file records what the silicon + tree actually do, phase by phase.

## State of the work (2026-12-04) — read this first

**Proven on the bench.** Two Zephyr images boot independently and talk over the mbox
UI bus with no loss: 582/582 frames delivered, one PONG per PING, `rx_dropped 0` on
both sides, and core 1 — which has no console by design — is fully observable from
core 0's `ui status` through its shared-memory counters. A core-0 flash operation
parks core 1 and nothing corrupts (`ui restart` → `peer (boot 2)`, no crash records).

**Not started.** Stage 2 (LVGL + panel + touch on core 1). Today the host image is
built without LVGL and the UI image has the panel, touch, `spi2` and `kscan0`
`status = "disabled"`, so an AMP pair shows a black screen — by design, not a fault.

**Two gates before stage 2.**

1. **PSRAM from APPCPU (P0.5, kill gate)** — LVGL's buffers plus a 320×240
   framebuffer do not fit core 1's ~48 KB retained DRAM. Never measured.
   `./build.sh tab1a-amp-probe`, then read `ui_psram` — which is only reachable over
   the UI bus, because the UI image has no console.
2. **[`c06`](../../backlogs/c06-settings-load-flash-storm.md) — the boot flash storm.**
   `settings_load()` issues ~18.8k cache-disabling flash reads; each one parks core 1
   and the whole of core 0 is unreachable for roughly the first 20 s of life. A UI on
   core 1 would be frozen for that window. Measured with the per-thread op counter
   described below; that instrument has since been removed, so reproduce it with
   `CONFIG_FLASH_STATISTICS` or re-add it from this section's history.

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
