/* a15-wedge-probe.mjs — is a stalled upload session really dead?
 *
 * After the wedge (host sees an unanswered chunk), the device-side endpoint reads
 * armed with nothing in flight. This tool re-opens the serial port (without a USB
 * port reset) and exercises each direction: RPC request/response (OUT+IN), a bare
 * data write to OUT (no answer expected), then another RPC. The sequence separates
 * "OUT path dead", "IN path dead", and "only the in-flight host request is stuck".
 *
 *   node tools/a15-wedge-probe.mjs --port <p> [--wait 60]
 */
import { SerialPort } from "serialport";
import { StudioRpc } from "../src/rpc.js";

const arg = (n, d) => {
  const i = process.argv.indexOf(`--${n}`);
  return i === -1 ? d : process.argv[i + 1];
};
const port = arg("port", null);
if (!port) { console.error("error: --port is required"); process.exit(1); }
const WAIT = Number(arg("wait", 60)) * 1000;

const t0 = Date.now();
const ms = () => String(((Date.now() - t0) / 1000).toFixed(1)).padStart(6);
const log = (...a) => console.log(`[${ms()}s]`, ...a);

const sp = new SerialPort({ path: port, baudRate: 115200 });
await new Promise((res, rej) => { sp.once("open", res); sp.once("err", rej); });
log("port open (close+open: no USB port reset)");

const client = await StudioRpc.connect(sp);
const call = (sys, type, payload, timeoutMs = 8000) =>
  client.call(sys, type, payload, { timeoutMs }).then(
    (r) => JSON.stringify(r).slice(0, 120),
    (e) => `FAIL ${String(e.message).slice(0, 60)}`);

log("deviceInfo:", await call("device", "getDeviceInfo", {}, 15000).catch((e) => "FAIL " + e.message));
log("uploadStatus:", await call("assets", "uploadStatus", {}, 6000));

const begin = await call("assets", "uploadBegin",
  { name: "wedgeprobe", size: 4096, crc32: 0, kind: 0, fps: 15 }, 6000);
log("uploadBegin:", begin);

const chunk = Buffer.alloc(1024, 0xa5);
log("uploadData seq0:", await call("assets", "uploadData", { seq: 0, data: chunk }, 6000));

log("uploadAbort:", await call("assets", "uploadAbort", {}, 6000));
log("deviceInfo again:", await call("device", "getDeviceInfo", {}, 6000));

/* Replay test: the uploader rejects a wrong seq with an error (proving the bytes
 * arrived), or accepts it (proving the OUT path works for the very chunk that was
 * lost). Payload matches the fault-probe pattern so it is the same frame shape.
 */
{
  const N = 64 * 1024;
  const full = Buffer.alloc(N);
  for (let i = 0; i < N; i++) full[i] = 0x81 + (i >> 10);
  const rb = await call("assets", "uploadBegin", { name: "replay", size: N, crc32: 0, kind: 0, fps: 15 }, 6000);
  log("replay begin:", rb);
  for (const seq of [41, 42, 43]) {
    log(`replay uploadData seq${seq}:`, await call("assets", "uploadData",
      { seq, data: full.subarray(seq * 1024, (seq + 1) * 1024) }, 6000));
  }
  log("replay abort:", await call("assets", "uploadAbort", {}, 6000));
}

sp.close(() => process.exit(0));
