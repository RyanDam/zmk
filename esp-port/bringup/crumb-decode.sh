#!/bin/sh
# Decode the numbers of an AMP breadcrumb into symbols (see tab1a-amp-crumbreport.conf):
#
#   esp-port/bringup/crumb-decode.sh build/cobantab1a-amp-usb/zephyr/zmk.elf 420225de 82022ed2
#
# Feed it the `epc`/`dpc`/`exc`/`sp`/`a0`/`thr`/`stk` values of a breadcrumb line. Two
# things it does that a bare addr2line does not: an Xtensa `a0` carries bit31 as the
# call-window marker, so it is masked before resolving; and a code object answers nothing,
# so data addresses (a thread object, a stack, a heap block) are resolved from the symbol
# table with their offset instead. Addresses in the ROM range are named there, not in this
# ELF, so they resolve to nothing — that is the answer, not a broken tool.
set -eu

TOOLCHAIN=${ESPRESSIF_TOOLCHAIN_PATH:-$HOME/.local/share/espressif-tools}
CROSS="$TOOLCHAIN/xtensa-esp32s3-elf/bin/xtensa-esp32s3-elf"

if [ $# -lt 2 ] || [ ! -f "$1" ]; then
  echo "usage: $0 <file.elf> <hex address>..." >&2
  exit 2
fi

ELF=$1
shift

SYMS=$(mktemp)
trap 'rm -f "$SYMS"' EXIT
"${CROSS}-nm" -S "$ELF" | sort > "$SYMS"

for addr in "$@"; do
  addr=${addr#0x}
  label=$addr

  case $addr in
    8*)
      # Windowed ABI: a0's bit31 is the call-window marker, and the code segment's
      # high bits are not part of it, so mask the marker and restore the segment.
      v=$((0x$addr & 0x7fffffff))
      [ $v -lt $((0x40000000)) ] && v=$((v | 0x40000000))
      addr=$(printf '%08x' $v)
      label="$addr (a0)"
      ;;
  esac

  printf '%s -> ' "$label"
  hex=$addr

  case $hex in
    4000????|4001????|4002????|4003????|4004????|4005????) echo "(on-chip ROM)"; continue ;;
  esac

  code=$("${CROSS}-addr2line" -f -C -e "$ELF" "0x$hex" | tr '\n' ' ')
  case $code in
    ??*) ;;
    *) echo "$code"; continue ;;
  esac

  awk '{ print }' "$SYMS" | python3 -c "
import sys
a = int('$hex', 16)
rows = []
for line in sys.stdin:
    p = line.split()
    if len(p) != 4:
        continue
    try:
        s, sz = int(p[0], 16), int(p[1], 16)
    except ValueError:
        continue
    rows.append((s, sz, p[3]))
hit = [(s, sz, n) for s, sz, n in rows if s <= a < s + sz]
if hit:
    s, sz, n = hit[0]
    print(f'{n}+0x{a - s:x} (object, {sz} B)')
else:
    below = max([(s, n) for s, sz, n in rows if s <= a] or [(0, '?')])
    print(f'no object contains it; nearest symbol below: {below[1]}+0x{a - below[0]:x}')
"
done
