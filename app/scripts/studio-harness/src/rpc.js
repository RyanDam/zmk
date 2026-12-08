/*
 * RPC core over a raw serial stream: framing + zmk.studio.Request/
 * Response with request-id matching, a global single-flight mutex
 * (mirroring the reference client's call_rpc), meta-error mapping and
 * a notification tap.
 */

import { encodeFrame, FrameDecoder } from "./framing.js";
import { loadProtos } from "./protos.js";

export class MetaError extends Error {}
export class NoResponseError extends Error {}

const RPC_TIMEOUT_MS = 10000;

export class StudioRpc {
  constructor(port, root) {
    this.port = port;
    this.root = root;
    this.Request = root.lookupType("zmk.studio.Request");
    this.Response = root.lookupType("zmk.studio.Response");
    this.decoder = new FrameDecoder();
    /* Never 0: request_id is proto3 scalar, so an id of 0 is dropped on the
     * wire and the device's echo comes back without it — the first call of a
     * session would never match. (The ts client gets away with starting at 0
     * only because its decoder fills the default in.) */
    this.currentRequestId = 1;
    this.pending = null;
    this.queue = Promise.resolve(); // strict one-in-flight, like call_rpc
    this.notificationHandlers = [];
    this.rawLog = false;

    port.on("data", (chunk) => this.#onData(chunk));
  }

  static async connect(port) {
    const root = await loadProtos();
    return new StudioRpc(port, root);
  }

  onNotification(cb) {
    this.notificationHandlers.push(cb);
  }

  /**
   * call(subsystem, requestType, payload, opts) -> resolves with the
   * decoded RequestResponse object (e.g. {requestId, screen:
   * {responseType: {screens: [...]}}}); rejects on meta errors /
   * timeouts. opts.timeoutMs overrides RPC_TIMEOUT_MS (a15 upload_end
   * blocks the device until the flash commit lands).
   */
  /**
   * opts.retries re-sends an identical request after a timeout (never after a
   * device-answered error). Only for calls the device treats as idempotent —
   * uploadData re-acks a repeat seq, so a response lost in the host's USB
   * stack (macOS throttles bulk OUT by seconds after ~43 KiB on this board)
   * recovers without aborting the upload.
   */
  call(subsystem, requestType, payload = {}, opts = {}) {
    const attempt = (triesLeft) =>
      this.#call(subsystem, requestType, payload, opts).catch((e) => {
        const timedOut =
          e instanceof Error && e.message.startsWith("timeout after");
        if (!timedOut || triesLeft <= 0) {
          throw e;
        }
        console.error(
          `retrying ${subsystem}.${requestType} after timeout (${triesLeft} left)`
        );
        return attempt(triesLeft - 1);
      });
    const run = () => attempt(opts.retries ?? 0);
    const p = this.queue.then(run, run);
    this.queue = p.then(
      () => {},
      () => {}
    );
    return p;
  }

  #call(subsystem, requestType, payload, opts = {}) {
    return new Promise((resolve, reject) => {
      const id = this.currentRequestId++;
      let obj;
      try {
        /* protobufjs fromObject takes oneof MEMBERS directly (the
         * virtual `requestType` wrapper is toObject-only) — and it
         * silently drops unknown keys, so the nested form here once
         * encoded every request as an empty subsystem. */
        obj = this.Request.fromObject({
          requestId: id,
          [subsystem]: { [requestType]: payload },
        });
        const bytes = this.Request.encode(obj).finish();
        if (this.rawLog) {
          console.error(`TX ${Buffer.from(bytes).toString("hex")}`);
        }
        this.port.write(encodeFrame(bytes));
      } catch (e) {
        reject(e);
        return;
      }

      const sentAt = Date.now();
      const timer = setTimeout(() => {
        this.pending = null;
        reject(
          new Error(
            `timeout after ${Date.now() - sentAt} ms waiting for response to #${id} ` +
              `(${subsystem}.${requestType})`
          )
        );
      }, opts.timeoutMs ?? RPC_TIMEOUT_MS);

      this.pending = {
        id,
        resolve,
        reject,
        timer,
        sentAt,
        what: `${subsystem}.${requestType}`,
      };
    });
  }

  #onData(chunk) {
    let frames;
    try {
      frames = this.decoder.push(chunk);
    } catch (e) {
      console.error(`framing: ${e.message} (resynced)`);
      return;
    }

    for (const frame of frames) {
      let resp;
      try {
        resp = this.Response.decode(frame);
      } catch (e) {
        console.error(`decode failed: ${e.message}`);
        continue;
      }
      const obj = this.Response.toObject(resp, { defaults: false });

      if (obj.notification) {
        for (const cb of this.notificationHandlers) {
          cb(obj.notification);
        }
        continue;
      }

      const rr = obj.requestResponse;
      if (!rr || !this.pending) {
        continue;
      }
      /* A response to request 0 arrives with request_id absent (proto3 drops
       * the default), and this decoder keeps absences absent — read 0. */
      if ((rr.requestId ?? 0) !== this.pending.id) {
        continue; // stale
      }

      const { resolve, reject, timer, sentAt, what } = this.pending;
      this.pending = null;
      clearTimeout(timer);

      const meta = rr.meta;
      if (meta && "noResponse" in meta) {
        resolve(null);
      } else if (meta && "simpleError" in meta) {
        // GENERIC is enum 0 — truthiness would miss it, so test presence.
        // Elapsed time is the diagnosis: single-digit ms is the device
        // refusing/handing back an error, thousands of ms is a peer that
        // never answered at all. The call name belongs here as well: a refusal
        // and a timeout are indistinguishable inside a step that makes several
        // calls, and "which call" is the whole question.
        const err = new MetaError(
          `device error: ${this.#errorName(meta.simpleError)} (${meta.simpleError}) ` +
            `on ${what ?? `#${rr.requestId ?? "?"}`} after ${Date.now() - (sentAt ?? Date.now())} ms`
        );
        err.code = meta.simpleError; // let callers branch on the enum, not the text
        reject(err);
      } else {
        resolve(rr);
      }
    }
  }

  #errorName(code) {
    try {
      const byId = this.root.lookupEnum("zmk.meta.ErrorConditions").valuesById;
      return byId[code]?.name ?? `code ${code}`;
    } catch {
      return `code ${code}`;
    }
  }
}

/** The subsystem payload out of a decoded RequestResponse. protobufjs
 *  toObject yields oneof MEMBERS flat, so rr.assets is already the
 *  inner zmk.assets.Response object ({listAssets: {…}}). */
export function responsePayload(rr, subsystem) {
  return rr?.[subsystem] ?? {};
}

export function notificationPayload(n, subsystem) {
  return n?.[subsystem] ?? {};
}
