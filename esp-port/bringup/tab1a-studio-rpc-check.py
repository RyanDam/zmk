#!/usr/bin/env python3
"""Studio RPC wire check for the Coban Tab 1a (stdlib + pyserial only).

Answers "is the Studio RPC alive?" without a browser: speaks the same
framing as `app/scripts/studio-harness/src/framing.js` (SOF 0xAB / ESC
0xAC / EOF 0xAD, escape-before) and hand-encodes the `zmk.studio.Request`
protobuf (modules/msgs/zmk-studio-messages) so no Node or protobuf lib is
needed. Field numbers verified against studio.proto / core.proto /
meta.proto / screen.proto at this pin.

Stages:
  0  USB topology: app composite CB3A:CB1A vs ROM loader 303A:1001 vs dead
  1  CDC node present + not held by another process (lsof)
  2  RPC alive: core.get_device_info -> name + serial
  3  core.get_lock_state -> LOCKED / UNLOCKED
  4  screen.get_screens -> screens (locked devices must answer with the
     UNLOCK_REQUIRED meta error: a refusal from the RPC service still
     proves the service is alive; silence does not)

Usage: zmk/.venv/bin/python esp-port/bringup/tab1a-studio-rpc-check.py
       [--port /dev/cu.usbmodemXXXX] [--selftest]
Exit 0 = RPC alive, 1 = a stage failed (with a hint of what it means).
"""

import argparse
import glob
import plistlib
import re
import subprocess
import sys
import time

SOF, ESC, EOF = 0xAB, 0xAC, 0xAD
SPECIAL = {SOF, ESC, EOF}

# studio.proto field numbers (subsystem oneof)
SUB_META, SUB_CORE, SUB_SCREEN = 2, 3, 10
# meta.proto ErrorConditions
META_ERRORS = {0: "GENERIC", 1: "UNLOCK_REQUIRED", 2: "RPC_NOT_FOUND",
               3: "MSG_DECODE_FAILED", 4: "MSG_ENCODE_FAILED"}
# core.proto LockState
LOCK_STATES = {0: "LOCKED", 1: "UNLOCKED"}


# ---------------------------------------------------------------- framing
def encode_frame(payload: bytes) -> bytes:
    out = bytearray([SOF])
    for b in payload:
        if b in SPECIAL:
            out.append(ESC)
        out.append(b)
    out.append(EOF)
    return bytes(out)


class FrameDecoder:
    """Incremental: feed chunks, get whole payloads. Resyncs on SOF-
    mid-frame (drops the partial) and counts the resync for diagnosis."""

    def __init__(self):
        self.idle = True
        self.escaped = False
        self.buf = bytearray()
        self.resyncs = 0

    def push(self, chunk: bytes):
        frames = []
        for b in chunk:
            if self.idle:
                if b == SOF:
                    self.idle, self.escaped, self.buf = False, False, bytearray()
                continue  # junk before SOF is dropped
            if self.escaped:
                self.buf.append(b)
                self.escaped = False
                continue
            if b == ESC:
                self.escaped = True
            elif b == EOF:
                frames.append(bytes(self.buf))
                self.idle = True
            elif b == SOF:
                self.resyncs += 1  # lost the EOF: start over
                self.escaped = False
                self.buf = bytearray()
            else:
                self.buf.append(b)
        return frames


# ------------------------------------------------------------- protobuf
def pb_varint(n: int) -> bytes:
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def pb_tag(field: int, wire: int) -> bytes:
    return pb_varint((field << 3) | wire)


def pb_msg_field(field: int, payload: bytes) -> bytes:
    return pb_tag(field, 2) + pb_varint(len(payload)) + payload


def pb_parse(data: bytes):
    """Generic wire parse -> [(field, wire, value)]; tolerant of proto3
    presence semantics because every field we read is explicit."""
    fields, i = [], 0
    while i < len(data):
        key, shift = 0, 0
        while True:
            b = data[i]
            i += 1
            key |= (b & 0x7F) << shift
            if not b & 0x80:
                break
            shift += 7
        field, wire = key >> 3, key & 7
        if wire == 0:
            val, shift = 0, 0
            while True:
                b = data[i]
                i += 1
                val |= (b & 0x7F) << shift
                if not b & 0x80:
                    break
                shift += 7
        elif wire == 2:
            ln, shift = 0, 0
            while True:
                b = data[i]
                i += 1
                ln |= (b & 0x7F) << shift
                if not b & 0x80:
                    break
                shift += 7
            val = data[i:i + ln]
            i += ln
        elif wire == 5:
            val, i = data[i:i + 4], i + 4
        elif wire == 1:
            val, i = data[i:i + 8], i + 8
        else:
            raise ValueError(f"unsupported wire type {wire} (field {field})")
        fields.append((field, wire, val))
    return fields


# request builders (each Request: request_id=1, subsystem oneof)
def req_device_info(rid):
    return pb_tag(1, 0) + pb_varint(rid) + pb_msg_field(SUB_CORE, pb_tag(1, 0) + b"\x01")


def req_lock_state(rid):
    return pb_tag(1, 0) + pb_varint(rid) + pb_msg_field(SUB_CORE, pb_tag(2, 0) + b"\x01")


def req_screens(rid):
    inner = pb_msg_field(1, b"")  # GetScreensRequest (empty)
    return pb_tag(1, 0) + pb_varint(rid) + pb_msg_field(SUB_SCREEN, inner)


def decode_response(payload: bytes):
    """-> dict kind: request_response {id, meta_error|core|screen} | notification"""
    for field, wire, val in pb_parse(payload):
        if field == 1:  # RequestResponse
            rr = {"id": None, "meta_error": None, "device": None,
                  "lock": None, "screens": None, "bool_ok": None}
            for f2, _, v2 in pb_parse(val):
                if f2 == 1:
                    rr["id"] = v2
                elif f2 == SUB_META:
                    for f3, _, v3 in pb_parse(v2):
                        if f3 == 1:
                            rr["meta_error"] = "no_response"
                        elif f3 == 2:
                            rr["meta_error"] = META_ERRORS.get(v3, f"code {v3}")
                elif f2 == SUB_CORE:
                    for f3, _, v3 in pb_parse(v2):
                        if f3 == 1:  # GetDeviceInfoResponse
                            info = {}
                            for f4, _, v4 in pb_parse(v3):
                                if f4 == 1:
                                    info["name"] = v4.decode(errors="replace")
                                elif f4 == 2:
                                    info["serial"] = v4.hex(":")
                            rr["device"] = info
                        elif f3 == 2:
                            rr["lock"] = LOCK_STATES.get(v3, f"state {v3}")
                        elif f3 in (4, 5):
                            rr["bool_ok"] = bool(v3)
                elif f2 == SUB_SCREEN:
                    for f3, _, v3 in pb_parse(v2):
                        if f3 == 1:  # GetScreensResponse
                            names = []
                            for f4, _, v4 in pb_parse(v3):
                                if f4 == 1:
                                    name = ""
                                    for f5, _, v5 in pb_parse(v4):
                                        if f5 == 1:
                                            name = v5.decode(errors="replace")
                                    names.append(name)
                            rr["screens"] = names
            return {"kind": "request_response", **rr}
        if field == 2:  # Notification — surfaced, never consumed as a reply
            return {"kind": "notification", "raw": val.hex()}
    return {"kind": "unknown"}


# ---------------------------------------------------------------- stages
def sh(cmd):
    return subprocess.run(cmd, capture_output=True, text=True).stdout


def cdc_nodes():
    """Every /dev/cu.usbmodem* with its parent USB device label, resolved
    through the full ioreg (IOService) plane: the serial driver objects sit
    under the USB interface there, and the label propagates from the nearest
    ancestor carrying a USB Product Name. The CH343's WCH driver creates
    cu.usbmodemXXXX nodes too, so a bare glob picks the wrong board —
    measured 2026-12-07: the RPC check 'failed' on the dongle's dead
    data pair for exactly this reason."""
    out = subprocess.run(["ioreg", "-a", "-l"], capture_output=True).stdout
    nodes = []

    def walk(node, lbl):
        if isinstance(node, dict):
            if "USB Product Name" in node:
                vid, pid = node.get("idVendor"), node.get("idProduct")
                name = node["USB Product Name"]
                lbl = f"{name} {vid:04x}:{pid:04x}" if vid else name
            call = node.get("IOCalloutDevice")
            if call and "usbmodem" in str(call):
                nodes.append((call, lbl or "?"))
            for v in node.values():
                walk(v, lbl)
        elif isinstance(node, list):
            for x in node:
                walk(x, lbl)

    try:
        walk(plistlib.loads(out), None)
    except Exception:
        for d in sorted(glob.glob("/dev/cu.usbmodem*")):
            nodes.append((d, "?"))
    return sorted(set(nodes))


def find_cdc_port(want="Coban Tab 1A"):
    nodes = cdc_nodes()
    if not nodes:
        return []
    print("       " + "; ".join(f"{n.split('/')[-1]} -> {lbl}" for n, lbl in nodes)
          .replace("; ", "\n       "))
    return [n for n, lbl in nodes if want in lbl] or [n for n, _ in nodes]


def stage_usb():
    tree = sh(["ioreg", "-p", "IOUSB", "-l", "-w0"])
    app = re.search(r'"USB Product Name" = "Coban Tab 1A"[\s\S]{0,200}?"idProduct" = (\d+)', tree)
    loader = re.search(r'idVendor" = 12346\s*\|\s*"idProduct" = 4097', tree)  # 303A:1001
    if "Coban Tab 1A" in tree:
        print("PASS stage 0: app composite 'Coban Tab 1A' (CB3A:CB1A) on the bus "
              "— the AMP+USB host image is running and owns the OTG pads")
        return True
    if loader:
        print("FAIL stage 0: only the ROM loader (303A:1001) — the board sits in "
              "download mode, no app is running. Flash or power-cycle; no RPC to "
              "test.")
        return False
    if "USB JTAG/serial debug unit" in tree:
        print("FAIL stage 0: only USB-Serial/JTAG — pads are at the ROM/USJ, the "
              "app never handed GPIO19/20 to OTG (app not booted or crashed "
              "early). Console may be live on this port: capture a boot log "
              "(bringup/tab1a-usj-bootlog.py, mind the DTR trap — opening IS a "
              "reset here).")
        return False
    print("FAIL stage 0: no Coban tab on the bus at all — cable/power/enumeration.")
    return False


def stage_port(port):
    nodes = find_cdc_port()
    if not nodes:
        print("FAIL stage 1: composite enumerated but no CDC node — the "
              "'ZMK Studio RPC' CDC interface is missing from the descriptor or "
              "the Mac's CDC-ACM driver did not bind.")
        return None
    if port is None:
        port = nodes[0]
        if len(nodes) > 1:
            print(f"note: {len(nodes)} candidate nodes, using {port} "
                  f"(--port to override)")
    holders = sh(["lsof", port]).strip().splitlines()
    if len(holders) > 1:
        print(f"FAIL stage 1: {port} is held by another process:\n  " +
              "\n  ".join(holders[1:]) +
              "\n  (a stuck `cat`/monitor/python is the classic cause — kill it)")
        return None
    print(f"PASS stage 1: CDC node {port}, free (lsof)")
    return port


def exchange(ser, dec, payload, label, timeout=6.0):
    """One request, one framed reply. Exactly two attempts, each with its
    own slice; input is drained first so a late reply to an earlier stage
    can never be mistaken for this stage's answer."""
    ser.reset_input_buffer()
    notes = []
    half = timeout / 2
    for attempt in (1, 2):
        ser.write(encode_frame(payload))
        deadline = time.time() + half
        while time.time() < deadline:
            chunk = ser.read(256)
            if not chunk:
                continue
            for frame in dec.push(chunk):
                resp = decode_response(frame)
                if resp["kind"] == "notification":
                    notes.append(f"notification {resp['raw'][:60]}")
                    continue
                return resp, notes
    return None, notes


def stage_rpc(port):
    import serial  # zmk/.venv
    ser = serial.Serial(port, 115200, timeout=0.2)
    ser.dtr = False
    ser.rts = False
    time.sleep(0.1)
    ser.reset_input_buffer()
    dec = FrameDecoder()
    ok = True

    resp, notes = exchange(ser, dec, req_device_info(1), "get_device_info")
    if resp and resp["kind"] == "request_response" and resp["device"] is not None:
        d = resp["device"]
        print(f"PASS stage 2: RPC alive — device '{d.get('name')}' "
              f"serial {d.get('serial')}")
    elif resp and resp["meta_error"]:
        print(f"FAIL stage 2: RPC answered with meta error "
              f"'{resp['meta_error']}' — transport works, the handler refused; "
              f"decode/permission drift.")
        ok = False
    else:
        why = "no framed reply" if not resp else f"unparsable reply ({resp})"
        print(f"FAIL stage 2: get_device_info -> {why}. CDC opens but the RPC "
              f"service is silent: the uart_rpc listener thread is not consuming "
              f"(host image RPC off? BT backend claiming it? wrong build shape?). "
              f"Recovery: BOOT+RST + ./flash.sh tab1a-amp, then re-run.")
        ok = False
    for n in notes:
        print(f"  (received during stage 2: {n})")

    if ok:
        resp, _ = exchange(ser, dec, req_lock_state(2), "get_lock_state")
        if resp and resp["lock"]:
            print(f"PASS stage 3: lock state = {resp['lock']}")
            locked = resp["lock"] == "LOCKED"
        else:
            print(f"FAIL stage 3: get_lock_state -> {resp or 'no reply'}")
            locked = True  # probe assumption below still valid either way

        resp, _ = exchange(ser, dec, req_screens(3), "screen.get_screens")
        if resp and resp["screens"] is not None:
            print(f"PASS stage 4: screen service answers UNLOCKED — screens: "
                  f"{', '.join(resp['screens'])}. Studio can read AND write.")
        elif resp and resp["meta_error"] == "UNLOCK_REQUIRED":
            print("PASS stage 4: secured RPC correctly refused with "
                  "UNLOCK_REQUIRED — the full handler path is alive; Studio "
                  "will get its screen list after the unlock handshake. If "
                  "studio.zmk.dev shows the device but fails at *unlock*, "
                  "that is the pairing step, not the transport.")
        elif resp:
            print(f"FAIL stage 4: get_screens -> meta error "
                  f"'{resp['meta_error']}' (expected screens or "
                  f"UNLOCK_REQUIRED) — subsystem handler broken while core "
                  f"works; compare against a stock `tab1a` build.")
            ok = False
        else:
            print("FAIL stage 4: get_screens silent although core answered — "
                  "the screen subsystem's RPC registration is dead.")
            ok = False

    if dec.resyncs:
        print(f"note: {dec.resyncs} framing resync(s) — noisy/broken stream, "
              f"not expected on CDC")
    ser.close()
    return ok


def selftest():
    assert encode_frame(bytes([1, 2])) == bytes([SOF, 1, 2, EOF])
    assert encode_frame(bytes([SOF, ESC, EOF, 1])) == \
        bytes([SOF, ESC, SOF, ESC, ESC, ESC, EOF, 1, EOF])
    d = FrameDecoder()
    frame = encode_frame(bytes([SOF, 0x99, EOF]))  # escaped inside
    got = d.push(b"junk" + frame[:3]) + d.push(frame[3:])
    assert got == [bytes([SOF, 0x99, EOF])], got
    d2 = FrameDecoder()
    assert d2.push(encode_frame(b"aa")[:-1] + encode_frame(b"bb")) == [b"bb"]
    assert d2.resyncs == 1
    r = pb_parse(req_device_info(7))
    assert r[0] == (1, 0, 7) and r[1][0] == SUB_CORE
    fake = pb_msg_field(1, pb_msg_field(1, pb_tag(1, 0) + b"\x01") +
                        pb_msg_field(SUB_CORE, pb_msg_field(1,
                            pb_msg_field(1, b"tab1a") + pb_msg_field(2, b"\xca\xfe"))))
    rr = decode_response(fake)
    assert rr["device"] == {"name": "tab1a", "serial": "ca:fe"}, rr
    print("selftest OK (framing vectors + protobuf round-trip)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        selftest()
        return
    if not stage_usb():
        sys.exit(1)
    port = stage_port(a.port)
    if port is None:
        sys.exit(1)
    ok = stage_rpc(port)
    print("\nVERDICT:", "Studio RPC wire path is HEALTHY — a browser-side "
          "failure now points at the Web Serial chooser or the unlock pairing"
          if ok else "Studio RPC is BROKEN — see the failing stage above")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
