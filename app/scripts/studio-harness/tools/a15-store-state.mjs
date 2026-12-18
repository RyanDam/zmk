/* a15-store-state.mjs — what does the asset store think it has?
 *
 * Free space (via an uploadBegin probe that is aborted immediately), generation,
 * entry count and which asset is active — the numbers that say "full" or "not full".
 *
 *   node tools/a15-store-state.mjs --port <p>
 */
import { SerialPort } from "serialport";
import { StudioRpc } from "../src/rpc.js";

const arg = (n, d) => {
  const i = process.argv.indexOf(`--${n}`);
  return i === -1 ? d : process.argv[i + 1];
};
const port = arg("port", null);
if (!port) { console.error("error: --port is required"); process.exit(1); }

const sp = new SerialPort({ path: port, baudRate: 115200 });
await new Promise((res, rej) => { sp.once("open", res); sp.once("error", rej); });
const c = await StudioRpc.connect(sp);

const l = await c.call("assets", "listAssets", true, { timeoutMs: 8000 });
const la = l?.assets?.listAssets;
console.log(`entries=${la?.assets?.length} gen=${la?.generation} free=${la?.freeBytes} err=${la?.error}`);
for (const a of (la?.assets ?? [])) {
  console.log(`  ${JSON.stringify(a)}`);
}

const b = await c.call("assets", "uploadBegin",
  { name: "freeprobe", size: 1024, crc32: 0, kind: 0, fps: 15 }, { timeoutMs: 8000 });
const bb = b?.assets?.uploadBegin;
console.log(`uploadBegin probe: accepted=${bb?.accepted} free=${bb?.freeBytes} err=${bb?.error}`);
if (bb?.accepted) {
  await c.call("assets", "uploadAbort", {}, { timeoutMs: 4000 }).catch(() => {});
  console.log("aborted (no bytes written)");
}

sp.close(() => process.exit(0));
