/* a15 app-mimic rider: the CobanConnect traffic shape, not the bare upload.
 * Full-rate full-size uploads that overwrite the ACTIVE asset (store
 * replace + gc churn) while the glass renders that same asset and the
 * session keeps a notification tap and UI-bus chatter alive.
 *
 *   node tools/a15-app-mimic-upload.mjs --port <p> --file <gif> [--rounds 6]
 */
import { readFileSync } from "node:fs";
import { basename } from "node:path";
import { SerialPort } from "serialport";
import { StudioRpc } from "../src/rpc.js";

const arg = (n, d) => {
  const i = process.argv.indexOf(`--${n}`);
  return i === -1 ? d : process.argv[i + 1];
};
const port = arg("port", null);
const file = arg("file", null);
if (!port || !file) {
  console.error("error: --port and --file are required");
  process.exit(1);
}
const ROUNDS = Number(arg("rounds", 6));
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const data = readFileSync(file);
let c = ~0;
for (let i = 0; i < data.length; i++) {
  c ^= data[i];
  for (let k = 0; k < 8; k++) c = (c >>> 1) ^ (0xedb88320 & -(c & 1));
}
const crc = ~c >>> 0;
const name = basename(file).replace(/\.[^.]*$/, "").slice(0, 15);

let serial = new SerialPort({ path: port, baudRate: 115200 });
await new Promise((res, rej) => {
  serial.once("open", res);
  serial.once("error", rej);
});
let rpc = await StudioRpc.connect(serial);
let notes = 0;
rpc.onNotification?.(() => notes++);
const call = (sub, type, payload, timeoutMs = 15000) =>
  rpc.call(sub, type, payload, { timeoutMs });

async function uiChatter() {
  // Host-local calls only. screen.setTime/setScreen are UI-bus TUNNELED on
  // the AMP host and are themselves a known wedge (c13) — they abort the
  // soak on the wrong bug. The c10 driver path cares about sustained full-
  // rate OUT traffic onto a rendering asset, not about which control
  // requests interleave.
  await call("core", "getDeviceInfo", {}, 8000).catch(() => {});
  await call("assets", "listAssets", true, 8000).catch(() => {});
}

let fail = null;
for (let round = 1; round <= ROUNDS && !fail; round++) {
  await call("assets", "activateAsset", { name }, 10000).catch(() => {});
  await uiChatter();
  let b = null;
  for (let d = 0; d < 24 && !b?.accepted; d++) {
    b = (
      await call("assets", "uploadBegin", {
        name,
        size: data.length,
        crc32: crc,
        kind: 0,
        fps: 15,
      })
    )?.assets?.uploadBegin;
    if (!b?.accepted) {
      // Bench images refuse the first begins of a boot to carry the boot/
      // crumb scan out; drain them (patient uploader does the same).
      console.log(`round ${round}: drain: ${b?.error ?? "?"}`);
      await call("assets", "uploadAbort", {}, 5000).catch(() => {});
    }
  }
  if (!b?.accepted) {
    fail = `round ${round}: begin refused 24x (${b?.error})`;
    break;
  }
  let seq = 0,
    stalled = 0;
  for (; seq * 1024 < data.length; seq++) {
    try {
      await call(
        "assets",
        "uploadData",
        { seq, data: data.subarray(seq * 1024, (seq + 1) * 1024) },
        stalled ? 60000 : 12000
      );
    } catch {
      if (++stalled > 3) {
        fail = `round ${round}: stalled at seq ${seq} (${seq * 1024} B)`;
        break;
      }
    }
  }
  if (!fail) {
    const e = (await call("assets", "uploadEnd", {}, 30000).catch(() => ({})))
      ?.assets?.uploadEnd;
    console.log(
      `round ${round}: committed=${!!e?.committed} notes=${notes} slow=${stalled}`
    );
    if (!e?.committed) fail = `round ${round}: not committed (${e?.error})`;
  }
  await sleep(500);
}

try {
  serial.close();
} catch {}
if (fail) {
  console.log(`FAIL: ${fail}`);
  await sleep(8000);
  for (let t = 0; t < 4; t++) {
    try {
      const s2 = new SerialPort({ path: port, baudRate: 115200 });
      await new Promise((res, rej) => {
        s2.once("open", res);
        setTimeout(() => rej(new Error("open")), 5000);
      });
      const r2 = await StudioRpc.connect(s2);
      const c2 = (sub, type, payload, ms = 8000) =>
        r2.call(sub, type, payload, { timeoutMs: ms });
      await c2("core", "getDeviceInfo", {});
      for (let i = 0; i < 14; i++) {
        const r = await c2(
          "assets",
          "uploadBegin",
          { name: "crumbread", size: 1024, crc32: 0, kind: 0, fps: 15 },
          8000
        ).catch((e) => ({ err: e.message }));
        const line = r?.assets?.uploadBegin?.error ?? r?.err ?? "?";
        console.log(`  crumb: ${line}`);
        if (r?.assets?.uploadBegin?.accepted) {
          await c2("assets", "uploadAbort", {}, 3000).catch(() => {});
          break;
        }
      }
      break;
    } catch (e) {
      console.log(`  fresh handle ${t}: ${e.message}`);
      await sleep(20000);
    }
  }
  process.exit(2);
}
console.log(`clean ${ROUNDS} rounds, notes=${notes}`);
