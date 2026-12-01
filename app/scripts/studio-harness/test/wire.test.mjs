/* a18 display-settings wire contract — run with: npm run wire-test
 *
 * Device-free on purpose: it encodes and decodes the a18 messages through the
 * same protobufjs + west-module protos the CLI uses, so a proto edit that
 * breaks what the firmware handlers assume fails here, not on the bench.
 * The device side of the same rules is nanopb, which agrees with proto3
 * presence semantics for these shapes.
 *
 * protobufjs fromObject takes oneof MEMBERS flat; the virtual `requestType`
 * wrapper is toObject-only (see src/rpc.js). */
import assert from "node:assert";

import { loadProtos } from "../src/protos.js";

const root = await loadProtos();
const Request = root.lookupType("zmk.studio.Request");
const Response = root.lookupType("zmk.studio.Response");
const Notification = root.lookupType("zmk.studio.Notification");

const roundTrip = (Type, obj, read) =>
  read(
    Type.toObject(Type.decode(Type.encode(Type.fromObject(obj)).finish()), {
      defaults: false,
      longs: Number,
    })
  );

const req = (subsystem, type, payload) =>
  roundTrip(Request, { requestId: 1, [subsystem]: { [type]: payload } }, (b) => b[subsystem]);

const resp = (subsystem, type, payload) =>
  roundTrip(
    Response,
    { requestResponse: { requestId: 1, [subsystem]: { [type]: payload } } },
    (b) => b.requestResponse[subsystem]
  );

const note = (subsystem, type, payload) =>
  roundTrip(Notification, { [subsystem]: { [type]: payload } }, (b) => b[subsystem]);

const DISPLAY = { brightnessPct: 100, dimPct: 40, dimTimeoutS: 60, blankTimeoutS: 300 };
const CLOCK = {
  layout: 2,
  clockStyle: 0,
  calendarStyle: 0,
  hourFormat: 1,
  hourIndicator: 1,
  dateFormat: 3,
  dateVisibility: 0,
};

// 1. Every a18 tag exists on both sides of each envelope.
assert.deepEqual(req("screen", "getDisplayConfig", {}), { getDisplayConfig: {} });
assert.deepEqual(resp("screen", "getDisplayConfig", DISPLAY), { getDisplayConfig: DISPLAY });
assert.deepEqual(req("screen", "getClockConfig", {}), { getClockConfig: {} });
assert.deepEqual(resp("screen", "getClockConfig", CLOCK), { getClockConfig: CLOCK });
assert.deepEqual(req("assets", "getBackground", true), { getBackground: true });
assert.deepEqual(resp("assets", "getBackground", { enabled: true, tintOpa: 160 }), {
  getBackground: { enabled: true, tintOpa: 160 },
});
assert.deepEqual(note("screen", "displayConfigChanged", DISPLAY), { displayConfigChanged: DISPLAY });
assert.deepEqual(note("screen", "clockConfigChanged", CLOCK), { clockConfigChanged: CLOCK });
assert.deepEqual(note("assets", "backgroundChanged", { enabled: false, tintOpa: 40 }), {
  backgroundChanged: { enabled: false, tintOpa: 40 },
});

// 2. The write replies carry the whole config inside `config`, so a client can
//    render what the device actually kept.
assert.deepEqual(resp("screen", "setClockConfig", { config: CLOCK }).setClockConfig.config, CLOCK);
assert.equal(
  resp("screen", "setDisplayConfig", { config: DISPLAY }).setDisplayConfig.config.brightnessPct,
  100
);

// 3. Partial writes: an omitted wrapped field stays ABSENT. Both set-handlers
//    patch only what arrived, so presence is the whole protocol.
const partial = req("screen", "setDisplayConfig", { dimPct: { value: 5 } }).setDisplayConfig;
assert.equal(partial.dimPct.value, 5);
for (const absent of ["brightnessPct", "dimTimeoutS", "blankTimeoutS"]) {
  assert.equal(partial[absent], undefined, `${absent} must not appear when not sent`);
}

// 4. A wrapped zero is a WRITE, not an absence: 0 brightness is a dark panel
//    and 0 blank timeout means "never blank" (a rung the client can set).
const zeros = req(
  "screen",
  "setDisplayConfig",
  Object.fromEntries(
    ["brightnessPct", "dimPct", "dimTimeoutS", "blankTimeoutS"].map((k) => [k, { value: 0 }])
  )
).setDisplayConfig;
for (const k of ["brightnessPct", "dimPct", "dimTimeoutS", "blankTimeoutS"]) {
  assert.equal(zeros[k].value, 0, `${k} zero must survive`);
}

// 5. BackgroundConfig is a plain message, so false/0 are explicit too, and the
//    scrim keeps the device's raw 0..255 LVGL scale (no percent round-trip).
assert.deepEqual(req("assets", "setBackground", { enabled: { value: false }, tintOpa: { value: 0 } })
  .setBackground, { enabled: { value: false }, tintOpa: { value: 0 } });
assert.deepEqual(note("assets", "backgroundChanged", { enabled: false, tintOpa: 0 })
  .backgroundChanged, { enabled: false, tintOpa: 0 });

// 6. An omitted `hour_format` never arrives, so the handler reads the zero it
//    was designed to mean: the tab's existing 24 h face. (protobufjs does
//    write an explicit 0, which decodes as 0; nanopb skips defaults and also
//    reads 0. Either way, zero is 24 h here — never pad10a's 12 h, which is
//    what a client that copies the pad10a byte without mapping it would get.)
assert.deepEqual(
  req("screen", "setClockConfig", { config: {} }).setClockConfig.config,
  {},
  "an empty config write must not invent ids"
);
assert.equal(
  req("screen", "setClockConfig", { config: { hourFormat: 0 } }).setClockConfig.config.hourFormat,
  0
);
assert.equal(
  req("screen", "setClockConfig", { config: { ...CLOCK, hourFormat: 1 } }).setClockConfig.config
    .hourFormat,
  1
);

// 7. request_id 0 is a trap this harness was once bitten by. protobufjs writes an explicit
//    0, so JS-to-JS hides it — but the device is nanopb, which omits any field equal to its
//    default, so its echo of a request whose id was 0 comes back WITHOUT the field. Decoded
//    with { defaults: false } (what presence-aware reads need) that is `undefined`, which
//    does not match a pending id of 0, and every first call of a session looks like a device
//    that never answers. So ids start at 1 in src/rpc.js and matching reads absent as 0. The
//    shape below is the reply nanopb actually sends.
const nanopbEcho = roundTrip(
  Response,
  { requestResponse: { core: { getDeviceInfo: { name: "Coban Tab 1A" } } } },
  (b) => b.requestResponse
);
assert.equal(nanopbEcho.requestId, undefined, "nanopb drops a 0 request id");
assert.equal(nanopbEcho.core.getDeviceInfo.name, "Coban Tab 1A", "...but keeps the payload");
assert.equal(
  roundTrip(Response, { requestResponse: { requestId: 1, core: { getDeviceInfo: { name: "x" } } } },
    (b) => b.requestResponse).requestId,
  1,
  "ids from 1 up survive the round-trip on both sides"
);

console.log("wire (a18 display settings): 7/7 vectors pass");
