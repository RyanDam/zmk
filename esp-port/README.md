# ESP32 port — working records

Working records for the ZMK ESP32-C3/S3 port and the Coban Tab 1a product
board. These are **records for the people working on the port** — silicon
facts, measurements, traps, bench procedures — not user-facing documentation.

Every record here is facts-only: dated status logs, investigation chronicles
and bench-evidence transcripts were compressed out of the working tree (the
2026-12-18 cleanup removed the rest — phase plans, `test-results/`, and the
closed-item bench fragments); their full text is in git history (chronicles up
to commit `2ea31bdd`, everything else up to the cleanup commit). Backlog
status lives in [`../../backlogs/`](../../backlogs/) and the workspace
`docs/`.

## Layout

| Path | Contents |
| --- | --- |
| `tab1a-hardware-map.md` | **pin authority** for Coban Tab 1a: GPIO allocation, GDMA channels, wiring decisions, conflicts ledger |
| `compat-matrix.md` | compatibility matrix / issue checklist per physical board |
| `tab1a-bench-runbook.md` | bench procedures that outlive a single item: console capture (DTR trap), Studio RPC walk, USB-C OTG topology, download mode, flashing, bulk asset upload |
| `display-touch-responsiveness.md` | the AMP system: who owns display/touch/flash/PSRAM per core, frame/tap journeys, measured fps, pacing rules, the smooth-swipe verdicts |
| `appcpu-amp-findings.md` | AMP facts: how the S3 second core really boots, memory budgets, peripheral-ownership rules, flash barrier + read window, Kconfig traps |
| `axs15231b-bringup-findings.md` | display/touch facts: QSPI wire protocol, the production frame, mode-3 inverter, RGB565 order, I²C open-drain trap, prior-work register |
| `studio-rpc-upload-findings.md` | Studio RPC upload facts: logging is the hot path (immediate mode + 115200 console + per-packet INF = ~107 ms/call; the WRN caps + LOG_DBG fix), verified rates, and chunk loss = the macOS host throttle (c08) with the retry/reattach client contract |
| `toolchain-esp32.md` | the Espressif cross-toolchain: why, install layout, exact compiler names, `ESPRESSIF_TOOLCHAIN_PATH` |
| `bringup/` | the AMP bench-build fragments the workspace `build.sh` tab1a-amp* targets consume (its README says what is kept and why); every other fragment is gone — git history |
| `patches/README.md` | one row per carried Zephyr/HAL patch: why, owner, how to retire (`apply-zephyr-patches.sh` re-applies after every `west update`) |
| `fixtures/` | C3/S3 matrix-keyboard fixture docs (BOM, pin maps), per-chip flash/monitor runbook, reference-board records |
| `build_esp32.sh`, `build_zmk_c3.sh`, `build_zmk_s3.sh` | C3/S3 SuperMini fixture builds |
| `build_cobantab1a.sh`, `build_cobantab1a_appcpu.sh` | Coban Tab 1a product / AMP-UI image builds (the everyday entry point is the workspace-root `./build.sh` / `./flash.sh`) |

## Standing facts and decisions

- **No eFuse is involved in tab1a USB.** `USB_PHY_SEL` only decides *boot-mode*
  pad ownership; at runtime the Zephyr DWC2-ESP UDC driver hands GPIO19/20
  from USB-Serial/JTAG to OTG (`usb_wrap` `OTG_CONF.pad_enable`), and every
  reset reverts — recovery/flashing on an unfused chip stays Serial/JTAG.
  Zero eFuse writes allowed. Deep dive: workspace
  `docs/b06-efuse-usb-phy-sel-report.md`; procedure: runbook §b06.
- **The C3 cannot do Studio-over-USB** (no USB OTG; ZMK's Studio UART
  transport registers as a USB transport and only activates with a ZMK USB
  endpoint — `app/src/studio/rpc.c`). The C3 stays BLE-only; the S3 carries
  the wired path.
- **LVGL memory on the S3 goes to PSRAM via the `.lvgl_buf`/`.lvgl_heap`
  custom sections**, not `zephyr,memory-region` nodes: the S3 linker script
  already `KEEP`s those into `.ext_ram.data` (→ PSRAM), while custom regions
  produce orphan sections dumped into `IDT_LIST` and overflowing. Hence
  `CONFIG_LV_Z_VDB_CUSTOM_SECTION` + `CONFIG_LV_Z_MEMORY_POOL_CUSTOM_SECTION`
  in the shield conf.
- **Product shields have no CI entries** (CI cannot see the external config
  repo); the in-repo `esp32s3_matrix_fixture` CI entry is a *port test
  fixture*, and its keymap ships in the repo because the build hard-fails
  without a keymap node — the config-repo copy still wins locally via
  `-DZMK_CONFIG`. ESP CI installs the Espressif 12.2.0 cross compilers and
  fetches `hal_espressif` blobs for any `toolchain: espressif` matrix entry.
- **Asset uploads are commit-last, not transactional** (`ZMKAS002` appends
  blobs into free gaps and rewrites only the manifest sector as the *last*
  act, so any interruption provably leaves the previous generation
  byte-identical; the validator checks the manifest CRC before trusting
  anything). Rationale: workspace `docs/a15-bulk-asset-upload-plan.md`;
  bench procedure: runbook §a15.
- **The studio-harness loads protos live from `modules/msgs/`** (protobufjs:
  fields camelCase, `fromObject` takes oneof *members* flat, virtual oneof
  wrappers are `toObject`-only, enum `GENERIC` is 0/falsy). The harness
  selftest covers this because a silently-empty subsystem encoding once went
  unnoticed until bench.