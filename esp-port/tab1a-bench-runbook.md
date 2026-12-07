# Coban Tab 1a — bench runbook

Everything on this page is **bench work** — the parts a code-side agent cannot
verify. Each procedure ends with the record to write into
[`test-results/`](test-results/format.md) (naming/format per `format.md`).
Board: Tab 1a proto #1 (`compat-matrix.md`). Display/AMP facts:
`axs15231b-bringup-findings.md`, `appcpu-amp-findings.md`.

## Console capture — read this first (DTR trap)

The USB-Serial/JTAG port **resets the S3 whenever the port is reopened with
DTR asserted** (`rst:0x15 USB_UART_CHIP_RESET`). A capture script that reopens
the port periodically looks *exactly* like a firmware crash every N seconds
(`axs15231b-bringup-findings.md` §Touch, `appcpu-amp-findings.md`
§Instruments).

Rules:

1. Open the port **once** per boot, in one long-lived process:
   `cat "$(ls /dev/cu.usbmodem* | head -1)" > run.log &` (port name is NOT
   stable across replugs — list, don't hardcode).
2. Never re-`open()` the port after the flash step; `./flash.sh tab1a`
   hard-resets the board itself, then start the capture exactly once.
3. `west monitor -d build/cobantab1a --no-reset` is the sanctioned long-lived
   alternative (no auto reset on open).
4. A picture surviving a reflash means the new firmware didn't touch the
   panel (the panel keeps GRAM across resets — only a power cycle clears it).

## c02 — storage + BLE qualification (closed; procedure superseded)

Result: the storage `ESP_ERR_NOT_FOUND` repro was fixed by the 4.5 pin + the
flash-size/partition work, and the BLE controller assert is gone with the
current pin — coexistence (BLE HID typing with display + touch live) passes.
Bench evidence and the archived repro builds: `backlogs/done/c02-*.md`,
`bringup/archive/c02-*.conf`. Still open on this board: the power/RAM budget
table — owned by `backlogs/p01-tab1a-power-battery.md`, and `test-results/`
is where its records go.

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

**Trap (already paid for once):** `i2s_trigger(START) -> -EIO` right after
configure is *not* hardware — `i2s_esp32` pops the first block from its write
queue at START, so on ESP32 you must `i2s_write()` the first block(s) **before**
START (the harness primes 2 blocks). Worth remembering for h03's real driver.
Likewise `mspi_esp32: Packet 0 failed: -12` means the internal-RAM bounce heap
is exhausted (see the shield conf note), not a bus fault.

Bare-board software pass (no wiring): chase error-free, tone completes after
the prime fix, ADC converts (floating raw ~185, `uncompensated` warning is
benign), matrix shows zero ghost events. The four rows above need the wiring
to close. Record: `test-results/12-s3-001-tab1a-devkit-probes.md`, one
observation per row.

## Studio RPC — the walk (`selftest`) and what moved

**Port history, one paragraph:** pre-merge images answered RPC on P1 UART0
(`zmk,studio-rpc-uart = &uart0`, wiring: IO43→adapter RX, IO44→adapter TX,
GND, 115200 8N1, 3V3 logic only). That applies only to pre-merge images or a
`-C` fragment re-choosing `&uart0`. The default build since b06 carries RPC
on the **"ZMK Studio RPC" CDC** on USB-C — the framing, harness and walk
below are unchanged; only the port moved. Boot-log proof either way:
`UART RPC transport: using device UART_0` / `RPC transport selected: uart`.

Harness (install: `../app/scripts/studio-harness/README.md`):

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

## b06 — Studio RPC + HID over the USB-C OTG port (no fuse; shipped default)

`./build.sh tab1a` + `./flash.sh tab1a` put the **HID-keyboard + CDC-ACM
composite** on the USB-C port (GPIO19/20 → the DWC2 OTG controller) in every
image. One cable carries wired typing *and* Studio RPC — the harness talks to
the "ZMK Studio RPC" CDC serial device. Plan of record:
[`docs/b06-tab1a-cdc-acm-usb-plan.md`](../../docs/b06-tab1a-cdc-acm-usb-plan.md);
eFuse analysis: [`docs/b06-efuse-usb-phy-sel-report.md`](../../docs/b06-efuse-usb-phy-sel-report.md).

**No eFuse is involved. Never `espefuse burn_efuse` anything.** At reset
GPIO19/20 belong to USB-Serial/JTAG (ROM download + `./flash.sh tab1a` keep
working, even recovering a wedged USB build); the device-stack init hands the
pads to OTG (`usb_wrap` `OTG_CONF.pad_enable`), and **any reset reverts
them**. Exception: flashing while a running app holds the CDC open needs
**BOOT+RST** once (ROM instead of app on the pads).

Port map (single build — this table is the whole truth):

| Port/pins | boot / ROM | running app |
|---|---|---|
| USB-C (19/20) | Serial/JTAG (ROM loader, `./flash.sh tab1a`) | HID keyboard + **CDC-ACM ("ZMK Studio RPC")** |
| P1 UART0 (43/44) | — | **console + shell** @ 115200 (+ ROM messages) |

Session walk (all reversible — a power-cycle hands the pads back to the ROM
loader):

1. Flash: `./flash.sh tab1a` (attach happens at reset, before the app grabs
   the pads; BOOT+RST if a running CDC app holds them).
2. Boot log on the **P1 UART0** console: `RPC transport selected: uart` —
   `UART_PREFERRED=y` pins the (CDC-backed) uart transport
   endpoint-independently. The endpoint-keyed variant (BLE → `gatt`, USB →
   `uart`) is the unproven path behind bug #3 — flip that pin in the conf as
   the first probe if the harness gets no reply.
3. Enumerate: `system_profiler SPUSBDataType` → one composite with a keyboard
   and a CDC-ACM interface.
4. `node src/cli.js --port /dev/cu.usbmodemXXXX selftest` (the full walk
   above on the OTG cable); then the extras: type while BLE is also paired
   (`zmk endpoint` output — plug switches the HID endpoint, unplug falls
   back), `stats push --demo --hz 50 --for 60` during typing (no key drops),
   host sleep→wake (CDC RX must re-arm — carried patch `d566a7f1b8` +
   `uart_rpc_listener` in `uart_rpc_transport.c`).
5. **Reversibility proofs, log them:** host-sleep/resume and crash-loop
   recovery must both restore with a bare power-cycle; finally power-cycle →
   Serial/JTAG console + `./flash.sh tab1a` work with zero intervention.
   Record per `format.md`; tick the compat-matrix tab1a USB_PHY_SEL column
   ("19/20 → OTG at runtime; reverts at reset; eFuse untouched"). A
   read-only `espefuse.py --chip esp32s3 summary` baseline belongs in
   `test-results/` once.

Failure modes: OTG port dead while the P1 console shows the app running →
the `usb_wrap` pad hand-off isn't reaching hardware (fallback: carried UDC
patch, rebuild); enumerates but no RPC → endpoint didn't switch to USB
(`zmk endpoint select usb` to isolate); CDC port vanishes on suspend → item 4's
sleep→wake leg.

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

**Neither dongle in the repo currently carries P1 data** — both drive EN/IO0
correctly (mode-walking works), but the console is dark until the
discriminator below runs. Flashing does not depend on this (native-USB
loader, section below).

| Dongle | Enumeration on the Mac | Verdict |
|---|---|---|
| CP2102 — "the clip" | `/dev/cu.usbserial-*` | Control lines live; UART0 data pair silent in all four polarity combos. Suspect-dead since its first night (failed a TX↔RX loopback at the dongle itself) |
| CH343 module | `1A86:55D3` on WCH's CH343 driver package (CH341SER does not bind); node stable across replugs, unlike the tab's USJ node | Control lines live (resets + download entry repeatedly observed via enumeration); data pair **silent in both directions**; loopback never run |

Wiring (both; data and strap lines are 3V3 — never wire P1's `+5VIN`):

| Tab 1a P1 | Dongle |
|---|---|
| `RXD2` (IO44, UART0 RX) | TX |
| `TXD2` (IO43, UART0 TX) | RX |
| GND | GND |
| IO0 — BOOT-button pad (the one that does not beep through to GND) | DTR |
| EN — RST-button pad (the one that does not beep through to GND) | RTS |

Asserted = low. 115200 8N1, RX/TX named from the dongle's side
(`tab1a-hardware-map.md`).

Measured (CH343, OTG app running): **EN (RTS) and IO0 (DTR) live** — RTS
pulse drops the app node `CB3A:CB1A` and restores ~1.2 s; hold DTR + pulse EN
raises `303A:1001`; download entry even latches at ~150 ms edges (the clip
needs the ≥200 ms sequence below). **Data pair dead both ways** — zero bytes
in capture windows that provably contain resets (the ROM's IO43 output runs
regardless of firmware), and a blind `kernel reboot cold` did nothing. Ruled
out: firmware console routing (uart0 is chosen console/shell/log) and the
eFuse state (`USB_PHY_SEL` only arbitrates GPIO19/20).

**The open-assert trap (WCH driver, macOS).** Every `open()` of the dongle
port physically asserts DTR+RTS — the chip is held in reset with IO0 low, and
when the lines release, IO0's pull-up races EN and the chip lands in app or
loader like a coin toss. Therefore:

1. The chip's mode is only knowable from enumeration: `CB3A:CB1A` = app,
   `303A:1001` = loader, neither = held in reset.
2. Never open the dongle port mid-USJ-flash — measured: a capture `open()`
   yanked the chip out of download mode before esptool could claim it.
3. esptool's `default_reset` through either dongle is not a reliable entry
   path. Ryan's ≥200 ms sequence below, or the Service-layer `&espboot`,
   remain the ways in.

Minimal bench instrument (pyserial; `esp-console.py` does its own DTR
discipline and fights this hardware):

```python
ser = serial.Serial(DONGLE, 115200, timeout=0.2)
ser.dtr = False; ser.rts = False              # undo the open-assert first
ser.rts = True;  time.sleep(0.2); ser.rts = False   # EN pulse -> ROM banner window
time.sleep(1.5); print(ser.read(4096))        # expect `ESP-ROM:esp32s3-…`; 0 bytes = data pair still dead
```

**Pending discriminator (run in order, before any console session).** Both
dongles fail with only the data pair dead while all four strap/GND signals
pass; the board is exonerated up to P1 (`tab1a-hardware-map.md`: continuity
GPIO43→P1-TXD, pad drive proven, RX verified end-to-end). The unmeasured
segment is the two data jumpers and their crimps:

1. **Dongle loopback:** jumper TX↔RX at the dongle's own header, send bytes,
   expect echo. No echo → retire the dongle.
2. **End-to-end continuity of both data jumpers, off-board** (dongle pin ↔ P1
   pin, wiggling the crimps while measuring).
3. Re-run the instrument: `ESP-ROM:` within ~2 s of the EN pulse closes it.

**Meanwhile:** flash via `303A:1001` per the section below (BOOT+RST or
keymap `&espboot` — unaffected by the dead data pair); keep the CH343 for
remote EN/IO0 only; never burn `USB_PHY_SEL` — its unburned state *is* the
only working flash path while the console is dark.

## Flashing a tab1a whose app already owns the USB-C port

The app's USB stack has to be gone before the ROM can answer — enter
download mode first. Fully remote on the P1 USB-TTL dongle (**DTR→BOOT/IO0,
RTS→EN/RST**, asserted = low); the board buttons are the fallback.

Working procedure (Ryan's sequence — enters first try; the ≤100 ms edges
esptool's `default_reset` replays never latched through the clip):

1. **BOOT first, then EN; release in the same order, ≥200 ms per step:**
   assert DTR (BOOT low) → 0.2 s → assert RTS (EN low) → 0.2 s → release
   RTS → 0.2 s → release DTR. (By hand: hold BOOT, hold RST, release
   RST, release BOOT — same delays.)
2. The ROM loader shows up as `303A:1001 "USB JTAG/serial debug unit"` on a
   fresh `/dev/cu.usbmodemXXXX` (not the app's node). It sits there until
   flashed or reset.
3. `./flash.sh tab1a --port /dev/cu.usbmodemXXXX --no-reset` (or esptool
   `--after no-reset`) — ends with `Hash of data verified`.
4. **Tap EN yourself (RTS pulse, BOOT released).** esptool's own "hard reset
   via RTS" does nothing through this clip; without a clean BOOT-high reset
   the chip waits in the loader forever.

When the app is up, prefer `tools/wire-probe.mjs` (harness folder) over
trusting "handler is dead".

## Reboot into download mode from the keymap (Service layer)

Images built with the `Service` layer (zmk-config `cobantab1a.keymap`,
layer 4) do not need the BOOT button at all while the app runs: tap
**pip 5**, then the bottom-right grid cell. The behavior
(`&espboot` = `RST_ESP_DOWNLOAD` on `zmk,behavior-reset`,
`app/src/behaviors/behavior_reset.c`) runs a **two-stage entry**, and both
stages exist because of what was measured on this board:

- Setting `RTC_CNTL_OPTION1_REG.FORCE_DOWNLOAD_BOOT` + soft-reset: the ROM
  *does* enter download mode, but the D+/D− pads are still claimed by the
  app's OTG PHY — the loader's CDC is electrically invisible (matches esptool
  issue #844).
- The force bit plus a *hard* reset: the pads park back at Serial/JTAG, but
  the ROM **ignores** the force bit on a hard reset — the app just boots
  (measured, three armed hard resets).

So stage A sets a token in `RTC_CNTL_STORE0_REG` and bites the timer
watchdog (`&wdt0`) — a hard reset that parks the pads. On the next boot an
init hook **before any driver binds** sees the token, arms
`FORCE_DOWNLOAD_BOOT` while the pads are fresh, and soft-resets: download
mode with pads free, `303A:1001` on a fresh node, ~0.5 s after the tap. If
the soft reset ignored the bit, the hook clears token+bit and the app boots
— a misbehaving ROM can never boot-loop the device (stale tokens self-heal
the same way). The loader sits there until power is cycled. The app's own
USB-CDC ignores DTR/RTS, so esptool can *never* pull a running app into
download mode — from the app, the keymap trigger (or BOOT button) is the
only way in; that makes it the production entry for `./flash.sh tab1a`.

The two entries enumerate as **different USB devices** — plan scripts for
both: keymap/FORCE-bit entry = `303A:0009 "ESP32-S3"` (ROM USB-OTG download
peripheral), BOOT+RST strap entry = `303A:1001 "USB JTAG/serial debug unit"`.
Both flash identically with esptool; watching for only one ID produced a long
chase of "vanishing" loaders during bring-up.

**Leaving the loader:** esptool's "hard reset via RTS" over the built-in USB
never resets this chip (force bit verified cleared, chip still in the
loader). `--after watchdog-reset` (register-driven ROM-internal reset) does
land — but clear an armed force bit first, or it re-enters the loader;
esptool ≥5's `hard-reset` pass performs the working register write even
though its own reset is inert:

```sh
esptool --chip esp32s3 --port X --before no-reset --after hard-reset    chip_id  # clears FORCE_DOWNLOAD_BOOT
esptool --chip esp32s3 --port X --before no-reset --after watchdog-reset chip_id  # real reset -> app
```

Bench-verified end-to-end (whole loop scripted, zero button presses;
self-heal runs confirmed the no-boot-loop property). Host-side note: when
the tab hard-resets while macOS has its CDC mounted, the host port can wedge
(`Device not configured`, stale ioreg name, opens hang) — recovery is
replugging, and a replug **power-cycles the chip**, so flash the loader
*before* touching the cable and flash on first node sighting (attach-flicker
grace loops just lose the window). BOOT+RST stays the fallback whenever the
app is stuck.

## a15 — bulk asset upload (chunked + CRC)

Prereq: the §Studio RPC walk green; `assets.bin` (v2 — `build.sh tab1a`
regenerates `firmware/assets.bin`) flashed at `0xda8000`. The 60 s/1 MB
acceptance bar runs on the **CDC path** (UART0@115200 is ~90 s of pure wire
time for 1 MB — that leg records a baseline instead).

**A. CDC acceptance (merged `tab1a` build, OTG cable, `/dev/cu.usbmodemXXXX`):**

1. `node src/cli.js --port ... lock`, then a 1 MB upload:
   `assets upload ~/Downloads/1mb.gif --fps 12` — expect progress ticks
   (device sends `upload_progress` every 32 KiB), `committed=true`, a KB/s
   line; **wall-clock < 60 s**. Record it.
2. `assets list` shows the new entry, `generation` advanced, `free` shrank
   by ≈ the file size; `assets activate <name>` → the background swaps on
   glass within ~200 ms (store-reprobe + epoch guard, live).
3. Display responsiveness during transfer: frames keep ticking on the clock
   page (or `stats push --demo` while uploading) — the writer runs on a
   preempt-low workqueue, never the display queue.
4. Bit-flip: `assets upload ... --corrupt` → `committed=false
   error="crc mismatch"`, list unchanged, live art unaffected (commit-last:
   the manifest was never rewritten).
5. Power-loss drill: yank power mid-upload → reboot → previous generation
   intact (partial blob orphaned, harmless until GC).
6. Resume drill: Ctrl-C the CLI mid-upload → `assets status` shows
   `{active, name, accepted}` → `upload <same file> --resume` continues at
   `accepted` and commits. Cross-reboot resume is explicitly out — after a
   reboot, re-upload.
7. Delete + GC: `assets delete <name>` → built-in art (if shadowed)
   reasserts; fill the partition with replace-uploads, `assets gc` →
   `gc_running` progress, `free` recovers, all assets still play (per-blob
   CRCs re-verified during relocation — a failed copy abandons before commit).

**B. UART baseline (stock `tab1a` build, P1 header):** repeat 1 once at
115200 and once with `--baud 921600` (spot-check, not a product default);
record both KB/s next to the CDC number in `test-results/a15-<date>.md`. At
115200 expect ~10 KB/s.

Console noise during 1 MB: `logs disable zmk_studio` if the UART capture
can't keep up — it never affects the transfer itself.
