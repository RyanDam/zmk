# Coban Tab 1a — bench runbook (c02 qualification + h01 dev harness)

Everything on this page is **bench work** — the parts a code-side agent cannot
verify. Each section ends with the record to write into
[`test-results/`](test-results/format.md) (naming/format per `format.md`).
Board: Tab 1a proto #1 (`compat-matrix.md`). Findings history:
[`axs15231b-bringup-findings.md`](axs15231b-bringup-findings.md).

## Console capture — read this first (DTR trap)

The USB-Serial/JTAG port **resets the S3 whenever the port is reopened with
DTR asserted** (`rst:0x15 USB_UART_CHIP_RESET`). A capture script that
reopens the port periodically looks *exactly* like the c02 "board halts"
symptom (findings §19 lesson, `:1158-1163`, `:1208-1210`).

Rules:

1. Open the port **once** per boot, in one long-lived process:
   `cat "$(ls /dev/cu.usbmodem* | head -1)" > run.log &` (port name is NOT
   stable across replugs — list, don't hardcode; findings `:630-631`).
2. Never re-`open()` the port after the flash step; `./flash.sh tab1a`
   hard-resets the board itself, then start the capture exactly once.
3. `west monitor -d build/cobantab1a --no-reset` is the sanctioned long-lived
   alternative (no auto reset on open).
4. A picture surviving a reflash means the new firmware didn't touch the
   panel (bringup README reset rule).

## c02 — storage + BLE qualification sequence

Pre-flight (code-side, one-time): `CONFIG_ESPTOOLPY_FLASHSIZE_16MB` is now in
the board defconfig, and `CONFIG_ZMK_TAB1A_DEBUG` forces `CONFIG_SETTINGS` on
independently of BLE (`app/src/tab1a/tab1a_debug.c`).

**Step A — storage-only repro (no BLE, no blobs).**

```sh
sh zmk/esp-port/build_cobantab1a.sh -C zmk/esp-port/bringup/c02-storage-only.conf
./flash.sh tab1a
# capture once; within ~5 s expect the `c02dbg:` block:
#   geometry line (ESPTOOLPY_FLASHSIZE / FLASH_SIZE)
#   storage area offset=0xfb0000 size=196608 (compare partitions_0x0_default_16M.dtsi:49-53)
#   settings_save_one -> <code>    (261/-5 path is the repro)
```

If `settings_save_one -> 0` and the round-trip prints OK, the storage bug is
**already fixed** by the 4.5 pin move or the flash-size defconfig fix — mark
acceptance box 2 accordingly and note which config flipped it.

**Step B — full repro with BLE.**

```sh
west blobs fetch hal_espressif   # BLE needs libble_app.a (findings §11, :634-639)
sh zmk/esp-port/build_cobantab1a.sh -C zmk/esp-port/bringup/c02-ble-repro.conf
./flash.sh tab1a
# capture from cold boot (start capture BEFORE power-cycling, or re-capture after
# a USB unplug — remember the panel reset rule)
```

What to capture into `test-results/10-s3-001-tab1a-ble-storage.md`:

- The `c02dbg:` block (storage verdict on the current tree).
- Assert/timeout evidence: search for `Controller unresponsive` /
  `command opcode … timeout` / `BT_ASSERT` — the failure now surfaces at
  `subsys/bluetooth/host/hci_core.c:651/:663` (the recorded `:482` was the
  v4.4.1 line). Note the opcode (expect `0x0c09` HCI_Read_BD_ADDR first).
- Time from boot to halt (the docs disagree: "~13.5 s" vs the 10 s
  `HCI_CMD_TIMEOUT` — re-measure).

**Step C — coexistence run (after A/B pass).** Pair as BLE HID from a host,
type with display + touch live: no assert, no storage errors, no visible
frame stutter → record PASS/PARTIAL with log.

**Step D — RAM / FPS / current records.**

- RAM: build-linker table is printed per build (`Memory region` in the build
  log); PSRAM total from the `esp_psram` boot log; runtime heap: open the
  console and `reboot`… (no runtime reporting exists yet — if needed, enable
  `CONFIG_THREAD_ANALYZER` + `CONFIG_HEAP_STATS`/shell in the repro conf and
  record the method, it becomes the standard).
- FPS: eyeball/stopwatch against the clock screen timer (1 s tick) or add a
  temporary `lv_timer` counter — record method + number per state.
- Current (bench PSU, annotate state per `format.md:54-65`):
  boot idle (display on, BLE idle), typing (BLE active), backlight 0 %/50 %/
  100 % (IO1 PWM proxy for "display power" states — the panel itself has
  no off state in rev A; record what "display off" means for you), touch
  pressed vs idle. → `test-results/11-s3-001-tab1a-ram-current.md`

**Step E — idle-screen policy decision.** Candidates (c02 item §): keep
always-on (status quo), touch-timeout blank, fixed schedule. tab1a rev A has
no key events, so `ZMK_DISPLAY_BLANK_ON_IDLE` can't key off activity. Record
the decision as a comment block in
`zmk-config/boards/shields/cobantab1a/cobantab1a.conf` (c02 acceptance 6).

## h01 — dev harness probe checklist

Build (blob-free is fine — BLE stays off in the base config):

```sh
sh zmk/esp-port/build_cobantab1a.sh \
  -O zmk/esp-port/bringup/tab1a-devkit.overlay \
  -C zmk/esp-port/bringup/tab1a-devkit.conf
./flash.sh tab1a
```

Capture once. ~5 s after boot the harness runs all probes; expected serial
output and wiring:

| Probe | Expected log | Wiring |
|---|---|---|
| WS2812 chase | `WS2812 chase on IO46 (8 px)` then silent | bar DIN→IO46 (P2), **SCLK→IO38** (harness-only, spare TE pin), 5V **from the bar's own supply or USB** + common GND |
| Keys | `harness: key pos N pressed/released` per press | 4 switches+diodes row→col to GND: rows IO7/IO14, cols IO15/IO16 |
| I2S tone | `playing i2s0 tone` → `i2s tone done` | speaker on P5 pads; amp already on SOUND nets (IO2/42/41) |
| VBAT | `VBAT raw <n>` | VBAT pad powered (battery or bench ≤4.2 V); **also** meter the divider: record meter volts + raw → compute ratio → write into `tab1a-hardware-map.md` |
| DS1302 | *(no probe yet — h02)* | pre-wire breakout SCLK=IO17, IO=IO18, CE=**IO6 (R1, unconfirmed)** if desired |

Failures to log verbatim: `led strip update failed` (check 5V common),
`i2s write failed` (GDMA conflict would show at configure), `adc read
failed` (IO5 conflict should be gone since the phantom move — if it returns,
something else claims IO5).

**Trap (already paid for once, 2026-11-21):** `i2s_trigger(START) -> -EIO`
right after configure is *not* hardware — `i2s_esp32` pops the first block
from its write queue at START, so on ESP32 you must `i2s_write()` the first
block(s) **before** START (the harness primes 2 blocks). Worth remembering
for h03's real driver. Likewise `mspi_esp32: Packet 0 failed: -12` means
the internal-RAM bounce heap is exhausted (see the shield conf note), not a
bus fault.

Software-verified on the bare board 2026-11-21 (no wiring): chase ran 55 s
error-free, tone completed all 8 blocks after the prime fix, ADC converted
(floating raw ~185, `uncompensated` warning is benign), matrix produced
zero ghost events. The four rows above need the wiring to close.

Record: `test-results/12-s3-001-tab1a-devkit-probes.md`, one observation per
row above, then tick h01's bench boxes. Board-designer sign-off for the P3
third signal closes h01 acceptance 3 (independent of the probes).

## a14 — Studio RPC (P1 bench path — superseded by the merged build)

> **2026-11-26:** the default `tab1a` build now carries the wired OTG
> composite (b06 merged): the RPC transport is the **"ZMK Studio RPC"
> CDC** on USB-C (`zmk,studio-rpc-uart = &studio_cdc_uart`) and P1 UART0
> is the **console/shell**. This section's P1-as-RPC wiring applies to
> pre-merge images (or a `-C` fragment re-choosing `&uart0`); the wire
> framing, harness and §walks are unchanged — only the port moved. The
> live bench walk is the **b06** section below.

The pre-merge product config chose UART0 as the RPC transport
(`zmk,studio-rpc-uart = &uart0`), so a stock build answered RPC on the P1
header. Console/shell stayed on USB-Serial/JTAG: keep the console
capture running (mind the DTR trap above) while the harness talks, the
firmware logs (`LOG_MODULE zmk_studio`) the request/response trail.

Wiring (3.3 V logic adapter only):

| Tab 1a P1 header | USB-TTL adapter |
|---|---|
| IO43 (UART0 TX) | RX |
| IO44 (UART0 RX) | TX |
| GND | GND |

115200 8N1. TX/RX are from the adapter's point of view (cross the pair).
Boot log confirms binding: `UART RPC transport: using device UART_0` +
`RPC transport selected: uart (endpoint transport=…)`. BLE stays up for
HID but the RPC ignores the endpoint while
`CONFIG_ZMK_STUDIO_RPC_TRANSPORT_UART_PREFERRED=y` (drop the flag when
b06 gives the OTG port a CDC-ACM endpoint).

Harness (see `../app/scripts/studio-harness/README.md` for install):

```sh
cd zmk/app/scripts/studio-harness && npm install && npm run framing-test
node src/cli.js --port /dev/cu.usbserial-XXXX info        # transport proof
node src/cli.js --port ... selftest 2>&1 | tee ../../esp-port/test-results/a14-$(date +%F)-selftest.md
```

`selftest` walks: device info → lock → screen list/navigate (+
`screen_changed`) → `set_time` shows synced → theme live set/restore (+
event) → stats config + data frame → pomo config/start/cancel (+ state
event) → assets list/activate → **a15 upload trio**: 64 KiB upload →
list/generation-bump → activate live, corrupt-stream upload refused
(`committed=false`, live art survives), delete → manifest rewrite →
built-in fallback reasserts → keymap rebind round-trip (stock keymap
RPC, a13 positions) → macro rename round-trip. Steps that need an
on-glass look print an `owner check` line — record what the panel did
next to each, per `format.md`.

Expected failure modes: no response at all → TX/RX crossed wrong or
adapter is 5 V; `Failed to select a transport` → chosen node missing
(rebuild pristine); MetaError `UNLOCK_REQUIRED` → run `lock` first.

## b06 — Studio RPC + HID over the USB-C OTG port (no fuse) — **merged into the default build 2026-11-26**

`./build.sh tab1a` + `./flash.sh tab1a` now put the
**HID-keyboard + CDC-ACM composite** on the USB-C port (GPIO19/20 → the
DWC2 OTG controller) in every image — the separate `tab1a-usb` variant
and its `cobantab1a-usb.{conf,overlay}` fragments are gone (merged into
`cobantab1a.{conf,overlay}`; see b06 Status 2026-11-26). One cable carries
wired typing *and* Studio RPC — the harness talks to the "ZMK Studio RPC"
CDC serial device. Plan of record:
[`docs/b06-tab1a-cdc-acm-usb-plan.md`](../../docs/b06-tab1a-cdc-acm-usb-plan.md)
rev 2; the eFuse question behind it:
[`docs/b06-efuse-usb-phy-sel-report.md`](../../docs/b06-efuse-usb-phy-sel-report.md).

**No eFuse is involved.** At reset GPIO19/20 still belong to
USB-Serial/JTAG (ROM download + `./flash.sh tab1a` keep working, even to
recover a wedged USB build — that is the whole reversibility story); the
device-stack init hands the pads to OTG (`usb_wrap` `OTG_CONF.pad_enable`),
and **any reset reverts them**. Never `espefuse burn_efuse` anything.
Exception at boot: flashing while the running app already holds the CDC
open needs **BOOT+RST** once (ROM instead of app on the pads).

Port map (single build — this table is now the whole truth):

| Port/pins | boot / ROM | running app |
|---|---|---|
| USB-C (19/20) | Serial/JTAG (ROM loader, `./flash.sh tab1a`) | HID keyboard + **CDC-ACM ("ZMK Studio RPC")** |
| P1 UART0 (43/44) | — | **console + shell** @ 115200 (+ ROM messages) |

Walk (all reversible — a power-cycle hands the pads back to the ROM
loader; `./flash.sh tab1a` re-flashes over it):

1. `espefuse.py --chip esp32s3 -p <usb-serial-port> summary` **read-only** →
   `test-results/` (date code + `USB_PHY_SEL=0` baseline; expect the
   `DIS_USB_OTG_DOWNLOAD_MODE` state documented in the fuse report §5).
2. Flash: `./flash.sh tab1a` (Serial/JTAG path — attach happens at reset,
   before the app grabs the pads; BOOT+RST if a running CDC app holds them).
3. Boot log on the **P1 UART0** console: `RPC transport selected: uart`
   at boot — `UART_PREFERRED=y` pins the (now CDC-backed) uart transport
   endpoint-independently. The endpoint-keyed variant (BLE → `gatt`,
   USB → `uart`, pin dropped) is the unproven path behind bug #3 — flip
   the pin in the conf as the first probe if the harness gets no reply
   (`docs/wave2-implementation-report.md` §3.2/§7).
4. Enumerate: `system_profiler SPUSBDataType` → one composite with a
   keyboard and a CDC-ACM interface (macOS names it by ZMK's descriptors).
5. `node src/cli.js --port /dev/cu.usbmodemXXXX selftest` — the entire a14
   acceptance walk now rides the OTG cable; transcript →
   `test-results/a14-b06-<date>-selftest.md`. Then the b06 extras: type
   while BLE is also paired (plug switches the HID endpoint, unplug falls
   back — `zmk endpoint` output), `stats push --demo --hz 50 --for 60`
   during typing (no key drops), host sleep→wake (CDC RX must re-arm — that
   is carried patch `d566a7f1b8` + the `uart_rpc_listener` in
   `uart_rpc_transport.c` doing their job).
6. **Reversibility proofs, log them:** host-sleep/resume and crash-loop
   recovery must both restore with a bare power-cycle; finally power-cycle →
   Serial/JTAG console + `./flash.sh tab1a` work with zero intervention.
7. Record per `format.md`; tick the compat-matrix tab1a USB_PHY_SEL column
   ("19/20 → OTG at runtime on tab1a; reverts at reset; eFuse
   untouched").

Expected failure modes: OTG port dead while the P1 console shows the app
running → the `usb_wrap` pad hand-off isn't reaching hardware (Phase-1
fallback: `esp-port/patches/0007-*`, then rebuild); enumerates but no RPC
→ endpoint didn't switch to USB (`zmk endpoint select usb` to isolate);
CDC port appears then vanishes on suspend → §5 walk item 5.

## Studio RPC on the AMP pair (2026-12-07)

Same USB topology as §b06 (composite on GPIO19/20 → DWC2, pads revert at
any reset), but it's the AMP host talking: `./build.sh tab1a-amp-usb` +
`./flash.sh tab1a-amp-usb` flash the shadow pair with the host's device
stack on (`bringup/tab1a-amp-usbon.conf`). What changes vs every other AMP
shape: **no console after boot** (the composite owns the port — early logs
still stream on the USJ node until hand-off), BLE off, and the verdicts are
visual: connect Studio (studio.zmk.dev, Chrome) to the "ZMK Studio RPC" CDC
(`/dev/cu.usbmodem…`) and every layer/pomodoro/stats edit must show up on
the glass **live** — that mirror is core 1 reading the UI bus, which is the
thing under test. Taps still act back up the bus, and each edit is a real
NVS write on core 0 while core 1 XIPs — the flash barrier's studio session.

Back to the instrumented pair afterwards: hold BOOT, tap RST (download mode
`303A:1001`, §Flashing a tab1a whose app already owns the USB-C port),
`./flash.sh tab1a-amp`, then `settings get` the changed keys — the settings
survived in NVS even though no console was listening. Budget, the two Kconfig
traps (BT `select`-back, battery `imply`) and the runtime proof:
`appcpu-amp-findings.md` §"Studio RPC on the AMP rig".

## USB-TTL bench dongles (P1 console + remote BOOT/EN)

The section below leans on a USB-TTL dongle for remote BOOT/EN and the P1 UART0
console. As of 2026-12-03 **neither dongle in the repo carries P1 data** — both
drive EN/IO0 correctly, so mode-walking works, but the console is dark until the
discriminator below runs. Flashing does not depend on this (native-USB loader,
section below).

| Dongle | Enumeration on the Mac | Verdict |
|---|---|---|
| CP2102 — "the clip" of the procedure below (first night wave2, 2026-11-26; re-measured 2026-12-02) | `/dev/cu.usbserial-*` | Control lines live; UART0 data pair silent in all four `probe` polarity combos (2026-12-02). **Suspect-dead since its first night**: enumerated once, failed a TX↔RX loopback at the dongle itself, missed the ROM banner with confirmed wiring, then dropped off the bus — `docs/wave2-implementation-report.md` §3.3. |
| CH343 module (added 2026-12-03) | `1A86:55D3` "USB Single Serial" on WCH's CH343 driver package (the CH341SER one does not bind); node `/dev/cu.usbmodem<SER>` (`…5AA90338141`) — stable across replugs, unlike the tab's USJ node | Control lines live (resets + download-mode entry repeatedly observed via enumeration); data pair **silent in both directions** (measurements below). Loopback never run — pending discriminator. |

Wiring (both dongles; data and strap lines are 3V3 — never wire P1's `+5VIN`,
wave2 §3.3):

| Tab 1a P1 | Dongle |
|---|---|
| `RXD2` (IO44, UART0 RX) | TX |
| `TXD2` (IO43, UART0 TX) | RX |
| GND | GND |
| IO0 — BOOT-button pad, the one that does not beep through to GND | DTR |
| EN — RST-button pad, the one that does not beep through to GND | RTS |

Asserted = low. 115200 8N1, RX/TX named from the dongle's side (`tab1a-hardware-map.md:49`).

**Measured 2026-12-03 (CH343, board running the OTG app):**

- **EN (RTS) and IO0 (DTR) live.** An RTS pulse drops the app node `CB3A:CB1A`
  and brings it back ~1.2 s later; holding DTR and pulsing EN raises
  `303A:1001` (download mode). Download entry even latched at esptool-ish
  ~150 ms edges — more permissive than the clip, which only latched with the
  ≥200 ms sequence of the procedure below.
- **Data pair dead both ways.** Board→host: zero bytes in every capture window
  that demonstrably contains a chip reset (enumeration proves resets occurred;
  the ROM's IO43 output runs regardless of firmware and eFuses). Host→board: a
  blind `kernel reboot cold` did nothing — a valid probe (`CONFIG_KERNEL_SHELL=y`
  in the tab1a builds; `tab1a-hardware-map.md:49` records that same command
  rebooting the tab over P1 on 2026-11-28). esptool `--before no-reset` got
  nothing even with the chip confirmed sitting in the UART0 ROM loader.
- Ruled out: firmware console routing (uart0 is chosen console/shell/log;
  `UART0_TX_GPIO43`/`UART0_RX_GPIO44` pinctrl; and ROM output precedes any
  firmware) and the eFuse state (`USB_PHY_SEL` only arbitrates GPIO19/20 — the
  loader appearing on USJ is that arbitration working).

**The open-assert trap (WCH driver, macOS).** Every `open()` of the dongle port
physically asserts DTR+RTS — the chip is held in reset with IO0 low; when the
lines release, IO0's weak pull-up races EN and the chip lands in the app or the
loader like a coin toss (both observed, same session, same wiring). Therefore:

1. The chip's mode is unknown until read from enumeration: `CB3A:CB1A` = app,
   `303A:1001` = loader, neither = held in reset.
2. Never open the dongle port mid-USJ-flash: measured — a capture `open()`
   yanked the chip out of download mode before esptool could claim the
   `303A:1001` node.
3. esptool's `default_reset` through either dongle is not a reliable entry
   path on this board (the clip never latched; the CH343 coin-toss is not a
   procedure). Ryan's ≥200 ms sequence below, or the Service-layer `&espboot`,
   remain the ways in.

Minimal bench instrument (pyserial; `esp-console.py` does its own DTR discipline
and fights this hardware):

```python
ser = serial.Serial(DONGLE, 115200, timeout=0.2)
ser.dtr = False; ser.rts = False              # undo the open-assert first
ser.rts = True;  time.sleep(0.2); ser.rts = False   # EN pulse -> ROM banner window
time.sleep(1.5); print(ser.read(4096))        # expect `ESP-ROM:esp32s3-…`; 0 bytes = data pair still dead
```

**Status + pending discriminator (run in order, before any console session).**
Two for two: dongles fail with only the data pair dead while all four
strap/ground signals pass. The board is exonerated up to P1
(`tab1a-hardware-map.md:49` — meter continuity GPIO43→P1-TXD, pad drive proven,
RX direction verified end-to-end on 2026-11-28). The never-measured segment:
the two data jumpers and their crimps, P1-pin to dongle-pin — the same suspect
the 2026-11-28 note named.

1. **Dongle loopback** (the wave2 §3.3 rule — skipped when the CH343 arrived,
   which is why today's result is still ambiguous): jumper TX↔RX on the dongle's
   own header, send bytes, expect the echo. No echo → retire the dongle.
2. **End-to-end continuity of both data jumpers, off-board** (dongle pin ↔ P1
   pin, wiggling the crimps while measuring).
3. Re-run the instrument above: `ESP-ROM:` within ~2 s of the EN pulse closes it.

**Meanwhile:** flash via `303A:1001` per the section below (BOOT+RST or keymap
`&espboot` entry — unaffected by the dead data pair); keep the CH343 plugged in
for remote EN/IO0 only; never burn `USB_PHY_SEL` (b06 — its unburned state *is*
the only working flash path while the console is dark).

## Flashing a tab1a whose app already owns the USB-C port

The app's USB stack has to be gone before the ROM can answer — enter
download mode first. This is fully remote on the P1 USB-TTL dongle
(**DTR→BOOT/IO0, RTS→EN/RST**, asserted = low); the board buttons are
just the fallback.

Working procedure (dongle, Ryan's sequence — measured 2026-12-02, enters
first try; the ≤100 ms edge sequences esptool's `default_reset` replays
never latched through this clip in dozens of tries):

1. **BOOT first, then EN; release in the same order, ≥200 ms per step:**
   assert DTR (BOOT low) → 0.2 s → assert RTS (EN low) → 0.2 s → release
   RTS → 0.2 s → release DTR. (By hand: hold BOOT, hold RST, release
   RST, release BOOT — same delays.)
2. The ROM loader shows up as `303A:1001 "USB JTAG/serial debug unit"` on a
   fresh `/dev/cu.usbmodemXXXX` (not the app's `...C49E7E3B87A42` node). It
   sits there until flashed or reset, so flashing is unhurried.
3. `./flash.sh tab1a --port /dev/cu.usbmodemXXXX --no-reset` (or esptool
   `--after no-reset`) — 1.44 MB in ~9 s at 921600; ends with `Hash of
   data verified`.
4. **Tap EN yourself (RTS pulse, BOOT released).** The tab does not reboot
   itself from the loader over this dongle — esptool's own "hard reset via
   RTS" pulse was measured doing nothing through it, and without a clean
   BOOT-high reset the chip just waits in the loader forever.

Data-pair status: superseded — see §USB-TTL bench dongles for the two-dongle
tally and the pending discriminator tests; meanwhile read state from USB
enumeration (`303A:1001` loader vs `CB3A:CB1A` app). `esp-console.py boot`
fights this procedure (its own DTR discipline and hold timing) — drive DTR/RTS
directly instead. When the app is up, prefer `tools/wire-probe.mjs` (harness
folder) over trusting "handler is dead".

## Reboot into download mode from the keymap (Service layer)

Images built with the `Service` layer (zmk-config `cobantab1a.keymap`,
layer 4) do not need the BOOT button at all while the app runs: tap
**pip 5**, then the bottom-right grid cell. The behavior
(`&espboot` = `RST_ESP_DOWNLOAD` on `zmk,behavior-reset`,
`app/src/behaviors/behavior_reset.c`) runs a **two-stage entry**, and
both stages exist because of what was measured on this board:

- Setting `RTC_CNTL_OPTION1_REG.FORCE_DOWNLOAD_BOOT` (RTC domain,
  survives resets) and soft-resetting (`esp_restart()` = Zephyr
  `sys_reboot()`): the ROM *does* enter download mode, but the D+/D−
  pads are still claimed by the app's OTG PHY, so the loader's CDC is
  electrically invisible — screen frozen, nothing on USB (matches
  esptool issue #844).
- The force bit plus a *hard* reset (watchdog or EN button): the pads
  park back at Serial/JTAG, but the ROM **ignores** the force bit when
  the reset was hard — the app just boots (measured: the chip walked
  back into the app after each of three armed hard resets).

So stage A sets a token in `RTC_CNTL_STORE0_REG` and bites the timer
watchdog (`&wdt0`, `WDT_FLAG_RESET_SOC`) — a hard reset that parks the
pads and ignores the token's meaning. On the next boot, an init hook
running **before any driver binds** sees the token, arms
`FORCE_DOWNLOAD_BOOT` while the pads are still fresh, and soft-resets:
the ROM then starts download mode with the pads free, and
`303A:1001 "USB JTAG/serial debug unit"` appears on a fresh
`/dev/cu.usbmodemXXXX` with no hands on the board (~0.5 s after the
tap, screen goes dark). If that soft reset also ignored the bit, the
hook clears token+bit and the app boots normally — a misbehaving ROM
can never boot-loop the device. The same hook also self-heals a stale
token from any failed attempt.

The loader sits there indefinitely (until power is cycled — this board has
no battery, so a USB replug power-cycles the chip back to the app). The
app's own USB-CDC deliberately ignores DTR/RTS, so esptool can *never*
pull a running app into download mode — from the app, the keymap trigger
(or the BOOT button) is the only way in. That is what makes the trigger
the production path for `./flash.sh tab1a`.

The two entries enumerate as **different USB devices** — plan scripts for
both: keymap/FORCE-bit entry = `303A:0009 "ESP32-S3"` (ROM USB-OTG
download peripheral, fresh `usbmodem` node), BOOT+RST strap entry =
`303A:1001 "USB JTAG/serial debug unit"`. (Both flash identically with
esptool; watching for only one ID produced a long chase of "vanishing"
loaders during bring-up.)

**Leaving the loader (bench-proven recipe):** on this unit esptool's
"hard reset via RTS" over the built-in USB never resets the chip at
all — measured: flashed, force bit verified cleared via `dump-mem`,
chip still sitting in the loader. `--after watchdog-reset` (a
register-driven ROM-internal chip reset) *does* land: app back on
USB 2.2 s later. If the force bit is still armed it would just re-enter
the loader, so clear it first — esptool ≥5's `hard-reset` pass does
the (working) register write even though its own reset is inert
(`targets/esp32s3.py`, workaround for espressif/arduino-esp32#6762):

```sh
esptool --chip esp32s3 --port X --before no-reset --after hard-reset    chip_id  # clears FORCE_DOWNLOAD_BOOT
esptool --chip esp32s3 --port X --before no-reset --after watchdog-reset chip_id  # real reset -> app
```

Bench verification (✅ **passed 2026-12-03**, continuous run): keymap taps
→ device drops off USB → download node appears (same second) → `write-flash`
first sighting `Hash of data verified` → force-bit clear + `--after
watchdog-reset` → app re-enumerates, screen back — zero button presses,
whole loop scripted (`final_test3.py`). Repeated self-heal runs (loader
abandoned → app returns by itself on next power event) confirmed the
no-boot-loop property.
Bench note: when the tab hard-resets while macOS has its CDC mounted, the
host port can wedge (`Device not configured`, stale device name in ioreg,
opening the node hangs) — recovery is replugging the tab, but note a
replug power-cycles the chip, so flash the loader **before** touching the
cable, and flash on first node sighting: attach-flicker grace loops just
lose the window. BOOT+RST stays the fallback entry whenever the app is
stuck.

## a15 — bulk asset upload (chunked + CRC)

Prereq: a14 §walk green; `assets.bin` (v2, gen 1 — `build.sh tab1a`
regenerates `firmware/assets.bin`) flashed at `0xda8000`. The 60 s/1 MB
acceptance bar runs on the **b06 CDC path** (UART0@115200 is ~90 s of
pure wire time for 1 MB — that leg records a baseline instead):

**A. CDC acceptance (merged `tab1a` build, OTG cable, `/dev/cu.usbmodemXXXX`):**

1. `node src/cli.js --port ... lock` then a 1 MB upload:
   `node src/cli.js --port ... assets upload ~/Downloads/1mb.gif --fps 12`
   — expect progress ticks (device sends `upload_progress` every 32 KiB),
   `end: committed=true`, a KB/s line; **wall-clock < 60 s**. Record it.
2. `assets list` shows the new entry, `generation` advanced, `free`
   shrank by ≈ the file size; `assets activate <name>` → the background
   swaps on glass within ~200 ms (this is the store-reprobe + epoch
   guard path working live).
3. Display responsiveness during transfer: watch the console clock page
   (or `stats push --demo` while uploading) — frames keep ticking; the
   writer runs on a preempt-low workqueue, never the display queue.
4. Bit-flip: `assets upload ~/Downloads/1mb.gif --corrupt` →
   `committed=false error="crc mismatch"`, list unchanged, live art
   unaffected on glass (commit-last: the manifest was never rewritten).
5. Power-loss drill: start an upload, yank power mid-stream → reboot →
   boots with the previous generation intact (built-ins + earlier
   uploads play; the partial blob is orphaned, harmless until GC).
6. Resume drill: start an upload, Ctrl-C the CLI → `assets status`
   shows `{active, name, accepted}` → `assets upload <same file>
   --resume` continues at `accepted` and commits. (Cross-reboot resume
   is explicitly v2 — after a reboot, just re-upload.)
7. Delete + GC: `assets delete <name>` → gone from list, built-in art
   (if the name shadowed one) reasserts; fill the partition with a few
   replace-uploads, then `assets gc` → `gc_running` progress
   notification, `free` recovers, all assets still play (per-blob CRCs
   re-verified during relocation — a failed copy abandons before commit).

**B. UART baseline (stock `tab1a` build, P1 header):**

Repeat 1 once at 115200 and once with `--baud 921600` (uart0 handles
it; this is a spot-check, not a product default). Record both KB/s
figures next to the CDC number in `test-results/a15-<date>.md` — this
is the "before/after throughput vs pad10a 25 B HID chunks" evidence.
At 115200 expect ~10 KB/s (vs pad10a's ~0.5 KB/s effective).

Console noise during 1 MB: the `zmk_studio` log lines are per-request —
quiet it (`logs disable zmk_studio`) if the UART console capture can't
keep up; it never affects the transfer itself.
