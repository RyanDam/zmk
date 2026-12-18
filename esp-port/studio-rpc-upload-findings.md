# Studio RPC upload findings — the logging hot path (c11), chunk loss (c08), and the black-gif gate (c14)

Facts: what the product build's upload path costs and why, measured on the
Coban Tab 1a bench. Backlog items:
[`c11`](../../backlogs/done/c11-product-upload-one-second-quantum.md) (the
1 s/chunk quantum — fixed), [`c10`](../../backlogs/c10-dwc2-usb-out-toggle-wedge.md)
(the DWC2 wedge — fixed, soak passed), the closed
[`c07`](../../backlogs/done/c07-amp-upload-stall-on-amp-pair.md) /
[`c08`](../../backlogs/done/c08-studio-rpc-usb-frame-loss.md) pair (host-side
frame loss — the chunk-loss story below is c08 in its upload shape), and
[`c14`](../../backlogs/c14-gif-upload-precheck.md) (the black-gif gate).

## Logging is the RPC hot path (c11 root cause)

The product build shipped `CONFIG_LOG_MODE_IMMEDIATE=y` with
`CONFIG_LOG_DEFAULT_LEVEL=3` on a 115200-baud console, and the USB stack logs
at INF on **every packet and every transfer**: CDC-ACM logs each TX/RX packet,
the DWC2 UDC logs each RX-buffer arm ("Prepare RX" / "Set FIFO"). Immediate
mode prints synchronously in the caller's context, so every log line costs
~3-9 ms of blocked caller time at 115200 baud — and the RPC hot path (one
1 KiB chunk = one request frame + one response frame + several UDC arms) sits
behind a dozen of those lines. The device-internal work per chunk is ~4 ms;
the logging was the other ~100 ms and the client-side round-trip inflation on
top of it.

**A/B proof (same image, same cable, trivial `core.getDeviceInfo` — no flash
at all):**

| build | trivial call round-trip |
|---|---|
| as-shipped (immediate logging, INF in USB stack) | **~107 ms** |
| `CONFIG_LOG=n` | **2-4 ms** |

The 107 ms was a per-call floor, not upload work: flash erase+write+stage for
a chunk measured only ~39 ms (`tm e26 w13 s26`), and the reply path was
already fast. Every ruled-out hypothesis before this (BLE, erase-yield,
payload content, GC/compaction, sync hop in the handler) is in the c11
backlog's Evidence section.

**Shipping fix (two parts, both in the tree):**

1. `app/src/studio/rpc.c` — the two per-call `LOG_INF` (request-decoded,
   `send_response`) demoted to `LOG_DBG`. These fire once per RPC call; at
   upload rate they are the dominant per-call lines.
2. `zmk-config/boards/shields/cobantab1a/cobantab1a.conf` —
   `CONFIG_USBD_CDC_ACM_LOG_LEVEL_WRN=y` + `CONFIG_UDC_DRIVER_LOG_LEVEL_WRN=y`:
   the per-packet/per-transfer INF in the USB stack compiles out; errors and
   warnings still log.

**What is deliberately kept:** `CONFIG_LOG_MODE_IMMEDIATE=y` and
`CONFIG_LOG_DEFAULT_LEVEL=3`. Boot faults must be visible without a console
reader, and immediate mode never drops lines on overflow. The fix is *not* a
blanket `CONFIG_LOG=n` — it is "no INF in per-packet/per-transfer paths".

**Rule for future work:** any `LOG_INF` inside a per-packet or per-transfer
path of a 115200 console is a latency bug, not a feature. Price a logging
change by A/B with `CONFIG_LOG=n`, never by reading the code.

## Verification (production build, bench, 2026-12-12)

| measurement | before (as-shipped) | after (shipping fix) |
|---|---|---|
| trivial `core.getDeviceInfo` | ~107 ms | **avg 7.3 ms** (min 4, max 19, n=20) |
| 256 KiB upload (256 × 1 KiB chunks) | ~1000 ms/chunk | **committed=true, 3514 ms** (~13.7 ms/chunk, 0 slow) |
| full-size `ghibli3.gif` (403,284 B) | ~8 min | **committed=true, 61.9 KiB/s, 0 stalls** |

c11 acceptance (sustained ≥ 20 KiB/s, slow ≈ 0) is met with margin.
## Chunk loss is the host throttle (c08), not the device

At full rate (which the c11 fix made possible for the first time), uploads
probabilistically lose one chunk at a random sequence number: the session
commits with `accepted = N×1024` exactly — the device never received that
chunk — while the device stays perfectly healthy (a trivial call answers in
~7 ms *during* the stall).

- **Device innocence was proven, not assumed** (c07 instruments, since
  removed — git history): during a stall the RX-bytes witness
  (`zmk_rpc_wit_rxbytes`, committed by the transport's serial callback) is
  frozen *short of the sent payload* — the bytes never reach the endpoint —
  and telemetry on the same endpoint pair answers in ~13 ms. The frame never
  crossed the wire; the device's RX ring never saw a byte to drop.
- **Trigger:** sustained full-rate full-speed bulk OUT past ~43 KiB cumulative
  makes the macOS CDC-ACM/XHCI OUT pipeline back off (~2.6 s windows); ~300 ms
  host pacing makes it disappear (c08 close notes). This is pre-existing host
  behavior that the c11 fix exposed by making uploads full-rate.
- **RX overflow refuted:** a 1 KiB chunk frame is ~1056 B un-escaped, well
  under the 2048 B RX ring; random-data runs commit cleanly.
- **Recovery:** immediate same-seq retries do **not** converge once in the
  backoff regime (one run failed 4× in a row). Closing and reopening the port
  (`--resume` in the harness) heals it and commits. The device re-acks repeat
  sequence numbers, so retries are safe (idempotent).
- **Client contract:** a full-rate client must tolerate an occasional lost
  chunk: resend the same seq (the device re-acks, so it is idempotent), and if
  that does not converge, **reattach** (close/reopen the port — resets the host
  pipe and re-enables the device OUT endpoint on DATA0 on both sides) and
  **resume** from `upload_status.accepted` (the session lives in device RAM and
  survives the reset); re-begin from 0 only if the session is gone. The harness
  pump (`studio-harness/src/cli.js`) resends with `{retries: 6}`; the
  `a15-patient-upload.mjs --resume` rider adds the reattach/resume escalation.

**Implemented in CobanConnect (2026-12-12):** `uart-assets.ts` now runs the
full ladder — in-band same-seq resends (`CHUNK_RETRIES`), then
`USBUARTTransport.reattach()` (close/reopen, listeners preserved) + resume from
`uploadStatus`, re-begin if the session died — plus a stale-session clear-and-
retry on `uploadBegin` and an `uploadEnd`→`listAssets` commit check (the end is
not re-sendable). Verified on the real hardware with the app's own
`UartAssets` code: full-size 403 KiB gif `committed=true` on every run, clean
runs ~63 KiB/s (6.4 s), throttled runs recovered and committed. The low-level
`zmk-studio-ts-client` library itself stays retry-free (the pump owns
tolerance).

## The black-gif gate (c14): decoder limits, not upload faults

A gif the device's decoder cannot open used to commit cleanly (CRC is the only
upload check) and render as a black background — and worse, the 200 ms anim
tick re-attempted the open every time, each attempt re-reading and re-parsing
from flash and starving the RPC thread, so the link *looked* wedged.

**What AnimatedGIF (LVGL's gif decoder) rejects** — the facts the gate mirrors:

- canvas wider than `MAX_WIDTH` = 480 px (`AnimatedGIF.h:58`, `GIF_TOO_WIDE`);
  LVGL documents "up to 480 × 32768 pixels". The gate is stricter on height
  (320 px = the panel, `ZMK_GRID_SCREEN_H`) because a taller gif could only
  render off it.
- header that is not GIF87a/GIF89a (`GIF_BAD_FILE`), truncated data
  (`GIF_EARLY_EOF`), frames outside the canvas and unknown blocks
  (`GIF_DECODE_ERROR`).

**The three layers now in the tree:**

1. `app/src/display/anim.c` — `bg_failed` backoff: a failed background open is
   remembered and not retried until the active asset changes or the store is
   re-probed. Kills the retry spin for anything already in the store.
2. `app/src/studio/gif_validate.{c,h}` — structural block walk (the pad10a
   `parse_gif` model) over the asset store through a 512 B window (the flush
   work runs on a 16 KiB stack), wired into `upload_end` after the CRC check
   and before the manifest commit. The reason string reaches the host, and a
   rejected gif never enters the manifest.
3. CobanConnect `frontend/src/app/utils/gif-validate.ts` — the same rules and
   the same reason strings, run on the optimizer's output before upload (not
   on the selected file: the server re-encodes and may repair structure, so
   the optimized bytes are the ones the device will see).

**Verification (2026-12-13, production build flashed and benched):**
standalone C harness 12/12 across the reject classes; CobanConnect 437/437;
on device over the Studio RPC harness, a too-wide gif → `committed=false
error="gif too wide (max 480)"`, a corrupt header → `"not a gif (bad header)"`,
a truncated gif → `"gif truncated"`, a valid gif → `committed=true`. Free
space unchanged by the refusals (commit-last holds).

## The 2026-12-13 "device unresponsive" incident was client-side, not firmware

The device was provably healthy the whole time (the bench harness answered
every call the moment the browser released the port; the product build has
`CONFIG_ZMK_UI_REMOTE` unset, so the AMP tunnel wedge of
[`c13`](../../backlogs/c13-amp-host-tunnel-call-wedges-rpc.md) does not
apply). The black hole was in the CobanConnect client: a module-global mutex
plus one-reader-per-call stranded every later call behind a single lost or
delayed reply, the framing decoder errored the whole response stream on one
partially lost frame (this link loses frames intermittently — c08), and the
disconnect cleanup self-locked the WebSerial streams. Fixed client-side
(per-connection response dispatch, framing resync, no self-locking cleanup).

**Rule for future benching:** when the app says "device unresponsive", open
the port with the harness first — the harness answering while the app times
out means the fault is client-side, and the device does not need a reboot.

## Bench instruments (removed in the 2026-12 cleanup)

The hunt instruments — the c10 stall sentinel (`CONFIG_ZMK_ASSET_BENCH_STALLWDT`
+ the `zmk_rpc_wit_*` RPC witnesses), the `storechurn` driver
(`CONFIG_ZMK_ASSET_STORE_BENCH`) and its crash recorder — were bench-gated,
never in production builds, and are removed from the tree; git history keeps
them. They are what proved the device innocent in the c08/c10 stories above.