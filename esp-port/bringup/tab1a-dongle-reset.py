#!/usr/bin/env python3
"""a19 bench helper: drive the tab's EN/BOOT from the USB-TTL dongle's control
lines, so download mode needs no hands on the board.

P1 wiring (`tab1a-bench-runbook.md` §USB-TTL bench dongles): DTR → BOOT/IO0 pad,
RTS → EN/RST pad, cross-coupled by the clip's two-transistor auto-reset circuit.
Only the control lines are usable on this rig — the dongle's data pair is silent
both ways — which is enough, because mode is read from USB enumeration:
`CB3A:CB1A` = an app that kept the USB device stack, absent = held in reset.
Note `303A:1001` is NOT enough to tell the ROM from the AMP bench image: with
`CONFIG_ZMK_USB=n` the firmware's console *is* the USB-Serial-JTAG CDC, same
VID:PID. Read the port to tell them apart (the ROM prints "waiting for download",
the firmware answers a shell prompt).

Levels below are the ones measured on this clip (each settled ≥3 s, then read
from enumeration, from the reset state so the transition is unambiguous):

    dtr=True,  rts=True   held in reset (no device on USB)
    dtr=False, rts=True   download mode, and it stays (releasing dtr is what
                          releases EN — the circuit couples the two lines, so
                          neither level alone means "EN low")
    dtr=True,  rts=False  runs the app

Two traps measured here:

  - Opening the port asserts both lines, so a script that opens, pokes and closes
    resets the board every time — and a board sitting in the loader gets kicked
    back into the app by the next `open()`. Keep ONE handle for the whole
    operation (`--run` below).
  - The ROM's USJ CDC also enumerates for ~1 s on an ordinary boot, so a loader
    node that appears and then vanishes means the strap was *not* held low: only
    a loader that is still there a couple of seconds later is download mode.

  tab1a-dongle-reset.py download --run 'esptool --port {port} --before no-reset \\
      --after no-reset write-flash 0x0 app.bin'
  tab1a-dongle-reset.py boot
"""

import argparse
import subprocess
import sys
import time

try:
    from serial.tools import list_ports
except ImportError:
    sys.exit("pyserial required (the zmk/.venv has it)")

DONGLE_VIDPID = (0x1A86, 0x55D3)  # CH343 "USB Single Serial"
LOADER_VIDPID = (0x303A, 0x1001)  # ESP32-S3 ROM USB-Serial/JTAG
APP_VID = 0xCB3A  # Coban

# (dtr, rts). Measured on this clip: DTR is the EN line (asserted = low = held in
# reset) and RTS is BOOT. So a reset is a DTR edge, and the RTS level set *during*
# the reset decides what the ROM does when DTR releases.
RESET_BOOT = (True, True)   # held in reset with BOOT low (pre-download)
RESET_RUN = (True, False)   # held in reset with BOOT high (pre-app)
DOWNLOAD = (False, True)    # EN released, BOOT low -> ROM download mode
RUN = (False, False)        # EN released, BOOT high -> app


def find(vid, pid=None):
    for p in list_ports.comports():
        if p.vid == vid and (pid is None or p.pid == pid):
            return p.device
    return None


def wait_for(pred, secs):
    end = time.time() + secs
    while time.time() < end:
        node = pred()
        if node:
            return node
        time.sleep(0.1)
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=["download", "reset", "boot"], nargs="?", default="reset")
    ap.add_argument("--dongle", help="dongle node (default: the CH343 on the bus)")
    ap.add_argument("--run", help="command to run with {port} filled in, dongle held open")
    ap.add_argument("--hold", action="store_true",
                    help="leave the control lines where the mode wants them")
    args = ap.parse_args()

    dongle = args.dongle or find(*DONGLE_VIDPID)
    if dongle is None:
        sys.exit("no CH343 dongle on the bus")

    import serial

    s = serial.Serial(dongle, 115200)
    s.dtr, s.rts = False, False  # undo the open-assert before anything else
    time.sleep(0.2)

    held, released = {"download": (RESET_BOOT, DOWNLOAD),
                      "boot": (RESET_RUN, RUN),
                      "reset": (RESET_RUN, RESET_RUN)}[args.mode]
    s.dtr, s.rts = held  # strap level first, then EN low
    time.sleep(0.4)
    s.dtr, s.rts = released  # EN released: the strap level picks the mode
    print(f"# lines: held dtr={held[0]} rts={held[1]} -> dtr={released[0]}"
          f" rts={released[1]} ({args.mode})", file=sys.stderr)

    time.sleep(2.0)  # a loader that survives this is download mode, not a boot window
    node = wait_for(lambda: find(*LOADER_VIDPID) if args.mode == "download"
                    else find(APP_VID) or find(*LOADER_VIDPID), 6.0)
    print(f"# node: {node or 'NONE'}", file=sys.stderr)

    rc = 1 if args.run and not node else 0
    if args.run and node:
        for attempt in range(3):
            rc = subprocess.call(args.run.format(port=node), shell=True)
            if rc == 0:
                break
            print(f"# attempt {attempt + 1} failed, retrying", file=sys.stderr)
            time.sleep(1.0)

    if not args.hold:
        s.dtr, s.rts = False, False
    s.close()
    return rc


if __name__ == "__main__":
    sys.exit(main())
