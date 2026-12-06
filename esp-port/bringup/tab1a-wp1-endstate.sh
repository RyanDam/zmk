#!/bin/sh
# a19 WP1 exit measurement (bench): build the AMP pair in the SHAPE stage 2 would run —
# the UI image with the renderer, the panel and PSRAM placement, the host with a funded
# block — and print both cores' free bytes plus the pair-consistency guard.
#
# This is the WP1 exit criterion as a command: "both images link with the WP2/WP3 feature
# set enabled with >= 16 KiB free per core, flat". It builds into its own directories and
# changes nothing about ./build.sh tab1a-amp / tab1a-amp-probe, which stay the stage-1
# shape. Nothing here is flashable-as-shipped: the UI image carries the PSRAM fragment
# whose header explains why it must not boot until the controller-init question is settled.
#
#   ./tab1a-wp1-endstate.sh [APPCPU_IRAM_SIZE] [APPCPU_DRAM_SIZE]
#       defaults: 0x8000 0xF000   (a 92 KiB block for core 1)
#
# Why those defaults: the renderer's internal need on core 1 is 73,464 B *once its two big
# buffers are placed outside internal SRAM* (variant `d`: `.dram0.*` sections total 73,464 B
# with `.ext_ram.bss` 307,200 B and `.lvgl_buf` 30,720 B allocated elsewhere), so 92 KiB is
# the smallest 4 KiB step that leaves a 16 KiB margin. Every byte of that block comes off
# the host's block 1:1, so the host fragments carry the DRAM shed that pays for it — priced
# by tab1a-price-host-dram.sh.
#
# Read the UI-image result as a prediction, not a pass: that 73,464 B is conditional on
# placement, and placement does not work on this image yet. `CONFIG_ESP_SPIRAM` + a sized
# `psram0` node do NOT give the secondary image a PSRAM region — its generated MEMORY is
# still only `iram0_1_seg` + `dram0_1_seg`, so `.ext_ram.bss` and `.lvgl_buf` are orphans
# (IDT_LIST) and this script says so instead of quoting a byte count. See the findings doc
# §"WP1b: the secondary image has no PSRAM region at all".

set -u

here=$(cd "$(dirname "$0")" && pwd)
zmk=$(cd "$here/../.." && pwd)
logs="$zmk/build/wp1-endstate"
appcpu_iram="${1:-0x8000}"
appcpu_dram="${2:-0xF000}"

cd "$zmk"
mkdir -p "$logs"
export ESPRESSIF_TOOLCHAIN_PATH="${ESPRESSIF_TOOLCHAIN_PATH:-$HOME/.local/share/espressif-tools}"

carve="-M -DCONFIG_ESP_APPCPU_IRAM_SIZE=$appcpu_iram -M -DCONFIG_ESP_APPCPU_DRAM_SIZE=$appcpu_dram"

echo "=== UI image (core 1): renderer + panel + touch + screens, PSRAM placed"
ZMK_CONFIG="$here/tab1a-appcpu-config" \
  sh esp-port/build_cobantab1a_appcpu.sh -A app -d build/cobantab1a-wp1-appcpu \
    -C "$here/tab1a-appcpu-ui.conf" \
    -C "$here/tab1a-appcpu-nocon.conf" \
    -C "$here/tab1a-amp-crumb.conf" \
    -C "$here/tab1a-appcpu-lvgl.conf" \
    -C "$here/tab1a-appcpu-zmk-display.conf" \
    -C "$here/tab1a-appcpu-psram.conf" \
    -O "$here/tab1a-amp.overlay" \
    -O "$here/tab1a-appcpu-drivers-off.overlay" \
    -O "$here/tab1a-appcpu-panel-on.overlay" \
    -M "-DSHIELD=cobantab1a" \
    $carve > "$logs/appcpu.log" 2>&1
echo "    exit=$?"

echo "=== host image (core 0): same block carve, priced DRAM shed"
BUILD_DIR_OVERRIDE=build/cobantab1a-wp1-host \
  sh esp-port/build_cobantab1a.sh \
    -C "$here/tab1a-amp-procpu.conf" \
    -C "$here/tab1a-amp-benchcon-usj.conf" \
    -C "$here/tab1a-amp-crumb.conf" \
    -C "$here/tab1a-psram-probe.conf" \
    -M "-DCONFIG_ZMK_DYNAMIC_MACROS_COUNT=8" \
    -M "-DCONFIG_HEAP_MEM_POOL_SIZE=32768" \
    -O "$here/tab1a-amp.overlay" \
    -O "$here/tab1a-amp-benchcon-usj.overlay" \
    $carve > "$logs/host.log" 2>&1
echo "    exit=$?"

echo
echo "=== WP1 exit measurement (block = $appcpu_iram + $appcpu_dram)"
for d in cobantab1a-wp1-host cobantab1a-wp1-appcpu; do
  elf="build/$d/zephyr/zmk.elf"
  if [ -f "$elf" ]; then
    printf '%-26s ' "$d"
    python3 "$here/tab1a-sram-budget.py" "$elf" --top 1 2>/dev/null |
      grep -E "FREE AT THE TOP" | sed -E 's/^ +//' | head -1
  else
    printf '%-26s no image — ' "$d"
    log="$logs/${d##*-}.log"
    if grep -q "IDT_LIST" "$log" 2>/dev/null; then
      # An orphan means a section was placed nowhere real, so no region figure in that log
      # describes a bootable image. Report the placement failure, never the byte count.
      echo "NOT A BUDGET: orphaned input section (IDT_LIST) — see $log"
    else
      over=$(grep -ohE "region .[a-z0-9_]+. overflowed by [0-9]+ bytes" "$log" 2>/dev/null |
        head -1)
      echo "${over:-see $log}"
    fi
  fi
done

echo
host_elf="$zmk/build/cobantab1a-wp1-host/zephyr/zmk.elf"
appcpu_elf="$zmk/build/cobantab1a-wp1-appcpu/zephyr/zmk.elf"
if [ -f "$host_elf" ] && [ -f "$appcpu_elf" ]; then
  python3 "$here/tab1a-sram-budget.py" "$host_elf" "$appcpu_elf" 2>/dev/null |
    sed -n '/AMP pair consistency/,$p'
else
  # No pair check without both images: the boundary guard compares two links, and while
  # the secondary image has no PSRAM region the UI link fails on purpose.
  echo "pair guard skipped: both images must link (see the UI image's verdict above)"
fi
