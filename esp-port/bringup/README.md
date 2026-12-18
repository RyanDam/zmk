# tab1a AMP bench build fragments

The build fragments (conf/overlay) the workspace-root `build.sh` tab1a-amp*
targets consume, and that `build_cobantab1a.sh -C/-O` accepts for manual bench
builds. None compiles code into a product image — they configure the AMP bench
pair (APPCPU UI image on core 1 + PROCPU host image on core 0).

| Fragments | Used by |
|---|---|
| `tab1a-amp.overlay` + `tab1a-amp-procpu.conf`, `tab1a-amp-crumb.conf`, `tab1a-amp-benchcon-usj.conf/.overlay` | the host (core 0) image of every AMP target |
| `tab1a-appcpu-ui.conf`, `-nocon.conf`, `-lvgl.conf`, `-display.conf`, `-zmk-display.conf`, `-psram.conf`, `-bench-indev.conf` + `tab1a-appcpu-drivers-off.overlay`, `-panel-on.overlay` | the UI (core 1) image, stage-2 shape |
| `tab1a-appcpu-shadow.conf`, `-dma.conf`, `-mspi-poll.conf`, `-mspi-pio-only.overlay`, `-axs-force-pio.conf` | the shadow / DMA / polled-bus bench variants (`tab1a-amp-shadow`, `-dma`, `-nodma`) |
| `tab1a-amp-usbon.conf` | the host half of `tab1a-amp-usb` (wired USB device stack on) |
| `tab1a-appcpu-config/` | the UI image's shadow shield conf (overlay/keymap only, empty product conf) |
| `appcpu-signing.cmake` | the no-op signing script `build_cobantab1a_appcpu.sh` requires |

Fragments that must stay paired, the PSRAM address contract, and the renderer
tier traps: `../appcpu-amp-findings.md`. The passive instruments (`crash`,
`benchpat`, `panelrecover`, frame cells) ride every AMP bench build through
`tab1a-amp-crumb.conf` + the bench Kconfig symbols.

Everything else that lived here — closed-item repro fragments, bench trace
patches, the python capture/reset tools, `archive/` — was removed in the
2026-12 cleanup; git history keeps all of it.