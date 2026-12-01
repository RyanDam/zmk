/* Raw probe of a ZMK Studio RPC endpoint: is the transport live, and does this
 * specific request get an answer? Prints every byte back plus its decoded
 * frame, which is what tells "the device is deaf" apart from "my client failed
 * to match the reply" and "this request killed the RPC thread".
 *
 * Payloads are inferred from the proto: a message-typed oneof member gets {},
 * a bool member gets true. Usage:
 *   node tools/wire-probe.mjs /dev/cu.usbmodemXXXX core.getDeviceInfo \
 *       keymap.getKeymap screen.getClockConfig
 * Requests go out one per second, so a reply gap is visible as a gap. */
import { SerialPort } from "serialport";
import { loadProtos } from "../src/protos.js";
import { encodeFrame, FrameDecoder } from "../src/framing.js";

const [portPath, ...requests] = process.argv.slice(2);
if (!portPath) {
  console.error("usage: node tools/wire-probe.mjs <port> [subsystem.field ...]");
  process.exit(1);
}
const spec = requests.length ? requests : ["core.getDeviceInfo", "screen.getDisplayConfig"];

const root = await loadProtos();
root.resolveAll(); // so fields[].resolvedType is filled in before we inspect it
const Request = root.lookupType("zmk.studio.Request");
const Response = root.lookupType("zmk.studio.Response");
const Notification = root.lookupType("zmk.studio.Notification");

/* subsystem.field -> the payload shape this field wants ({} for a message,
 * true for a bare bool), read off the .proto rather than hardcoded. */
function payloadFor(field) {
  const [subsystem, name] = field.split(".");
  const msg = root.lookupType(`zmk.${subsystem}.Request`);
  const f = msg.fields[name];
  if (!f) throw new Error(`zmk.${subsystem}.Request has no field "${name}"`);
  return f.resolvedType ? {} : true;
}

const port = new SerialPort({ path: portPath, baudRate: 115200, autoOpen: false });
await new Promise((res, rej) => port.open((e) => (e ? rej(e) : res())));

const dec = new FrameDecoder();
let bytes = 0;
port.on("data", (chunk) => {
  bytes += chunk.length;
  console.log(`  RX ${chunk.length}B: ${chunk.toString("hex")}`);
  for (const frame of dec.push(chunk)) {
    for (const Type of [Response, Notification]) {
      try {
        const obj = Type.toObject(Type.decode(frame), { defaults: false, longs: Number });
        const kind = Type === Response ? "RESPONSE" : "NOTIF  ";
        console.log(`  ${kind}: ${JSON.stringify(obj)}`);
      } catch {
        /* not this type */
      }
    }
  }
});

let id = 1;
for (const field of spec) {
  const [subsystem, name] = field.split(".");
  const req = Request.fromObject({
    requestId: id,
    [subsystem]: { [name]: payloadFor(field) },
  });
  const wire = encodeFrame(Request.encode(req).finish());
  console.log(`TX #${id} ${field}: ${Buffer.from(wire).toString("hex")}`);
  port.write(wire);
  await new Promise((r) => setTimeout(r, 1500));
  id++;
}

console.log(`--- total RX bytes: ${bytes} ---`);
port.close();
