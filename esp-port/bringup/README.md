# tab1a bench instruments

Build fragments for on-glass work on the Coban Tab 1a: what to flash to see a
thing. Everything here is **bench-only** — none of it is in the product build
(`zmk-config/boards/shields/cobantab1a/`), and none of it compiles extra code
into the product image.

For panel-driver instruments (fill/command/blank/readback probes, the old
`CONFIG_AXS15231B_*` symbols) see
[`../axs15231b-bringup-findings.md`](../axs15231b-bringup-findings.md) §16 and
commit `cd01099` (`git show cd01099 -- esp-port/bringup app/module/drivers/display`)
— the panel now ships production code only.

## Live — open backlog items

Build with `sh zmk/esp-port/build_cobantab1a.sh [-C <conf>] [-O <overlay>]` from
the workspace root, then `./flash.sh tab1a`. Wiring + expectations:
[`../tab1a-bench-runbook.md`](../tab1a-bench-runbook.md).

| Item | File(s) | What it is |
|---|---|---|
| b06 / a14 bug #3 (RPC over the CDC does not answer) | `tab1a-usb-1cdc.overlay` | the known-good daily shape: HID + one Studio-RPC CDC, console/shell on UART0 |
| | `tab1a-usb-1cdc-usj.overlay` | same, console/shell on USB-Serial/JTAG instead (dark by design once the OTG hand-off runs — use for enumeration only) |
| | `tab1a-usb-uart0-console.overlay`, `tab1a-usb-usj-console.overlay` | console-pinning variants used by the bisection that closed bug #2; still the only way to see boot logs on a USB build |
| P1 console TX silence (unit tab-01, 2026-11-28) | `tab1a-console-probe.overlay` | drove UART0 TX onto GPIO43+44 at once (matrix fan-out) to localise the silence: `RXD2` arrives end-to-end (kernel-shell commands reboot the tab), the TXD-side line reads floating-noise at the bench. A meter shows GPIO43→P1-TXD continuous and the driver provably drives the pad (same pinctrl pass as the working RX) — so the board is exonerated; the remaining suspect is the bench jumper moved during the session (check continuity end-to-end off-board, then reseat/replace) |
| | `tab1a-console-ioport.overlay` | the usable bench console: UART0 TX → GPIO17 (IO-port pin, fan-out on 43 kept for a fixed final board), RX stays on proven GPIO44. Bench delta is one wire: P1 TXD → IO-port IO17; RX/GND do not move. ROM banners never appear on this board at all — GPIO46 (WS2812 DIN, idles low) is the ROM-log strapping, so expect Zephyr's banner only |
| Studio-RPC connect freeze (a14, b06) — **closed 2026-11-27** | *(nothing live — the instruments moved to `archive/` below)* | **Root cause: the `usbd` thread ran out of stack.** Zephyr's `CONFIG_USBD_THREAD_STACK_SIZE=1024` default is exceeded on this board (peak 1408 B — DWC2 UDC + CDC-ACM class, with `LOG_MODE_IMMEDIATE` formatting on the caller's stack), and the overrun wrote an `-ENOMEM` over the adjacent `bt_task_handle` thread object, so ~1 s after a host write a context switch into `btController` died in `xtensa_restore_high_regs`: `EXCCAUSE 28 (load prohibited)`, `VADDR 0`, `A2 = 0xfffffff4`. That is why it read as a USB/RPC bug: making the app's `serial_cb` a literal no-op changed nothing. **Fix, both now product settings in `zmk-config`'s `cobantab1a.conf`:** `CONFIG_USBD_THREAD_STACK_SIZE=2048` (1024 faults at *any* `UDC_DWC2_STACK_SIZE`, 8192 tried; 2048 and 4096 clean — selftest + 14-rung ladder + 25 heartbeat beats, 640 B spare at the peak) and `CONFIG_RESET_ON_FATAL_ERROR=y` (a fault then drops the bus and re-enumerates instead of halting with the CDC still answering a connect — which is exactly what made the symptom "frozen screen, port alive"). Survives with Bluetooth off too, so the BT controller was only the victim |
| c03 (S3 live-BLE wedge) | `tab1a-ble-noconsole.conf` | minimal self-typing repro (`CONFIG_ZMK_VKEY_BENCH`, no console) — wedges ~10 s after a central reconnects |
| | `tab1a-ble-rlfix.conf` | same + console/link logging: capture the mode-(b) last words |
| | `tab1a-ble-smpoff.conf` + `a19-smpoff-experiment.patch` | A19 open-link build (SMP off; phones cannot pair by design). Patch is a **source hack — never commit it**, `zephyr/` stays clean |
| | `tab1a-display-only.conf` | display ON / BLE OFF arm of the a13 crash bisection (2026-11-23) |
| | `c3-ble-bench.conf` | the ESP32-C3 CONTROL build (survives → the bug is S3-side) |
| | `c3-central/` + `c3-central-capture.py` | open-link BLE central for esp32c3_supermini; built, never run — c03 next-step #1 |
| | `patches/hci_esp32-rl-emul-and-recv-wait.patch` | the two zephyr HCI experiments, re-appliable on demand |
| | `logs/` | preserved death evidence (`dumpall.log` = mode-(b) last words, `repro-v3.log` = tap-5 burst death) |
| c03 write-up | `a13-upstream-report-draft.md` | near-complete upstream report, ready to file |
| h03 (I2S audio) | `tab1a-devkit.overlay` + `tab1a-devkit.conf` | final-board peripheral harness (4-key matrix, WS2812 chase, I2S tone, VBAT ADC); probes in `app/src/tab1a/`. Validated driver-side 2026-11-21 (h01 closed) — it is now the vehicle for h03/h04 |
| | `tab1a-devkit-i2sdbg.conf` | same overlay with `I2S`/`DMA` at DBG (the `trigger(START) → -EIO` trap, see runbook) |
| h05 (touch INT) | `tab1a-touchdbg.conf` | puts the on-glass touch readout back (`CONFIG_ZMK_DISPLAY_DEBUG_OVERLAY_TOUCH`): raw x/y + swipe verdict chip, plus a dot-under-finger page with the controller's watchdog counters |
| a17 (display lag / refresh strategy) | — bench cleaned up 2026-11-29 | measured matrix (baseline/flush-thread/DIRECT/80 MHz + live touch→paint windows) concluded: shipped shape is FULL_REFRESH + DOUBLE_VDB + **FLUSH_THREAD(prio 6)** @ 40 MHz (now in `zmk-config` cobantab1a.conf); DIRECT rendering is compile-blocked with software rotation (`BUILD_ASSERT` in `axs15231b.c`); DT 80 MHz corrupts on glass (bus-integrity qualification = open follow-up). Instruments (`CONFIG_ZMK_DISPLAY_PERF`, `tabperf`/`busbench`, `tab1a-perf-*.conf`, runners, logs) removed after capture — full snapshot incl. diffs + all raw logs: workspace `firmware/bench-a17-snapshot-2026-11-29.tar.gz`; decisions + numbers: `backlogs/a17-tab1a-lvgl-fullframe-refresh.md` |
| a19 (LVGL on the second core — stage 1 **proven on the bench**, stage 2 not started) | `tab1a-amp.overlay` | the AMP comm fabric: mbox0 + `mbox_consumer`, and the shm0 cells both images share (flash barrier, crash breadcrumb, boot-stage, per-core link counters). **Opt-in** so the product `zephyr.dts` stays untouched; required by every AMP build, both cores |
| | `tab1a-amp-procpu.conf` | host image (core 0): UI-bus client (`CONFIG_ZMK_UI_REMOTE`) + the AMP loader + a 4 KB system workqueue (state publishing walks the keymap; at 2048 it overflowed and took the core down) |
| | `tab1a-amp-benchcon-usj.conf` + `tab1a-amp-benchcon-usj.overlay` | the console this pair has: boot log, `<wrn>` traffic and the shell (`ui status`, `crash`, `settings`) on the internal USB-Serial-JTAG CDC — the same cable that flashes the board — with ZMK's USB device stack and Studio's UART RPC off. Not a convenience: with the device stack on, the AMP host's `.dram0.bss` overflows `dram0_0_seg` by ~3.8 KB (measured 2026-12-04) |
| | `tab1a-appcpu-ui.conf` + `tab1a-appcpu-nocon.conf` + `tab1a-appcpu-drivers-off.overlay` + `tab1a-appcpu-config/` | UI image (core 1) from the full ZMK app tree: UI-bus server, no console at all (its telemetry is the shm0 counters, read by `ui status`), every PROCPU-owned device `status = "disabled"` (their Kconfig symbols are DT-gated promptless, so a conf line would be ignored), and a shadow shield conf — same overlay/keymap, empty `cobantab1a.conf` |
| | `appcpu-signing.cmake` | no-op `-DSIGNING_SCRIPT`: the AMP linker's load header is what the loader parses, so there is nothing for imgtool to do |
| | `tab1a-amp-crumb.conf` | crash breadcrumb (`CONFIG_ZMK_TAB1A_CRUMB`, pass to both images): `app/src/ui_link/crumb.S` overrides the arch's weak triple-fault breadcrumb so a core that faults *while handling a fault* — no register frame, no fatal dump — writes EXCCAUSE/EPC1/DEPC/EXCVADDR/windowstate plus its boot stage into shm0, and `crash` on the host console prints both cores. Records survive a warm reset (shm0 is not cleared), so read `crash` before `ui restart` |
| | `tab1a-psram-probe.conf` | P0.5 kill-gate (`CONFIG_ZMK_TAB1A_PSRAM_PROBE`): the host links a 64 KB slice into PSRAM (`.ext_ram.bss`) and publishes it in shm0, core 1 pattern-reads it through the shared MMU with explicit `esp_cache_msync` and heartbeats markers back (`ui_psram`). Decides whether stage 2 can exist: `./build.sh tab1a-amp-probe` |
| | `tab1a-usj-bootlog.py` | console capture across a chip reset: the CDC node disappears while the ROM bootloader runs, so a plain `cat` misses the boot log — this follows the node across re-enumeration and keeps collecting. Opens with `O_NONBLOCK` (asserting DTR on open is what triggers `USB_UART_CHIP_RESET`), so reading never resets the board; `-s CMD` types shell commands, `--prime` pokes an already-booted idle console without resetting, pair with `tab1a-dongle-reset.py` for the reset itself |
| | `tab1a-dongle-reset.py` | EN/BOOT from the CH343 debug dongle's control lines (**`DTR` = EN**, asserted = held in reset; **`RTS` = BOOT**) — hands-free `download` / `boot` / `reset` / `status`, and `--hold --run 'esptool ... {port} ...'` to flash without touching a button. No data flows through the dongle (that pair is dead); it is only a reset/mode actuator. Level table in the file header |
| a19 trimmed 2026-12-04 | — | removed as superseded or unproven: the P0 doorbell tester (`app/src/tab1a/appcpu_p0.c`, `tab1a-appcpu-p0.*`, `bringup/appcpu-hello/` — the real bus now proves both cores' boot and the doorbell, and the `&amp_stage` cells cover early-boot position), the `uart0` console variants (`tab1a-amp-benchcon.conf/.overlay` + five pin-pair overlays), the console handed to core 1 (`tab1a-amp-usj-silent.conf`, `tab1a-appcpu-usj.overlay`), the OpenOCD/GDB set (`tab1a-amp-jtag*`, `tab1a-appcpu-core1-crash.gdb`) and `a19-tab1a-appcpu-early.patch`. Every finding they produced is recorded in [`../appcpu-amp-findings.md`](../appcpu-amp-findings.md)

## Archived — backing item closed

`archive/` keeps the recipe, not the workflow. Each file's header says which
item it belongs to and where the evidence landed.

| Item (status) | File | Why it is here |
|---|---|---|
| c02 (DONE 2026-11-21) | `archive/c02-ble-repro.conf`, `archive/c02-ble-repro-v3.conf`, `archive/c02-storage-only.conf` | repro + qualification builds for BLE/storage; the findings moved to `esp-port/README.md` and c03 |
| panel bring-up (solved) | `archive/boost-clock.overlay` | frequency was exonerated (1 MHz and 40 MHz paint alike) |
| a14/b06 crash instruments (closed 2026-11-27) | `archive/tab1a-crash-smuggle.conf` | the fault smuggler that found the stack overflow: fault text kept in `.rtc_noinit` and re-emitted unprompted as `#CRASH1` chunks on the RPC port, with `#SMUGGLE1` reset counters and a `#STK` stack high-water table. The module it enabled was removed with the investigation; the header keeps the knob recipe plus the two traps it exposed — `__noinit` does not survive this board's reset (`.rtc_noinit` does), and the reboot lives inside `k_sys_fatal_error_handler`, so an override must call `sys_reboot()` itself |
| | `archive/tab1a-crash-forensics.conf` | stack sentinel + periodic thread analyzer: **dead end**, each one makes the tab fault ~1 s into boot, so it is not a usable repro vehicle |
| console over the RPC CDC (tried, rejected) | `archive/tab1a-console-over-usb.conf` + `.overlay` | negative result kept so nobody retries it: the composite enumerates but macOS binds no CDC interface, so there is no `/dev/cu` node to read. The tab's console stays on UART0/P1 |

## The one rule these experiments ran on

The panel has no reset line, so **a USB unplug is its only reset**: a picture
that survives a reflash is a picture the new firmware never touched, and a
polluted panel (stray sleep commands) misbehaves even under good commands.
