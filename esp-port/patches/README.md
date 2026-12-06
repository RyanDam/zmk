# Carried Zephyr patches

`west update` resets `zephyr/` and `modules/` to the pins in `app/west.yml`, so
every patch here is re-applied by [`../apply-zephyr-patches.sh`](../apply-zephyr-patches.sh)
after each update. Each patch ships with a `.verify` sidecar (probe strings that
only the patched tree contains — exit codes from `patch(1)` are not evidence) and
optionally a `.target` sidecar naming the repo it applies to (default `zephyr/`).
`RETIRED` lists patches that must **not** come back because the pin now has the
fix.

This directory is deliberately diff-quiescent (`.gitattributes`: `-diff`), so a
code review never reads 3.8 k lines of vendored hunks. Read the table below
instead.

| Patch | Repo | Why it exists | Owner | Can it go away? |
|---|---|---|---|---|
| `0002-mspi-esp32` | zephyr | ESP32 MSPI (memory-mapped/quad) SPI controller support. The AXS15231B panel runs on MSPI (`[axs15231b.c](../../app/module/drivers/display/axs15231b.c)`) | upstream PRs [#121107](https://github.com/zephyrproject-rtos/zephyr/pull/121107) stacked on [#117188](https://github.com/zephyrproject-rtos/zephyr/pull/117188) | when those merge |
| `0003-hal-espressif-spi-hal-for-mspi` | hal_espressif | the `spi_hal` companion to 0002 | same PRs | same |
| `0004-zephyr-post-boards-shields-extension` | zephyr | adds the `post_boards_shields` cmake hook; without it ZMK's `app/boards/post_boards_shields.cmake` never runs, so the `<shield>.keymap` and `app/dts/behaviors.dtsi` never reach the devicetree — **every ZMK build in this workspace breaks** | fork content (Pete Johanson) | if upstream ever takes the hook |
| `0005-soc-nordic-optional-binding-header-validation` | zephyr | `soc/nordic/validate_binding_headers.c` force-includes every dt-bindings header the DT pulled in; ZMK's `app/include/dt-bindings/zmk/keys.h` defines single-letter HID macros (`A`…`Q`) that collide with CMSIS → **the nRF pads do not build without it** | fork content | if upstream makes validation opt-out |
| `0006-usbd-cdc-acm-suspend-resume-and-irq-loop` | zephyr | four CDC-ACM fixes (suspend/resume + an IRQ loop) re-authored against the 4.5 `usbd_cdc_acm.c` rewrite; replaces two fork commits that do not cherry-pick | **ours** (2026-11-19) | upstream candidate — file together with the DWC2 TxFIFO report, [`../../../../docs/wave2-implementation-report.md`](../../../../docs/wave2-implementation-report.md) §9.5 |
| `0007-boards-boardsource-blok-rp2040` | zephyr | the BoardSource blok board is absent from stock 4.5 while `app/boards/boardsource/blok/` carries ZMK overlays for it | fork content (board parity) | when the ZMK overlays are dropped or the board is upstream |
| `0008-soc-arm-stm32-rom-bootloader` | zephyr | `st,stm32-bootloader` binding + f0/f4/wb dtsi work that fork board defs rely on | fork content (board parity) | same |
| `0009-retention-skip-mutex-pre-kernel` | zephyr | retention must not take a mutex before the kernel starts; the pads boot with `CONFIG_RETENTION=y` + `CONFIG_RETAINED_MEM_MUTEXES=y` | fork content | if upstream merges it |
| `0010-boards-seeed-xiao-ble-uf2-runner` | zephyr | `xiao_ble` UF2 runner default (board exists upstream; the runner choice does not) and `app/boards/seeed/xiao_ble/` uses it | fork content (board parity) | same |
| `0011-drivers-retained-mem-bbram` | zephyr | BBRAM `retained_mem` driver + `zephyr,retained-bbram` binding, used by [`ferris_stm32f072xb_zmk.dts:160`](../../app/boards/pierrechevalier83/ferris/ferris_stm32f072xb_zmk.dts) | fork content (third party) | if upstream takes it |
| `0012-pm-restore-always-defined-slots` | zephyr | carry of the revert of "pm: only define slots if CONFIG_PM is enabled"; all three products build `CONFIG_PM_DEVICE=y` | fork content | when the revert is resolved upstream |
| `0013-spi-flash-amp-pause-others` | modules/hal/espressif | a19 AMP: with `CONFIG_SMP=n` but a booted APPCPU, `SPI_FLASH_PAUSE_OTHERS()` must park core 1 (`esp_amp_pause/resume_appcpu`, implemented in `app/src/ui_link/flash_barrier.c`); single-image builds keep the empty macros | ours (AMP) | when upstream covers AMP (non-SMP with APPCPU) in the SPI-flash cache guard |
| `0014-esp32s3-amp-user-dram-end-priority` | zephyr | simple-boot + APPCPU procpu builds must cap user DRAM at the IPC region (`ipmmem0`), not the simple-boot shared-buffer end: upstream order lets PROCPU link 0x4704 B past the start of the APPCPU SRAM pool, so the APPCPU IRAM load corrupts PROCPU `.bss` (bench: boot loop in `esp_intr_noniram_disable` right after the segment copy) | upstream latent (only MCUboot AMP is CI-tested) | upstream fix to the `USER_DRAM_END` branch order in `soc/espressif/esp32s3/memory.h` |
| `0015-esp32s3-amp-appcpu-xip-alignment` | zephyr | `esp_appcpu_image_load()` maps the APPCPU IROM/DROM through the flash MMU, whose 64K page entries truncate a misaligned physical address in silence (`HAL_ASSERT` compiled out), so an appcpu partition placed off the page boundary loads IRAM/DRAM correctly, logs a sane entry address, then triple-faults core 1 on its first XIP fetch (bench: partition at `0xba8000` → MMU entry 480 pointed at flash `0xbb0000` while the image's IROM sat at `0xbb8000`). The patch makes the loader abort and name the rule; the placement itself is fixed in [`cobantab1a-partitions.dtsi`](../../app/boards/others/cobantab1a/cobantab1a-partitions.dtsi) and checked by `build_cobantab1a_appcpu.sh` | upstream latent (any AMP image off the 64K boundary; core 0 path in `common/loader.c` has the same truncation) | upstream check in `esp_appcpu_image_load()` or `mmu_hal_map_region()` |

| `0016-esp32s3-amp-appcpu-cache-writeback-invalidate` | zephyr | the APPCPU loader writes the peer's IRAM/DRAM through this core's data path and maps its IROM/DROM apertures, then releases the core with no cache maintenance (the ESP32-P4 branch of the same `loader.c` does invalidate, naming stale lines as the reason; the S3 branch has no case at all), so a line cached by this boot's bootloader — or by an image that used the same apertures before, since a core reset does not clear the cache — can answer the released core's first fetch. Bench note: this was **not** what wedged the APPCPU (see [`../appcpu-amp-findings.md`](../appcpu-amp-findings.md)); carried as latent-correctness | ours (AMP), P4 branch is the precedent | upstream: `esp_appcpu_image_load()` + an S3 case in `common/loader.c` |
| `0017-esp32s3-amp-appcpu-ready-core` | zephyr | the APPCPU entry left the core able to destroy itself on its first interrupt: `&_kernel.cpus[1]` is past the end of `_kernel` in an AMP image (`CONFIG_MP_MAX_NUM_CPUS=1`) and the arch IRQ entry uses that record for its nesting counter *and* its interrupt stack; `z_init_cpu()` names the interrupt stack only at the end of `z_cstart()`, i.e. after the EARLY/PRE_KERNEL hooks where a driver enabling its IRQ can already take one — the handler then runs on a NULL stack and the core double-faults inside `_handle_excint`; and the SYSTEM `CPU_INTR_FROM_CPU_*` level bits are not interrupt-matrix sources, so `core_intr_matrix_clear()` leaves them latched (a core reset does not clear them either) and delivers them the moment the core unmasks, with no handler connected. Bench proof: `crash` gave `LOAD_PROHIBITED`, `epc1` in `_xstack_call0_6`, `depc` at `_handle_excint`'s `l32i a2, a1, 0`, `excvaddr 0x30`, `sp` = NULL−124 | ours (AMP) | upstream: the same three lines in every `soc_appcpu.c`/`soc_cpucpu.c` entry (the shape is shared across the ESP SoC families) |

| `0018-drivers-flash-esp32-read-window` | zephyr | every `esp_flash_read()` suspends the flash cache (and in AMP parks core 1), so ZMK's settings load at boot is almost all cache-down time — bench control for one boot: 19,650 flash ops / 6,048 ms of bus (27,932 / 31,234 ms on dirtier NVS). The patch maps the partitions flagged `read-window` (new optional property on both partition bindings) at driver init, where no second core exists yet, and serves reads of them from that mapping: the same boot is 3 ops / 9 ms, and a 64 KB read costs 0 ms instead of 12-13 ms with identical content. Writes/erase, encrypted flash and the APPCPU/remote image keep the old path — core 1 must never edit the MMU table — and the mapping is made once at init, never at runtime, see [`../appcpu-amp-findings.md`](../appcpu-amp-findings.md) | ours | upstream candidate: the binding property plus the bypass is a self-contained Zephyr feature request |

## Do not "clean up" by dropping a row

Each of 0004, 0005, 0007, 0008, 0010, 0011 exists because **this fork's board
tree still carries the boards/headers it touches** — they are not tab1a files,
but a build of `nice_nano` (pads) or any of those boards fails without them.
Before removing one: delete nothing here, instead try one build of `pad12b` plus
the affected board with the patch unapplied (`git -C zephyr checkout -- <files>
in the patch>`) and let `apply-zephyr-patches.sh`'s verify step be the judge.
Real retirements go into `RETIRED` with the commit that fixed it upstream, the
way `0001-spi-esp32-fix-quad-line-mode-truncated-to-16-bit.patch` did (fixed
upstream by `24cc93286`, retired with the v4.5.0 pin).
