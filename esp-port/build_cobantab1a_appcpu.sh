#!/bin/bash
# Build the Coban Tab 1a APPCPU (core 1) image (a19). Companion of
# build_cobantab1a.sh (which builds the PROCPU image that loads this one
# from the `image-0-appcpu` partition at 0xbb0000 (64K-aligned, a hard
# requirement — see esp32s3-mp.c and the partitions dtsi).
#
# Usage (works from anywhere in the repo; sh or bash):
#   sh esp-port/build_cobantab1a_appcpu.sh -C esp-port/bringup/tab1a-appcpu-ui.conf
#
# Options:
#   -A, --app <dir>     App source dir, relative to the repo root
#                       (default: app — the ZMK app tree is the only core-1
#                       image this branch ships)
#   -C, --conf <file>   Extra Kconfig fragment (repeatable)
#   -O, --overlay <file>
#                       Extra devicetree overlay (repeatable)
#   -d, --build-dir <dir>
#                       Build dir (default: build/cobantab1a-appcpu)
#   -M, --cmake-arg <arg>
#                       Extra raw CMake argument (repeatable)
#   -h, --help          Show help
#
# The output zephyr.bin flashes VERBATIM into the image-0-appcpu partition
# (./flash.sh handles the order): the AMP linker already emits the 0x20
# MCUboot-pad + load header the PROCPU loader parses; it is not an ESP
# image and must not go through the image tooling. See
# esp-port/appcpu-amp-findings.md.
set -eu

INVOKE_DIR="$(pwd)"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

resolve_file() {
  case "$1" in
    /*)
      if [ -f "$1" ]; then printf '%s\n' "$1"; return 0; fi
      ;;
    *)
      if [ -f "$INVOKE_DIR/$1" ]; then printf '%s\n' "$INVOKE_DIR/$1"; return 0; fi
      if [ -f "$ROOT/$1" ]; then printf '%s\n' "$ROOT/$1"; return 0; fi
      ;;
  esac
  return 1
}

usage() {
  cat <<EOF
Usage: $(basename "$0") [options]

Options:
  -A, --app <dir>         App source dir (default: app)
  -C, --conf <file>       Extra Kconfig fragment (repeatable)
  -O, --overlay <file>    Extra devicetree overlay (repeatable)
  -d, --build-dir <dir>   Build dir
  -M, --cmake-arg <arg>   Extra raw CMake argument (repeatable)
  -h, --help              Show help

Environment:
  ESPRESSIF_TOOLCHAIN_PATH Toolchain dir (default: /opt/espressif/tools)
  ZMK_CONFIG               External ZMK config repo, only consulted when
                           building the full app tree (-A app)
EOF
}

APP_DIR="app"
BUILD_DIR=""
CONF_FILES=""
OVERLAY_FILES=""
CMAKE_ARGS=""

while [ $# -gt 0 ]; do
  case "$1" in
    -A|--app)       [ $# -ge 2 ] || { echo "ERROR: $1 needs an argument" >&2; exit 2; }; APP_DIR="$2"; shift ;;
    -C|--conf)      [ $# -ge 2 ] || { echo "ERROR: $1 needs a file argument" >&2; exit 2; }; CONF_FILES="$CONF_FILES $2"; shift ;;
    -O|--overlay)   [ $# -ge 2 ] || { echo "ERROR: $1 needs a file argument" >&2; exit 2; }; OVERLAY_FILES="$OVERLAY_FILES $2"; shift ;;
    -d|--build-dir) [ $# -ge 2 ] || { echo "ERROR: $1 needs an argument" >&2; exit 2; }; BUILD_DIR="$2"; shift ;;
    -M|--cmake-arg) [ $# -ge 2 ] || { echo "ERROR: $1 needs an argument" >&2; exit 2; }; CMAKE_ARGS="$CMAKE_ARGS $2"; shift ;;
    -h|--help)      usage; exit 0 ;;
    *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
  shift
done

BOARD=cobantab1a/esp32s3/appcpu
BUILD_DIR="${BUILD_DIR:-build/cobantab1a-appcpu}"

# ESP32 toolchain — same handling as build_cobantab1a.sh (toolchain-esp32.md):
# cross-compile variant, TOOLCHAIN_HOME via -D (no env fallback in
# gcc/generic.cmake), -p always so a stale cache cannot pin the wrong variant.
export ZEPHYR_TOOLCHAIN_VARIANT=cross-compile
export ESPRESSIF_TOOLCHAIN_PATH="${ESPRESSIF_TOOLCHAIN_PATH:-/opt/espressif/tools}"
export CROSS_COMPILE="${CROSS_COMPILE:-xtensa-esp32s3-elf-}"
export TOOLCHAIN_HOME="$ESPRESSIF_TOOLCHAIN_PATH/xtensa-esp32s3-elf/bin"
export PATH="$TOOLCHAIN_HOME:$HOME/.local/bin:$PATH"

if [ ! -x "$TOOLCHAIN_HOME/${CROSS_COMPILE}gcc" ]; then
  echo "ERROR: ESP32 toolchain not found at $ESPRESSIF_TOOLCHAIN_PATH/xtensa-esp32s3-elf" >&2
  echo "Install it first — see esp-port/toolchain-esp32.md" >&2
  exit 1
fi

EXTRA_ARGS=""
CONF_ARGS=""
OV_ARGS=""
for f in $CONF_FILES; do
  if ! f="$(resolve_file "$f")"; then
    echo "ERROR: Kconfig fragment not found: $f" >&2; exit 1
  fi
  CONF_ARGS="$CONF_ARGS;$f"
done
for f in $OVERLAY_FILES; do
  if ! f="$(resolve_file "$f")"; then
    echo "ERROR: devicetree overlay not found: $f" >&2; exit 1
  fi
  OV_ARGS="$OV_ARGS;$f"
done

# One -D per list (repeat -DEXTRA_* cache entries would overwrite each other).
[ -z "$CONF_ARGS" ] || EXTRA_ARGS="$EXTRA_ARGS -DEXTRA_CONF_FILE=${CONF_ARGS#;}"
[ -z "$OV_ARGS" ] || EXTRA_ARGS="$EXTRA_ARGS -DEXTRA_DTC_OVERLAY_FILE=${OV_ARGS#;}"

# The AMP loader parses the linker-emitted load header, not an MCUboot
# signature, and this workspace ships no mcuboot/imgtool — replace the
# default sign step with the no-op script instead of failing on it.
SIGNING_SCRIPT="$ROOT/esp-port/bringup/appcpu-signing.cmake"

# The display needs the SPI_LINES_QUAD patch before configure (idempotent,
# same as the procpu build).
sh esp-port/apply-zephyr-patches.sh

if [ "$APP_DIR" = "app" ]; then
  ZMK_CONFIG="${ZMK_CONFIG:-$(cd "$ROOT/.." && pwd)/zmk-config}"
  EXTRA_ARGS="$EXTRA_ARGS -DZMK_CONFIG=$ZMK_CONFIG"
fi

echo "=== building APPCPU image ($BOARD, app=$APP_DIR) -> $BUILD_DIR (pristine) ==="
# shellcheck disable=SC2086
west build -b "$BOARD" -d "$BUILD_DIR" -s "$APP_DIR" -p always \
  -- -DTOOLCHAIN_HOME="$TOOLCHAIN_HOME" \
     -DSIGNING_SCRIPT="$SIGNING_SCRIPT" $EXTRA_ARGS $CMAKE_ARGS

if [ "$APP_DIR" = "app" ]; then
  BIN="$BUILD_DIR/zephyr/zmk.bin"   # the ZMK app image is named zmk.*
else
  BIN="$BUILD_DIR/zephyr/zephyr.bin"
fi
echo
echo "=== $BIN ==="
# Load header magic 0xace637d3 must sit at offset 0x20 for esp32s3-mp.c.
if command -v xxd >/dev/null 2>&1; then
  xxd -s 0x20 -l 16 "$BIN"   # expect d337 e6ac (ESP_LOAD_HEADER_MAGIC)
fi

# The PROCPU loader XIP-maps this image's IROM/DROM through the flash MMU,
# whose entries address whole CONFIG_MMU_PAGE_SIZE pages and whose helper
# truncates a misaligned flash address rather than rejecting it: a partition
# off the page boundary maps the APPCPU one page early, its IRAM/DRAM load
# and entry address still look right, and core 1 dies on its first XIP fetch.
DT="$BUILD_DIR/zephyr/zephyr.dts"
PAGE=$(sed -n 's/^CONFIG_MMU_PAGE_SIZE=\(0x[0-9a-fA-F]*\).*/\1/p' "$BUILD_DIR/zephyr/.config")
OFF=$(grep -A2 'label = "image-0-appcpu"' "$DT" 2>/dev/null |
      sed -n 's/.*reg = <[[:space:]]*\(0x[0-9a-fA-F]*\).*/\1/p' | head -1)
if [ -n "$OFF" ] && [ -n "$PAGE" ] && [ $((OFF % PAGE)) -ne 0 ]; then
  echo "ERROR: image-0-appcpu at $OFF is not $PAGE aligned - the flash MMU would" \
       "map the APPCPU image one page early and core 1 would fault on its first" \
       "XIP fetch (see app/boards/others/cobantab1a/cobantab1a-partitions.dtsi)" >&2
  exit 1
fi

echo "Flash (via ./flash.sh tab1a-amp, or manually): "
echo "  ./flash.sh --file $BIN --offset ${OFF:-0xbb0000} --no-reset   # BEFORE an MBOX-enabled procpu image"
