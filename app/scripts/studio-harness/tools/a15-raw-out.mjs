/* a15-raw-out.mjs — does macOS deliver a 64 KiB serial write with no RPC protocol?
 *
 * Writes 1 KiB chunks to the CDC port with nothing on the wire beyond raw bytes.
 * If delivery stops at the same cumulative size the upload wedge shows, the stall
 * lives in the host's serial/USB path alone, not in the request/response cadence.
 *
 *   node tools/a15-raw-out.mjs --port <p> [--kb 64] [--gap 0]
 */
import { SerialPort } from "serialport";

const arg = (n, d) => {
  const i = process.argv.indexOf(`--${n}`);
  return i === -1 ? d : process.argv[i + 1];
};
const port = arg("port", null);
if (!port) { console.error("error: --port is required"); process.exit(1); }
const KB = Number(arg("kb", 64));
const GAP = Number(arg("gap", 0));

const sp = new SerialPort({ path: port, baudRate: 115200 });
await new Promise((res, rej) => { sp.once("open", res); sp.once("error", rej); });

const data = Buffer.alloc(1024);
data.fill(0xa5);

const t0 = Date.now();
for (let i = 0; i < KB; i++) {
  const ts = Date.now();
  await new Promise((res, rej) =>
    sp.write(data, (err) => (err ? rej(err) : res())));
  const dt = Date.now() - ts;
  if (dt > 5 || i % 8 === 7) console.log(`chunk ${i} (${(i + 1) * 1024} B): write cb ${dt} ms`);
  if (GAP) await new Promise((r) => setTimeout(r, GAP));
}
console.log(`all ${KB} KiB accepted by the driver in ${Date.now() - t0} ms`);
sp.close(() => process.exit(0));
