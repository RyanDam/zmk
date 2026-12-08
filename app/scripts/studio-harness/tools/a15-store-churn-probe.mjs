/* c07 follow-up probe: time the a15 store group with per-call latency, because the
 * walk's 10 s per-call timeout cannot tell a slow store op from a wedged one. The
 * device allows itself 13 s in `zmk_asset_store_delete` (a GC compaction), so a
 * 10 s failure there is a measurement question, not yet a defect.
 *
 *   node tools/a15-store-churn-probe.mjs --port <p> [--rounds N] [--kb 8]
 *                                       [--activate] [--gap MS]
 *
 * `--activate` adds what the walk does after a commit — activate the new asset right
 * away — and `--gap` waits that long first, which is how a delivery race is told apart
 * from a genuinely missing asset.
 *
 * Each round replays what the walk does to the store — commit an asset, fail a
 * second upload on CRC (the state that precedes the failing step), delete, list —
 * with 30 s per-call ceilings, and prints every call's latency plus the store's free
 * bytes, so the question "slow or stuck" is answered by the numbers.
 */
import { SerialPort } from "serialport";
import { StudioRpc, notificationPayload } from "../src/rpc.js";

const arg = (name, dflt) => {
  const i = process.argv.indexOf(`--${name}`);
  return i === -1 ? dflt : process.argv[i + 1];
};

const port = arg("port", null);
if (!port) {
  console.error("error: --port is required");
  process.exit(1);
}
const ROUNDS = Number(arg("rounds", 10));
const KB = Number(arg("kb", 8));
const ACTIVATE = process.argv.includes("--activate");
const GAP = Number(arg("gap", 0));
const N = KB * 1024;

const data = Buffer.alloc(N);
for (let i = 0; i < N; i++) data[i] = (i * 29 + 5) & 0xff;
const crc32 = (buf, seed = ~0) => {
  let c = seed;
  for (let i = 0; i < buf.length; i++) {
    c ^= buf[i];
    for (let k = 0; k < 8; k++) c = c >>> 1 ^ (0xedb88320 & -(c & 1));
  }
  return ~c >>> 0;
};
const crc = crc32(data);

const serial = new SerialPort({ path: port, baudRate: 115200 });
await new Promise((res, rej) => {
  serial.once("open", res);
  serial.once("err", rej);
});
const client = await StudioRpc.connect(serial);

/* Progress notifications come from `progress_work`, a work item, so several accepted
 * chunks coalesce into one notification: the count is a liveness signal (frames are
 * flowing on the Studio TX path), NOT a per-chunk expectation, and a shortfall means
 * nothing on its own. What the Studio TX path CAN do is drop a frame outright when
 * the ring has not drained in 500 ms (`RPC_TX_BUF_DRAIN_TIMEOUT_MS`, rpc.c) - and a
 * dropped frame may be a response, which looks like a client timeout on a healthy
 * device. Proving that needs the device's own counter, i.e. a console.
 */
let progress = [];
let otherNotes = 0;
client.onNotification((n) => {
  const p = notificationPayload(n, "assets").uploadProgress;
  if (p) {
    progress.push(Number(p.acceptedBytes ?? 0));
  } else {
    otherNotes++;
  }
});

const samples = {};
async function timed(label, sys, type, payload, timeoutMs = 30000) {
  const t0 = Date.now();
  try {
    const v = await client.call(sys, type, payload, { timeoutMs });
    const ms = Date.now() - t0;
    (samples[label] ??= []).push(ms);
    return { ms, v, slow: ms > 1000 };
  } catch (e) {
    const ms = Date.now() - t0;
    const s = (samples[`${label} (FAILED)`] ??= []);
    s.push(ms);
    console.log(`  ${label}: FAILED after ${ms} ms — ${String(e.message).slice(0, 60)}`);
    return { ms, v: null, failed: true };
  }
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let notesGot = 0;

for (let r = 1; r <= ROUNDS; r++) {
  const notes = [];
  await timed("uploadBegin", "assets", "uploadBegin", {
    name: "a15probe",
    size: N,
    crc32: crc,
    kind: 0,
    fps: 15,
  });
  progress = [];
  for (let seq = 0; seq * 1024 < N; seq++) {
    const res = await timed(
      "uploadData",
      "assets",
      "uploadData",
      { seq, data: data.subarray(seq * 1024, (seq + 1) * 1024) },
      10000
    );
    if (res.failed) notes.push(`data#${seq}`);
  }
  const end = await timed("uploadEnd(commit)", "assets", "uploadEnd", {});
  if (end.failed) notes.push("commit");
  await sleep(200); /* let in-flight notifications land before counting */

  notesGot += progress.length;
  const reached = progress.length ? progress.at(-1) : 0;
  /* Coalesced by design, so only a stall of the progress itself is worth printing:
   * the last notification must have reached the full size, or the device never told
   * us the transfer completed.
   */
  if (reached !== N) {
    notes.push(`last progress said ${reached}/${N} in ${progress.length} notifications`);
  }

  /* The state that precedes the failing step: a second upload that fails its CRC. */
  await client.call("assets", "uploadBegin", {
    name: "a15bad",
    size: 1024,
    crc32: (crc + 1) >>> 0,
    kind: 0,
    fps: 15,
  });
  await client.call("assets", "uploadData", { seq: 0, data: data.subarray(0, 1024) });
  await client.call("assets", "uploadEnd", {}, { timeoutMs: 30000 });

  /* The walk activates immediately after a commit, and the peer learns about a new
   * generation from a pushed frame that can be refused while it is parked for the
   * commit's own flash ops. `--gap` is the discriminator: refusals at gap 0 that
   * vanish at gap 500 are a delivery race, not a missing asset.
   */
  if (ACTIVATE) {
    if (GAP) await sleep(GAP);
    const act = await timed("activateAsset", "assets", "activateAsset", { name: "a15probe" }, 10000);
    if (act.failed) notes.push(`activate refused after commit (${act.ms} ms)`);
  }

  const del = await timed("deleteAsset", "assets", "deleteAsset", { name: "a15probe" });
  const lst = await timed("listAssets", "assets", "listAssets", true);
  const st = await timed("uploadStatus", "assets", "uploadStatus", true, 10000);
  const free = st.v?.assets?.uploadStatus?.freeBytes ?? st.v?.assets?.uploadStatus?.free ?? "?";

  const flags = notes.length ? `  notes: ${notes.join(",")}` : "";
  console.log(
    `round ${r}: commit ${end.ms} ms  delete ${del.ms} ms  list ${lst.ms} ms  ` +
      `free ${typeof free === "number" ? `${(free / 1024) | 0} KiB` : free}${flags}`
  );
  if (del.failed || lst.failed) {
    console.log("  --- the store op did not answer inside 30 s; stopping here ---");
    break;
  }
}

console.log(
  `\nStudio TX progress notifications seen: ${notesGot} (coalesced by design; other ` +
    `notifications: ${otherNotes})`
);

console.log("\nper-call latency ms (sorted, * = over 1 s):");
for (const [label, arr] of Object.entries(samples)) {
  arr.sort((a, b) => a - b);
  const shown = arr.length <= 8 ? arr.join(" ") : `${arr.slice(0, 4).join(" ")} … ${arr.at(-1)}`;
  console.log(`  ${label.padEnd(20)} n=${String(arr.length).padStart(3)}  ${shown}`);
}

serial.close();
process.exitCode = Object.keys(samples).some((k) => k.includes("FAILED")) ? 1 : 0;
