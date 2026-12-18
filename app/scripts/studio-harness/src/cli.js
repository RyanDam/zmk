#!/usr/bin/env node
/*
 * Coban Tab 1a Studio RPC bench harness (backlog a14).
 *
 * Raw-serial ZMK Studio client: framing + protobuf straight from the
 * west module, so what runs here is exactly what the firmware speaks.
 * Bench wiring + baud: zmk/esp-port/tab1a-bench-runbook.md
 * (UART0 TX GPIO43 / RX GPIO44, P1 header, 115200 8N1).
 *
 * Usage: node src/cli.js --port /dev/cu.usbserial-XXXX <command> [...]
 *        node src/cli.js ... selftest
 */

import { parseArgs } from "node:util";
import { readFileSync } from "node:fs";
import { basename } from "node:path";
import { SerialPort } from "serialport";

import {
  StudioRpc,
  responsePayload,
  notificationPayload,
  MetaError,
} from "./rpc.js";

const USAGE = `studio-harness — Coban Tab 1a Studio RPC bench client (a14 + a15)

Global options:
  --port <path>   serial device (required; e.g. /dev/cu.usbserial-FT6...)
  --baud <n>      default 115200
  --raw           hex-dump every request frame (debug)

Commands:
  info | lock | reboot
  screens
  screen <name>
  time --sync | time
  display get | display set [brightness <pct>] [dim <pct>] [dimS <secs>] [blankS <secs>]
                  (a18: backlight level + the touch-idle rungs; 0 turns a rung
                   off; every write persists and answers with the live truth)
  clock get | clock set <layout> <clockStyle> <calStyle> <hourFmt> <ampm> <dateFmt> <dateVis>
                  (a18: layout 0 clock-only 1 calendar-only 2 fusion; hourFmt
                   0 24h 1 12h; ampm 0 hide 1 show; dateFmt 0 DD/MM/YYYY
                   1 MM/DD/YYYY 2 YYYY/MM/DD 3 "5 Dec 2026"; dateVis 0 show 1 hide)
  theme get | theme set <bg> <textP> <textS> <accent> <inactive>   (hex, 0xRRGGBB)
  stats config [layout m1 m2 m3 m4]
  stats push [--demo] [--hz N] [--for SECS]
  pomo get | status | set <sets> <work_s> <rest_s> <noti> | start | pause | resume | cancel
  assets list | activate <name> | delete <name> | status | gc
  assets bg [on|off [tint <0-255>]]
                  (a18: the shared background art on every page + its scrim;
                   no args reads, and a write persists)
  assets upload <file> [--name <n>] [--kind gif|json] [--fps N]
                  [--corrupt] [--resume]
                  (a15: 1 KB chunked upload, CRC-32 verified device-side;
                   --corrupt flips a byte to prove commit-last safety;
                   --resume continues an interrupted session via upload_status)
  keymap get | rebind <layer> <pos> <behaviorId> [param1 param2] | save | discard
  macro list | rename <idx> <name> | save
  selftest [--only <name substring>]
                  (the a14/a15 acceptance walk; --only runs just the steps whose
                   name matches, for re-running one that flaked)
`;

function parse() {
  const { values, positionals } = parseArgs({
    options: {
      port: { type: "string" },
      baud: { type: "string", default: "115200" },
      raw: { type: "boolean", default: false },
      demo: { type: "boolean", default: false },
      sync: { type: "boolean", default: false },
      hz: { type: "string", default: "2" },
      for: { type: "string", default: "10" },
      name: { type: "string" },
      kind: { type: "string" },
      fps: { type: "string", default: "15" },
      corrupt: { type: "boolean", default: false },
      resume: { type: "boolean", default: false },
      only: { type: "string" },
    },
    allowPositionals: true,
  });
  return { values, args: positionals };
}

const ok = (msg) => console.log(`  ✔ ${msg}`);
const pjson = (label, obj) => console.log(`  ${label}: ${JSON.stringify(obj)}`);

/* nanopb omits any reply field equal to its default, so a plain uint32/bool arrives
 * ABSENT when it is 0 or false — and here those are real values (never blank, 24 h,
 * clock-only, no scrim, background off). Never compare or print one raw. */
const u32 = (v) => v ?? 0;
const bit = (v) => Boolean(v);

/* RPC_NOT_FOUND (2): the handler is not in this build. Lets callers tell "this
 * firmware has no locking" apart from a genuine failure. */
const isNotSupported = (e) =>
  e instanceof MetaError && (e.code === 2 || e.code === "RPC_NOT_FOUND");

function colorToProto(hex) {
  const v = parseInt(hex, 16);
  return { r: (v >> 16) & 0xff, g: (v >> 8) & 0xff, b: v & 0xff };
}
const colorFromProto = (c) =>
  "0x" + [c.r, c.g, c.b].map((x) => x.toString(16).padStart(2, "0")).join("");

/* Post-mortem polling window for `selftest`: how long to keep asking a silent
 * device before calling it wedged rather than merely slow (see postmortem).
 */
const RECOVER_WINDOW_MS = 180000;

/* zlib-compatible CRC-32 (the device verifies blobs with the same one) */
const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[n] = c >>> 0;
  }
  return t;
})();
function crc32(buf) {
  let c = 0xffffffff;
  for (let i = 0; i < buf.length; i++)
    c = CRC_TABLE[(c ^ buf[i]) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

const UPLOAD_CHUNK = 1024; // firmware assets.options max_size for data chunks

/* a15 selftest payload: the c14 upload gate structurally validates GIFs
 * (header, block walk, trailer-last — gif_validate.c), so the probe must be
 * a decodable gif, not just carry a good CRC. This is a real 64x64 solid
 * gif padded to exactly @p target bytes with a comment extension (0x21 0xFE)
 * before the trailer: the validator and the decoder both skip comment
 * sub-blocks, so the padding is invisible to them. */
const PROBE_GIF_B64 =
  "R0lGODlhQABAAIEAAP8A/wAAAAAAAAAAACwAAAAAQABAAEAIaQABCBxIsKDBgwgTKlzIsKHDhxAjSpxIsaLFixgzatzIsaPHjyBDihxJsqTJkyhTqlzJsqXLlzBjypxJs6bNmzhz6tzJs6fPn0CDCh1KtKjRo0iTKl3KtKnTp1CjSp1KtarVq1izagUQEAA7";

function makeProbeGif(target) {
  const base = Buffer.from(PROBE_GIF_B64, "base64");
  const body = base.subarray(0, base.length - 1); // drop the trailer
  // total = body + 0x21 0xFE + L payload + ceil(L/255) length bytes + terminator + trailer
  for (let l = 0; l < target; l++) {
    const chunks = l ? Math.ceil(l / 255) : 0;
    if (body.length + 2 + l + chunks + 1 + 1 === target) {
      const out = Buffer.alloc(target); // comment payload is zero-filled
      body.copy(out, 0);
      let p = body.length;
      out[p++] = 0x21;
      out[p++] = 0xfe;
      let i = 0;
      while (i < l) {
        const n = Math.min(255, l - i);
        out[p++] = n;
        p += n; // data bytes stay zero
        i += n;
      }
      out[p++] = 0x00; // block terminator
      out[p++] = 0x3b; // trailer, final byte
      return out;
    }
  }
  throw new Error(`cannot pad probe gif to ${target} B`);
}

/**
 * a15 chunked upload: begin -> data* -> end, lockstep (the RPC layer is
 * one-in-flight), progress from the device's upload_progress
 * notifications. Returns { committed, error, freeBytes }.
 */
async function uploadAsset(rpcClient, file, opts, ctx) {
  const data = readFileSync(file);
  const stem = basename(file)
    .replace(/@(\d+)\.[^.]+$/, "")
    .replace(/\.[^.]+$/, "");
  const name = (opts.name ?? stem).slice(0, 15);
  if (!name) throw new Error("empty asset name");
  const kind =
    (opts.kind ?? (file.endsWith(".json") ? "json" : "gif")) === "json" ? 1 : 0;
  const fps = Number(opts.fps);
  const sum = crc32(data);

  let resumeFrom = 0;
  if (opts.resume) {
    const st = responsePayload(
      await rpcClient.call("assets", "uploadStatus", true),
      "assets"
    ).uploadStatus;
    if (!st?.active)
      throw new Error("--resume: no active session on the device");
    if (st.name !== name)
      throw new Error(
        `--resume: device session is "${st.name}", file is "${name}"`
      );
    if (st.accepted % UPLOAD_CHUNK !== 0) {
      throw new Error(
        `--resume: accepted ${st.accepted} not chunk-aligned — abort and restart`
      );
    }
    resumeFrom = st.accepted;
    console.log(`  resuming "${name}" at ${resumeFrom} B`);
  } else {
    const begin = async () =>
      responsePayload(
        /* retries + the clear below cover the same lost-reply window as
         * uploadData: a begin that timed out but landed answers "session
         * open" on resend, which the clear path resolves. */
        await rpcClient.call(
          "assets",
          "uploadBegin",
          { name, size: data.length, crc32: sum, kind, fps },
          { retries: 6 }
        ),
        "assets"
      ).uploadBegin;

    /* The bench image answers refused begins with one instrumented crumb line
     * per call, boot reports included: drain until a begin is accepted (an
     * accepted begin leaves our session open, which is what the pump wants).
     * On the product image this is one begin + one abort at most. */
    let b = null;
    for (let attempt = 0; attempt < 30; attempt++) {
      b = await begin();
      if (b?.accepted) {
        break;
      }
      await rpcClient
        .call("assets", "uploadAbort", {}, { timeoutMs: 5000, retries: 2 })
        .catch(() => {});
    }
    if (!b?.accepted)
      throw new Error(`begin refused: ${b?.error ?? "no response"}`);
    console.log(
      `  begin "${name}" ${data.length} B crc=${sum.toString(16)} (free ${((b.freeBytes ?? 0) / 1024) | 0} KiB)`
    );
  }

  const t0 = Date.now();
  const seenProgress = new Set();
  const tap = (n) => {
    const p = notificationPayload(n, "assets")?.uploadProgress;
    if (p && p.name === name && !p.gcRunning && p.totalBytes > 0) {
      const pct = Math.floor((p.acceptedBytes / p.totalBytes) * 20) * 5;
      if (!seenProgress.has(pct)) {
        seenProgress.add(pct);
        process.stdout.write(`\r  ${String(pct).padStart(3)}%`);
      }
    }
  };
  rpcClient.onNotification(tap);

  let ended = false;
  try {
    let seq = Math.floor(resumeFrom / UPLOAD_CHUNK);
    for (let off = resumeFrom; off < data.length; off += UPLOAD_CHUNK, seq++) {
      const chunk = Buffer.from(
        data.subarray(off, Math.min(off + UPLOAD_CHUNK, data.length))
      );
      if (opts.corrupt && off <= resumeFrom && chunk.length > 8) {
        chunk[4] ^= 0xff; // first staged chunk corrupted -> device CRC must catch it
      }
      const r = responsePayload(
        /* retries: the host's USB stack can hold a bulk OUT burst for seconds
         * (~43 KiB in on macOS), losing the reply but not the chunk — the
         * device re-acks a repeat seq, so an identical resend recovers. */
        await rpcClient.call(
          "assets",
          "uploadData",
          { seq, data: chunk },
          { retries: 6 }
        ),
        "assets"
      ).uploadData;
      if (r?.error) {
        throw new Error(`data #${seq} refused: ${r.error}`);
      }
    }
    let e;
    try {
      e = responsePayload(
        /* UploadEndRequest / UploadAbortRequest are empty *messages*, not bools: protobufjs
         * rejects `true` for a message field, and oneof presence is what selects the request
         * type, so the payload must be {}. */
        await rpcClient.call("assets", "uploadEnd", {}, { timeoutMs: 30000 }),
        "assets"
      ).uploadEnd;
    } catch (endErr) {
      /* uploadEnd is not re-sendable (a second end answers "no open session"), so a
       * reply lost in the host's throttled window is checked against the store
       * instead: the asset listed at full size means the commit already landed. */
      const l =
        responsePayload(
          await rpcClient.call("assets", "listAssets", true, { retries: 4 }),
          "assets"
        ).listAssets ?? {};
      if (
        !(l.assets ?? []).some((a) => a.name === name && a.len === data.length)
      ) {
        throw endErr;
      }
      console.error(
        `  uploadEnd reply lost — listAssets proves "${name}" committed`
      );
      e = { committed: true };
    }
    ended = true;
    const secs = (Date.now() - t0) / 1000;
    process.stdout.write("\r");
    console.log(
      `  end: committed=${!!e?.committed} ${e?.error ? `error="${e.error}" ` : ""}` +
        `(${((data.length - resumeFrom) / 1024 / secs).toFixed(1)} KiB/s over the wire, ` +
        `${data.length} B total, free ${((e?.freeBytes ?? 0) / 1024) | 0} KiB)`
    );
    return { committed: !!e?.committed, error: e?.error ?? "", name };
  } catch (err) {
    /* Anything that goes wrong before `end` — a chunk whose reply never came, a
     * refused chunk, a lost `end` — must still close the session on the device. A
     * half-open session makes every later uploadBegin answer "session open", so one
     * bad transfer would wedge the bench until the board is rebooted. Best effort:
     * if the device is the thing that stopped answering, this times out too.
     */
    if (!ended) {
      await rpcClient
        .call("assets", "uploadAbort", {}, { timeoutMs: 5000, retries: 4 })
        .catch(() => {});
    }
    throw err;
  } finally {
    const i = rpcClient.notificationHandlers.indexOf(tap);
    if (i >= 0) rpcClient.notificationHandlers.splice(i, 1);
  }
}

async function rpc(rr) {
  if (rr === null) return {};
  for (const subsys of [
    "screen",
    "theme",
    "stats",
    "pomo",
    "assets",
    "keymap",
    "macros",
    "core",
  ]) {
    if (rr[subsys]) return responsePayload(rr, subsys);
  }
  return rr;
}

/**
 * An upload that finishes — committed or refused — must leave no session behind.
 * That is what keeps one bad transfer from wedging the next one (c05), so the
 * selftest checks it instead of finding out by hand on the next run.
 */
async function assertNoUploadSession(rpcClient, label) {
  const st =
    (
      await rpc(
        await rpcClient.call("assets", "uploadStatus", true, { retries: 4 })
      )
    ).uploadStatus ?? {};
  if (st.active) {
    throw new Error(
      `${label}: device still holds the upload session "${st.name}" (${st.accepted} B)`
    );
  }
}

/* ---- commands ------------------------------------------------------- */

const cmds = {
  async info(rpcClient) {
    const p = await rpc(await rpcClient.call("core", "getDeviceInfo", true));
    const name = p.getDeviceInfo?.name ?? "(no name)";
    ok(`device: ${name}`);
    const lock = await rpc(await rpcClient.call("core", "getLockState", true));
    pjson("lock", lock.getLockState);
  },

  async lock(rpcClient) {
    try {
      await rpcClient.call("core", "lock", true);
      ok("unlocked (10 min idle timeout)");
    } catch (e) {
      /* CONFIG_ZMK_STUDIO_LOCKING=n compiles the handler out, so `lock` is not a no-op
       * there — it answers RPC_NOT_FOUND — while SECURED calls already work because the
       * lock state is UNLOCKED from boot. */
      if (!isNotSupported(e)) throw e;
      ok("no locking on this build — SECURED calls already reachable");
    }
  },

  async reboot(rpcClient) {
    await rpcClient.call("core", "reboot", true);
    ok("reboot requested — device drops in ~500 ms");
  },

  async screens(rpcClient) {
    const p = await rpc(await rpcClient.call("screen", "getScreens", {}));
    const g = p.getScreens ?? {};
    for (const s of g.screens ?? []) {
      console.log(
        `  ${s.name === g.current ? ">" : " "} ${s.name} (order ${s.order})`
      );
    }
    pjson("current", g.current);
  },

  async screen(rpcClient, [name]) {
    if (!name) throw new Error("screen <name>");
    await rpc(await rpcClient.call("screen", "setScreen", { name }));
    ok(`screen -> ${name} (watch the panel)`);
  },

  async time(rpcClient, _a, opts) {
    if (opts.sync) {
      const epoch = Math.floor(Date.now() / 1000);
      await rpc(await rpcClient.call("screen", "setTime", { epochS: epoch }));
      ok(`set_time ${epoch} (host clock)`);
    }
    const p = await rpc(await rpcClient.call("screen", "getTime", true));
    const g = p.getTime ?? {};
    pjson("device clock", {
      epochS: g.epochS,
      synced: g.synced,
      utc: new Date((g.epochS ?? 0) * 1000).toISOString(),
    });
    if (opts.sync && !g.synced)
      throw new Error("synced flag still false after set_time");
  },

  async display(rpcClient, [what, ...rest]) {
    if (what === "set") {
      // Wrapped values: presence is what makes the write partial, so a
      // brightness slider never has to know the idle policy.
      const fields = {
        brightness: "brightnessPct",
        dim: "dimPct",
        dimS: "dimTimeoutS",
        blankS: "blankTimeoutS",
      };
      const payload = {};
      for (let i = 0; i < rest.length; i += 2) {
        const key = fields[rest[i]];
        const value = Number(rest[i + 1]);
        if (!key)
          throw new Error(
            `display set: unknown "${rest[i]}" (brightness|dim|dimS|blankS)`
          );
        if (!Number.isInteger(value) || value < 0) {
          throw new Error(`display set ${rest[i]}: needs a whole number`);
        }
        payload[key] = { value };
      }
      if (Object.keys(payload).length === 0) {
        throw new Error(
          "display set [brightness <pct>] [dim <pct>] [dimS <secs>] [blankS <secs>]"
        );
      }
      const p = await rpc(
        await rpcClient.call("screen", "setDisplayConfig", payload)
      );
      pjson("live", p.setDisplayConfig?.config ?? p.setDisplayConfig);
      ok(
        "display config applied + persisted (0 on a rung turns that rung off)"
      );
      return;
    }
    const p = await rpc(await rpcClient.call("screen", "getDisplayConfig", {}));
    const c = p.getDisplayConfig ?? {};
    pjson("display", c);
    /* Plain proto3 fields arrive absent when they are 0, and 0 is a real value here
     * (0 % brightness, "never blank"), so print 0, not undefined. */
    console.log(
      `  active ${u32(c.brightnessPct)}% -> dim ${u32(c.dimPct)}% after ${u32(c.dimTimeoutS)}s` +
        ` -> blank after ${u32(c.blankTimeoutS)}s (0 = never)`
    );
  },

  async clock(rpcClient, [what, ...rest]) {
    if (what === "set") {
      if (rest.length !== 7) {
        throw new Error(
          "clock set <layout> <clockStyle> <calStyle> <hourFmt> <ampm> <dateFmt> <dateVis>"
        );
      }
      const names = [
        "layout",
        "clockStyle",
        "calendarStyle",
        "hourFormat",
        "hourIndicator",
        "dateFormat",
        "dateVisibility",
      ];
      const config = {};
      names.forEach((name, i) => {
        const value = Number(rest[i]);
        if (!Number.isInteger(value) || value < 0)
          throw new Error(`clock set ${name}: needs a number`);
        config[name] = value;
      });
      const p = await rpc(
        await rpcClient.call("screen", "setClockConfig", { config })
      );
      pjson("live", p.setClockConfig?.config ?? p.setClockConfig);
      ok("clock page rebuilt with the new config + persisted");
      return;
    }
    const p = await rpc(await rpcClient.call("screen", "getClockConfig", {}));
    const c = p.getClockConfig ?? {};
    pjson("clock", c);
    /* Absent id == 0, and 0 is a real choice here (clock-only, 24 h, DD/MM). */
    console.log(
      `  layout ${u32(c.layout)} hour ${c.hourFormat === 1 ? "12h" : "24h"}` +
        ` marker ${c.hourIndicator === 1 ? "AM/PM" : "off"}` +
        ` date fmt ${u32(c.dateFormat)} vis ${c.dateVisibility === 1 ? "hidden" : "shown"}`
    );
  },

  async theme(rpcClient, [what, ...rest]) {
    if (what === "set") {
      if (rest.length !== 5)
        throw new Error("theme set <bg> <textP> <textS> <accent> <inactive>");
      const [background, textPrimary, textSecondary, accent, inactive] =
        rest.map(colorToProto);
      await rpcClient.call("theme", "setTheme", {
        theme: { background, textPrimary, textSecondary, accent, inactive },
      });
      ok("theme applied live + persisted");
      return;
    }
    const p = await rpc(await rpcClient.call("theme", "getTheme", true));
    const t = p.getTheme ?? {};
    for (const [k, v] of Object.entries(t)) {
      console.log(`  ${k.padEnd(15)} ${colorFromProto(v)}`);
    }
  },

  async stats(rpcClient, [what, ...rest], opts) {
    if (what === "config" && rest.length > 0) {
      const [layout, ...metrics] = rest.map(Number);
      await rpcClient.call("stats", "setStatsConfig", {
        config: { layout, metricIds: metrics },
      });
      ok(`stats config -> layout ${layout}, metrics ${metrics.join(",")}`);
      return;
    }
    if (what === "push") {
      const hz = Number(opts.hz);
      const secs = Number(opts.for);
      const end = Date.now() + secs * 1000;
      let n = 0;
      console.log(
        `  pushing demo frames at ${hz} Hz for ${secs}s (Ctrl-C stops)`
      );
      while (Date.now() < end) {
        const t = n / hz;
        const values = [
          {
            id: 0x01,
            value: Math.round(50 + 50 * Math.sin(t * 2)),
            max: 100,
            unitId: 0x01,
          },
          {
            id: 0x02,
            value: Math.round(40 + 20 * Math.sin(t * 1.3)),
            max: 95,
            unitId: 0x02,
          },
          {
            id: 0x03,
            value: Math.round(16 + 12 * Math.sin(t * 0.7)),
            max: 32,
            unitId: 0x05,
          },
          {
            id: 0x04,
            value: Math.round(50 + 50 * Math.cos(t * 1.7)),
            max: 100,
            unitId: 0x01,
          },
        ];
        await rpcClient.call("stats", "pushStatsData", { values });
        n++;
        await new Promise((r) => setTimeout(r, 1000 / hz));
      }
      ok(
        `${n} frames pushed (stats screen animates; bars grey out after the stale window)`
      );
      return;
    }
    const p = await rpc(await rpcClient.call("stats", "getStatsConfig", true));
    pjson("stats config", p.getStatsConfig);
  },

  async pomo(rpcClient, [what, ...rest]) {
    const map = {
      start: "start",
      pause: "pause",
      resume: "resume",
      cancel: "cancel",
    };
    if (map[what]) {
      const p = await rpc(await rpcClient.call("pomo", map[what], true));
      ok(`pomo ${what}: ${JSON.stringify(p[map[what]])}`);
      return;
    }
    if (what === "set") {
      if (rest.length !== 4)
        throw new Error("pomo set <sets> <work_s> <rest_s> <noti>");
      const [sets, workS, restS, notiMode] = rest.map(Number);
      await rpcClient.call("pomo", "setConfig", {
        config: { sets, workS, restS, notiMode },
      });
      ok("pomo config set (clamped) + persisted");
      return;
    }
    if (what === "status") {
      const p = await rpc(await rpcClient.call("pomo", "getStatus", true));
      pjson("status", p.getStatus);
      return;
    }
    const p = await rpc(await rpcClient.call("pomo", "getConfig", true));
    pjson("config", p.getConfig);
  },

  async assets(rpcClient, [what, ...rest], opts, ctx) {
    if (what === "activate") {
      await rpcClient.call("assets", "activateAsset", { name: rest[0] });
      ok(`activated ${rest[0]} (background swaps within ~200 ms)`);
      return;
    }
    if (what === "delete") {
      await rpc(
        await rpcClient.call("assets", "deleteAsset", { name: rest[0] })
      );
      ok(
        `deleted ${rest[0]} (new manifest generation; built-ins survive as fallback)`
      );
      return;
    }
    if (what === "status") {
      const p = await rpc(await rpcClient.call("assets", "uploadStatus", true));
      pjson("session", p.uploadStatus ?? {});
      return;
    }
    if (what === "gc") {
      const p = await rpc(
        await rpcClient.call("assets", "uploadGc", true, { timeoutMs: 30000 })
      );
      pjson("gc", p.uploadGc ?? {});
      console.log(
        "  (compaction runs async on the device; watch upload_progress notifications)"
      );
      return;
    }
    if (what === "upload") {
      if (!rest[0]) throw new Error("assets upload <file>");
      const r = await uploadAsset(rpcClient, rest[0], opts, ctx);
      if (!r.committed) throw new Error(`upload not committed: ${r.error}`);
      ok(`uploaded "${r.name}" (list to confirm; activate to play it live)`);
      return;
    }
    if (what === "bg") {
      if (rest[0] === "on" || rest[0] === "off") {
        const payload = { enabled: { value: rest[0] === "on" } };
        const ti = rest.indexOf("tint");
        if (ti >= 0) {
          const value = Number(rest[ti + 1]);
          if (!Number.isInteger(value) || value < 0 || value > 255) {
            throw new Error("assets bg tint <0-255>");
          }
          payload.tintOpa = { value };
        }
        const p = await rpc(
          await rpcClient.call("assets", "setBackground", payload)
        );
        pjson("live", p.setBackground);
        ok("background art + scrim applied and persisted (every page)");
        return;
      }
      const p = await rpc(
        await rpcClient.call("assets", "getBackground", true)
      );
      const b = p.getBackground ?? {};
      pjson("background", b);
      console.log(`  ${b.enabled ? "on" : "off"}, scrim opa ${b.tintOpa}/255`);
      return;
    }
    const p = await rpc(await rpcClient.call("assets", "listAssets", true));
    const l = p.listAssets ?? {};
    pjson("ready/active", {
      ready: l.ready,
      active: l.active,
      generation: l.generation,
      free: `${((l.freeBytes ?? 0) / 1024) | 0} KiB`,
    });
    for (const a of l.assets ?? []) {
      console.log(
        `  ${a.name.padEnd(16)} kind=${a.kind} len=${a.len} fps=${a.fps}`
      );
    }
  },

  async keymap(rpcClient, [what, ...rest]) {
    if (what === "rebind") {
      const [layer, pos, behaviorId, p1 = 0, p2 = 0] = rest.map(Number);
      const p = await rpc(
        await rpcClient.call("keymap", "setLayerBinding", {
          layerId: layer,
          keyPosition: pos,
          binding: { behaviorId, param1: p1, param2: p2 },
        })
      );
      ok(`set_layer_binding -> ${p.setLayerBinding}`);
      return;
    }
    if (what === "save" || what === "discard") {
      const p = await rpc(
        await rpcClient.call(
          "keymap",
          what === "save" ? "saveChanges" : "discardChanges",
          true
        )
      );
      ok(
        `keymap ${what}: ${JSON.stringify(p[what === "save" ? "saveChanges" : "discardChanges"])}`
      );
      return;
    }
    const p = await rpc(await rpcClient.call("keymap", "getKeymap", true));
    const km = p.getKeymap ?? {};
    for (const [i, layer] of (km.layers ?? []).entries()) {
      console.log(
        `  layer ${i}: ${layer.bindings?.length} bindings, ${layer.name ?? layer.displayName ?? ""}`
      );
    }
    pjson(
      "physicalLayouts",
      km.physicalLayouts?.layouts?.map((l) => l.name) ?? km.physicalLayouts
    );
  },

  async macro(rpcClient, [what, ...rest]) {
    if (what === "rename") {
      const [idx, name] = [Number(rest[0]), rest.slice(1).join(" ")];
      await rpcClient.call("macros", "setMacroName", { index: idx, name });
      ok(`macro ${idx} -> "${name}" (staged; save persists)`);
      return;
    }
    if (what === "save") {
      await rpcClient.call("macros", "saveChanges", true);
      ok("macros saved");
      return;
    }
    const p = await rpc(await rpcClient.call("macros", "getMacroList", true));
    for (const m of p.getMacroList?.macros ?? []) {
      console.log(`  ${m.index}: "${m.name}" (max ${m.maxSteps} steps)`);
    }
  },

  /* ---- selftest: the a14 acceptance sequence ------------------------ */
  async selftest(rpcClient, _a, o, ctx) {
    const results = [];

    /* A timeout says only that nothing came back, not what stopped: the host's RPC
     * thread may be busy, dead, or the peer may have stopped answering. One
     * host-local call, one tunneled call and one store call, each with a ceiling
     * long enough to separate "slow" from "gone" — and they have to run in the SAME
     * session the failure happened in, which is why they live here.
     */
    /* Every Studio call shares one thread on the device, so one slow call shows up
     * as latency on whatever was queued behind it. Record the slow ones even when
     * the run passes: that is what separates "a tunneled call costs the host its
     * budget" from "the device is wedged", without needing a failure to happen.
     */
    const slow = [];
    const origCall = rpcClient.call.bind(rpcClient);
    rpcClient.call = async (sys, type, payload, opts) => {
      const t0 = Date.now();
      try {
        return await origCall(sys, type, payload, opts);
      } finally {
        const ms = Date.now() - t0;
        if (ms > 1000) {
          slow.push(`${sys}.${type} ${ms} ms`);
        }
      }
    };

    const postmortem = async () => {
      /* A bench image refuses one `assets.uploadBegin` per pending AMP breadcrumb and
       * carries the record in `error` (esp-port/bringup/tab1a-amp-crumbreport.conf),
       * which is how a fault on the wired pair — no console, PHY owned by the device
       * stack — reaches a log at all. Read them all: consuming a line silently here
       * would lose it.
       */
      const crumbReadout = async () => {
        const out = [];
        for (let i = 0; i < 3; i++) {
          let refused;
          try {
            const p = responsePayload(
              await rpcClient.call(
                "assets",
                "uploadBegin",
                { name: "crumbread", size: 1024, crc32: 0, kind: 0, fps: 15 },
                { timeoutMs: 8000 }
              ),
              "assets"
            ).uploadBegin;
            if (p?.accepted) {
              await rpcClient
                .call("assets", "uploadAbort", {}, { timeoutMs: 5000 })
                .catch(() => {});
              out.push(
                "breadcrumb: none pending (or this image carries no reader)"
              );
              break;
            }
            refused = p?.error ?? "";
          } catch (e) {
            out.push(
              `breadcrumb: readout failed (${String(e.message).slice(0, 24)})`
            );
            break;
          }

          if (!/^c[01] F\d+ /.test(refused)) {
            out.push(`breadcrumb: uploadBegin answered "${refused}"`);
            break;
          }
          out.push(`breadcrumb: ${refused}`);
        }
        return out.join(", ");
      };

      const probe = async (label, sys, type, payload) => {
        const t0 = Date.now();
        try {
          await rpcClient.call(sys, type, payload, { timeoutMs: 30000 });
          return `${label} answered ${Date.now() - t0} ms`;
        } catch {
          return `${label} silent ${Date.now() - t0} ms`;
        }
      };
      const parts = [
        await probe("host-local keymap", "keymap", "getKeymap", true),
        await probe("tunneled screen", "screen", "getDisplayConfig", {}),
        await probe("store status", "assets", "uploadStatus", true),
        await crumbReadout(),
      ];

      /* Deadlock or just enormous? A stall bounded by flash work (every chunk of a
       * 64 KiB upload paying a park wait, say) answers eventually; a deadlock never
       * does. Poll until it speaks or the window closes.
       */
      let recovered = null;
      const t0 = Date.now();
      while (Date.now() - t0 < RECOVER_WINDOW_MS) {
        try {
          await rpcClient.call("keymap", "getKeymap", true, {
            timeoutMs: 10000,
          });
          recovered = Date.now() - t0;
          break;
        } catch {
          /* still stuck */
        }
      }

      return (
        `\n      after the timeout: ${parts.join("; ")};` +
        ` host-local recovered ${recovered === null ? `never within ${RECOVER_WINDOW_MS / 1000} s` : `${recovered} ms`}`
      );
    };

    let spent = false;

    const step = async (name, fn) => {
      if (o.only && !name.includes(o.only)) {
        return;
      }
      if (spent) {
        /* The post-mortem already showed the session is gone; the steps after it
         * would measure the wedge, not the feature.
         */
        return;
      }
      try {
        await fn();
        results.push([name, true]);
        console.log(`  ✔ ${name}`);
      } catch (e) {
        results.push([name, false]);
        const pm = /timeout after/.test(e.message) ? await postmortem() : "";
        if (pm) {
          spent = true;
        }
        console.error(`  ✘ ${name}: ${e.message}${pm}`);
      }
    };

    await step("core.getDeviceInfo (transport alive)", async () => {
      await cmds.info(rpcClient);
    });

    await step("core.lock (SECURED handlers reachable)", async () => {
      await cmds.lock(rpcClient);
    });

    let screens;
    await step("screen list + navigate + screen_changed event", async () => {
      const p = await rpc(await rpcClient.call("screen", "getScreens", {}));
      screens = p.getScreens.screens.map((s) => s.name);
      if (screens.length < 5)
        throw new Error(`expected >=5 screens, got ${screens.length}`);

      const target = screens.find((s) => s !== p.getScreens.current);
      const ev = ctx.waitForNotification(
        (n) => notificationPayload(n, "screen").screenChanged,
        5000
      );
      await rpc(await rpcClient.call("screen", "setScreen", { name: target }));
      const seen = ctx.needEvent(await ev, "screen_changed");
      if (seen.name !== target)
        throw new Error(`screen_changed said ${seen.name}, wanted ${target}`);
      // restore
      await rpc(
        await rpcClient.call("screen", "setScreen", {
          name: p.getScreens.current,
        })
      );
    });

    await step("set_time -> clock shows synced", async () => {
      const epoch = Math.floor(Date.now() / 1000);
      await rpc(await rpcClient.call("screen", "setTime", { epochS: epoch }));
      const p = await rpc(await rpcClient.call("screen", "getTime", true));
      if (!p.getTime.synced) throw new Error("synced false after set_time");
      if (Math.abs(p.getTime.epochS - epoch) > 3)
        throw new Error("clock did not move");
      console.log(`    (owner check: the clock page shows the synced state)`);
    });

    await step("theme get/set/restore + theme_changed event", async () => {
      const before = (
        await rpc(await rpcClient.call("theme", "getTheme", true))
      ).getTheme;
      /* A colour of #000000 is all-defaults, so nanopb omits the whole sub-message:
       * read channels through u32(), not `.r`. */
      const accent = {
        r: u32(before.accent?.r),
        g: u32(before.accent?.g),
        b: u32(before.accent?.b),
      };
      accent.r = (accent.r + 32) & 0xff;
      const ev = ctx.waitForNotification(
        (n) => notificationPayload(n, "theme"),
        5000
      );
      await rpcClient.call("theme", "setTheme", {
        theme: { ...before, accent },
      });
      ctx.needEvent(await ev, "theme_changed");
      const after = (await rpc(await rpcClient.call("theme", "getTheme", true)))
        .getTheme;
      if (u32(after.accent?.r) !== accent.r)
        throw new Error("theme not applied");
      await rpcClient.call("theme", "setTheme", { theme: before }); // restore
      console.log(`    (owner check: accent recolors live, then restores)`);
    });

    await step(
      "display config get/partial set/restore + display_config_changed",
      async () => {
        const before = (
          await rpc(await rpcClient.call("screen", "getDisplayConfig", {}))
        ).getDisplayConfig;
        if (before.brightnessPct === undefined && before.dimPct === undefined) {
          throw new Error("no display config in the reply");
        }

        const ev = ctx.waitForNotification(
          (n) => notificationPayload(n, "screen").displayConfigChanged,
          5000
        );
        const p = await rpc(
          await rpcClient.call("screen", "setDisplayConfig", {
            brightnessPct: { value: 40 },
          })
        );
        const live = p.setDisplayConfig?.config ?? p.setDisplayConfig;
        const seen = ctx.needEvent(await ev, "display_config_changed");
        if (live.brightnessPct !== 40)
          throw new Error(`reply said ${live.brightnessPct}%`);
        if (seen.brightnessPct !== 40)
          throw new Error(`event said ${seen.brightnessPct}%`);
        // Partial: the rungs nobody sent must survive.
        if (
          u32(live.dimTimeoutS) !== u32(before.dimTimeoutS) ||
          u32(live.blankTimeoutS) !== u32(before.blankTimeoutS)
        ) {
          throw new Error("partial write clobbered the idle policy");
        }

        // Out of range gets clamped, never rejected: 255 is pad10a's byte, and a
        // client that sends it must land on full, not on an error.
        const clamped = await rpc(
          await rpcClient.call("screen", "setDisplayConfig", {
            brightnessPct: { value: 255 },
            dimPct: { value: 90 },
          })
        );
        const c = clamped.setDisplayConfig?.config ?? clamped.setDisplayConfig;
        if (u32(c.brightnessPct) !== 100 || u32(c.dimPct) !== 90) {
          throw new Error(`clamp gave ${c.brightnessPct}/${c.dimPct}`);
        }
        // An oversized timeout clamps too (0 on a rung means "never").
        const long = await rpc(
          await rpcClient.call("screen", "setDisplayConfig", {
            blankTimeoutS: { value: 1e6 },
          })
        );
        const l = long.setDisplayConfig?.config ?? long.setDisplayConfig;
        if (u32(l.blankTimeoutS) > 3600)
          throw new Error(`blank timeout ${l.blankTimeoutS}s not clamped`);

        await rpcClient.call("screen", "setDisplayConfig", {
          brightnessPct: { value: u32(before.brightnessPct) },
          dimPct: { value: u32(before.dimPct) },
          dimTimeoutS: { value: u32(before.dimTimeoutS) },
          blankTimeoutS: { value: u32(before.blankTimeoutS) },
        });
        const back = (
          await rpc(await rpcClient.call("screen", "getDisplayConfig", {}))
        ).getDisplayConfig;
        for (const k of [
          "brightnessPct",
          "dimPct",
          "dimTimeoutS",
          "blankTimeoutS",
        ]) {
          if (u32(back[k]) !== u32(before[k]))
            throw new Error(`restore failed for ${k}`);
        }
        console.log(
          `    (owner check: duty drops to 40% then restores; the dim rung never exceeds the active one)`
        );
      }
    );

    await step(
      "clock config 12h + AM/PM + date format, bad id rejected",
      async () => {
        const before = (
          await rpc(await rpcClient.call("screen", "getClockConfig", {}))
        ).getClockConfig;

        const ev = ctx.waitForNotification(
          (n) => notificationPayload(n, "screen").clockConfigChanged,
          5000
        );
        const next = {
          ...before,
          layout: 0,
          hourFormat: 1,
          hourIndicator: 1,
          dateFormat: 3,
          dateVisibility: 0,
        };
        const p = await rpc(
          await rpcClient.call("screen", "setClockConfig", { config: next })
        );
        const live = p.setClockConfig?.config ?? p.setClockConfig;
        const seen = ctx.needEvent(await ev, "clock_config_changed");
        if (
          live.hourFormat !== 1 ||
          live.hourIndicator !== 1 ||
          live.dateFormat !== 3
        ) {
          throw new Error(`reply ${JSON.stringify(live)}`);
        }
        if (seen.dateFormat !== 3)
          throw new Error(`event said fmt ${seen.dateFormat}`);
        const now = (
          await rpc(await rpcClient.call("screen", "getClockConfig", {}))
        ).getClockConfig;
        if (now.hourFormat !== 1)
          throw new Error("config did not persist across reads");

        let rejected = false;
        try {
          await rpc(
            await rpcClient.call("screen", "setClockConfig", {
              config: { ...next, layout: 99 },
            })
          );
        } catch (e) {
          // A meta error is the device refusing the id; anything else (a
          // timeout) is a harness or link problem and must fail the step.
          if (!/device error/i.test(e.message)) throw e;
          rejected = true;
        }
        if (!rejected) throw new Error("out-of-range layout id was accepted");

        await rpc(
          await rpcClient.call("screen", "setClockConfig", { config: before })
        ); // restore
        console.log(
          `    (owner check: "09:15" + "PM" beside it, then "5 Dec 2026" above the hero)`
        );
      }
    );

    await step("stats config round-trip + data frame -> screen", async () => {
      const before = (
        await rpc(await rpcClient.call("stats", "getStatsConfig", true))
      ).getStatsConfig;
      const next = { ...before, layout: (u32(before.layout) + 1) % 4 };
      await rpcClient.call("stats", "setStatsConfig", { config: next });
      const now = (
        await rpc(await rpcClient.call("stats", "getStatsConfig", true))
      ).getStatsConfig;
      if (u32(now.layout) !== next.layout)
        throw new Error("layout not persisted");
      await rpcClient.call("stats", "setStatsConfig", { config: before }); // restore

      await rpcClient.call("stats", "pushStatsData", {
        values: [
          { id: 0x01, value: 42, max: 100, unitId: 0x01 },
          { id: 0x02, value: 51, max: 95, unitId: 0x02 },
        ],
      });
      console.log(
        `    (owner check on the stats page: layout flips back/forth, CPU "42%" bar lands)`
      );
    });

    await step("pomo config + start/cancel + state event", async () => {
      const before = (
        await rpc(await rpcClient.call("pomo", "getConfig", true))
      ).getConfig;
      const cfg = { sets: 2, workS: 120, restS: 60, notiMode: 0 };
      await rpcClient.call("pomo", "setConfig", { config: cfg });
      const now = (await rpc(await rpcClient.call("pomo", "getConfig", true)))
        .getConfig;
      if (now.workS !== 120 || now.sets !== 2)
        throw new Error(`config ${JSON.stringify(now)}`);

      const seen = [];
      const ev = ctx.waitForNotification(
        (n) => {
          const p = notificationPayload(n, "pomo").stateChanged;
          if (p) seen.push(p);
          return p;
        },
        8000,
        () => seen.some((s) => s.state === 1) // reached WORK
      );
      await rpc(await rpcClient.call("pomo", "start", true));
      ctx.needEvent(await ev, "pomo state_changed (WORK)");
      await rpc(await rpcClient.call("pomo", "cancel", true));
      await rpcClient.call("pomo", "setConfig", { config: before }); // restore
      console.log(`    (owner check: pomo page starts + cancels on the tab)`);
    });

    await step("assets list + activate (a14 seam still works)", async () => {
      const p = await rpc(await rpcClient.call("assets", "listAssets", true));
      const l = p.listAssets;
      if (l.assets.length === 0)
        throw new Error("asset store empty — pack + flash assets.bin first");
      await rpc(
        await rpcClient.call("assets", "activateAsset", {
          name: l.assets[0].name,
        })
      );
    });

    await step(
      "background art on/off + scrim + background_changed event",
      async () => {
        const before = (
          await rpc(await rpcClient.call("assets", "getBackground", true))
        ).getBackground;
        const wasOn = bit(before.enabled);
        const wantOn = !wasOn;

        const ev = ctx.waitForNotification(
          (n) => notificationPayload(n, "assets").backgroundChanged,
          5000
        );
        const p = await rpc(
          await rpcClient.call("assets", "setBackground", {
            enabled: { value: wantOn },
            tintOpa: { value: 160 },
          })
        );
        const live = p.setBackground;
        const seen = ctx.needEvent(await ev, "background_changed");
        /* Turning the art off answers with `enabled` omitted (false is the default), and a
         * tint of 0 likewise, so compare normalised values. */
        if (bit(live.enabled) !== wantOn)
          throw new Error(`reply did not flip: ${live.enabled}`);
        if (u32(live.tintOpa) !== 160)
          throw new Error(`scrim ${live.tintOpa}, wanted 160`);
        if (bit(seen.enabled) !== wantOn)
          throw new Error("event did not carry the flip");
        // Tint-only write must leave `enabled` alone (partial update).
        const tintOnly = await rpc(
          await rpcClient.call("assets", "setBackground", {
            tintOpa: { value: 40 },
          })
        );
        if (bit(tintOnly.setBackground.enabled) !== wantOn) {
          throw new Error("scrim-only write re-set enabled");
        }
        const now = (
          await rpc(await rpcClient.call("assets", "getBackground", true))
        ).getBackground;
        if (u32(now.tintOpa) !== 40) throw new Error("scrim not persisted");

        await rpcClient.call("assets", "setBackground", {
          /* Restore through the normalisers: if the art was OFF to begin with,
           * `before.enabled` is an absence, and { value: undefined } encodes an empty
           * wrapper the device reads as "not sent" — leaving the flip in place after an
           * otherwise green step. */
          enabled: { value: wasOn },
          tintOpa: { value: u32(before.tintOpa) },
        });
        console.log(
          `    (owner check: art hidden then back on every page; the scrim fades in/out)`
        );
      }
    );

    await step(
      "a15 upload 64 KiB -> list + generation bump -> activate live",
      async () => {
        const before = (
          await rpc(await rpcClient.call("assets", "listAssets", true))
        ).listAssets;
        const data = makeProbeGif(64 * 1024);
        const tmp = "/tmp/a15-selftest-probe.gif";
        (await import("node:fs")).writeFileSync(tmp, data);
        const r = await uploadAsset(
          rpcClient,
          tmp,
          { name: "a15probe", kind: "gif", fps: 15 },
          ctx
        );
        if (!r.committed) throw new Error(`committed=false (${r.error})`);
        await assertNoUploadSession(rpcClient, "after a committed upload");
        const after = (
          await rpc(await rpcClient.call("assets", "listAssets", true))
        ).listAssets;
        if (after.generation <= (before.generation ?? 0)) {
          throw new Error(
            `generation did not advance (${before.generation} -> ${after.generation})`
          );
        }
        if (!after.assets.some((a) => a.name === "a15probe"))
          throw new Error("probe asset not listed");
        await rpc(
          await rpcClient.call("assets", "activateAsset", { name: "a15probe" })
        );
        console.log(
          `    (owner check: background swaps to the probe gif — solid 64x64, no artifacts)`
        );
      }
    );

    await step(
      "a15 corrupt stream: committed=false, live image survives",
      async () => {
        const data = Buffer.alloc(8 * 1024, 0xa5);
        const tmp = "/tmp/a15-selftest-corrupt.gif";
        (await import("node:fs")).writeFileSync(tmp, data);
        const r = await uploadAsset(
          rpcClient,
          tmp,
          { name: "a15bad", kind: "gif", fps: 15, corrupt: true },
          ctx
        );
        if (r.committed) throw new Error("corrupt stream was committed!");
        if (!/crc/i.test(r.error))
          throw new Error(`expected crc error, got "${r.error}"`);
        await assertNoUploadSession(rpcClient, "after a refused upload");
        const l = (
          await rpc(await rpcClient.call("assets", "listAssets", true))
        ).listAssets;
        if (l.assets.some((a) => a.name === "a15bad"))
          throw new Error("corrupt entry leaked into manifest");
        await rpc(
          await rpcClient.call("assets", "activateAsset", { name: "a15probe" })
        );
        console.log(`    (owner check: art unaffected by the failed upload)`);
      }
    );

    await step(
      "a15 delete makes it real + builtin fallback survives",
      async () => {
        await rpc(
          await rpcClient.call("assets", "deleteAsset", { name: "a15probe" })
        );
        const l = (
          await rpc(await rpcClient.call("assets", "listAssets", true))
        ).listAssets;
        if (l.assets.some((a) => a.name === "a15probe"))
          throw new Error("deleted asset still listed");
        if (l.assets.length === 0)
          throw new Error("built-ins vanished after delete");
        await rpc(
          await rpcClient.call("assets", "activateAsset", {
            name: l.assets[0].name,
          })
        );
        console.log(
          `    (owner check: deleted art gone, original background back)`
        );
      }
    );

    await step(
      "keymap RPC rebind one position (stock keymap RPC)",
      async () => {
        const km = (
          await rpc(await rpcClient.call("keymap", "getKeymap", true))
        ).getKeymap;
        const b4 = km.layers[0].bindings[4];
        const b5 = km.layers[0].bindings[5];
        const set = async (pos, binding) => {
          const p = await rpc(
            await rpcClient.call("keymap", "setLayerBinding", {
              layerId: 0,
              keyPosition: pos,
              binding: {
                behaviorId: binding.behaviorId,
                param1: binding.param1,
                param2: binding.param2,
              },
            })
          );
          /* SetLayerBindingResponse is an *enum* whose OK is 0, so nanopb omits it and the
           * only honest reading of "no field" / 0 is success. */
          if (
            p.setLayerBinding &&
            p.setLayerBinding !== "SET_LAYER_BINDING_RESP_OK"
          )
            throw new Error(`resp ${p.setLayerBinding}`);
        };
        await set(4, b5);
        await rpc(await rpcClient.call("keymap", "saveChanges", true));
        const km2 = (
          await rpc(await rpcClient.call("keymap", "getKeymap", true))
        ).getKeymap;
        if (km2.layers[0].bindings[4].behaviorId !== b5.behaviorId)
          throw new Error("rebind not live");
        await set(4, b4);
        await rpc(await rpcClient.call("keymap", "saveChanges", true));
        console.log(
          `    (owner check: tile 5's label moved onto tile 4, then back)`
        );
      }
    );

    await step(
      "macros RPC rename a dynamic macro (stock macros RPC)",
      async () => {
        const list = (
          await rpc(await rpcClient.call("macros", "getMacroList", true))
        ).getMacroList.macros;
        const m0 = list[0];
        const before = m0.name ?? "";
        await rpcClient.call("macros", "setMacroName", {
          index: 0,
          name: "MAIL",
        });
        await rpcClient.call("macros", "saveChanges", true);
        const after = (
          await rpc(await rpcClient.call("macros", "getMacroList", true))
        ).getMacroList.macros[0];
        if (after.name !== "MAIL")
          throw new Error(`name after save: "${after.name}"`);
        await rpcClient.call("macros", "setMacroName", {
          index: 0,
          name: before,
        });
        await rpcClient.call("macros", "saveChanges", true);
        console.log(`    (owner check: keymap screen tile relabels live)`);
      }
    );

    if (slow.length) {
      console.log(
        `  calls over 1 s: ${slow.slice(0, 8).join(", ")}${slow.length > 8 ? " …" : ""}`
      );
    }

    const failed = results.filter(([, pass]) => !pass);
    console.log(
      `\nselftest: ${results.length - failed.length}/${results.length} passed`
    );
    if (failed.length) throw new Error(`${failed.length} step(s) failed`);
  },
};

/* ---- main ----------------------------------------------------------- */

const { values, args } = parse();
const command = args[0];
if (!command || command === "help") {
  console.log(USAGE);
  process.exit(command ? 0 : 1);
}
if (!values.port) {
  console.error("error: --port is required\n" + USAGE);
  process.exit(1);
}
if (!cmds[command]) {
  console.error(`unknown command "${command}"\n` + USAGE);
  process.exit(1);
}

const port = new SerialPort({
  path: values.port,
  baudRate: Number(values.baud),
});
/* serialport emits 'error', never 'err' (once("err") never fires, so an
 * open failure became an uncaught 'error' crash). Keep a session-long
 * listener so a mid-run unplug fails the run instead of crashing. */
port.on("error", (e) => console.error(`serial: ${e.message}`));
await new Promise((resolve, reject) => {
  port.once("open", resolve);
  port.once("error", reject);
});

const rpcClient = await StudioRpc.connect(port);
rpcClient.rawLog = values.raw;

const notifications = [];
rpcClient.onNotification((n) => notifications.push(n));

const ctx = {
  /** Resolve with the first mapped notification passing pred (or wait
   * one tick if pred omitted), or with null on timeout: a step creates its
   * waiter before the RPC that triggers the event, so a rejecting waiter the
   * step never reaches (because that RPC failed) would surface as an
   * unhandled rejection and take the whole run down with it. */
  waitForNotification(map, timeoutMs, pred) {
    const t0 = notifications.length;
    return new Promise((resolve) => {
      const check = () => {
        for (let i = t0; i < notifications.length; i++) {
          const mapped = map(notifications[i]);
          if (mapped && (!pred || pred(mapped))) {
            clearInterval(iv);
            clearTimeout(to);
            resolve(mapped);
            return true;
          }
        }
        return false;
      };
      const iv = setInterval(() => {
        if (check()) return;
      }, 50);
      const to = setTimeout(() => {
        clearInterval(iv);
        resolve(null);
      }, timeoutMs);
      check();
    });
  },

  /** Turn a timed-out wait into a failure that names the event. */
  needEvent(seen, what) {
    if (!seen) throw new Error(`no ${what} notification within the wait`);
    return seen;
  },
};

try {
  await cmds[command](rpcClient, args.slice(1), values, ctx);
  console.log("done");
  process.exitCode = 0;
} catch (e) {
  console.error(`FAIL: ${e.message}`);
  process.exitCode = 1;
} finally {
  await new Promise((r) => port.close(r));
}
