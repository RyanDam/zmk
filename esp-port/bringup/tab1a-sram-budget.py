#!/usr/bin/env python3
"""a19 WP1 bench helper: what internal SRAM an ESP32-S3 image really leaves free.

The linker's `Region Info` table cannot answer the AMP question. On this SoC the
internal SRAM is one physical array seen through two buses, and Zephyr's ESP32-S3
linker script fills it **from one end**: an image's `.iram0.*` goes in first, then its
`.dram0.*` continues immediately after, in the same bytes seen through the other bus.
(a19 WP1, measured: appcpu `.iram0.text` ends at 0x403c7a30 and `.dram0.data` starts at
0x3fcd7a40 = that address minus the 0x6f0000 bus offset.) So a region's "% used" is
worthless on its own — `iram0_1_seg` and `dram0_1_seg` both report the length of the
whole block, and the two used figures add up to more memory than exists.

So fold every section onto its physical address (subtracting the bus offset), place
them in the block, and report the one number that matters: bytes free at the top of the
physical block. Then name the objects that put the top where it is, because that is what
decides whether the fix is "move it to PSRAM" or "make it smaller".

Reads a linked image. A region overflow leaves no ELF at all (`ld.bfd` exits 1 without
writing the output — measured), so an overflowing build is priced from its log line,
`region 'dram0_1_seg' overflowed by N bytes`. To see what such an overflow is made of,
build once with the region grown until it links and measure that; that build's pair
partner still carves the old boundary, so it is never flashed.

  ./tab1a-sram-budget.py                        # the AMP pair, from ../../build
  ./tab1a-sram-budget.py path/to/zmk.elf ...     # or any images
  ./tab1a-sram-budget.py --top 20                # more contributors per block
"""

import argparse
import os
import re
import subprocess
import sys

# An IRAM-bus address and the same cell on the data bus differ by exactly this.
IRAM_DRAM_OFFSET = 0x006F0000
# PSRAM is reached through the MMU-backed external window; `ext_ram`/`ext_dram` sections live here.
PSRAM_LO, PSRAM_HI = 0x3C000000, 0x3E000000


def tool(name):
    """Path to a binutils tool, using the same convention as build.sh."""
    from shutil import which

    home = os.environ.get("ESPRESSIF_TOOLCHAIN_PATH", os.path.expanduser("~/.local/share/espressif-tools"))
    for candidate in (which(name),
                      os.path.join(home, "xtensa-esp32s3-elf", "bin", name)):
        if candidate and os.path.exists(candidate):
            return candidate
    return name


READER = tool("xtensa-esp32s3-elf-readelf")

INTERNAL_LO, INTERNAL_HI = 0x3FC00000, 0x40400000


def run(cmd):
    found = subprocess.run(cmd, capture_output=True, text=True)
    if found.returncode != 0:
        sys.exit(f"{cmd[0]} failed: {found.stderr.strip() or 'is it on PATH?'}")
    return found.stdout


def blocks_from_map(map_path):
    """(name, org, length) from a linker map's `Memory Configuration` table.

    Plain hex from the linker, not the symbolic arithmetic in linker.cmd.
    """
    text = open(map_path, errors="replace").read()
    head = text.index("Memory Configuration")
    body = text[head:text.index("Linker script and memory map", head)]
    out = []
    for line in body.splitlines():
        parts = line.split()
        if len(parts) != 4 or not parts[1].startswith("0x"):
            continue
        name, org, ln = parts[0], int(parts[1], 16), int(parts[2], 16)
        if name in {"FLASH", "IDT_LIST", "*default*"}:
            continue
        out.append((name, org, ln))
    return out


def sections(elf_path):
    """(name, addr, size) for every allocated section, from the section headers."""
    out = []
    for line in run([READER, "-W", "-S", elf_path]).splitlines():
        m = re.match(r"\s*\[\s*\d+\]\s+(\S+)\s+(\S+)\s+([0-9a-f]{8,16})\s+[0-9a-f]+\s+([0-9a-f]+)",
                     line)
        if m:
            out.append((m.group(1), int(m.group(3), 16), int(m.group(4), 16), m.group(2)))
    return out


def symbols(elf_path):
    """(name, size, section) per defined symbol.

    Section indices come from the same `readelf` dump as the section table, so a symbol
    can be attributed to the section — and therefore the physical block — it was placed
    in. `nm`'s type letter cannot do this: it does not distinguish internal SRAM from
    PSRAM, and on this SoC that is the whole question.
    """
    index_to_name = {}
    for line in run([READER, "-W", "-S", elf_path]).splitlines():
        m = re.match(r"\s*\[\s*(\d+)\]\s+(\S+)", line)
        if m:
            index_to_name[int(m.group(1))] = m.group(2)

    out = []
    for line in run([READER, "-W", "-s", elf_path]).splitlines():
        m = re.match(r"\s*\d+:\s+([0-9a-f]+)\s+(0x[0-9a-f]+|\d+)\s+\S+\s+\S+\s+\S+\s+(\S+)"
                     r"\s+(\S+)", line)
        if not m:
            continue
        # readelf prints a size in decimal up to 99999 and switches to `0x` hex above it,
        # so a parser that only accepts digits silently loses every buffer 100 KB or
        # larger — which is precisely the class of symbol that decides a memory budget.
        size = int(m.group(2), 0)
        ndx, name = m.group(3), m.group(4)
        if size == 0 or not ndx.isdigit():
            continue
        out.append((name, size, index_to_name.get(int(ndx), "?")))
    return out


def psram_sections(elf_path):
    """Sections the linker put in PSRAM, by NAME.

    Not by address: on this SoC the flash MMU window and PSRAM share the 0x3c000000
    virtual range, so an address filter sweeps in all of `.flash.rodata` and reports a few
    megabytes of "PSRAM" that is really code. The names the ESP linker script collects into
    PSRAM are `.ext_ram.data` / `.ext_ram.bss` (which is where `.lvgl_buf` and friends land
    too); `.ext_ram.dummy` is the linker's own reservation and is excluded — it is the
    same trick `.dram0.dummy` plays, and counting it would charge reserved space as used.

    Worth printing even though PSRAM is not the scarce resource: a buffer declared
    `Z_GENERIC_SECTION(.ext_ram.bss)` lands here only when the image builds PSRAM support,
    and silently becomes internal SRAM when it does not. "0 B placed" on an image that
    declares PSRAM buffers is the whole symptom of `../appcpu-amp-findings.md`
    §"Step 2 finding".
    """
    out = []
    for name, addr, size, kind in sections(elf_path):
        if not size or "dummy" in name:
            continue
        # By name, not address: the flash MMU window and PSRAM share 0x3c000000, so an
        # address filter reports megabytes of code as "PSRAM". These names are the
        # PSRAM-destined contract — the ESP/Zephyr scripts collect `.ext_ram.*` and
        # `.lvgl_*` into it, and `linker/appcpu-psram.ld` gives the secondary image a
        # single named slice of its own.
        if name.startswith((".ext_ram", ".lvgl_buf", ".lvgl_heap", ".appcpu_ext_ram")):
            out.append((name, addr, size))
    return out


def psram_symbols(elf_path, section_names):
    return [(n, s) for n, s, sec in symbols(elf_path) if sec in section_names]


def phys(addr):
    """The data-bus address of an internal-SRAM byte, whichever bus names it."""
    if addr >= 0x40000000:
        return addr - IRAM_DRAM_OFFSET
    return addr


def report(elf_path, regions, top):
    blocks = {}
    projections = {}
    for name, addr, size, kind in sections(elf_path):
        if size == 0 or not (INTERNAL_LO <= phys(addr) < INTERNAL_HI):
            continue
        for rname, org, ln in regions:
            if org <= addr < org + ln:
                # `.dram0.dummy` is how the linker script keeps DRAM data off the bytes
                # `.iram0.*` already took in the same physical block: it advances the DRAM
                # location counter by however much IRAM used, and occupies nothing itself.
                # Counting it as memory would double-count that IRAM usage.
                (projections if name.endswith(".dummy") else
                 blocks).setdefault(rname, []).append((phys(addr), size, name, kind))
                break

    print(f"\n=== {elf_path}")
    if not blocks:
        print("  no internal SRAM sections")
        return

    # Regions whose physical spans touch are the same bytes seen through two buses, so
    # they get one report. Folded by transitive overlap: there are only a few regions.
    spans = {name: (phys(org), phys(org) + ln) for name, org, ln in regions if name in blocks}
    groups = []
    for name in spans:
        for group in groups:
            if any(spans[g][0] < spans[name][1] and spans[name][0] < spans[g][1]
                   for g in group):
                group.append(name)
                break
        else:
            groups.append([name])
    merged = True
    while merged:
        merged = False
        for a in list(groups):
            for b in list(groups):
                if a is not b and any(spans[x][0] < spans[y][1] and spans[y][0] < spans[x][1]
                                      for x in a for y in b):
                    a.extend(b)
                    groups.remove(b)
                    merged = True

    for group in groups:
        items = sorted(it for n in group for it in blocks[n])
        projections_in = sorted(it for n in group for it in projections.get(n, []))
        lo_block = min(spans[n][0] for n in group)
        hi_block = max(spans[n][1] for n in group)
        lo_used = min(a for a, _, _, _ in items)
        hi_used = max(a + s for a, s, _, _ in items)
        section_bytes = sum(s for _, s, _, _ in items)

        print(f"\n  {'+'.join(group)}  (one physical block, two bus views)")
        print(f"    block {lo_block:#010x}..{hi_block:#010x}  "
              f"({(hi_block - lo_block) // 1024} KiB physical)")
        print(f"    used  {lo_used:#010x}..{hi_used:#010x}  "
              f"({(hi_used - lo_used) / 1024:.1f} KiB spanned, "
              f"{section_bytes / 1024:.1f} KiB of real sections)")
        print(f"    ** FREE AT THE TOP OF THE BLOCK: {hi_block - hi_used} B "
              f"({(hi_block - hi_used) / 1024:.1f} KiB) **")

        cursor = lo_used
        for addr, size, name, kind in items:
            if addr > cursor:
                print(f"      {cursor:#010x} .. {addr:#010x}  hole of {addr - cursor} B")
            flag = " (NOBITS)" if kind == "NOBITS" else ""
            print(f"      {addr:#010x} +{size:#08x} {name}{flag}")
            cursor = max(cursor, addr + size)
        for addr, size, name, _kind in projections_in:
            print(f"      {addr:#010x} +{size:#08x} {name} "
                  f"(linker's projection of IRAM usage into the data-bus region: "
                  f"occupies nothing, already counted above)")

        collisions = [(x, y) for i, x in enumerate(items) for y in items[i + 1:]
                      if x[0] < y[0] + y[1] and y[0] < x[0] + x[1]]
        for x, y in collisions:
            print(f"      !! {x[2]} and {y[2]} overlap by "
                  f"{min(x[0] + x[1], y[0] + y[1]) - max(x[0], y[0])} B")

        in_block = {name for _, _, name, _ in items}
        mine = [(n, s, sec) for n, s, sec in symbols(elf_path) if sec in in_block]
        print(f"    biggest symbols inside this block ({sum(s for _, s, _ in mine)} B named "
              f"of {section_bytes} B placed — the shrink / move-to-PSRAM candidates):")
        for name, size, sec in sorted(mine, key=lambda kv: -kv[1])[:top]:
            print(f"      {size:8d} B  {name}  [{sec}]")

    placed = psram_sections(elf_path)
    total = sum(size for _, _, size in placed)
    print(f"  PSRAM placed: {total} B in {', '.join(n for n, _, _ in placed) or 'nothing'}")
    if total == 0:
        print("    (0 B: this image has no PSRAM placement at all — a `.ext_ram.bss` buffer "
              "declared here is internal SRAM, or an orphaned section)")
    else:
        for name, size in sorted(psram_symbols(elf_path, {n for n, _, _ in placed}),
                                 key=lambda kv: -kv[1])[:4]:
            print(f"      {size:8d} B  {name}")


def pair_check(host_elf, appcpu_elf):
    """The AMP pair must agree on where core 1's RAM starts.

    Both images carry the same CONFIG_ESP_APPCPU_* values, and they are duplicated by
    hand across two build invocations. Get them out of step and the host writes into
    what core 1 believes is its own heap: no link error, no crash signature, just two
    images sharing bytes. So compare the boundary the linker actually used, and the
    settings that produced it.
    """
    print("\n=== AMP pair consistency")
    ok = True

    def regions_of(elf):
        return dict((n, (o, l)) for n, o, l in blocks_from_map(
            os.path.join(os.path.dirname(elf), "zmk.map")))

    try:
        host, appcpu = regions_of(host_elf), regions_of(appcpu_elf)
        host_top = host["dram0_0_seg"][0] + host["dram0_0_seg"][1]
        appcpu_org = appcpu["dram0_1_seg"][0]
        if host_top == appcpu_org:
            print(f"  boundary agrees: host ends and APPCPU starts at {host_top:#010x}")
        else:
            ok = False
            print(f"  MISMATCH: host dram0_0_seg ends {host_top:#010x}, "
                  f"APPCPU dram0_1_seg starts {appcpu_org:#010x} "
                  f"({appcpu_org - host_top:+d} B apart) — the two images alias")
    except KeyError as exc:
        ok = False
        print(f"  no {exc} in one of the images: is this a host+APPCPU pair?")

    settings = []
    for elf in (host_elf, appcpu_elf):
        config = os.path.join(os.path.dirname(elf), ".config")
        try:
            lines = open(config, errors="replace").read().splitlines()
        except OSError:
            continue
        settings.append({ln for ln in lines if "CONFIG_ESP_APPCPU_" in ln})
    owned = []
    for elf in (host_elf, appcpu_elf):
        placed = psram_sections(elf)
        owned.append((elf, sum(size for _, _, size in placed)))
    def psram_span(elf):
        placed = psram_sections(elf)
        if not placed:
            return None
        lo = min(a for _, a, _ in placed)
        # `.appcpu_ext_ram` is one section whose size is the whole slice, so top = max(end)
        # over (addr + size); a name-based list can hold overlapping families, hence max.
        hi = max(a + s for _, a, s in placed)
        return lo, hi

    spans = [(e, psram_span(e)) for e in (host_elf, appcpu_elf)]
    if all(sp for _, sp in spans):
        (helf, (hlo, hhi)), (aelf, (alo, ahi)) = spans
        if alo < hhi:
            print(f"  WARNING the UI image's PSRAM slice starts at 0x{alo:08x}, below the "
                  f"host image's PSRAM top 0x{hhi:08x} — the two images would share bytes "
                  f"(host slice 0x{hlo:08x}..0x{hhi:08x})")
        else:
            print(f"  PSRAM slices disjoint: host 0x{hlo:08x}..0x{hhi:08x}, "
                  f"UI 0x{alo:08x}..0x{ahi:08x} ({(alo - hhi) // 1024} KiB gap)")

    if len(owned) == 2 and (owned[0][1] > 0) != (owned[1][1] > 0):
        def label(elf):
            return os.path.basename(os.path.dirname(os.path.dirname(elf)))
        for elf, placed in owned:
            print(f"  NOTE PSRAM ownership differs: {label(elf)} places {placed} B in PSRAM")
        print("        On the image that places 0 B, a `Z_GENERIC_SECTION(.ext_ram.bss)` "
              "buffer is internal SRAM instead (or an orphaned section, which `ld` reports "
              "as IDT_LIST) — so its internal figure is not comparable with the other "
              "image's until placement is settled: see tab1a-appcpu-psram.conf")

    if len(settings) == 2 and settings[0] != settings[1]:
        ok = False
        print("  CONFIG_ESP_APPCPU_* differs between the images:")
        for line in sorted(settings[0].symmetric_difference(settings[1])):
            print(f"    {line}")
    elif len(settings) == 2:
        print("  CONFIG_ESP_APPCPU_* identical on both images")

    return ok


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    build = os.path.join(here, "..", "..", "build")
    default = [os.path.join(build, b, "zephyr", "zmk.elf")
               for b in ("cobantab1a-amp", "cobantab1a-appcpu")]

    ap = argparse.ArgumentParser()
    ap.add_argument("elfs", nargs="*", default=default)
    ap.add_argument("--top", type=int, default=12)
    args = ap.parse_args()

    for elf in args.elfs:
        map_path = os.path.join(os.path.dirname(elf), "zmk.map")
        if not os.path.exists(elf):
            print(f"missing ELF: {elf}", file=sys.stderr)
            return 1
        if not os.path.exists(map_path):
            print(f"missing map for region sizes: {map_path}", file=sys.stderr)
            return 1
        report(elf, blocks_from_map(map_path), args.top)

    # Two images with the AMP region names: the boundary check is the point of running
    # them together, and a mismatch must fail loudly rather than scroll by.
    # Detect the pair by the regions the linkers actually used, not by directory names:
    # the AMP pair is whatever contributes dram0_0_seg together with dram0_1_seg, and the
    # measurement scripts build such a pair under their own names.
    def has_region(elf, name):
        try:
            return name in dict((n, (o, l)) for n, o, l in
                                blocks_from_map(os.path.join(os.path.dirname(elf), "zmk.map")))
        except OSError:
            return False

    hosts = [e for e in args.elfs if has_region(e, "dram0_0_seg")]
    appcpus = [e for e in args.elfs if has_region(e, "dram0_1_seg")]
    if hosts and appcpus:
        host, appcpu = hosts[0], appcpus[0]
        return 0 if pair_check(host, appcpu) else 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
