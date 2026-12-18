/* a15-rxleak-curve.mjs — watch the CDC-ACM rx pool drain chunk by chunk.
 *
 * A bench image answers a refused uploadBegin (session open) with rotating telemetry
 * lines, the third of which carries the pool's available count. Begin a 64 KiB
 * upload, send one chunk per iteration, and interleave the telemetry reads to see
 * whether buffers leak per chunk, per packet, or only once something breaks.
 *
 *   node tools/a15-rxleak-curve.mjs --port <p> [--kb 64] [--every 4]
 */
import { SerialPort } from "serialport";
import { StudioRpc } from "../src/rpc.js";

const arg = (n, d) => {
  const i = process.argv.indexOf(`--${n}`);
  return i === -1 ? d : process.argv[i + 1];
};
const port = arg("port", null);
if (!port) { console.error("error: --port is required"); process.exit(1); }
const KB = Number(arg("kb", 64));
const EVERY = Number(arg("every", 4));

const N = KB * 1024;
const data = Buffer.alloc(N);
for (let i = 0; i < N; i++) data[i] = 0x81 + (i >> 10);
let c = ~0;
for (let i = 0; i < N; i++) {
  c ^= data[i];
  for (let k = 0; k < 8; k++) c = c >>> 1 ^ (0xedb88320 & -(c & 1));
}
const crc = ~c >>> 0;

const sp = new SerialPort({ path: port, baudRate: 115200 });
await new Promise((res, rej) => { sp.once("open", res); sp.once("error", rej); });
const client = await StudioRpc.connect(sp);
const call = (sys, type, payload, ms = 15000) => client.call(sys, type, payload, { timeoutMs: ms });

/* Close any session left open by a previous run, then drain the once-per-boot report
 * so the next begin is a real begin.
 */
await call("assets", "uploadAbort", {}, 4000).catch(() => {});
for (;;) {
  const rr = await call("assets", "uploadBegin",
    { name: "leakprobe", size: 1024, crc32: 0, kind: 0, fps: 15 }, 8000);
  const b = rr?.assets?.uploadBegin;
  if (b?.accepted) { await call("assets", "uploadAbort", {}, 4000).catch(() => {}); break; }
}

const begin = await call("assets", "uploadBegin",
  { name: "leakprobe", size: N, crc32: crc, kind: 0, fps: 15 }, 8000);
console.log(`begin accepted=${begin?.assets?.uploadBegin?.accepted}`);

for (let seq = 0; seq * 1024 < N; seq++) {
  try {
    await call("assets", "uploadData", { seq, data: data.subarray(seq * 1024, (seq + 1) * 1024) }, 8000);
  } catch (e) {
    console.log(`chunk ${seq} (${(seq + 1) * 1024} B sent): NO ANSWER (${String(e.message).slice(0, 40)})`);
    break;
  }
  if (seq % EVERY === 0) {
    let line = "(none)";
    for (let i = 0; i < 3; i++) {
      const rr = await call("assets", "uploadBegin",
        { name: "leakread", size: 1024, crc32: 0, kind: 0, fps: 15 }, 6000);
      const b = rr?.assets?.uploadBegin;
      if (b?.accepted) { await call("assets", "uploadAbort", {}, 4000).catch(() => {}); break; }
      line = b?.error ?? "(refused, no error)";
      if (line.startsWith("ep ") || line.startsWith("rx ")) break; /* the pool line */
    }
    console.log(`after chunk ${seq} (${(seq + 1) * 1024} B): ${line}`);
  }
}

await call("assets", "uploadAbort", {}, 4000).catch(() => {});
sp.close(() => process.exit(0));
