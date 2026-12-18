/* a15-stall-watch.mjs — raw OUT pressure with live device-side RX counters.
 *
 * Writes raw 1 KiB chunks (no RPC payload semantics) to the Studio RPC port while,
 * between chunks, reading the device's per-layer RX counters through refused
 * uploadBegin telemetry (the bench line "c rf=/od=/ar=/t=" and "c en=/cl=/rd=").
 * A frozen counter set with the host write callback still completing = bytes died
 * before the endpoint; counters advancing while writes stall = the drain side is
 * the slow one. Needs the holder session open (same tool, --hold first).
 *
 *   node tools/a15-stall-watch.mjs --port <p> [--kb 48] [--every 2]
 */
import { SerialPort } from "serialport";
import { StudioRpc } from "../src/rpc.js";

const arg = (n, d) => {
  const i = process.argv.indexOf(`--${n}`);
  return i === -1 ? d : process.argv[i + 1];
};
const port = arg("port", null);
if (!port) { console.error("error: --port is required"); process.exit(1); }
const KB = Number(arg("kb", 48));
const EVERY = Number(arg("every", 2));
const GAP = Number(arg("gap", 0));

const sp = new SerialPort({ path: port, baudRate: 115200 });
await new Promise((res, rej) => { sp.once("open", res); sp.once("error", rej); });
const client = await StudioRpc.connect(sp);
const call = (sys, type, payload, ms = 6000) => client.call(sys, type, payload, { timeoutMs: ms });

/* Close any leftover session, drain the boot report, then open ours. */
await call("assets", "uploadAbort", {}, 4000).catch(() => {});
for (;;) {
  const b = await call("assets", "uploadBegin", { name: "watch", size: 4096, crc32: 0, kind: 0, fps: 15 }, 8000);
  if (b?.assets?.uploadBegin?.accepted) break;
}
console.log("session open");

const tel = [];
async function telemetry() {
  let fails = 0;
  for (let i = 0; i < 30; i++) {
    let r;
    try {
      const b = await call("assets", "uploadBegin", { name: "tel", size: 1024, crc32: 0, kind: 0, fps: 15 }, 2500);
      r = b?.assets?.uploadBegin;
      fails = 0;
    } catch {
      if (++fails >= 2) return [...tel, "TELEMETRY OUT FROZEN"];
      continue;
    }
    if (r?.accepted) { await call("assets", "uploadAbort", {}, 4000).catch(() => {}); continue; }
    const e = String(r?.error ?? "");
    if (e.startsWith("c ") || e.startsWith("upl ") || e.startsWith("e1")) tel.push(e);
    if (e.startsWith("wq=")) return tel;
  }
  return tel;
}

const data = Buffer.alloc(1024);
data.fill(0xa5);
const t0 = Date.now();
for (let i = 0; i < KB; i++) {
  const ts = Date.now();
  await new Promise((res, rej) => sp.write(data, (err) => (err ? rej(err) : res())));
  const dt = Date.now() - ts;
  if (GAP) await new Promise((r) => setTimeout(r, GAP));
  if (dt > 100 || i % 6 === 5) {
    const t = await telemetry();
    const cnt = t.filter((l) => l.startsWith("c ")).join(" | ");
    console.log(`chunk ${i} (+${(i + 1) * 1024} B) cb=${dt}ms @${Date.now() - t0}ms :: ${cnt || t.slice(-2).join(" | ")}`);
  }
}
await call("assets", "uploadAbort", {}, 4000).catch(() => {});
sp.close(() => process.exit(0));
