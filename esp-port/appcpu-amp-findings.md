# APPCPU / AMP findings — a19 ("LVGL on core 1")

Facts: what the silicon and this tree do, measured on the bench. The dated
bring-up chronicle (state-of-the-work logs, postmortem narratives, probe
history) was compressed into this record; its full text is in git history up
to commit `2ea31bdd` (`git log --follow -p -- esp-port/appcpu-amp-findings.md`).

Plan + rationale:
[`docs/a19-tab1a-lvgl-second-core-plan.md`](../../docs/a19-tab1a-lvgl-second-core-plan.md);
acceptance gate: [`backlogs/a19-tab1a-lvgl-on-second-core.md`](../../backlogs/a19-tab1a-lvgl-on-second-core.md).
How the running pair is put together (ownership map, frame/tap journeys,
measured fps): [`display-touch-responsiveness.md`](display-touch-responsiveness.md).

**State:** stage 2 proven on the bench — LVGL renders, flushes and takes touch
on core 1, self-verified (bench walks every registered page and injects clicks
through the real pointer chain: `2 of 2 CLICKED on the widget`, driver trace
healthy). Core 0 runs ZMK; the pair talks over the mbox UI bus; each core's
controller ownership is enforced by overlays, not convention.

## Live recipe

All commands from the workspace root; both images need `ESPRESSIF_TOOLCHAIN_PATH`.

```sh
./build.sh tab1a-amp          # console pair: host without the USB device stack
./flash.sh tab1a-amp          # appcpu image @ dtsi offset FIRST, then procpu @ 0x0
./build.sh tab1a-amp-ui       # stage-2 shadow pair (glass alive, shadow flush route)
./build.sh tab1a-amp-usb      # shadow pair + host with wired USB (HID + Studio CDC)
./flash.sh tab1a-amp-usb
```

- **Flash order is load-bearing:** an MBOX-enabled PROCPU image `abort()`s at
  boot against an empty/foreign `image-0-appcpu` partition ("Unknown or empty
  image detected") and boot-loops. If the tab goes dark after an AMP build,
  the appcpu image is missing or at the wrong offset — `0xbb0000`, and it must
  stay 64K-aligned (see §Closed incidents).
- **A dark screen on the stage-1 shapes is the design, not a fault:** the AMP
  host has `CONFIG_ZMK_DISPLAY=n`/`CONFIG_LVGL=n` (the carve leaves no room
  for the display stack) and stage 1 disables the panel nodes on the UI image.
  `./build.sh tab1a-amp` says so in its own last line.
- Console is the host's USB-Serial-JTAG CDC, VID:PID `303A:1001` — identical
  to the ROM bootloader's, so match on `VID:PID`, never on the
  `/dev/cu.usbmodem…` name. `bringup/tab1a-usj-bootlog.py` captures across a
  reset (the CDC node vanishes while the chip resets, so a plain `cat` misses
  the boot log; `--prime` pokes a long-idle console without resetting);
  `bringup/tab1a-dongle-reset.py` drives reset/boot/download over the clip's
  control lines. **Measured on this clip: DTR = EN, RTS = BOOT** (older bench
  docs had these swapped). Commands: `ui status`, `ui restart`, `ui ready`,
  `crash`, `settings`, `device list`.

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
- **Console:** Zephyr serial is PROCPU-only; APPCPU output would go through
  `esp_rom_printf` → UART0, whose leg is dead on this board — core 1 is
  observable only through shared-memory counters, the fatal relay, and
  `dev->state->init_res` (see §Instruments).
- **mbox:** one `mbox0` (FROM_CPU_INTR0/1 doorbell, `ipmmem0` 0x400 B); the
  driver reports **max_channels = 1** and treats the channel id as a tag — the
  pair (proccpu tx=1/rx=0, appcpu tx=0/rx=1) is the upstream convention.
- **Memory:** APPCPU dtsi = `esp32s3_appcpu.dtsi` (sram1 AMP carve at
  0x3fc88000); do NOT include the PROCPU dtsi in an APPCPU image.

## Memory contract and internal-SRAM budget

**The carve is one pool.** `ESP_APPCPU_IRAM_SIZE=0x8000` +
`ESP_APPCPU_DRAM_SIZE=0xA000`: the window is IRAM+DRAM together (`default.ld`
carves one pool out of PROCPU DRAM; the APPCPU linker sizes `dram0_1_seg` as
IRAM+DRAM) — a 72 KiB pool. Only `CONFIG_MBOX` builds pay it; product
`.config`/dts untouched. **Both images must be rebuilt together whenever these
numbers move.**

**Internal SRAM is filled from one end** (proven from the linker script, ELF
placement, and arithmetic): an image's `.iram0.*` goes in first and `.dram0.*`
continues immediately after — the same bytes, named through the other bus
(anchor `0x40378000` ↔ `0x3fc88000`, the 0x6f0000 bus offset). Therefore:

- `Region Info` percentages price nothing — both region lengths are the whole
  aliased block (appcpu once reported 75.4 KiB "used" inside 72 KiB);
- **`iram0_*` headroom is not free memory** — those are bytes `.dram0.*`
  already reached. One number per image: the gap from the top of what was
  placed to the top of the block. `bringup/tab1a-sram-budget.py` computes it
  (works even on a failed link; reproduces the linker to the byte).

Measured budget (probe-tree, so slightly conservative):

| image | block | size | placed | **free** |
|---|---|---|---|---|
| product `cobantab1a` (single image) | `iram0_0`+`dram0_0` @0x3fc84000 | 405 KiB | 338.0 KiB | **69,340 B** |
| AMP host (core 0) | same, minus the AMP carve | 316 KiB | 310.5 KiB | **5,672 B** |
| AMP `appcpu` (core 1) | `iram0_1`+`dram0_1` @0x3fcd3000 | 72 KiB | 58.4 KiB | **15,344 B** |

- **AMP costs core 0 89 KiB, not 72:** the block plus 17,424 B of shared
  communication memory (`ipmmem0` + `shm0` + `ipm0` + `mbox0`,
  `esp32s3_common.dtsi:145-168`) — paid whether or not anything renders.
- **LVGL + panel + touch on core 1 costs 57,128 B of internal SRAM**; ZMK's
  screen layer another 4,136 B. The 307,200 B software-rotation frame
  (`axs_rotate_frame`) cannot fit internal SRAM at **any** split — PSRAM
  placement on the UI image is mandatory, not an optimization.
- Host levers, each measured once (`bringup/tab1a-price-host-dram.sh`):
  `CONFIG_ZMK_DYNAMIC_MACROS_COUNT` 16→8 = **+14,560 B** (not 14,336 — the
  same Kconfig sizes four smaller arrays; **price a Kconfig by diffing symbols
  between two builds, never by reading one array**), and
  `CONFIG_HEAP_MEM_POOL_SIZE` 65536→32768 = +32,768 B (peak-usage question,
  answerable only on the bench). At the split the renderer needs (92 KiB UI
  block, `0x8000` + `0xF000`) with both levers, the host keeps **32,520 B
  free** — the deficit was never capacity, it was placement.
- `dma_config_0` (8,024 B of initialized data) is **not** a relocation
  candidate: GDMA descriptors must sit in internal, cache-line-aligned RAM
  (`dma_esp32_gdma.c:129-162`). The only knobs inside it (descriptor/channel
  counts) govern whether a 307 KB frame can chain at all — small and risky.

## PSRAM on core 1

**Core 0 owns PSRAM bring-up; core 1 only dereferences addresses core 0
mapped.** Measured (M1–M4):

| test | result |
|---|---|
| translation | all 65536 words of a 256 KB slice readable through core 1's own MMU + cache |
| coherence | no stale read of memory core 0 changed, 3/3, line proven warm |
| dirty-line lifetime | core-1 dirty lines survive a real core-0 `settings_save_one()` through the barrier |
| bandwidth | write 36 KB/ms, read 59 KB/ms → a 150 KB draw buffer fills in ~4 ms against a 40 ms frame |

The *why* of the coherence is not established; the rule is safe either way:
**producer write-backs (`C2M`) before publishing, consumer invalidates (`M2C`)
before reading** — priced at 480 µs per 256 KB. `M2C` rejects
`ESP_CACHE_MSYNC_FLAG_UNALIGNED` outright (`esp_cache_msync.c:133`) — a msync
can "run" and do nothing (error 258); use the aligned form. Line size is 16 B
(`CONFIG_DCACHE_LINE_SIZE=16`), not the 32 B assumed elsewhere.

**The UI image cannot have PSRAM the usual way** (each verified):
`CONFIG_SOC_ESP32_APPCPU_TARGET` links a different, hand-written script
(`default_appcpu.ld`) whose `MEMORY` has no external region at all —
`CONFIG_ESP_SPIRAM` has zero effect on the map; and `esp_psram.c` is not even
compiled for the APPCPU target, so `CONFIG_ESP_SPIRAM=y` would not link.
**What works, zero patches:** a fixed-address `NOLOAD` section via the
`snippets-sections.ld` hook the appcpu script does include —
`app/src/ui_link/linker/appcpu-psram.ld` under
`CONFIG_ZMK_TAB1A_APPCPU_PSRAM_LINK` (no product/pad path). Two details are
load-bearing:

- **the location-counter restore is mandatory** — leaving the counter in PSRAM
  corrupts the image's rodata accounting (`snippets-sections.ld` is included
  mid-evaluation);
- **the address is a contract:** core 0 maps PSRAM as one contiguous block
  aliasing the cached external-data window, so the UI slice must sit above
  everything core 0 places and below the mapping's end. Chosen
  `0x3c200000`; core 0's AMP usage ends at `0x3c0b0000`.

Proven on the device: `appcpu_psram.c` reads every 16 B word of the link-time
slice (a read, not a write — a wrong address must fault, not damage core 0) —
1,667,072 B placed, zero mismatches. Stage-2 usage: 1,974,272 B of the 2 MB
slice (2×300 KB VDBs + 1 MB LVGL pool + 300 KB rotation frame + glue).

**MMU discipline (structural, not a convention):** `nm` on the UI image finds
no `esp_mmu_map`/`spi_flash_mmap`/`esp_init_psram` — core 1 *cannot* remap.
On core 0 the mapping writers are one-shot (SoC init PSRAM, AMP loader). The
one runtime-reachable remap site (`esp_flash_read_encrypted()` →
`spi_flash_mmap()`) is dead code here (flash encryption off). If a future
feature wants `spi_flash_mmap()` at runtime it may only run on core 0, with
core 1 parked.

## Flash-op barrier and the read window (c06)

Every HAL flash op is bracketed by
`spi_flash_disable_interrupts_caches_and_other_cpu()`
(`spi_flash/cache_utils.c:108`) — so a plain `flash_read()` takes the caches
down and parks core 1. `settings_load()` alone issued ~19.6k reads (~6 s of
bus) at boot; the count is NVS-state dependent (up to 27.9k / 31 s), so any
measurement here must control for NVS state.

- **The barrier:** patch 0013 rewires `SPI_FLASH_PAUSE/RESUME_OTHERS()` to
  `esp_amp_pause/resume_appcpu()` (`app/src/ui_link/flash_barrier.c`; handshake
  in shm0 @ 0x3fce5400, core-1 INTLEVEL-3 park on FROM_CPU_INTR2 — above the
  mbox doorbell, which keeps it masked while parked). Frames sent while the
  peer is parked are refused **by design**; `esp_amp_resume_appcpu()` bumps a
  `resync` flag and the client re-publishes state after every completed op.
- **What does NOT work:** `CONFIG_NVS_LOOKUP_CACHE` /
  `CONFIG_SETTINGS_NVS_NAME_CACHE` measured as a **regression** — fewer,
  larger reads, 3.7× the parked time. Never re-propose them.
- **The fix (patches/0018):** a partition opts in with `read-window`; the
  driver maps it once in `flash_esp32_init()` (before any second core exists;
  deliberately no map API, which keeps the MMU rule structural) and serves
  contained reads as `memcpy` under the MSPI lock. Coban Tab flags
  `&storage_partition`, host image only.

| | ops | core-0 bus busy | core 1 parked | worst op |
|---|---|---|---|---|
| control (2026-12-04) | 19,650 | 6,048 ms | 6,014 ms | 7 ms |
| control, dirtier NVS | 27,932 | 31,234 ms | 31,185 ms | 10 ms |
| **read window** | **3** | **9 ms** | **9 ms** | **3 ms** |

Writes still park the peer — correct (300-save churn = 606 ops / 2,062 ms).
Window safety was proven, not assumed: the window never steals an entry from
the running image (XIP round-trip compare), erase/write are visible through it
without extra invalidation, all fallbacks (flash encryption, unmapped read,
`CONFIG_MCUBOOT`) fall back to the old path with a `LOG_WRN`, and the product
image (no MCUboot) gets the window too. Remaining flash MMU room is ample for
mapping assets the same way (~10 MB free run measured).

## Peripheral ownership across the two images

**The ESP32-S3 interrupt matrix is per-CPU rows of the same source.** If both
images initialize a controller, both `esp_intr_alloc` it into their own row;
the first ISR to run reads-and-clears the shared status, and the other core's
waiter starves (`-ETIMEDOUT`). This was the entire stage-2 blocker — panel
init timing out (`init_res 116 = -ETIMEDOUT`), then touch dead, same
mechanism, one controller at a time.

- **Rule: a controller may be initialized by exactly one image.** Enforced by
  `bringup/tab1a-amp-procpu-periph-off.overlay` — disables `spi2`, `i2c0`,
  `ledc0` **in the host image only** (used by the stage-2 builders). The only
  in-tree precedent for per-core interrupt ownership is the mbox/IPM driver
  (`mbox_esp32.c:257-296`) — the model any future "core 1 owns peripheral X"
  patch should follow.
- **Latent APPCPU intc bug:** on an image with `CONFIG_SMP=n` but core id 1,
  `intc_esp32.c` indexes per-CPU arrays sized `CONFIG_MP_MAX_NUM_CPUS=1` with
  `cpu=1` — `non_iram_int_mask[cpu]` writes out of bounds, and
  `intr_has_handler` reads the *neighbour* vector. Fixing interrupt-mode MSPI
  on core 1 needs this repaired (poll mode sidesteps it — and poll mode is a
  bench instrument, not the shipping shape: core 1 spins for every transfer).
- GDMA channels are a **static devicetree assignment with zero cross-image
  arbitration** (`dma_esp32_gdma.c:864,876`; `dma_config()` hard-resets the
  hardware channel at `:722`). Two images listing `<&dma 0>` share the
  hardware with private ledgers. Only one image may ever drive a channel.
- **Polled-vs-IRQ describes the device protocol, not the transport:** the
  touch device is polled (`k_timer`), yet died because its I2C *transports*
  complete by interrupt. Reason about the transport, not the driver's loop.
- **MSPI DMA decision fact:** the mspi driver honours only the DT
  `dma-enabled` property (`mspi_esp32.c` `transfer()`: `bool dma =
  config->dma_enabled`) — `xfer_mode` is validated, never honoured. And
  `CONFIG_MSPI_ESP32_PSRAM_DMA` depends on host-owned `CONFIG_ESP_SPIRAM`, so
  it is unreachable on the UI image: PSRAM sources → attempted 300 KB
  internal-RAM bounce → ENOMEM. The working UI-image combination is **both**
  no `dma-enabled` on the bus node **and** `CONFIG_AXS15231B_FORCE_PIO=y`
  (a PIO-only overlay without the driver flag is vacuous: `-ENOTSUP` on every
  write).

## Panel facts (under AMP)

- **The panel has no reset GPIO** — reset is SWRESET-only, and RTS-based hard
  resets (esptool, flash.sh) reset the MCU but not the panel. Once its QSPI
  engine wedges, software cannot recover it: a **full power cycle** is the
  only cure. Symptom seen: stale GRAM from an old firmware era on the glass
  (a UI the running image cannot even render) while flush counters climbed —
  `init said 0` means the bus transaction finished, not that the panel obeyed.
  **A render/flush counter proves the pipeline, never the glass**; prove the
  glass with something stale content cannot imitate (a full-screen colour
  heartbeat).
- `k_msleep` on the UI image's sysworkq is unreliable (measured `k_msleep(700)`
  returning in 238 ms) — timing on core 1 must come from an `lv_timer` on the
  LVGL thread, the same clock indev polls run against.
- **Ghost touch stream:** the AXS controller emits bursts of ABS + KEY reports
  with no finger (402 phantom `BTN_TOUCH` downs in one untouched boot). A
  driver-layer filter (pressure/consistency) is open stage-2 work.
- **Two pointer indevs do not coexist** — product `zmk_ui_indev_init()` plus a
  second = interleaved PRESSED/PRESS_LOST, zero clicks. Bench indev uses
  `CONFIG_ZMK_TAB1A_APPCPU_SKIP_UI_INDEV` (default n; never in a product build).
- **LVGL rotates indev points itself** (`lv_display_rotate_point` inside
  `indev_pointer_proc`, honouring `lv_display_get_rotation`): an indev read_cb
  must feed **physical portrait** coordinates; LVGL composes
  `logical = (479 - phys_y, phys_x)` for this panel's 90°. A coordinate-mirror
  bug is invisible to injection that inverts the same map — only a real finger
  catches it.
- Assets stay host-owned on core 1 (`CONFIG_ZMK_ASSETS` off there): `assets.c`
  binds the flash controller, and main flash (MSPI) is core 0's — same rule as
  PSRAM. `screen_mgr.c` guards `zmk_assets_probe_early()` with `IS_ENABLED`.

## UI image (core 1) build facts

The UI image reads **no shield conf** — the shadow `ZMK_CONFIG`
(`esp-port/bringup/tab1a-appcpu-config`) keeps the shield's overlay/keymap and
empties the conf, because the product conf would enable every PROCPU stack on
the UI core. Consequence: five values the product picks up implicitly must be
set explicitly, and each fails differently:

| what | without it |
|---|---|
| `CONFIG_LV_Z_BITS_PER_PIXEL=16` | fails to **compile** (`lvgl.c:52` — pinned LVGL lacks `LV_COLOR_FORMAT_DEFAULT`) |
| `CONFIG_AXS15231B=y` | **silently no driver** (`depends on DT_HAS_…` but no `default y`) → link dies on `__device_dts_ord_*` |
| `CONFIG_AXS15231B_TOUCH=y` + `CONFIG_I2C=y` + `CONFIG_INPUT=y` | the one Kconfig *warning* in this stack |
| `CONFIG_PWM=y` | backlight guarded on node **existence** (`axs15231b.c:44`) → link fails on missing `ledc0` |
| `chosen { zephyr,display = <&axs15231b>; }` | glue + `unblank_display_cb` `DEVICE_DT_GET(DT_CHOSEN(...))` → link fails |

Three of five fail only at link, one at compile, and the worst is silent
(links, boots, has no touch). To read an opaque `__device_dts_ord_N`: ask what
the referencing object needs (`nm` the driver's `.obj`), don't decode N.

## UI bus (protocol and transport facts)

- **The ESP32 mbox driver reports the whole configured window as every
  message's `size`** (`mbox_esp32.c`: `msg.size = mbox->fifo[rx].max`) —
  never trust a fixed frame size; validate `size - UI_FRAME_HDR <= UI_MSG_MAX`
  against the driver's value. The length field is 16-bit because the log
  relay sends 499-byte frames.
- **The core-1 liveness/drop counters live in shared uncached DRAM**
  (`amp_link@3fce5640`, two 48-byte `struct ui_link_slot` in `&ipmmem0`) —
  that's how `ui status` shows `peer (boot N) …` for a core with no console.
- **RX overload discards the OLDEST queued frame, never the newest**
  (`transport.c`: state that the next frame supersedes is the worthless one) —
  so a growing `rx_dropped` under bursts is policy, not loss.
- Stack budgets that were over and silently threatened the only console:
  `CONFIG_SYSTEM_WORKQUEUE_STACK_SIZE=4096` (sysworkq overflowed mid-resync at
  2048) and `CONFIG_SHELL_STACK_SIZE=4096` (shell thread measured 84% of 2048).
  `ui_send` uses one core-wide frame buffer under `tx_lock` rather than a
  503-byte stack local per caller.
- Endurance measured: ~195k messages / 2.66 h, 0 dropped client-side, pings
  accepted 1:1.

## Instruments and measurement rules (each cost bench time to learn)

- **`readelf -W -s` prints sizes in decimal up to 99,999 and hex above** —
  parsing with `(\d+)` silently skips every buffer ≥ 100,000 B (the 307,200 B
  rotation frame vanished from a "biggest holders" report).
- On core 1, **`dev->state->init_res` is the only place a driver's init error
  survives**. `esp_rom_printf` is not a fallback: its uart0 leg is dead here
  and it blocks once the FIFO has no reader — a printf report stalls the very
  work queue it reports from.
- A boot check of a memory region must run **before** anything touches it:
  `POST_KERNEL/05`, not `APPLICATION/90` where LVGL had already initialized
  its pool inside the slice being reported on.
- Shared breadcrumb page: **one slot per core, defined once**
  (`AMP_CRUMB_SLOT`/`_ADDR` in `crumb_shm.h`). A core writing the other
  core's slot reads back silence and calls a working init a hang.
- **A shell prompt is not service.** `main()` runs the settings load at
  priority 0 and prints the prompt ~0.75 s regardless; only *a command being
  answered* measures what the boot path costs.
- **The USJ console can wedge in a way that looks exactly like firmware:**
  boot log prints, cores idle under JTAG, input never answered; a chip reset
  does not clear it — forcing USB re-enumeration (download mode → boot, or
  replug) does. Any timing taken through it is bench state.
- **JTAG and the console are the same USB device:** OpenOCD and a console
  capture cannot coexist; and an OpenOCD `init` resets both cores, so it shows
  the state it created, not the one you attached to. Both cores in
  `arch_cpu_idle` is still useful: a silent console is not a dead board.
- **One internal USB PHY:** the USJ peripheral and the OTG device controller
  share the D+/D− pads, so exactly one personality owns the connector per
  image state. Measured matrix: ZMK USB stack on → enumeration only, 0 bytes
  ever read from USJ; USJ driver + ZMK USB off → working console (`303A:1001`);
  USJ off + ZMK USB on → core 1 sees nothing (core 0 holds the PHY); both
  images' USJ pairing (host off, UI on) → core 1's boot log and fatal dump.

### JTAG notes (core 1, ESP32-S3, OpenOCD 0.12.0-esp32-20260831)

- `mdw` of a flash-mapped aperture returns `bad00bad` on **both** cores (the
  debug read bypasses the flash cache) — never conclude "not mapped"; read the
  MMU table (`DR_REG_MMU_TABLE`, entry id = `(vaddr & SOC_MMU_VADDR_MASK) / page`).
- Hardware breakpoints armed on cpu1 land on cpu0's list; single-stepping
  works. `PS.EXCM` is **bit 4** — hand-restoring state to re-enter a windowed
  prologue needs `ps=0x0f` (`0x1f` leaves EXCM set and `entry` faults).
  `set_reg {ar1 …}` works; bare `reg a1 <val>` silently does not.
- GDB binds cpu0 only; core-1 reads go through the telnet server under
  `targets esp32s3.cpu1`.

## Closed incidents (each one line; the full investigation is in git history)

- **PROCPU linked into the APPCPU pool → silent `abort()` boot-loop:**
  `memory.h` tests `CONFIG_ESP_SIMPLE_BOOT` before `CONFIG_SOC_ENABLE_APPCPU`,
  capping DRAM at the simple-boot end; the APPCPU IRAM image copy wrote over
  PROCPU's `.bss`. Patch **0014** gives the APPCPU branch priority.
- **APPCPU partition 32K off the MMU page → core 1's first XIP fetch faulted:**
  the loader maps IROM/DROM at `fa_offset + <seg>_flash_offset` in 64K pages
  and `HAL_ASSERT` is compiled out, so it silently mapped the page *below*.
  Partition moved to `0xbb0000` (slot1 shrunk 3936K→3904K, which had also
  overlapped), patch **0015** makes the loader abort and name the rule, and
  `build_cobantab1a_appcpu.sh` fails the build on misalignment.
- **Keymap chunks all landed at position 0:** client set `origin` and left
  `first_pos = 0` while the server honoured the field name — every layer wider
  than the 8-tile chunk was wrong, with a bounds check that could never fail.
  Contract now: one field, `first_pos` = keymap position of `tiles[0]`, bounds
  against the mirror's own width, `BUILD_ASSERT`s against the wire maxima.
  The missing native_sim test is what let it live; a `region 'IDT_LIST'
  overflowed` error means **orphaned input sections** (e.g. `.ext_ram.bss`
  with no PSRAM region), not a second shortage.
- **`CONFIG_ZMK_USB=n` link trap:** `zmk_usb_is_powered()` referenced usb.c
  unconditionally through a header inline; guarded with `IS_ENABLED`.
  Same class: `IS_ENABLED`-guard every cross-subsystem call in `ui_link` —
  ZMK's own enable chains (e.g. battery implied by `ZMK_BLE`) will not warn
  you, the linker will (§Studio RPC, trap 2).
- **A `dt_spec` reference needs the driver built, not just `status = "okay"`:**
  referencing `&wdt0` with `CONFIG_WDT_ESP32` unset fails at link
  (`undefined reference to __device_dts_ord_NN`); `DEVICE_DT_GET_OR_NULL`
  keys on node existence, so optional-device helpers must guard on the driver
  symbol too.
- **Event-manager listener signatures are load-bearing:** the dispatcher
  switches on the listener's `int` return; a `void` handler (the
  `-Wincompatible-pointer-types` the AMP listeners produced) leaks a garbage
  register value and can stop key events reaching later subscribers. Same for
  `SYS_INIT` return values.
- **CMake caches overlays:** a build dir previously configured with an overlay
  keeps it invisibly (`DTC_OVERLAY_FILE`); delete the dir or pass `-p auto`
  when switching shapes.

## Studio RPC on the AMP rig (2026-12-07) — a wired-USB host shape, and two Kconfig traps

Studio needs the USB device stack (HID + the product's "ZMK Studio RPC" CDC on
DWC2 OTG), which every AMP host shape before this left off. The shape is a
bench target: `./build.sh tab1a-amp-usb` + `./flash.sh tab1a-amp-usb` — the
shadow-glass pair with a host built from `tab1a-amp-usbon.conf` into its own
dir, so the console pair stays intact and separately flashable.

**Budget (this host shape = macros8 + 32K heap levers, 280 KB region):**
composite with BLE on: `dram0_0_seg` 263032 B = 91.74%. BLE off: 197952 B =
69.04% — **BLE costs 65080 B of `.dram0.bss`**; off is a margin decision and
buys the single-transport property (one cable, and no stray Web Bluetooth
session connecting to a bench rig). USB composite FLASH cost: host image
609620 B.

**Trap 1 — `CONFIG_BT=n` is silently overruled.** The shield conf ships
`CONFIG_ZMK_BLE=y` and `ZMK_BLE` `select BT` (app/Kconfig:178): the fragment
looked effective and the generated `.config` said `CONFIG_BT=y` anyway. Kill
it at the backend (`CONFIG_ZMK_BLE=n`); the Studio BLE transport follows it
(`depends on ZMK_BLE`).

**Trap 2 — BLE-off silently kills the UI bus battery publisher.** ZMK gates
battery reporting only via `ZMK_BLE`'s `imply ZMK_BATTERY_REPORTING`
(app/Kconfig:187) — no other enabler on this board. BLE off ⇒ `battery.c`
leaves the build ⇒ `state_client.c`'s unconditional
`zmk_battery_state_of_charge()` call **fails the link**. Fixed both ways: the
fragment enables battery reporting explicitly, and `publish_battery()` guards
on `IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)` and sends the format's own
unknown-level value (0xFF, which the mirror initializes to).

Runtime, on the bench: composite enumerates as `CB3A:CB1A "Coban Tab 1A"` —
HID keyboard bound (`PrimaryUsagePage 1 / PrimaryUsage 6`) and the Studio CDC
at `/dev/cu.usbmodem…`; the USJ console port is gone once the device stack
takes the pads (one port, one personality). Flashing keeps its contract: any
reset reverts the pads to the Serial/JTAG for the ROM, and a *running* app
holding the CDC enters download mode via BOOT+RST, exactly like the product
shape (runbook §b06). Post-session verdicts: reflash `tab1a-amp` and
`settings get` — NVS survived without a console listening.

## Open threads

- `.rtc.force_slow` (36 B, the PM sleep-mode refcount) and `.iram0.vectors`
  both land at `0x3fcd3000` on the APPCPU image — core 1's vector base. Touch
  interrupts have since run on core 1 without incident, but the overlap is
  unexplained (no `rtc_slow_seg` in the APPCPU region list); verify before
  trusting a core-1 fault dump.
- One long busy boot reported `peer … dropped 16` (frames arriving while core 1
  was parked during churn writes, suspected); re-check after a quiet boot.
- 3 flash ops (9 ms total) remain after the read window, unidentified.
- Something maps MMU pages beyond the driver's three windows
  (`bootloader_mmap()` / AMP loader suspected); benign so far — the XIP
  round-trip is the safety answer, not the map dumps.
- Interrupt-mode MSPI on core 1 still needs the intc indexing repair
  (poll mode is bench-only).
- A `native_sim` unit test over `zmk_ui_state_server_rx` (two chunks,
  `first_pos` 0 and 8) — needs the `x86_64-zephyr-elf` SDK; its absence is
  why the chunk bug survived.
- The glue (`LV_Z_POINTER_FROM_CHOSEN_TOUCH`) vs `ui_helpers.c` indev overlap
  is worth a look in stage 2.
- Product decisions, open: does the shipping build become an AMP pair (power
  qualification first — core 1 idle draw is unmeasured), and how do asset
  blobs reach core 1 (read-window mapping for the assets partition is
  affordable, measured).
- The asset GC quiesce handshake cannot complete on an AMP pair: the only
  ack-er (`anim_tick_cb`) lives on the UI image while the store/GC live on
  the host image, and `state_client.c` forwards only `ZMK_ASSETS_CHANGED` —
  so the host's `request_quiesce()` always times out (3 s) and compaction is
  skipped with a log. Bench-only and fail-safe today (the shipping product
  is a single image, where the local handshake completes). If the product
  adopts the AMP pair, add a host→server QUIESCE request and server→host ACK
  over ui_link (new protocol.h ids, e.g. `UI_T_D_QUIESCE`/`UI_T_U_QUIESCE_ACK`,
  handled in state_server.c/state_client.c) so the UI core's anim engine can
  park and ack.
