/* c07 bench probes for the UI-bus tunnel. Both need the AMP-USB pair (`tab1a-amp-usb`)
 * and a Studio RPC port; nothing here changes device state beyond what Studio would.
 *
 * 1. latency mode (default) — the position of the loss around a host flash op:
 *
 *      node tools/tunnel-latency-probe.mjs --port <p> [--writes N] [--reads R]
 *                                          [--gap MS] [--call screens|theme|clock|display]
 *
 *    Each round: one persisted write (theme.setTheme -> a settings save on the host
 *    core, which parks the UI core), optional wait, then R tunneled reads. Only
 *    position 0 failing means one frame per op is lost; every position failing
 *    means the peer's RX worker is the thing that is stuck.
 *
 * 2. freshness mode — does a read of tunneled state show the write just made:
 *
 *      node tools/tunnel-latency-probe.mjs --port <p> mode=freshness [--writes N]
 *
 *    Each round writes a known accent colour, reads it back through the tunnel and
 *    reports what it got instead. The host republishes its own mirror of peer-owned
 *    state after every flash op, so a read that comes back with the PREVIOUS value
 *    means that push overwrote what the peer had just applied.
 *
 * 3. event mode — which of the two directions loses that frame:
 *
 *      node tools/tunnel-latency-probe.mjs --port <p> mode=event [--writes N]
 *
 *    A tunneled `setScreen` has an observable side effect: the UI core raises
 *    `screen_changed`, which travels the same peer->host path as the reply. So a
 *    call that fails while the event arrives lost a REPLY (peer->host), and a call
 *    that fails with no event never reached the peer (host->peer) — or lost both
 *    frames, which the timing separates: the event is raised within a few ms of
 *    the reply, so one lost reply and one delivered event cannot be a wide window.
 */
import { SerialPort } from "serialport";
import { StudioRpc, responsePayload, notificationPayload } from "../src/rpc.js";

const arg = (name, dflt) => {
  const i = process.argv.indexOf(`--${name}`);
  return i === -1 ? dflt : process.argv[i + 1];
};

const port = arg("port", null);
if (!port) {
  console.error("error: --port is required");
  process.exit(1);
}
const MODE = (process.argv.find((a) => a.startsWith("mode=")) || "mode=latency").slice(5);
const ROUNDS = Number(arg("writes", MODE === "event" ? 12 : 20));
const READS = Number(arg("reads", 4));
const GAP = Number(arg("gap", 0));
const WHICH = arg("call", "screens");
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const CALLS = {
  screens: ["screen", "getScreens", {}],
  theme: ["theme", "getTheme", true],
  clock: ["screen", "getClockConfig", {}],
  display: ["screen", "getDisplayConfig", {}],
};
if (!CALLS[WHICH]) {
  console.error(`unknown call "${WHICH}"`);
  process.exit(1);
}

const serial = new SerialPort({ path: port, baudRate: 115200 });
await new Promise((res, rej) => {
  serial.once("open", res);
  serial.once("error", rej);
});
const client = await StudioRpc.connect(serial);

/* Both modes drive flash on the host core the same way, so the two probes are
 * comparing the same op: a theme write persists (settings save) and is itself
 * tunneled, so its own failure is reported as a data point, not an error. */
let base = null;
/* nanopb drops an all-defaults sub-message, so a channel can be absent, a plain
 * number, or a { value } wrapper depending on the field. */
const chan = (colour, k) => Number(colour?.[k]?.value ?? colour?.[k] ?? 0);
async function readTheme() {
  return responsePayload(await client.call("theme", "getTheme", true), "theme").getTheme;
}
async function persistedWrite(round) {
  try {
    if (!base) base = await readTheme();
    const accent = { ...base.accent, r: (chan(base.accent, "r") + round) & 0xff };
    await client.call("theme", "setTheme", { theme: { ...base, accent } });
    return null;
  } catch (e) {
    return e.message;
  }
}

if (MODE === "freshness") {
  let themeChanged = 0;
  client.onNotification((n) => {
    if (notificationPayload(n, "theme").themeChanged) themeChanged++;
  });

  base = await readTheme();
  const first = chan(base.accent, "r");
  console.log(
    `freshness: ${ROUNDS} rounds of accent.r write + tunneled read-back (start ${first}, ` +
      `theme_changed counted separately)`
  );

  let wrong = 0;
  let reverted = 0;
  let writeFails = 0;
  let readFails = 0;
  let want = first;
  let previous = first;

  for (let w = 0; w < ROUNDS; w++) {
    previous = want;
    want = (first + 1 + w * 7) & 0xff;
    themeChanged = 0;
    try {
      await client.call("theme", "setTheme", { theme: { ...base, accent: { ...base.accent, r: want } } });
    } catch (e) {
      writeFails++;
      console.log(`  #${w}: write failed: ${e.message}`);
      continue;
    }

    let got;
    try {
      got = chan((await readTheme()).accent, "r");
    } catch (e) {
      readFails++;
      console.log(`  #${w}: read failed: ${e.message}`);
      continue;
    }

    if (got === want) {
      continue;
    }

    wrong++;
    if (got === previous) {
      reverted++;
    }
    console.log(
      `  #${w}: wrote ${want}, read ${got}` +
        `${got === previous ? " (= previous value)" : ""} after ${themeChanged} theme_changed`
    );
  }

  console.log(
    `read-back ok ${ROUNDS - wrong - writeFails - readFails}/${ROUNDS}` +
      `  wrong ${wrong} (of which reverted to the previous value: ${reverted})` +
      `  write fails ${writeFails}  read fails ${readFails}`
  );
  serial.close();
  process.exitCode = wrong + writeFails + readFails ? 1 : 0;
} else if (MODE === "event") {
  const list = responsePayload(await client.call("screen", "getScreens", {}), "screen").getScreens;
  const names = list.screens.map((s) => s.name).filter((n) => n !== list.current);
  const events = [];
  client.onNotification((n) => {
    const p = notificationPayload(n, "screen").screenChanged;
    if (p) events.push({ name: p.name, at: Date.now() });
  });

  console.log(`event mode: ${ROUNDS} rounds of persisted write + tunneled setScreen (${names[0]} / ${names[1]})`);
  let failWithEvent = 0;
  let failNoEvent = 0;
  let ok = 0;

  for (let w = 0; w < ROUNDS; w++) {
    const target = names[w % 2];
    events.length = 0;
    const writeErr = await persistedWrite(w);
    if (writeErr) console.log(`  write ${w}: ${writeErr}`);

    const t0 = Date.now();
    let fail = null;
    const call = client
      .call("screen", "setScreen", { name: target })
      .catch((e) => {
        fail = e.message;
      });
    await sleep(1200);
    const evMs = events.some((e) => e.name === target) ? events.at(-1).at - t0 : null;
    await call;

    if (fail) {
      if (evMs !== null) {
        failWithEvent++;
        console.log(`  #${w}: FAIL (${fail}) but screen_changed arrived at +${evMs} ms -> reply lost`);
      } else {
        failNoEvent++;
        console.log(`  #${w}: FAIL (${fail}) and no screen_changed -> request never landed`);
      }
    } else {
      ok++;
      if (evMs === null) console.log(`  #${w}: ok, but no event (peer did not raise it)`);
    }
  }

  console.log(`setScreen: ok ${ok}, failed with event ${failWithEvent}, failed without event ${failNoEvent}`);
  serial.close();
  process.exitCode = failWithEvent + failNoEvent ? 1 : 0;
} else {
  console.log(`${ROUNDS} rounds: persisted write, gap ${GAP} ms, ${READS} tunneled ${WHICH}`);
  const pos = Array.from({ length: READS }, () => ({ ok: 0, fail: 0, lat: [], why: [] }));

  for (let w = 0; w < ROUNDS; w++) {
    const writeErr = await persistedWrite(w);
    if (writeErr) console.log(`  write ${w}: ${writeErr}`);
    if (GAP) await sleep(GAP);

    for (let r = 0; r < READS; r++) {
      const t0 = Date.now();
      try {
        const rr = await client.call(...CALLS[WHICH]);
        const payload = responsePayload(rr, CALLS[WHICH][0]);
        if (!payload || Object.keys(payload).length === 0) throw new Error("empty payload");
        pos[r].ok++;
        pos[r].lat.push(Date.now() - t0);
      } catch (e) {
        pos[r].fail++;
        if (pos[r].why.length < 3) pos[r].why.push(`${e.message} @${Date.now() - t0}ms`);
      }
    }
  }

  for (let r = 0; r < READS; r++) {
    const p = pos[r];
    p.lat.sort((a, b) => a - b);
    const p50 = p.lat.length ? p.lat[Math.floor(p.lat.length / 2)] : 0;
    console.log(`  read #${r}: ok ${p.ok}/${p.ok + p.fail}  p50 ${p50} ms` +
      (p.why.length ? `  e.g. ${p.why[0]}` : ""));
  }

  const okTotal = pos.reduce((a, p) => a + p.ok, 0);
  const total = pos.reduce((a, p) => a + p.ok + p.fail, 0);
  console.log(`total ok ${okTotal}/${total}`);
  serial.close();
  process.exitCode = pos.some((p) => p.fail) ? 1 : 0;
}
