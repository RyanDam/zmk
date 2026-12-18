# Flash / monitor / recovery runbook (ESP32-C3 & ESP32-S3 SuperMini)

Per-board flash/monitor/recovery procedure for the C3/S3 SuperMini fixtures.
All steps verified once; the flash-monitor records are in git history
(pre-cleanup `esp-port/test-results/`).
The everyday path is the wrapper scripts (`esp-port/build_esp32.sh`,
`build_zmk_c3.sh`, `build_zmk_s3.sh`) — they set the toolchain env, build
`-p always`, and apply the console overlay below.

Prerequisites:

- Toolchain: `../toolchain-esp32.md` (Espressif 12.2.0 cross compilers via
  `cross-compile`; the legacy `espressif` variant was removed in Zephyr 4.4).
  Per-build env only — never global (ARM boards use the Zephyr SDK).
- A USB-C **data** cable (SuperMini bundles ship charge-only ones — verify a
  device node appears on plug).
- Run builds from the **workspace root** (dir containing `.west`): `west
  build` resolves the sample path against the cwd, so `samples/hello_world`
  from `app/` fails.

## Console routing (the one gotcha on both boards)

Devkitc board defs route the Zephyr console to UART0 (C3: GPIO21, S3: GPIO43),
which the SuperMini does **not** bridge to USB — and the S3 devkitc def
*explicitly disables* the `usb_serial` node. So builds must apply
`esp-port/fixtures/usb-console.overlay` (absolute path in
`-DEXTRA_DTC_OVERLAY_FILE`), which moves console + shell to the USB
Serial/JTAG CDC — the same port used for flashing. Without it, `west monitor`
on the USB port shows nothing.

```sh
sh esp-port/build_esp32.sh --board c3 --sample philosophers --flash
# manual equivalent (devkitc boards carry the samples; supermini boards are
# used for the ZMK fixture builds in build_zmk_c3/s3.sh):
west build -b esp32c3_devkitc/esp32c3 -p always -d build/c3-hello \
  zephyr/samples/hello_world \
  -- -DEXTRA_DTC_OVERLAY_FILE=$PWD/esp-port/fixtures/usb-console.overlay
west flash -d build/c3-hello          # or: esptool --port <node> write-flash 0x0 <bin>
west monitor -d build/c3-hello        # or: screen /dev/cu.usbmodemXXXX 115200
```

- **`hello_world` prints once, at boot** — for monitor checks use
  `philosophers` (continuous; output resumes after a reset with no boot
  moment to catch).
- **A reset kills the monitor:** the chip's USB Serial/JTAG re-enumerates and
  the tty vanishes; re-attach. (A UART0 + USB-UART bridge connection survives
  resets.)
- esptool from another host / plain `screen` on the CDC node are the verified
  macOS paths (esptool v5.4).

## Per-chip facts

| | ESP32-C3 SuperMini (FN4) | ESP32-S3 SuperMini (FH4R2) |
|---|---|---|
| USB / flash path | Serial/JTAG GPIO18/19 | Serial/JTAG GPIO19/20 |
| esptool reports | QFN32 rev v0.4, 4 MB XMC, 40 MHz crystal, USB mode USB-Serial/JTAG | QFN56 rev v0.2, dual core + LP 240 MHz, 4 MB XMC + 2 MB PSRAM (AP_3v3), USB mode USB-Serial/JTAG |
| download mode | hold **BOOT** (GPIO9), pulse RESET, release BOOT | hold **BOOT** (GPIO0), pulse RESET |
| recovery console | UART0 GPIO20/21 (default; the fixture takes them — `fixtures/matrix-fixture.md`) | UART0 **GPIO43/44 — kept free as the recovery console**; wire TX→RXI/RX→TXI of a 3.3 V UART bridge, 115200; ROM loader + Zephyr console fall back to UART0 when Serial/JTAG is unresponsive |
| dual-core | — | board targets need a core qualifier: `esp32s3_devkitc/esp32s3/procpu` (= core 0) |

`USB_PHY_SEL` is never written on dev boards (read-only `esptool efuse
summary` when in doubt); the internal PHY is in use on both units.
