/* a15 upload/store fault locator. Reproduces the two shapes seen on the SINGLE-CORE
 * tab1a image (no peer, no barrier, no tunnel), so they are not AMP effects, and
 * records what the device says about itself at the moment each happens.
 *
 *   node tools/a15-upload-fault-probe.mjs --port <p> [--rounds 8] [--kb 64]
 *
 * Shape A: `activateAsset` answers GENERIC in ~25 ms immediately after a committed
 * upload that the list right before showed the asset in. Retried after a pause: if it
 * then succeeds, the refusal was a window, not a missing asset.
 * Shape B: an `uploadData` chunk gets no answer at all. `uploadStatus` then says how
 * many bytes the device actually took, which locates the stop (sector boundary, last
 * chunk before commit, ...).
 */
import { SerialPort } from "serialport";
import { StudioRpc } from "../src/rpc.js";

const arg = (n, d) => {
  const i = process.argv.indexOf(`--${n}`);
  return i === -1 ? d : process.argv[i + 1];
};

const port = arg("port", null);
if (!port) {
  console.error("error: --port is required");
  process.exit(1);
}
const ROUNDS = Number(arg("rounds", 8));
const N = Number(arg("kb", 64)) * 1024;
/* `uploadData` only stages bytes: the erase/program runs on the uploader's work
 * queue while the host is already sending later chunks. So a host call that makes
 * the UI core redraw lands *during* a flash op, which is the interleaving under
 * test. `--stir 4` does one forced redraw every 4 chunks; `--stir 0` is control.
 */
const STIR = Number(arg("stir", 0));
/* Pacing that keeps the host's OUT ring from wedging (c07: macOS backs off hard
 * once ~43 KiB of back-to-back FS bulk OUT piles up; with a gap, no stall). */
const GAP = Number(arg("gap", 120));
/* Control mode: same tunneled traffic, no upload (so no flash op at all). */
const NO_UPLOAD = process.argv.includes("--no-upload");

/* Every byte is nonzero and identical across one 1 KiB chunk (0x81 + chunk index): a
 * corrupted register holding payload bytes then says which upload buffer wrote it, and
 * no payload byte can be confused with a zero or a 0x3f.. DRAM pointer.
 */
const data = Buffer.alloc(N);
for (let i = 0; i < N; i++) data[i] = 0x81 + (i >> 10);
let c = ~0;
for (let i = 0; i < N; i++) {
  c ^= data[i];
  for (let k = 0; k < 8; k++) c = (c >>> 1) ^ (0xedb88320 & -(c & 1));
}
const crc = ~c >>> 0;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const serial = new SerialPort({ path: port, baudRate: 115200 });
/* When the device disappears the port emits 'error'; with no listener Node takes that
 * as fatal and the post-mortem (the whole point of this probe) never runs.
 */
serial.on("error", () => {});
await new Promise((res, rej) => {
  serial.once("open", res);
  serial.once("err", rej);
});
const client = await StudioRpc.connect(serial);
const call = (sys, type, payload, ms = 15000) =>
  client.call(sys, type, payload, { timeoutMs: ms });

async function deviceSaid(label) {
  try {
    const st = await call("assets", "uploadStatus", true, 20000);
    const s = st?.assets?.uploadStatus;
    console.log(
      `      ${label}: uploadStatus active=${s?.active} accepted=${s?.acceptedBytes} ` +
        `name=${JSON.stringify(s?.name)} gc=${s?.gcRunning}`
    );
  } catch (e) {
    console.log(
      `      ${label}: uploadStatus itself FAILED (${String(e.message).slice(0, 50)})`
    );
  }
  try {
    const l = await call("assets", "listAssets", true, 20000);
    const la = l?.assets?.listAssets;
    console.log(
      `      ${label}: listAssets gen=${la?.generation} entries=${la?.assets?.length}`
    );
  } catch (e) {
    console.log(
      `      ${label}: listAssets itself FAILED (${String(e.message).slice(0, 50)})`
    );
  }
}

let shapeA = 0;
let shapeB = 0;
let reached = 0; /* the caller's verdict must tell "ran out of rounds" from "died mid-run" */

/* A bench image publishes one report per boot — fault records if any, otherwise the
 * stack headroom — and each line refuses one uploadBegin. Consume it before the walk:
 * round 1's begin would otherwise be refused and read as Shape B. Marker is PREFLIGHT
 * so the hunt script's CRUMB grep stays a crash signal.
 */
if (!NO_UPLOAD) {
  for (let i = 0; i < 20; i++) {
    let line;
    try {
      const rr = await call(
        "assets",
        "uploadBegin",
        { name: "preflight", size: 1024, crc32: 0, kind: 0, fps: 15 },
        8000
      );
      const b = rr?.assets?.uploadBegin;
      if (b?.accepted) {
        await call("assets", "uploadAbort", {}, 4000).catch(() => {});
        break;
      }
      line = b?.error ?? "(refused, no error field)";
    } catch (e) {
      line = `uploadBegin ${String(e.message).slice(0, 35)}`;
    }
    console.log(`  preflight ${i + 1}: ${line}`);
  }
}

/* Silent forever usually means the device re-enumerated and this fd is stale,
 * which looks exactly like a wedged core from a dead handle. Drop the handle
 * first (macOS will not share the node), then reopen and ask.
 */
async function rebootCheck() {
  try {
    serial.close();
  } catch {
    /* already gone */
  }
  console.log(`      waiting 10 s, then reopening ${port} ...`);
  await sleep(10000);
  let verdict;
  try {
    const s2 = new SerialPort({ path: port, baudRate: 115200 });
    s2.on("error", () => {});
    await new Promise((res, rej) => {
      s2.once("open", res);
      s2.once("err", rej);
    });
    const c2 = await StudioRpc.connect(s2);
    await c2.call("core", "getDeviceInfo", {}, { timeoutMs: 15000 });
    verdict =
      "answered getDeviceInfo -> the device REBOOTED (the dead handle was masking it)";

    /* Read the breadcrumb FIRST: it is the reason for reopening at all, host-local,
     * and the tunnel polling below can take 80 s. A bench image refuses one
     * uploadBegin per pending fault record and carries the record in `error`
     * (`c0 F3 LPROT epc 3fc... exc 3fc...`) — the only way a fault on this shape
     * reaches the host, since the wired AMP pair has no console.
     */
    try {
      await c2.call("core", "lock", true, { timeoutMs: 6000 });
    } catch {
      /* CONFIG_ZMK_STUDIO_LOCKING=n compiles `lock` out; SECURED is open already */
    }
    // One call per line: a record is three lines per core, the dying core's snapshot two
    // more and the stack headroom eleven, so draining takes longer than counting cores.
    for (let i = 0; i < 24; i++) {
      let line;
      try {
        const rr = await c2.call(
          "assets",
          "uploadBegin",
          { name: "crumbread", size: 1024, crc32: 0, kind: 0, fps: 15 },
          { timeoutMs: 6000 }
        );
        const b = rr?.assets?.uploadBegin;
        if (b?.accepted) {
          await c2.call("assets", "uploadAbort", {}, { timeoutMs: 4000 });
          console.log(
            `      CRUMB: uploadBegin accepted -> no breadcrumb record in shm0`
          );
          break;
        }
        line = b?.error ?? "(refused with no error field)";
      } catch (e) {
        line = `uploadBegin ${String(e.message).slice(0, 35)}`;
      }
      console.log(`      CRUMB ${i + 1}: ${line}`);
    }

    /* Which core died, and whether it comes back: a tunneled call goes to the UI
     * core, so if that core never went down it answers as soon as the host's RPC
     * thread is back. Poll it: "silent at +0 s, answering at +12 s" is a UI core
     * that rebooted with the host, "silent forever" is one that died or was never
     * parked-again.
     */
    const t0 = Date.now();
    const probe = async (label, sys, type, payload) => {
      const t = Date.now();
      try {
        await c2.call(sys, type, payload, { timeoutMs: 6000 });
        return `${label} ${Date.now() - t} ms`;
      } catch {
        return `${label} silent`;
      }
    };
    let tun = await probe("tunneled", "screen", "getDisplayConfig", {});
    const first = Date.now() - t0;
    let tries = 0;
    while (tun === "tunneled silent" && tries++ < 40) {
      await sleep(2000);
      tun = await probe("tunneled", "screen", "getDisplayConfig", {});
    }
    verdict +=
      ` | ${await probe("host-local", "keymap", "getKeymap", true)}` +
      `, ${tun} (first try +${first} ms, polled ${tries * 2} s)`;
    s2.close();
  } catch (e) {
    verdict = `still silent after reopen (${String(e.message).slice(0, 45)}) -> consistent with a stuck core`;
  }
  console.log(`      ${verdict}`);
}

/* One call that must not end the run: losing the device here is the result, not an error. */
async function lost(label, sys, type, payload, ms = 20000) {
  try {
    return await call(sys, type, payload, ms);
  } catch (e) {
    console.log(
      `  ${label}: ${sys}.${type} failed (${String(e.message).slice(0, 55)})`
    );
    return "LOST";
  }
}

for (let r = 1; r <= ROUNDS; r++) {
  reached = r;

  if (NO_UPLOAD) {
    /* Control: the same number of tunneled calls as the upload walk would make, but no
     * upload and therefore no flash op and no cache-suspended window. Faults here are
     * the RX/tunnel path alone.
     */
    const calls = Math.floor(N / 1024 / Math.max(STIR, 1));
    for (let i = 0; i < calls; i++) {
      const s = await lost(
        `round ${r} stir#${i}`,
        "assets",
        "setBackground",
        { enabled: { value: i % 2 === 0 } },
        4000
      );
      if (s === "LOST") {
        shapeB++;
        await rebootCheck();
        r = ROUNDS;
        break;
      }
      await lost(`round ${r} get#${i}`, "assets", "getBackground", true, 4000);
    }
    console.log(`  round ${r}: clean (stir-only x${calls})`);
    continue;
  }

  const begin = await lost(`round ${r} begin`, "assets", "uploadBegin", {
    name: "a15probe",
    size: N,
    crc32: crc,
    kind: 0,
    fps: 15,
  });
  if (begin === "LOST") {
    shapeB++;
    await rebootCheck();
    break;
  }

  let stalled = null;
  let throttled = 0;
  for (let seq = 0; seq * 1024 < N; seq++) {
    if (GAP) await new Promise((r) => setTimeout(r, GAP));
    const t0 = Date.now();
    try {
      await call(
        "assets",
        "uploadData",
        { seq, data: data.subarray(seq * 1024, (seq + 1) * 1024) },
        20000
      );
      if (Date.now() - t0 > 2000)
        console.log(`  round ${r}: chunk ${seq} took ${Date.now() - t0} ms`);
    } catch (e) {
      /* Discriminate before declaring shape B: the device re-acks a repeated seq,
       * so a resend answers even when the first reply was lost. A resend that
       * answers means the host's USB stack held the burst, not the device. The
       * host's back-off at the 43 KiB wall runs tens of seconds, so the resend
       * waits far longer than the first try. */
      try {
        await call(
          "assets",
          "uploadData",
          { seq, data: data.subarray(seq * 1024, (seq + 1) * 1024) },
          90000
        );
        throttled++;
        console.log(
          `  round ${r}: chunk ${seq} reply lost, resend re-acked -> host throttle, continuing`
        );
      } catch {
        stalled = {
          seq,
          ms: Date.now() - t0,
          why: String(e.message).slice(0, 60),
        };
        break;
      }
    }

    if (STIR && seq % STIR === 0) {
      /* `enabled` is a google.protobuf.BoolValue, so the payload is { value: bool }:
       * a bare bool fails protobufjs encoding here and never reaches the device,
       * which is how an earlier A/B came to "measure" a stir that did nothing.
       */
      await lost(
        `round ${r} stir@${seq}`,
        "assets",
        "setBackground",
        { enabled: { value: seq % (2 * STIR) === 0 } },
        4000
      );
    }
  }

  if (stalled) {
    shapeB++;
    console.log(
      `  round ${r}: SHAPE B - chunk ${stalled.seq}/${N / 1024} unanswered after ${stalled.ms} ms` +
        ` (bytes at stop = ${stalled.seq * 1024}, 0x${(stalled.seq * 1024).toString(16)})`
    );
    await deviceSaid("at stop");
    await rebootCheck();
    break;
  }

  const end = await lost(`round ${r} end`, "assets", "uploadEnd", {}, 40000);
  if (end === "LOST") {
    shapeB++;
    await rebootCheck();
    break;
  }
  if (!end?.assets?.uploadEnd?.committed) {
    console.log(
      `  round ${r}: commit reported ${JSON.stringify(end?.assets?.uploadEnd)}`
    );
    continue;
  }

  const la = await lost(`round ${r} list`, "assets", "listAssets", true, 20000);
  if (la === "LOST") {
    shapeB++;
    await rebootCheck();
    break;
  }
  /* The refusal is `!zmk_anim_available(name)`, which fails either because the name
   * is not in this core's table or because the entry is not kind==GIF, and the walk
   * uploads a fake payload - so record the entry as the device lists it, right here.
   */
  const entry = la?.assets?.listAssets?.assets?.find(
    (a) => a.name === "a15probe"
  );
  const seen = JSON.stringify(entry);

  const t0 = Date.now();
  let refused = null;
  try {
    await call("assets", "activateAsset", { name: "a15probe" }, 15000);
  } catch (e) {
    refused = { ms: Date.now() - t0, why: String(e.message).slice(0, 70) };
  }

  if (refused) {
    shapeA++;
    console.log(
      `  round ${r}: SHAPE A - activate refused after ${refused.ms} ms: ${refused.why}`
    );
    console.log(`      what listAssets said just before: ${seen}`);
    await deviceSaid("at refusal");
    await sleep(600);
    try {
      await call("assets", "activateAsset", { name: "a15probe" }, 15000);
      console.log(
        "      retry 600 ms later: SUCCEEDED -> the refusal was a window"
      );
    } catch (e) {
      const la2 = await call("assets", "listAssets", true, 20000).catch(
        () => null
      );
      const e2 = la2?.assets?.listAssets?.assets?.find(
        (a) => a.name === "a15probe"
      );
      console.log(
        `      retry 600 ms later: still refused (${String(e.message).slice(0, 45)}); ` +
          `entry now {kind=${e2?.kind} len=${e2?.len}}`
      );
    }
  } else {
    console.log(
      `  round ${r}: clean (${seen})${throttled ? ` host-throttle re-acks: ${throttled}` : ""}`
    );
  }

  await call("assets", "deleteAsset", { name: "a15probe" }, 30000).catch(
    () => {}
  );
}

console.log(
  `\nSUMMARY reached=${reached}/${ROUNDS} shapeA=${shapeA} shapeB=${shapeB} ` +
    `(activate refused after commit / upload stalls)`
);
try {
  serial.close();
} catch {
  /* the device may already have re-enumerated (its own reboot) */
}
process.exitCode = shapeA + shapeB ? 1 : 0;
