/* a15-crumb-dump.mjs — drain the bench breadcrumb pump and print every line verbatim.
 *
 * The wired AMP pair has no console, so the only carrier for a fault record is
 * `assets.uploadBegin`'s `error[48]`: one line per refusal, until it answers accepted.
 * One call per line means a record (three lines), the dying core's snapshot (two more)
 * and the stack headroom (four) take a dozen calls, which is why this exists rather than
 * a single uploadBegin.
 *
 *   node tools/a15-crumb-dump.mjs --port <p> [--max 24]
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
const MAX = Number(arg("max", 24));

const sp = new SerialPort({ path: port, baudRate: 115200 });
await new Promise((res, rej) => {
  sp.once("open", res);
  sp.once("error", rej);
});
const c = await StudioRpc.connect(sp);

try {
  await c.call("core", "lock", true, { timeoutMs: 6000 });
} catch {
  /* CONFIG_ZMK_STUDIO_LOCKING=n compiles `lock` out */
}

for (let i = 0; i < MAX; i++) {
  /* One timeout must not lose the rest of the queue: a faulted core can be silent for
   * a second and the lines after it are the ones with the stack figures.
   */
  let b;
  try {
    const rr = await c.call("assets", "uploadBegin",
      { name: "crumbread", size: 1024, crc32: 0, kind: 0, fps: 15 }, { timeoutMs: 8000 });
    b = rr?.assets?.uploadBegin;
  } catch (e) {
    console.log(`${String(i).padStart(2)}: no answer (${String(e.message).slice(0, 40)})`);
    continue;
  }

  if (b?.accepted) {
    await c.call("assets", "uploadAbort", {}, { timeoutMs: 4000 }).catch(() => {});
    console.log(`${String(i).padStart(2)}: ACCEPTED — nothing else pending`);
    break;
  }

  console.log(`${String(i).padStart(2)}: ${b?.error ?? "(refused, no error field)"}`);
}

sp.close(() => process.exit(0));
