# ESP32 toolchain (Espressif cross compilers)

The ESP32-C3 / ESP32-S3 builds use Espressif's cross compilers through
Zephyr's `cross-compile` variant — the Zephyr SDK here
(`/opt/zephyr-sdk-1.0.1`) ships `xtensa-espressif_esp32s3_zephyr-elf` but
**no riscv32 toolchain**, so the C3 needs the Espressif `riscv32-esp-elf`
compiler, and the matched 12.2.0 pair keeps both architectures consistent.
This document is the reproducible install record.

## Why these exact toolchains, and version 12.2.0

Zephyr's toolchain layer requires **exact per-SoC toolchain names**
(`CROSS_COMPILE_TARGET_<arch>_<soc>`: `riscv32-esp-elf` for the C3,
`xtensa-esp32s3-elf` for the S3 — `<name>/bin/<name>-gcc` must exist).
Espressif's newer releases (13.x+) ship a **unified** `xtensa-esp-elf` whose
binary names do not match; the last release with the separate
`xtensa-esp32s3-elf` toolchain is **`esp-12.2.0_20230208`** (the set from
ESP-IDF v5.1). The legacy `ZEPHYR_TOOLCHAIN_VARIANT=espressif` path is gone —
upstream removed the variant in Zephyr 4.4 (`d8215fe2891`); everything runs on
`cross-compile`.

Installed pair (verified building ZMK images for both SoCs against the pinned
`hal_espressif`):

- `riscv32-esp-elf-12.2.0_20230208` — ESP32-C3
- `xtensa-esp32s3-elf-12.2.0_20230208` — ESP32-S3

## Install layout

`ESPRESSIF_TOOLCHAIN_PATH` (default `/opt/espressif/tools`; `setup-dev.sh`
writes the export into `~/.zshrc`) directly contains the toolchain dirs —
the tarballs extract to exactly the names Zephyr wants:

```
/opt/espressif/tools/
├── riscv32-esp-elf/bin/riscv32-esp-elf-gcc ...
└── xtensa-esp32s3-elf/bin/xtensa-esp32s3-elf-gcc ...
```

Reproducible install (aarch64 host; substitute `-x86_64-linux-gnu` + the
x86_64 checksums below on x86_64):

```sh
set -euo pipefail
TC=/opt/espressif/tools
VER=12.2.0_20230208
BASE="https://github.com/espressif/crosstool-NG/releases/download/esp-${VER}"
mkdir -p "$TC"

curl -fL -o riscv32-esp-elf.tar.xz     "$BASE/riscv32-esp-elf-${VER}-aarch64-linux-gnu.tar.xz"
curl -fL -o xtensa-esp32s3-elf.tar.xz  "$BASE/xtensa-esp32s3-elf-${VER}-aarch64-linux-gnu.tar.xz"

# checksums from ESP-IDF v5.1 tools/tools.json
echo "aefbf1e6f2c91a10e8995399d2003502e167e8c95e77f40957309e843700906a  riscv32-esp-elf.tar.xz"    | sha256sum -c -
echo "30a1fed3ab6341feb1ae986ee55f227df6a594293ced13c65a0136eb4681087d  xtensa-esp32s3-elf.tar.xz" | sha256sum -c -

tar -xJf riscv32-esp-elf.tar.xz     -C "$TC"
tar -xJf xtensa-esp32s3-elf.tar.xz  -C "$TC"
```

x86_64 checksums (same manifest):

| file | sha256 (x86_64) |
| --- | --- |
| `riscv32-esp-elf-12.2.0_20230208-x86_64-linux-gnu.tar.xz` | `21694e5ee506f5e52908b12c6b5be7044d87cf34bb4dfcd151d0a10ea09dedc1` |
| `xtensa-esp32s3-elf-12.2.0_20230208-x86_64-linux-gnu.tar.xz` | `29b5ea6b30d98231f0c17f2327404109e0abf59b48d0f2890d9d9899678a89a3` |

## Using the toolchain

**Prefer the wrapper scripts** — `esp-port/build_zmk_c3.sh`,
`build_zmk_s3.sh`, `build_cobantab1a.sh`, `build_esp32.sh` (fixtures/samples)
set all of this up. They always build `-p always` (pristine) and apply
`fixtures/usb-console.overlay` for the SuperMini samples (no UART0 bridge —
without it the monitor shows nothing; see `fixtures/flash-monitor-runbook.md`).

The manual invocation, per build — **never export these globally**: ARM ZMK
boards still build with the Zephyr SDK, and a global
`ZEPHYR_TOOLCHAIN_VARIANT` would break them:

```sh
export ZEPHYR_TOOLCHAIN_VARIANT=cross-compile
export CROSS_COMPILE=riscv32-esp-elf-          # S3: xtensa-esp32s3-elf-
west build -b <board> -p always -d <dir> ... \
  -- -DTOOLCHAIN_HOME=$ESPRESSIF_TOOLCHAIN_PATH/riscv32-esp-elf/bin
```

Traps, all measured:

- **A stale CMake cache pins the variant.** `ZEPHYR_TOOLCHAIN_VARIANT` is
  read with precedence **cache > environment** (`zephyr_get()`,
  `zephyr/cmake/modules/extensions.cmake`): a dir first configured with the
  SDK toolchain keeps looking for SDK compilers regardless of the
  environment. Delete the build dir (hence `-p always`).
- **`TOOLCHAIN_HOME` is not read from the environment** by the cross-compile
  variant — pass `-DTOOLCHAIN_HOME=<bin dir>` (the dir directly containing
  `<prefix>gcc`).
- **Do not pass `-DCROSS_COMPILE=<prefix>`**: the cache variable is typed
  `PATH`, so a relative prefix resolves against the source dir. Pass it via
  the environment only.

Hardware verification records: the flash-monitor transcripts were removed in
the 2026-12 cleanup — git history keeps them
(`esp-port/test-results/00-{c3,s3}-001-flash-monitor.md`: philosophers on both
SuperMinis, console via USB-Serial/JTAG, esptool v5.4 from macOS).
