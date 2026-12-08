# 10-tab1a-002 — AMP pair: anim screen from the asset partition + full Studio RPC (plan C / a19)

- Date: 2026-12-08
- Test case: amp-assets-xip-studio-rpc
- Result: **PASS for the feature, PARTIAL for reliability.** Every Studio surface
  works on the AMP pair (`cobantab1a-amp-usb` host + `cobantab1a-appcpu` UI image):
  `selftest` reaches **16/16** there and on the single-core `cobantab1a` control, with
  the a15 steps (upload → list → activate → corrupt → delete) passing on the pair,
  which is what the asset aperture makes possible. But the AMP pair is **intermittent**
  at reaching that: on the last four runs of the final tree it scored
  `16/16, 11/16, 16/16, 11/16`, each failure being the same stall (`c07`) starting at a
  flash-writing request. The single-core control did it every time (7 runs, 7 clean).
  The stall is not caused by this change set (the pre-change AMP pair failed all three
  a15 steps outright, and the cascade reproduces with the anim background off), but it
  is now the thing standing between this pair and a dependable 16/16.
- Duration: ~4h (builds + nine flash cycles + ~25 selftest runs + probe sweeps)

## Environment

- Board: Coban Tab 1a AMP pair on the bench rig (`esp-port/bringup/README.md`);
  console/debug through the USB-Serial-JTAG unit, product connector for Studio CDC
- Board/module revision: tab1a rev-1 prototype, ESP32-S3-WROOM-1
- Flash / PSRAM: 16 MB octal flash, 8 MB OPI PSRAM
- USB-PHY / eFuse state: unburned — GPIO19/20 hand to OTG at runtime and revert at
  reset (`docs/b06-efuse-usb-phy-sel-report.md`). Once the device stack starts, the
  JTAG unit's node disappears (shared PHY), so the Studio image has no console:
  diagnosis for it runs on the `tab1a-amp-ui` host shape.
- Firmware: `zmk` @ `c0709c29f445268c834777137430a0e365b2e572`
  (`feat/a19-lvgl-on-core1`) **+ the uncommitted change set under review**
  - Studio host (AMP): `build/cobantab1a-amp-usb/zephyr/zmk.bin` 383 860 B,
    SHA-256 `dcadbecc2aad6d11…` (FLASH 2.29 %)
  - UI image (core 1): `build/cobantab1a-appcpu/zephyr/zmk.bin` 720 028 B,
    SHA-256 `9c660ab7bed052cd…`
  - Single-core control: `build/cobantab1a/zephyr/zmk.bin` 1 477 764 B,
    SHA-256 `6a6c8468afe6c17f…` (FLASH 8.81 %)
- Asset partition: `assets` @ `0xda8000`, 2016 KiB
  (`app/boards/others/cobantab1a/cobantab1a-partitions.dtsi:43`), packed with
  `firmware/assets.bin` (26 836 B: `animbg_dev`, `pulse`)
- Aperture: `CONFIG_ZMK_ASSETS_XIP_VADDR=0x3DC00000`,
  `CONFIG_MMU_PAGE_SIZE=0x10000` → maps `0xda0000 + 2 MiB` (32 pages) into core 1's
  flash MMU table; the partition view starts at `0x3DC08000`
- Protos: `zmk-studio-messages` @ `845a93b` (west module, pinned by `app/west.yml`)
- Hash note: these images embed the build date/time in `esp_app_desc`, so rebuilding
  the same tree does not reproduce a hash. The hashes above identify the build that
  was flashed and tested; they are not proof of codegen equality either way.
- Zephyr: `v4.5.0-18-g1510fe4048` ; hal_espressif: `cc81db0023`
- Toolchain: Espressif cross compilers via `ESPRESSIF_TOOLCHAIN_PATH`; Node v26.3.0
  (harness); pyserial through `zmk/.venv`
- Host OS: macOS
- Power: USB-C from the Mac

## Procedure

1. `./build.sh tab1a-amp-usb` (workspace root) — host + appcpu images.
2. ROM loader through the CH343 reset dongle, then flash the pair:
   `bringup/tab1a-dongle-reset.py download --run './flash.sh tab1a-amp-usb --port {port}'`
   (appcpu partition at `0xbb0000`, host at `0x0`), then `... boot`.
3. Re-pack the store so the run starts from the shipped art:
   `... download --run './flash.sh --file firmware/assets.bin --offset 0xda8000 --port {port}'`.
4. `app/scripts/studio-harness`: `node src/cli.js --port /dev/cu.usbmodemC49E7E3B87A42 selftest`.
5. Same tree, single-core control: `./build.sh tab1a` → `./flash.sh tab1a` →
   `selftest` on the same CDC node.
6. Bench-pair shape (`./build.sh tab1a-amp-ui` → `./flash.sh tab1a-amp`) for the
   console-only evidence: `ui status` (which now reports the asset window), `crash`.
7. Upload-path probes (`app/scripts/studio-harness/tools/amp-upload-stall-probe.mjs`):
   seven bare back-to-back 64 KiB uploads, then four rounds replaying the selftest
   prelude before each upload, timing every chunk and reading `uploadStatus` on a
   stall — all clean, which is why the stall is recorded as a separate item.

## Observations / measurements

Studio surface, AMP pair (fresh `assets.bin`, then again after):

```
selftest: 16/16 passed
```

Studio surface, single-core image of the same tree:

```
selftest: 16/16 passed
```

The AMP pair passes the steps that are impossible without the aperture: the screen
list returns **5** screens (the anim screen registers only when the UI image has a
store), `assets activate` and `assets bg` round-trip, and an upload commits on the
host and then **plays on the UI core** (64 KiB at 12–13 KiB/s over the wire, the
line's own limit, no slow chunk in ten attempts). Before this change set the same
pair reported `-EAGAIN`/`RPC_NOT_FOUND` for those steps and listed 4 screens.

Boot evidence from the console-bearing host shape (`./build.sh tab1a-amp-ui` →
`./flash.sh tab1a-amp`): the peer comes up, the host has installed the window, and
neither core has faulted after the anim has been playing from the partition. `ui
status` grew the line that makes this readable on the bench, because the host's
`LOG_INF` at that init level is dropped by the log init order (the first Zephyr log
line of the boot only appears at 5 s):

```
server: online
asset window: core 1 @0x3dc00000 <- flash 0x00da0000 + 2048 KiB (32 pages)
peer (boot 2): rx isr/ok/dropped/stale: 221/200/21/0
crash
core 0: no crash recorded
core 1 (UI): no crash recorded
core 1 boot stage 7 (about to run z_prep_c)
core 1 progress: report 4, lvgl tick 17031, display yes, screen children 6
  render buffers: 1974272 B of the PSRAM slice
```

Three defects had to fall before the AMP pair reached parity; each is a constraint
that the code now carries as a comment:

- **Cache-down window must be *frozen*, and must be forced into IRAM.** The first
  implementation used the flash driver's suspend path
  (`spi_flash_disable_interrupts_caches_and_other_cpu`); on this SoC a runtime MMU
  remap uses esp_mm's freeze path (`esp_mm/esp_cache_utils.c:95`), and with the peer
  parked behind a suspended external cache neither core came back. Then the AMP/usb
  host still died silently: `IRAM_ATTR` alone does not stop GCC from inlining the
  frozen span into its flash-resident caller, so the section attribute vanished and
  the core fetched its next instruction from a cache that had just stopped. Compare
  the link maps: the bench host's object carried `.iram1.*` sections and booted; the
  Studio host's object had none, all of it at `0x420035xx`, and stopped right after
  `Application start`. `FORCE_IRAM_ATTR` (noinline + section) fixes it.
- **The peer's clock mirror crossed uptime domains.** `UI_T_D_TIME_SYNC` carries an
  epoch taken at the *sender's* uptime, and the peer subtracted that sender uptime
  while adding its own — two separate kernels — so every synced epoch came out behind
  by the peer's boot delay (`set_time` reported `clock did not move`). The peer now
  stamps the offset with its own uptime, the host advances the mirrored epoch to
  "now" before publishing, and `setTime` is answered by the host (the only core with
  settings) instead of being written into a mirror.
- **Locally built tunnel responses carried no `request_id`.** The RPC core stamps
  the id only onto a handler's *return* value, so every response sent from inside the
  handler — the lock gate, the too-large/busy/no-answer errors, and `setTime` —
  reached the client with id 0 and was dropped as stale. This is why an earlier
  failure looked like a timeout instead of the `GENERIC` error the code was sending.

## Artifacts

- logs: `logs/10-tab1a-002-amp-selftest.log` (16/16, AMP pair, fresh asset pack),
  `logs/10-tab1a-002-singlecore-selftest.log` (16/16, single-core control),
  `logs/10-tab1a-002-bench-pair-console.log` (boot log + `ui status` + `crash` on the
  console-bearing host shape), `logs/10-tab1a-002-amp-stall-example.log` (a cascade,
  for `c07`)
- probe: `app/scripts/studio-harness/tools/amp-upload-stall-probe.mjs` (bench)
- probe: `app/scripts/studio-harness/tools/tunnel-latency-probe.mjs` — three modes:
  default (position of a loss around a host flash op), `mode=event` (which direction
  the frame died in), `mode=freshness` (does a tunneled read show the value just
  written). ~30 s each; they are what turned this from a 16-step walk into numbers.
- bench instrument: `esp-port/bringup/tab1a-amp-flashstress.conf` (`CONFIG_FLASH_SHELL`
  on the console-bearing host shape only) drives erase/program/verify storms while the
  UI core is live; the two `c07` bench logs above came from it.
- logs: `logs/10-tab1a-002-c07-bench-barrier-latch.log` (the `skip` latch and the core
  fault it caused), `logs/10-tab1a-002-c07-bench-flash-storm.log` (204-op storm after
  the fix, `ui status` + `crash` clean on both cores)
- follow-up item: `backlogs/c07-amp-upload-stall-on-amp-pair.md`

## Notes / follow-ups

- **The `c07` stall: three defects fixed here; the residue is a fourth, elsewhere.** The
  intermittency of the barrier/UI-bus part is explained and each part has its own
  measurement.
  1. *Barrier latch.* `skip` was a whole-boot decision: one boot where core 1 had not
     armed the park ISR when core 0's first flash op started cost the rest of the
     session, ending in `CPU 0 EXCCAUSE 28 (load prohibited)` — the class the item
     predicted. Now a per-op wait with counters, proof at 204 erase/program/verify
     cycles with the UI core live: `barrier: ops 204, unprotected 0 (missed parks 0),
     armed 1` (`logs/10-tab1a-002-c07-bench-flash-storm.log`; the latch itself is
     `logs/10-tab1a-002-c07-bench-barrier-latch.log`).
  2. *One tunneled frame lost per flash op.* Measured with
     `app/scripts/studio-harness/tools/tunnel-latency-probe.mjs`: 100 tunneled reads
     with nothing else running are 100/100 at p50 6 ms, but one persisted write per
     round loses exactly the **first** read after it — 8/20 (40 %) — and positions 1-3
     are 60/60. A 500 ms gap after the write makes it vanish, so it is a short window,
     and `mode=event` puts the loss on the host→peer *request* (all 7 failures came
     with no `screen_changed`). The tunnel now re-offers an unanswered request within
     the caller's existing 5 s budget, which needs reply matching by `request_id`, so
     a late reply can no longer be handed to the next request: 72/72 at gap 0,
     14/14 navigation rounds.
  3. *A healing push that reverted peer state.* After 1 and 2 were gone, `selftest`
     failed as `theme not applied`: the write was answered, `theme_changed` arrived,
     and the read-back showed the pre-write value. The post-flash resync re-published
     four frames the **peer** authors (theme, anim, clock and display config) from
     this core's mirror of them, which lags the peer's uplink echo — pushing it
     overwrites what the peer just applied. The healing push now carries only
     host-authored frames; the mirrored four go down at connect/READY only.
     `mode=freshness` (40/40) and the theme step alone (20/20, new `--only`) cover the
     class; a forced repro of the clobber was not built, since it needs the peer's
     echo frame dropped while a resync is pending.
  **What still fails (cause 4, open):** about one run in 10-14, in two shapes — a single
  Studio frame lost on the USB path (the call times out at 10 s and the next one is
  answered in 7-14 ms), and once a whole session gone silent for minutes. Neither is the
  UI bus: the store itself measures fast (32 KiB churn: chunks 62-111 ms, commit
  104-109 ms, delete 46-53 ms, list 5-9 ms), and `rpc.c` has a designed silent-drop path
  for TX when the ring has not drained in 500 ms — a dropped item can be a response.
  Naming it needs the device's drop counters, and the Studio shape has no console.
  Detail, constraints and the remaining persistence gap: `backlogs/c07-…`.
- `zmk_ui_state_client_publish_time()` is now the single owner of the time frame;
  the tunnel only mirrors + publishes through it, so a restored (older-boot) mirror
  cannot push a stale epoch onto the peer.
- Studio RPC on AMP has no CI coverage (the product shields live in `zmk-config`, and
  CI cannot see them); this entry is the bench record for the pair.

## Closing entry (2026-12-08) — cause 4 identified: host-side bulk-OUT stall; acceptance 16/16 ×3 both images

"Open" above is now closed with device-side evidence: the Studio-path stalls are the **host's**
CDC-ACM/XHCI OUT pipeline backing off (macOS, through a hub chain) under sustained full-rate
FS bulk OUT from ~43 KiB cumulative — ~2.6 s per 1 KiB write, gone with a 300 ms inter-write
gap. The device was cleared by three instruments (raw serial without the protocol, frozen
per-layer RX counters with 13 ms telemetry on the same endpoint pair, and an empty flash-op
trace during every stall window); the endpoint registers read armed-and-healthy throughout.
Full trail: `backlogs/c07-…` "Status (2026-12-08, close)". The `REBOOTED` probe label on
shape B was a dead-fd artifact — the surviving session proves no reboot.

Fixes shipped instead of chasing the host stack:
- harness RPC retries for idempotent calls (`src/rpc.js` `opts.retries`; device re-acks a
  repeat seq, `app/src/studio/asset_upload.c:587`); lost `uploadEnd` replies verified via
  `listAssets`; begin drain; probe throttle discrimination.
- shipping stacks: `CONFIG_USBD_THREAD_STACK_SIZE=3072`, `CONFIG_UDC_DWC2_STACK_SIZE=2048`
  in `zmk-config/…/cobantab1a.conf` (peaks 1808/1440 B; the 1024 dwc2 default overran into
  the endpoint pool). c09's `rx_isr` 1 KiB interrupt-stack footprint fixed in-tree.
- all bench instruments reverted; they live as `esp-port/bringup/patches/`
  (udc-dwc2-bench-trace, esp32-flash-op-trace, cdc-acm-bench-trace) for the next time.

Acceptance, clean west tree + `esp-port/patches` stack only, one board, dongle-reset flashes:
`node src/cli.js --port … selftest` → **16/16 three consecutive rounds on `tab1a-amp-usb`** and
**16/16 three consecutive rounds on single-core `tab1a`**. Shape A (F29/STPROH at `pb_decode_tag`)
has not recurred since the stack fixes; a shape-A soak with the throttle-aware hammer follows.

Soak beyond acceptance (same clean builds, 5 uploads per selftest run): `tab1a` 5/5 runs 16/16.
`tab1a-amp-usb` 6/8 runs 16/16 — the two failures were one `keymap.saveChanges` 10 s single-frame
loss and one fast `activateAsset` refusal, i.e. the historical once-per-10-14-frames host class
(never a device wedge: telemetry answered in ~13 ms in both), and both steps passed in the
surrounding rounds. Shape A (F29/STPROH) did not occur in any run. The probe tool's 1 KiB-chunk
`--stir` shape still reproduces the host 43 KiB wall deterministically and is kept as the
repro tool for that, not as an acceptance gate.
