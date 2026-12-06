#!/bin/sh
# a19 WP1 step 2 (bench): price LVGL + panel + touch on core 1, in tiers.
#
# Builds the UI image three ways so each tier's cost is attributable, and prints the
# internal-SRAM verdict for each. Nothing here is a product build: every variant uses
# the bench fragments next to this file.
#
#   ./tab1a-price-appcpu-ui.sh [variant ...]     # default: a b c
#
#   a  LVGL + panel + touch                     — the floor
#   b  a + ZMK's screen layer                   — closest to what stage 2 runs
#   c  a with core 1's block grown until `dram0_1_seg` fits, so the layout reads
#   d  b + PSRAM placement (tab1a-appcpu-psram.conf) — WP1b's payoff. LINK ONLY: that
#      fragment makes this image re-run PSRAM bring-up on a bus core 0 owns, so d is
#      never flashable; it exists to price what moves out of internal SRAM.
#
# A region overflow leaves no image (`ld.bfd` exits 1 without writing), so an
# overflowing variant is priced from its log line — which is why this script keeps
# each build's log. Variant c exists to make the composition of that overflow
# readable, and it desynchronizes the pair (its partner still carves the old
# boundary): build it, read it, never flash it. When even the pre-link leaves no
# ELF, `zephyr/zephyr_pre0.map` still has the section sizes — that is where the
# 115,512 B composition came from — and it is worth diffing two variants' maps
# before believing any shortfall moved.
#
# Read the numbers with tab1a-sram-budget.py: it folds the aliased IRAM/DRAM region
# views onto physical bytes, which the linker's own "%age Used" cannot do.

set -u

here=$(cd "$(dirname "$0")" && pwd)
zmk=$(cd "$here/../.." && pwd)
logs="$zmk/build/price-appcpu-ui"

cd "$zmk"
mkdir -p "$logs"
export ESPRESSIF_TOOLCHAIN_PATH="${ESPRESSIF_TOOLCHAIN_PATH:-$HOME/.local/share/espressif-tools}"

build() { # $1 = variant, remaining args = this variant's extra cmake args
  variant="$1"
  shift
  dir="build/cobantab1a-appcpu-price-$variant"
  echo "=== $variant -> $dir (log: $logs/$variant.log)"
  ZMK_CONFIG="$here/tab1a-appcpu-config" \
    sh esp-port/build_cobantab1a_appcpu.sh -A app -d "$dir" \
      -C "$here/tab1a-appcpu-ui.conf" \
      -C "$here/tab1a-appcpu-nocon.conf" \
      -C "$here/tab1a-amp-crumb.conf" \
      -O "$here/tab1a-amp.overlay" \
      -O "$here/tab1a-appcpu-drivers-off.overlay" \
      -O "$here/tab1a-appcpu-panel-on.overlay" \
      -M "-DSHIELD=cobantab1a" \
      "$@" > "$logs/$variant.log" 2>&1
  echo "    exit=$?"
}

for variant in ${*:-a b c}; do
  case "$variant" in
    a)
      build a -C "$here/tab1a-appcpu-lvgl.conf"
      ;;
    b)
      build b -C "$here/tab1a-appcpu-lvgl.conf" -C "$here/tab1a-appcpu-zmk-display.conf"
      ;;
    d)
      build d -C "$here/tab1a-appcpu-lvgl.conf" -C "$here/tab1a-appcpu-zmk-display.conf" \
              -C "$here/tab1a-appcpu-psram.conf"
      ;;
    c)
      # Grown past the measured shortfall (42288 B over the 72 KiB block at 2026-12-05)
      # so the image actually links and the layout becomes readable. The number is a
      # measurement target, not a design value: nothing ships with core 1 at 128 KiB.
      build c -C "$here/tab1a-appcpu-lvgl.conf" -M "-DCONFIG_ESP_APPCPU_DRAM_SIZE=0x20000"
      ;;
    *)
      echo "unknown variant: $variant (want a, b or c)" >&2
      exit 2
      ;;
  esac
done

echo
echo "=== verdict (internal SRAM, physical bytes)"
for variant in ${*:-a b c}; do
  elf="build/cobantab1a-appcpu-price-$variant/zephyr/zmk.elf"
  if [ -f "$elf" ]; then
    printf '%s  linked   ' "$variant"
    python3 "$here/tab1a-sram-budget.py" "$elf" --top 1 2>/dev/null |
      grep -E "FREE AT THE TOP" | sed -E 's/^ +//' | head -1
  else
    printf '%s  no image ' "$variant"
    over=$(grep -ohE "region .dram0_1_seg. overflowed by [0-9]+ bytes" "$logs/$variant.log" 2>/dev/null |
      head -1)
    if grep -q "IDT_LIST" "$logs/$variant.log" 2>/dev/null; then
      # Check this BEFORE any region number: an orphan means part of the image was placed
      # nowhere real, so every region figure in the same log describes an image that would
      # not boot. `dram0_1_seg overflowed by 304 bytes` next to an IDT_LIST orphan is not
      # "almost fits", it is a meaningless number (measured: variant d, 2026-12-05).
      echo "NOT A BUDGET: orphaned input section (IDT_LIST) — placement is broken, see $logs/$variant.log"
    elif [ -n "$over" ]; then
      echo "$over"
    else
      echo "see $logs/$variant.log"
    fi
  fi
done
