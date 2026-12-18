/* Bench probe: replay the selftest's prelude (which is the only known context in
 * which the AMP upload stall appears), then hammer a 64 KiB upload, and
 * discriminate the mechanism the moment a stall shows up.
 *
 *   node tools/amp-upload-stall-probe.mjs --port /dev/cu.usbmodem... [rounds]
 */
import { SerialPort } from "serialport";
import { StudioRpc } from "../src/rpc.js";

const argv = process.argv;
const port = argv[argv.indexOf("--port") + 1];
const ROUNDS = Number(argv[argv.indexOf("--port") + 2] || 4);
const CH = 1024;
const data = Buffer.alloc(64 * 1024);
for (let i = 0; i < data.length; i++) data[i] = (i * 29 + 5) & 0xff;
const crc = (() => {
  let c = ~0;
  for (let i = 0; i < data.length; i++) {
    c ^= data[i];
    for (let k = 0; k < 8; k++) c = c >>> 1 ^ (0xedb88320 & -(c & 1));
  }
  return ~c >>> 0;
})();

const serial = new SerialPort({ path: port, baudRate: 115200 });
await new Promise((res, rej) => {
  serial.once("open", res);
  serial.once("error", rej);
});
const client = await StudioRpc.connect(serial);
let notes = 0;
client.onNotification(() => notes++);

const call = (sys, type, payload, timeoutMs = 10000) =>
  client.call(sys, type, payload, { timeoutMs });

async function timed(label, fn, timeoutMs = 10000) {
  const t0 = Date.now();
  try {
    return { label, ms: Date.now() - t0, ok: true, v: await fn(timeoutMs) };
  } catch (e) {
    return { label, ms: Date.now() - t0, ok: false, err: String(e.message).slice(0, 70) };
  }
}

/* Everything the selftest does before the a15 steps, including the notification
 * waits, so the host and the peer are equally busy. */
async function prelude() {
  const errs = [];
  const step = async (label, sys, type, payload, timeoutMs = 10000) => {
    const r = await timed(label, (ms) => call(sys, type, payload, ms), timeoutMs);
    if (!r.ok) errs.push(`${label}: ${r.err}`);
    return r.v;
  };
  const screens = (await step("getScreens", "screen", "getScreens", {}))?.getScreens?.screens ?? [];
  if (screens.length > 1) {
    await step("setScreen", "screen", "setScreen", { name: screens[1].name });
    await step("setScreen back", "screen", "setScreen", { name: screens[0].name });
  }
  await step("setTime", "screen", "setTime", { epochS: Math.floor(Date.now() / 1000) });
  const theme = (await step("getTheme", "theme", "getTheme", true))?.getTheme;
  if (theme) {
    const accent = { r: ((theme.accent?.r ?? 0) + 32) & 0xff, g: theme.accent?.g ?? 0, b: theme.accent?.b ?? 0 };
    await step("setTheme", "theme", "setTheme", { theme: { ...theme, accent } });
    await step("setTheme restore", "theme", "setTheme", { theme });
  }
  await step("setDisplayConfig", "screen", "setDisplayConfig", { brightnessPct: { value: 40 } });
  await step("setDisplayConfig restore", "screen", "setDisplayConfig", { brightnessPct: { value: 80 } });
  await step("getClockConfig", "screen", "getClockConfig", {});
  await step("setClockConfig", "screen", "setClockConfig", { formatId: 0 });
  await step("getStatsConfig", "stats", "getStatsConfig", true);
  await step("getPomoConfig", "pomo", "getPomoConfig", true);
  await step("startPomo", "pomo", "startPomo", {});
  await step("cancelPomo", "pomo", "cancelPomo", {});
  const list = (await step("listAssets", "assets", "listAssets", true))?.listAssets;
  const first = list?.assets?.[0]?.name;
  if (first) await step("activateAsset", "assets", "activateAsset", { name: first });
  await step("bg off", "assets", "setBackground", { enabled: { value: false } });
  await step("bg on", "assets", "setBackground", { enabled: { value: true } });
  return errs;
}

async function upload(round) {
  const t = await timed("uploadBegin", (ms) =>
    call("assets", "uploadBegin", { name: `st${round}`, size: data.length, crc32: crc, kind: 0, fps: 15 }, ms)
  );
  if (!t.ok) return { stall: `begin: ${t.err}`, sentBytes: 0 };
  let slow = 0;
  let max = 0;
  for (let seq = 0; seq * CH < data.length; seq++) {
    const chunk = data.subarray(seq * CH, (seq + 1) * CH);
    const r = await timed(`data#${seq}`, (ms) => call("assets", "uploadData", { seq, data: chunk }, ms));
    max = Math.max(max, r.ms);
    if (r.ms > 250) slow++;
    if (!r.ok) return { stall: `data#${seq}: ${r.err}`, sentBytes: (seq + 1) * CH, slow, max };
  }
  const e = await timed("uploadEnd", (ms) => call("assets", "uploadEnd", {}, ms), 30000);
  if (!e.ok) return { stall: `end: ${e.err}`, sentBytes: data.length, slow, max };
  return { stall: null, sentBytes: data.length, slow, max };
}

let found = null;
for (let round = 1; round <= ROUNDS && !found; round++) {
  const pre = await prelude();
  if (pre.length) console.log(`round ${round} prelude errors: ${pre.join(" | ")}`);
  const r = await upload(round);
  console.log(
    `round ${round}: ${r.stall ? `STALL at ${r.stall}` : "clean"} (slow >250 ms: ${r.slow ?? 0}, ` +
      `slowest ${r.max ?? 0} ms, sent ${r.sentBytes ?? 0} B, notifications so far ${notes})`
  );
  if (r.stall) found = r;
}

if (!found) {
  console.log(`no stall in ${ROUNDS} prelude+upload rounds`);
} else {
  console.log("--- stall captured ---");
  const st = await timed("uploadStatus", (ms) => call("assets", "uploadStatus", true, ms), 60000);
  console.log(
    `  uploadStatus: ${st.ok ? `${st.ms} ms` : `no answer (${st.err})`} -> ` +
      `${st.ok ? JSON.stringify(st.v?.assets?.uploadStatus) : "-"}  [wire delivered ${found.sentBytes} B]`
  );
  const host = await timed("keymap", (ms) => call("keymap", "getKeymap", true, ms), 60000);
  console.log(`  host-local keymap:    ${host.ok ? `${host.ms} ms` : `no answer (${host.err})`}`);
  const peer = await timed("screen", (ms) => call("screen", "getDisplayConfig", {}, ms), 60000);
  console.log(`  tunneled screen:      ${peer.ok ? `${peer.ms} ms` : `no answer (${peer.err})`}`);
}

process.exit(0);
