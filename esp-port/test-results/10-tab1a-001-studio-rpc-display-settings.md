# 10-tab1a-001 — Studio RPC display/clock/background settings (a18) on device

- Date: 2026-12-01
- Test case: studio-rpc-display-settings
- Result: PARTIAL — the whole RPC surface passes on hardware; the on-glass
  checks (dim/blank rungs, AM/PM legibility, scrim fade) are still open as
  backlog `d07`
- Duration: ~50m (flash + three selftest runs + scripted read/write walk)

## Environment

- Board: Coban Tab 1a (see `esp-port/bringup/` for the bench fragments)
- Board/module revision: tab1a rev-1 prototype, ESP32-S3-WROOM-1
- Chip marking: n/a (not desoldered)
- Flash / PSRAM: 16 MB octal flash, 8 MB OPI PSRAM (boot log `esp_psram`)
- USB-PHY / eFuse state: unburned — GPIO19/20 hand over to OTG at runtime and
  revert at reset (`docs/b06-efuse-usb-phy-sel-report.md`)
- Firmware: `zmk` @ `beb85e4d5120a57e775879cd9ae8ad0a02943dbb`
  (`feat/cobantab1a`), target `cobantab1a`, image
  `build/cobantab1a/zephyr/zmk.bin` 1 477 156 B,
  SHA-256 `33f27de8c1903410…` (full: `shasum -a 256` on the image)
- Protos: `zmk-studio-messages` @ `845a93b367024cf3959229bb265adc3ba46d4675`
  (west module at `modules/msgs/zmk-studio-messages`, pinned by `app/west.yml`)
- Zephyr: `v4.5.0-18-g1510fe4048` (west workspace)
- Toolchain: Espressif cross compilers via `ESPRESSIF_TOOLCHAIN_PATH`;
  esptool v5.6.0; Node v26 (harness)
- Host OS: macOS 27.2.1
- Power: USB-C from the Mac (the tab's own charger not used)

## Procedure

1. `bash esp-port/build_cobantab1a.sh` → `EXIT=0`, FLASH 1 477 156 B (8.80 %),
   no new warnings.
2. The running app held the CDC endpoint, so the ROM loader was entered by
   hand: hold BOOT, pulse EN, `303A:1001 "USB JTAG/serial debug unit"` appears
   on a fresh node (walk + the two bench gotchas: `tab1a-bench-runbook.md`
   §"Flashing a tab1a whose app already owns the USB-C port").
3. `./flash.sh tab1a --port /dev/cu.usbmodem83101` (921600).
4. Release BOOT, pulse EN → the HID+CDC composite enumerates.
5. `app/scripts/studio-harness`: `npm run wire-test` (7) and
   `npm run framing-test` (5), then
   `node tools/wire-probe.mjs <port> …` for the raw frames, then the CLI walk
   `info` / `lock` / `display get` / `clock get` / `assets bg` / writes and
   read-backs / `reboot` / read-back, then `selftest` (run three times, the
   later two against the fixed harness).

## Observations / measurements

Flash:

```
Wrote 1477156 bytes (1036686 compressed) at 0x00000000 in 8.9 seconds
Hash of data verified.
```

`tools/wire-probe.mjs` on a fresh boot — the shipped seeds, straight off the
wire (note which fields are *absent*, and that this is nanopb omitting
defaults, not a missing handler):

```
TX 8B: ab08011a020801ad
RX 32B: ab0a1c08011a180a160a0c436f62616e205461622031411206c49e7e3b87a4ad
  RESPONSE: {"requestResponse":{"requestId":1,"core":{"getDeviceInfo":
    {"name":"Coban Tab 1A","serialNumber":…}}}}
TX 8B: ab080252022a00ad
RX 16B: ab0a0c080252082a0608641028183cad
  RESPONSE: {"requestResponse":{"requestId":2,"screen":{"getDisplayConfig":
    {"brightnessPct":100,"dimPct":40,"dimTimeoutS":60}}}}   ← blank omitted = never
```

Reads / writes / persistence (all through the harness CLI):

| Call | Device answer |
|---|---|
| `screen.getDisplayConfig` (fresh) | `{brightnessPct:100, dimPct:40, dimTimeoutS:60}` |
| `screen.getClockConfig` (fresh) | `{}` — all seven ids 0 |
| `assets.getBackground` (fresh) | `{enabled:true, tintOpa:51}` |
| `setDisplayConfig {brightnessPct:{value:40}}` | `{brightnessPct:40, dimPct:40, dimTimeoutS:60}` — the partial-write contract holds end to end |
| `setClockConfig {…12 h, AM/PM, fmt 3}` | `{hourFormat:1, hourIndicator:1, dateFormat:3}` |
| `setClockConfig {layout:9,…}` | `simpleError GENERIC (0)`, next read unchanged |
| `setBackground {off, tint 0}` | `{}` |
| brightness 30 → `core.reboot` → read | 30 (≈2 s) |

`selftest` (the harness's own acceptance walk) — **12/16**, and the a18 steps
are all green:

```
  ✔ core.getDeviceInfo (transport alive)
  ✔ no locking on this build — SECURED calls already reachable
  ✔ core.lock (SECURED handlers reachable)
  ✔ screen list + navigate + screen_changed event
  ✔ set_time -> clock shows synced
  ✘ theme get/set/restore + theme_changed event: theme not applied
  ✔ display config get/partial set/restore + display_config_changed
  ✔ clock config 12h + AM/PM + date format, bad id rejected
  ✔ stats config round-trip + data frame -> screen
  ✔ pomo config + start/cancel + state event
  ✔ assets list + activate (a14 seam still works)
  ✔ background art on/off + scrim + background_changed event
  ✘ a15 upload 64 KiB -> list + generation bump -> activate live: probe asset not listed
  ✘ a15 corrupt stream: committed=false, live image survives: device error: 0
  ✘ a15 delete makes it real + builtin fallback survives: device error: 0
  ✔ keymap RPC rebind one position (stock keymap RPC)
  ✔ macros RPC rename a dynamic macro (stock macros RPC)
```

The four failures are **not a18** and are not link problems (every one of them
was re-probed with `wire-probe.mjs` and answered). They are recorded as
backlog items `c04` (theme RPC reads empty on tab1a) and `c05` (asset upload: a
CRC-failed `end` leaves the session open; a committed non-GIF blob is not
listed). The three a15 lines are one cause: `listAssets` never shows the
committed probe, so the two later steps activate/delete something that is not
there and get `GENERIC`.

Harness bugs found by running this on real hardware (firmware was right in
every case; all fixed here):

1. Request ids started at 0. protobufjs happily writes an explicit 0, but
   nanopb omits that default from the **reply**, so the echo came back with no
   `request_id`, never matched the pending request, and the *first* call of
   every short-lived CLI process timed out. Ids now start at 1 and matching
   reads an absent id as 0 (wire-test vector 7).
2. Replies were compared against raw fields. Any zero-valued plain field —
   including `SetLayerBindingResponse`'s `OK = 0` — arrives absent, so
   `display get` printed `undefined`, the background step called a correct
   flip "did not flip", and the keymap step called success `resp 0`. Fields
   now go through `u32()` / `bit()`.
3. `assets.uploadEnd` / `uploadAbort` are empty **messages**, not bools; the
   harness sent `true`, protobufjs refused to encode it, so `end` never
   reached the device, the upload session was left open, and every later
   upload was refused with "session open". Both now send `{}`, and the upload
   step reaches `committed=true`.
4. `core.lock` was treated as mandatory. With
   `CONFIG_ZMK_STUDIO_LOCKING=n` the handler is absent and answers
   `RPC_NOT_FOUND`, which `lock` now reports as "no locking on this build".

One device-side episode worth recording: after the first selftest run the RPC
thread stopped answering **everything** (raw probe: 0 bytes back) while USB
stayed up; an EN pulse restored it. That run was the one where the harness's
broken `uploadEnd`/`uploadAbort` left a session open. With those fixed, the
same sequence ran twice with no wedge, so the harness bug is the likely cause
— not proven, because the tab's UART0 console wire is currently dead (silent
in all four `esp-console.py probe` polarity combos), so there is no boot log
to read.

## Follow-ups

- `d07` — the optical half (dim/blank rungs on glass, AM/PM at all three
  layouts, scrim fade, hero repaint only on minute change, the 3-byte
  `display/clock/config` reset).
- `c04` — theme RPC reads empty / writes do not stick on tab1a.
- `c05` — asset upload session wedged by a CRC-failed commit; committed
  non-GIF blob absent from `listAssets`.
- Client side: `docs/a18-studio-frontend-handoff.md` §6 now lists both
  nanopb-omission traps this bench session produced.
