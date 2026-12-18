/* a15 full-size upload rider: pumps a real file (asset store sizing on the
 * real gif payloads the app sends, not the probe's synthetic 64 KiB) with a
 * patience budget past the host's bulk-OUT back-off windows, and on every
 * unanswered chunk proves on the same endpoint pair whether the device is
 * alive — the c07 discriminator, run against the shipping-size transfer.
 *
 *   node tools/a15-patient-upload.mjs --port <p> --file <gif>
 *       [--timeout 15000]  per-chunk first-try budget
 *       [--retries 20]     resends of the same seq (the device re-acks)
 *       [--gap 0]          ms of pacing between chunks (~150 clears the wall)
 *       [--resume]         on a stall, close/reopen the port (the only known
 *                          recovery for the dwc2 OUT-toggle wedge) and pick
 *                          the session back up at accepted instead of
 *                          calling a verdict.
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
const TIMEOUT = Number(arg("timeout", 15000));
const RETRIES = Number(arg("retries", 20));
const GAP = Number(arg("gap", 0));
const RESUME = process.argv.includes("--resume");

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const data = readFileSync(file);
let c = ~0;
for (let i = 0; i < data.length; i++) {
  c ^= data[i];
  for (let k = 0; k < 8; k++) c = (c >>> 1) ^ (0xedb88320 & -(c & 1));
}
const crc = ~c >>> 0;
const name = basename(file)
  .replace(/\.[^.]*$/, "")
  .slice(0, 15);

let serial = new SerialPort({ path: port, baudRate: 115200 });
serial.on("error", (e) =>
  console.log(`SERIAL ERROR on main handle: ${e.message}`)
);
await new Promise((res, rej) => {
  serial.once("open", res);
  serial.once("error", rej);
});
let rpc = await StudioRpc.connect(serial);
const call = (sub, type, payload, timeoutMs) =>
  rpc.call(sub, type, payload, { timeoutMs });

/* A stall where the board itself is dead looks identical from a stale handle:
 * the c07 lesson — after a reboot every write goes to a dead fd and every
 * probe "times out" no matter what the device is doing. The only trustworthy
 * witness is a freshly opened handle, and the bench image hands back one
 * fault-report line per refused uploadBegin after boot. */
async function freshHandleVerdict() {
  const s2 = new SerialPort({ path: port, baudRate: 115200 });
  try {
    await new Promise((res, rej) => {
      s2.once("open", res);
      s2.once("error", rej);
      setTimeout(() => rej(new Error("open timeout")), 5000);
    });
  } catch (e) {
    return `fresh open FAILED (${e.message})`;
  }
  try {
    const r2 = await StudioRpc.connect(s2);
    const c2 = (sub, type, payload, timeoutMs) =>
      r2.call(sub, type, payload, { timeoutMs });
    let t = Date.now();
    // The board reboots seconds after the stall. A drain attempt that timed out
    // would leave its response to misalign every later frame on this handle,
    // so wait until the board actually answers before asking it anything else.
    for (;;) {
      try {
        await c2("core", "getDeviceInfo", {}, 3000);
        break;
      } catch {
        await new Promise((res) => setTimeout(res, 1000));
        if (Date.now() - t > 60_000) {
          return "fresh handle: board never came back within 60 s";
        }
      }
    }
    let verdict = `fresh handle: getDeviceInfo answered in ${Date.now() - t} ms`;
    const st = (await c2("assets", "uploadStatus", true, 5000))?.assets
      ?.uploadStatus;
    verdict += `, uploadStatus active=${st?.active} accepted=${st?.accepted}`;
    const lines = [];
    let prev = null;
    for (let i = 0; i < 40; i++) {
      let b;
      try {
        b = (
          await c2(
            "assets",
            "uploadBegin",
            { name: "crumbread", size: 1024, crc32: 0, kind: 0, fps: 15 },
            8000
          )
        )?.assets?.uploadBegin;
      } catch (err) {
        /* A line the device consumed but the host never saw: say so on the
         * record and keep draining — the rest is still evidence. */
        lines.push(`?begin ${err.message}`);
        continue;
      }
      if (b?.accepted) {
        await c2("assets", "uploadAbort", {}, 3000).catch(() => {});
        break;
      }
      const line = b?.error ?? "?";
      if (line === prev && lines.length && lines.at(-1) === line) {
        break; // refusal exhausted: repeated same line means nothing left
      }
      prev = line;
      lines.push(line);
    }
    if (lines.length) {
      verdict += `\n  CRUMBS:\n   ` + lines.join("\n   ");
    }
    return verdict;
  } catch (e) {
    return `fresh handle: RPC FAILED on live handle (${e.message})`;
  } finally {
    try {
      s2.close();
    } catch {}
  }
}

/* A dwc2 OUT endpoint whose data toggle desynced NAKs every packet forever
 * (EPDMIS in doepint, XFERCOMPL never comes): nothing the protocol sends
 * recovers it, but a host-side close disables the endpoint and the reopen
 * re-enables it on DATA0 on both sides at once. The upload session lives in
 * RAM, so the transfer can continue from accepted after that dance.
 */
async function reattach() {
  try {
    serial.close();
  } catch {}
  await sleep(1500);
  serial = new SerialPort({ path: port, baudRate: 115200 });
  serial.on("error", () => {});
  await new Promise((res, rej) => {
    serial.once("open", res);
    serial.once("error", rej);
    setTimeout(() => rej(new Error("reopen timeout")), 8000);
  });
  rpc = await StudioRpc.connect(serial);
  const t = Date.now();
  for (;;) {
    try {
      await call("core", "getDeviceInfo", {}, 3000);
      return;
    } catch {
      await sleep(1000);
      if (Date.now() - t > 90_000)
        throw new Error("device never came back after reopen");
    }
  }
}

async function sessionState() {
  return (await call("assets", "uploadStatus", true, 8000))?.assets
    ?.uploadStatus;
}

async function beginFresh() {
  for (let attempt = 0; attempt < 10; attempt++) {
    const b = (
      await call(
        "assets",
        "uploadBegin",
        { name, size: data.length, crc32: crc, kind: 0, fps: 15 },
        15000
      )
    )?.assets?.uploadBegin;
    if (b?.accepted) return;
    await call("assets", "uploadAbort", {}, 5000).catch(() => {});
  }
  throw new Error("re-begin refused after 10 attempts");
}

let stalls = 0;
let slowChunks = 0;
let startSeq = 0;
try {
  if (RESUME) {
    const st = await sessionState().catch(() => null);
    if (st?.active && st.name === name) {
      startSeq = Math.trunc((st.accepted ?? 0) / 1024);
      console.log(
        `open session "${name}" at ${st.accepted} B — resuming at seq ${startSeq}`
      );
    }
  }
  if (!startSeq) {
    let b = null;
    for (let attempt = 0; attempt < 40 && !b?.accepted; attempt++) {
      b = (
        await call(
          "assets",
          "uploadBegin",
          { name, size: data.length, crc32: crc, kind: 0, fps: 15 },
          15000
        )
      )?.assets?.uploadBegin;
      if (!b?.accepted) {
        console.log(`crumb: ${b?.error}`);
        await call("assets", "uploadAbort", {}, 5000).catch(() => {});
      }
    }
    if (!b?.accepted) throw new Error(`begin refused: ${b?.error}`);
    console.log(`begin "${name}" ${data.length} B crc=${crc.toString(16)}`);
  }

  const t0 = Date.now();
  let nextPrint = 0;
  for (let seq = startSeq; seq * 1024 < data.length; seq++) {
    if (GAP) await sleep(GAP);
    const chunk = data.subarray(seq * 1024, (seq + 1) * 1024);
    for (let tryNo = 0; ; tryNo++) {
      const tc = Date.now();
      try {
        await call(
          "assets",
          "uploadData",
          { seq, data: chunk },
          tryNo === 0 ? TIMEOUT : TIMEOUT * 4
        );
        const ms = Date.now() - tc;
        if (ms > 1000) {
          slowChunks++;
          console.log(`  slow: seq ${seq} answered in ${ms} ms`);
        }
        break;
      } catch (e) {
        if (!String(e.message).startsWith("timeout after") || tryNo >= RETRIES)
          throw e;
        stalls++;
        const sent = (seq + 1) * 1024;
        console.log(
          `STALL: seq ${seq} unanswered after ${Date.now() - tc} ms ` +
            `(${sent}/${data.length} B sent, ${stalls} stalls so far)`
        );
        if (RESUME) {
          await reattach();
          const st = await sessionState();
          if (st?.active && st.name === name) {
            startSeq = Math.trunc((st.accepted ?? 0) / 1024);
            console.log(
              `REATTACH: session live at ${st.accepted} B — resume at seq ${startSeq}`
            );
            seq = startSeq - 1;
            break;
          }
          await beginFresh();
          seq = -1;
          console.log(`REATTACH: session gone — re-begun from seq 0`);
          break;
        }
        /* Only one fd may read this endpoint: the bench hands the fault report
         * one refused-uploadBegin line at a time, and a second open handle
         * steals bytes and destroys the evidence. Retire this handle before
         * the fresh one opens; this rider is a repro, not a resumable upload,
         * so the run ends either way. */
        try {
          serial.close();
        } catch {}
        const verdict = await freshHandleVerdict();
        console.log(`  ${verdict}`);
        if (verdict.includes("getDeviceInfo answered")) {
          const dead =
            !verdict.includes("active=true") ||
            Number(verdict.match(/accepted=(\d+)/)?.[1] ?? 0) <
              sent - 32768;
          console.log(
            dead
              ? `VERDICT: board itself restarted mid-upload at ~${sent} B`
              : "VERDICT: board alive with the session — host pipe held the burst"
          );
          throw new Error(
            dead
              ? `device restart mid-upload at seq ${seq}`
              : `board alive mid-upload at seq ${seq}`
          );
        }
      }
    }
    const pct = Math.floor(((seq + 1) * 1024) / data.length / 0.1) * 10;
    if (pct >= nextPrint) {
      nextPrint = pct + 10;
      process.stdout.write(
        `  ${String(pct).padStart(3)}% @${(((seq + 1) * 1024) / 1024) | 0} KiB\n`
      );
    }
  }

  let e;
  try {
    e = (await call("assets", "uploadEnd", {}, 30000))?.assets?.uploadEnd;
  } catch (endErr) {
    const l = (await call("assets", "listAssets", true, 15000))?.assets
      ?.listAssets;
    if (
      !(l?.assets ?? []).some((a) => a.name === name && a.len === data.length)
    )
      throw endErr;
    console.log("uploadEnd reply lost — listAssets proves it committed");
    e = { committed: true };
  }
  const secs = (Date.now() - t0) / 1000;
  console.log(
    `END: committed=${!!e?.committed} ${e?.error ? `error="${e.error}"` : ""} ` +
      `(${(data.length / 1024 / secs).toFixed(1)} KiB/s wall, ${secs.toFixed(1)} s)`
  );
  const l = (await call("assets", "listAssets", true, 15000))?.assets
    ?.listAssets;
  const a = (l?.assets ?? []).find((x) => x.name === name);
  console.log(
    `list: ${a ? `${a.name} ${a.len} B (file ${data.length} B)` : "ABSENT"}`
  );
  console.log(
    `SUMMARY: stalls=${stalls} slowChunks=${slowChunks} committed=${!!e?.committed}`
  );
} catch (err) {
  /* Any unanswered call may be a rebooted board behind a dead handle or a
   * wedged host pipe: only a fresh open tells them apart, and it also drains
   * the boot report the bench image refuses its first uploadBegins with. */
  if (String(err.message).startsWith("timeout after")) {
    console.log(await freshHandleVerdict());
  }
  throw err;
} finally {
  await call("assets", "uploadAbort", {}, 5000).catch(() => {});
  try {
    serial.close();
  } catch {}
}
