#!/bin/sh
# a19 WP1 step 3c (bench): price the HOST core's internal-SRAM levers one at a time, so a
# re-split decision is made from numbers instead of from hope.
#
# The host is the side that is actually tight: 5,672 B free against core 1's 15,344
# (findings doc §WP1 step 1), and every byte core 1's block grows costs the host 1:1. The
# AMP pair cannot fund a UI core that needs 16 KiB of headroom until someone on core 0
# gives DRAM up, so "who gives it up, and what does it cost" has to be a measured table.
#
#   ./tab1a-price-host-dram.sh [variant ...]    # default: base heap32 macros8 slim
#
#   base     the host exactly as ./build.sh tab1a-amp-probe builds it (the reference)
#   heap32   CONFIG_HEAP_MEM_POOL_SIZE 65536 -> 32768   (the system heap, 65,620 B in .bss)
#   macros8  CONFIG_ZMK_DYNAMIC_MACROS_COUNT 16 -> 8    (dynamic_macros, 28,672 B in .bss)
#   slim     both together
#
# These are PRICEINGS, not recommendations. Each one removes capacity a product feature
# uses, and whether the smaller value is *safe* is a runtime question: the heap's peak
# usage under BT + settings + Studio is measured on the bench (`kernel heap usage` with
# CONFIG_SYS_HEAP_RUNTIME_STATS), not here. Nothing this script builds is flashed.
#
# What is deliberately NOT priced here, because it is not a Kconfig:
#   staging_mem  16,384 B — Studio asset-upload ring (app/src/studio/asset_upload.c:70,
#                STAGING_SIZE). Reclaiming it is a source change that has to keep the RPC
#                chunk window in mind, i.e. a decision, not a flag.
#   dma_config_0  8,024 B — GDMA descriptor storage; must stay internal and
#                cache-line-aligned (findings doc §"Who holds internal SRAM today").

set -u

here=$(cd "$(dirname "$0")" && pwd)
zmk=$(cd "$here/../.." && pwd)
logs="$zmk/build/price-host-dram"

cd "$zmk"
mkdir -p "$logs"
export ESPRESSIF_TOOLCHAIN_PATH="${ESPRESSIF_TOOLCHAIN_PATH:-$HOME/.local/share/espressif-tools}"

build() { # $1 = variant, remaining args = extra conf fragments
  variant="$1"
  shift
  dir="build/cobantab1a-host-price-$variant"
  echo "=== $variant -> $dir (log: $logs/$variant.log)"
  # Same fragments ./build.sh tab1a-amp-probe uses for the host image, so `base` reproduces
  # the budget table's numbers and the others differ by exactly one knob.
  BUILD_DIR_OVERRIDE="$dir" \
    sh esp-port/build_cobantab1a.sh \
      -C "$here/tab1a-amp-procpu.conf" \
      -C "$here/tab1a-amp-benchcon-usj.conf" \
      -C "$here/tab1a-amp-crumb.conf" \
      -C "$here/tab1a-psram-probe.conf" \
      -O "$here/tab1a-amp.overlay" \
      -O "$here/tab1a-amp-benchcon-usj.overlay" \
      "$@" > "$logs/$variant.log" 2>&1
  echo "    exit=$?"
}

for variant in ${*:-base heap32 macros8 slim}; do
  case "$variant" in
    base)
      build base
      ;;
    heap32)
      build heap32 -M "-DCONFIG_HEAP_MEM_POOL_SIZE=32768"
      ;;
    macros8)
      build macros8 -M "-DCONFIG_ZMK_DYNAMIC_MACROS_COUNT=8"
      ;;
    slim)
      build slim -M "-DCONFIG_HEAP_MEM_POOL_SIZE=32768" -M "-DCONFIG_ZMK_DYNAMIC_MACROS_COUNT=8"
      ;;
    *)
      echo "unknown variant: $variant (want base, heap32, macros8 or slim)" >&2
      exit 2
      ;;
  esac
done

echo
echo "=== verdict (free bytes at the top of the host's block, physical)"
for variant in ${*:-base heap32 macros8 slim}; do
  elf="build/cobantab1a-host-price-$variant/zephyr/zmk.elf"
  if [ -f "$elf" ]; then
    printf '%-8s ' "$variant"
    python3 "$here/tab1a-sram-budget.py" "$elf" --top 1 2>/dev/null |
      grep -E "FREE AT THE TOP" | sed -E 's/^ +//' | head -1
  else
    printf '%-8s no image — ' "$variant"
    over=$(grep -ohE "region .[a-z0-9_]+. overflowed by [0-9]+ bytes" "$logs/$variant.log" 2>/dev/null |
      head -1)
    echo "${over:-see $logs/$variant.log}"
  fi
done
