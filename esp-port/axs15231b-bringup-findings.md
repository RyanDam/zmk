# AXS15231B on Coban Tab 1a — driver findings

Facts about the panel, its bus, and its touch, each one bench-proven. The
six-day bring-up chronicle (hypothesis ledgers, probe history, process notes)
was compressed into this record; its full text is in git history up to commit
`2ea31bdd` (`git log --follow -p -- esp-port/axs15231b-bringup-findings.md`).

**Status:** display and touch both work and ship. The production contract that
survived the bring-up: one-transaction MSPI frames with the header in the
command+address phases, the GPIO-matrix inverter for mode 3, GDMA for large
payloads, `PIXEL_FORMAT_RGB_565X`, RASET skipped in QSPI, RAMWR/RAMWRC chosen
by row, touch polled over I²C with open-drain pinctrl. Everything the digging
needed was stripped in the same pass (preserved at commit `cd01099`; see
`esp-port/bringup/README.md`).

## Panel and module facts

Coban Tab 1a = ESP32-S3 + JC3248W535EN module: AXS15231B controller, 320×480
RGB565 on QSPI (CS 45, SCLK 47, D0 21, D1 48, D2 40, D3 39; backlight LEDC
ch0 → GPIO1), capacitive touch on I²C 0x3B. Pin authority:
`tab1a-hardware-map.md`; the vendor ground truth stays in `ref/JC3248W535EN`.

- **The module has no reset line** (vendor `RST = NC`): power is the reset,
  and only a **full USB power cycle** clears the panel's GRAM. **GRAM survives
  every reflash and reset** — so "the glass changed" is evidence only when the
  change is one the current firmware provably caused (this property saved and
  poisoned the bring-up in roughly equal measure).
- Panel wants **SPI mode 3 at 40 MHz** (`.pclk_hz` in the vendor's
  `AXS15231B_PANEL_IO_QSPI_CONFIG`; ESPHome drives the family at 40 MHz too).
  After reset the interface pixel format **defaults to 16 bits/pixel**
  (datasheet §4.2.2.35 area) — the "maybe it wants 24-bit" worry is answered
  by `RDDIPF (0Ch)` if it ever resurfaces.
- **Deferral trap:** "commands 10h, 20h, 21h, 28h, 29h, 36h are updated only
  during V-sync periods while in Sleep-Out … and immediately in Sleep-In"
  (datasheet). A *missing* command effect is ambiguous until you know what
  state the panel's last bad frame left it in; a mis-framed stream can park
  the panel sleep-dark and poison every later experiment.
- **The panel can read:** `RDDID 04h`, `RDDPM 0Ah`, `RDDMADCTL 0Bh`,
  `RDDIPF 0Ch`, `RDID1 DAh`, and GRAM via `RAMRD 2Eh` (datasheet §5.3.2.2).
  The QSPI read opcode is disputed — `03h` (datasheet figures) vs `0x0B`
  (vendor driver's unused `LCD_OPCODE_READ_CMD`); non-MIPI interfaces return
  only `par0` of the ID commands (§4.2.2.22), so trust read-backs as
  *consistency between reads*, never as absolute values.
- `./flash.sh jc3248` remains the **positive control** (vendor ESP-IDF demo on
  the same board): if the glass misbehaves, first prove it isn't the panel.

## Wire protocol and production frame

Verified against the vendor driver + IDF's `esp_lcd_panel_io_spi.c`, then on
glass. Three rules, each of which cost a debugging day:

1. **The header is 32 bits on ONE data line; pixels are 4-wire.** Header
   `[opcode][0x00][cmd][0x00]` — opcode `0x02` = command+params on D0, `0x32`
   = pixels on four lines; byte order confirmed against IDF's
   `spi_lcd_prepare_cmd_buffer()` and the vendor's `(opcode<<24)|(cmd<<8)`.
   The same header sent on four lines is **ignored outright**. This maps
   natively to `mspi-io-mode = "MSPI_IO_MODE_QUAD_1_1_4"`.
2. **RASET is never sent in QSPI mode** (vendor guards it; the panel takes its
   rows from the write command plus pixel count).
3. **`RAMWR` (0x2C) restarts the window; `RAMWRC` (0x3C) continues it** —
   vendor picks by `y_start == 0`. Chopping a fill into several frames that
   each issue `RAMWR` repaints the same first pixels forever.

**The production frame is ONE hardware transaction:** header split across the
MSPI controller's 16-bit command and 16-bit address phases (`[opcode][0x00]` +
`[cmd][0x00]`, both 1-wire), payload as the data phase. Two
`mspi_transceive` calls glued by a software-GPIO CS hold **do not work**: when
CS wavers at the boundary the panel parses the payload *as* a header — the
symptom catalogue is "commands half-decode (sleeps, never wakes), pixels
arrive as edge-to-edge snow, every transfer returns 0". This was root cause 1
of the six-day dark-panel saga; the earlier reading "the address phase never
made the panel react" was symptom, not property.

**Root cause 2: mode 3 is a waveform, not a register pair.** Programming the
S3's `ck_idle_edge`/`ck_out_edge` pair does *not* put a mode-3 waveform on a
GPIO-matrix-routed SCLK pad — the clock arrives a half-edge out of step, and
every negative result of the bring-up was this one defect, at 1 MHz and
40 MHz, DMA and PIO. IDF's answer is the GPIO-matrix inverter; the fix is
`axs_mspi_clock_invert()` (one `func_out_sel_cfg[47].inv_sel = 1` write at
init for `MSPI_CPP_MODE_3`, pad number tied to the overlay's clock group by
comment). Zephyr's ESP32 pinctrl has no inversion concept — that is the hole
to fix upstream if this ever goes up.

Bus-side traps, all live hazards:

- **`chunk-size` ≤ 4092, never 4096:** GDMA `lldesc_t.length` is 12 bits, so
  4096 silently drops every chunk tail *while reporting success*.
- D1 needs both directions in the pinmux (`FSPIQ_IN` + out) — corroborated by
  two independent hardware-verified ports, and our overlay already does it.
- LVGL dirty-region smearing/shift → `CONFIG_LV_Z_AREA_X_ALIGNMENT_WIDTH=2`
  / `_Y_=2` (even column/row addresses; lever exists in our LVGL pin).
- Do not wire TE to a wait: the upstream co5300 MSPI path `k_sem_take(K_FOREVER)`
  on a never-posted TE deadlocks with no diagnostic.
- The `select SPI` vs `depends on SPI_EXTENDED_MODES` shape is a Kconfig
  dependency loop the moment the panel sits on an SPI bus — keep
  `AXS15231B` on `depends on SPI` for the SPI-bus case.
- A fill's timing floor is `2 457 600 bits ÷ (clock × lines)` — 2457.6 ms /
  614.4 ms at 1 MHz one-line/quad, 61/15 ms at 40 MHz. "Painted" without a
  rate is not a measurement; a build that "succeeded" in 10 ms had sent
  nothing.

## Colour: RGB565 byte order

The panel consumes pixels **big-endian** like any MIPI DDI part; the LVGL
flush passes VDB bytes through unchanged. Declare `PIXEL_FORMAT_RGB_565X`
("byte-swapped 565") in the driver capabilities — Zephyr's LVGL glue then maps
`LV_COLOR_FORMAT_RGB565_SWAPPED` and LVGL renders wire-order natively; no swap
pass. Symptom catalogue: white cores crisp, grey anti-aliased edges as
*coloured* speckle (a swapped grey is a saturated colour). It hid during
bring-up because every test fill was `0x0000`/`0xFFFF` — byte-order-invariant.
(`PIXEL_FORMAT_RGB_565X` did not exist in the old pin's LVGL; it does in the
current one — do not "restore" `RGB_565` on an LVGL bump without re-checking
the mapping.)

## Touch (I²C 0x3B)

Polling driver (`k_timer`, 20 ms), `i2c_write_read()` (repeated START — proven
fine; the vendor's split write+read is not needed), 8-byte reply to an 11-byte
request. Reply decoding: byte 2's top nibble is the event state (0x40 down /
0x80 move), bytes 6/7 a controller frame counter.

- **`drive-open-drain` on the `espressif,esp32-i2c` pinctrl groups is
  load-bearing.** Zephyr's `pinctrl_esp32.c` runs `gpio_ll_od_disable()`
  *unless* the group carries `drive-open-drain`; with push-pull pads the
  master drives high in every ninth bit, samples its own driver, and NACKs
  the entire world — bus scan zero ACKs at every address, speed, and
  transaction shape — **while every status register says green**. It is the
  one I2C failure that looks healthy from the master side, and it had poisoned
  every scan (and one wrong "dead hardware" verdict) until found.
- **A zero-ACK bus scan is evidence only after the pads' open-drain and input
  routing are shown, not assumed.**
- Bus at **100 kHz by decision**: the datasheet (§5.7.1) wants SCL-low ≥ 1300
  ns; 400 kHz symmetric gives ~1.25 µs and only works with asymmetric tuning.
- The touch host interface is a **separate I²C/SPI slave port inside the
  AXS15231B with its own firmware boot** (datasheet §5.7) — it can be absent
  even when the display half is perfect.
- Glitch frames (all-`ff` with a bogus 255-point count, or byte-shifted, ~1/s)
  are filtered by point-count sanity: the panel reports ≤ 2 points; >2 is
  never real data. (The ghost `BTN_TOUCH` stream under AMP is a separate,
  still-open filter item: `appcpu-amp-findings.md` §Panel facts.)
- Chosen wiring: `zephyr,touch = &axs15231b_touch` +
  `CONFIG_LV_Z_POINTER_FROM_CHOSEN_TOUCH`; coordinate rotation is LVGL's job —
  feed physical portrait points (`appcpu-amp-findings.md` §Panel facts).
- Console note that once faked a driver crash: opening the serial port with
  DTR asserted resets the ESP32-S3 (`rst:0x15 USB_UART_CHIP_RESET`) — every
  capture tool that toggles line states will reboot this board. Runbook
  §Console capture.

## Side issues (historical, all closed)

- `flash_esp32: Flash write error: 261` on `storage` — partition-table work
  done since (a12 carve fix); c02 re-qualified storage writes on the bench.
- BLE controller assert `hci_core.c:482` — gone with the current pin; BLE
  ships in the product build.
- `CONFIG_SYS_CLOCK_TICKS_PER_SEC=250000` and `CONFIG_ZMK_BLE=n` were
  bring-up temporaries; both removed in the production cleanup.

## Pin, patches and the branch

- Zephyr pin: upstream tag **`v4.5.0`** + the numbered patch set in
  `esp-port/patches/`, re-applied by `apply-zephyr-patches.sh` (that README is
  the per-patch authority — why, owner, how to retire). The quad-line-mode fix
  (`24cc93286`) is in 4.5.0, which is why patch 0001 was retired; its
  end-to-end proof is the measured 3.93× 1-wire→quad fill ratio.
- A mirror branch **`v4.5.0+coban-fixes`** (18 commits) exists on
  `RyanDam/zephyr`. The choose-one decision is open: pin `west.yml` at the
  branch **by SHA** and delete the patches, or keep the patch set — while both
  exist, the tree diff is mandatory, and nothing runs it automatically.
  Verify a patch set **by tree diff, not by its own `.verify` probes** (an
  added *empty* file passes content probes and is silently absent), and
  `git add -A` first — plain `git diff` omits every file a patch adds.
- **Patch 0003 (hal_espressif) is committed nowhere** — `west update` wipes it
  and the applier puts it back; a real branch needs a RyanDam fork +
  `west.yml` remote.
- A pin move is not finished when builds pass: it is finished when the fork's
  delta is listed **commit-by-commit against the branch it was cut from**
  (never against the nearest tag — a tag compare reported 409 commits where
  the real delta was 20) and every entry is carried, shown upstream, or
  deliberately dropped. `esp-port/patches/RETIRED` records the re-check
  results so nobody re-carries them.
- Espressif blobs are pinned to the hal_espressif revision: after any Zephyr
  or HAL pin move, `west blobs fetch hal_espressif` (or `setup-dev.sh`) before
  the BLE-carrying `c3`/`s3` fixtures will configure.
- Patch **0012** touches `pm/device.h` — every ZMK build includes it; first
  place to look if a pad build breaks in power-management code.

## Measurement rules (the expensive ones)

- Run the **positive control first** (`./flash.sh jc3248`): it moves the search
  from "is the hardware alive?" to "what differs between two firmwares".
- Experiments must **discriminate**: two hypotheses, two different answers.
  "Are the pads moving?" answered yes, twice, and advanced nothing.
- A probe must **self-check first** (pad readback, clock sampled from the pad) —
  a negative result from a broken probe is worse than none: it retires good
  hypotheses.
- Design probes **immune to the unknown variable** where possible
  (`0xFFFF`/`0x0000` fills are invariant to every intra-pixel permutation —
  and also, it turned out, to byte order: see §Colour).
- Choose commands whose effects stay distinguishable whatever GRAM holds:
  **inversion turns black frames white; `DISPLAY_OFF` makes "output off" and
  "all-black" the same black screen** and made one whole run unreadable.
- When an instrument owns the panel, hold everything else off the panel
  (ZMK's blanking hooks silently sent `SLPOUT`+`DISPON` into every run —
  exactly the pair that can blank it).
- **Read the reference implementation top to bottom before writing any probe
  against it** — three separate dead ends here were unstated rules from
  `panel_axs15231b_draw_bitmap()` (no RASET, RAMWR-restart, one CS assertion).

## Prior work to reference

### In this workspace

| Path | Why it matters |
| --- | --- |
| `ref/JC3248W535EN/src/esp_lcd_axs15231b.c` | positive control's driver: `tx_param`/`tx_color` framing, `panel_axs15231b_draw_bitmap()` (authoritative write path), `panel_axs15231b_reset()` = SWRESET + 120 ms |
| `ref/JC3248W535EN/src/esp_bsp.h` / `.c` | authoritative pin map, `BSP_I2C_CLK_SPEED_HZ`, the 40-line `lcd_init_cmds` table (byte-identical to ours) |
| `ref/JC3248W535EN/src/esp_lcd_axs15231b.h:144` | `AXS15231B_PANEL_IO_QSPI_CONFIG`: mode 3, 40 MHz, `lcd_cmd_bits=32`, `quad_mode`, queue depth 10 |
| `~/.platformio/.../esp_lcd/src/esp_lcd_panel_io_spi.c` | how IDF puts a 32-bit header on one line and colour on four (`SPI_TRANS_CS_KEEP_ACTIVE`, `SPI_TRANS_MODE_QIO` on color only) |
| `app/module/drivers/display/axs15231b.c` | our production driver (frame, inverter, GDMA split, rotation frame in PSRAM) |
| `docs/AXS15231_Datasheet_V0.4_20221108-.1.pdf` (workspace) | 181 pp.; §4.2.2 command reference, §5.3.2.2 read sequence, §5.7 touch interface |

### Upstream Zephyr register (checked 2026-11-18)

| Thread | State | What it gives |
| --- | --- | --- |
| [`#102333`](https://github.com/zephyrproject-rtos/zephyr/issues/102333) *QSPI LCD with ESP32* | open, active | the live thread for this problem class: DT template, the 4092 trap, LVGL alignment answer, pinctrl confirmation |
| [`#117188`](https://github.com/zephyrproject-rtos/zephyr/pull/117188) + [`#121107`](https://github.com/zephyrproject-rtos/zephyr/pull/121107) + [`hal_espressif#670`](https://github.com/zephyrproject-rtos/hal_espressif/pull/670) | open, unmerged | the ESP32 MSPI backend — the whole stack is carried as patch 0002/0003 |
| [`#117765`](https://github.com/zephyrproject-rtos/zephyr/pull/117765) co5300 MSPI | **merged, v4.5.0** | the accepted device-side layering for a DCS-ish panel on a 4-line bus (and the TE-deadlock pattern to not copy) |
| [`#115966`](https://github.com/zephyrproject-rtos/zephyr/pull/115966) axs15231b upstream | closed, not merged | same controller as plain `mipi_dbi` — no QSPI header, so no solution; useful for the init table and `MADCTL BGR` handling; note their binding name `axstechnology,axs15231b` vs ours |
| `24cc93286` quad line-mode fix | in v4.5.0 + main | was our patch 0001 |
| [`#110412`](https://github.com/zephyrproject-rtos/zephyr/issues/110412), [`#107529`](https://github.com/zephyrproject-rtos/zephyr/pull/107529), [`#94140`](https://github.com/zephyrproject-rtos/zephyr/pull/94140), [`#119918`](https://github.com/zephyrproject-rtos/zephyr/issues/119918) | closed / prior art | QSPI transport design discussion, earlier MSPI attempts, and the size of the `SPI_HALF_DUPLEX`/`SPI_HOLD_ON_CS` hole across drivers |

### Outside Zephyr

`EerieLeap/rt_gauge` (full ESP32-S3 QSPI AMOLED port, incl. the
invalidate-cb fix for smeared frames), `canpool/pony_zephyr` (RGB565 port of
the above, screenshots), `AmbiqMicro/ambiqzephyr` co5300, ESPHome
`qspi_dbi` (same controller family, 40 MHz),
`waveshareteam/ESP32-S3-Touch-AMOLED-2.16#10` (vendor-BSP-vs-generic-driver
mismatch pattern), and a Stack Overflow thread on AXS15231B QSPI on S3
(403 to fetch; open in a browser).
