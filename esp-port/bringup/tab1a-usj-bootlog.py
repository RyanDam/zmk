#!/usr/bin/env python3
"""a19 bench helper: read the tab's console — and type into its shell — without
resetting the tab to do it.

The console is the ESP32-S3's built-in USB-Serial-JTAG CDC, which belongs to the
firmware only when the firmware leaves the internal USB PHY alone
(`bringup/tab1a-amp-benchcon-usj.conf`). Two properties of that peripheral drive
the design of this script:

  - Asserting DTR on it resets the chip (`rst:0x15 USB_UART_CHIP_RESET`), and a
    plain `open()` asserts it — which is why the runbook says "open the port once
    per boot", and why a capture that reopens the port looks exactly like a board
    that halts. Opening with `O_NONBLOCK` does not touch the modem lines, so this
    reads the console without disturbing the board, at any time.
  - A chip reset re-enumerates the CDC, which kills the open fd (`ENXIO`). Losing
    the fd is therefore *evidence*, not an error: the reader re-finds the node and
    keeps collecting, so a reset loop and the boot text that follows it land in
    one capture.

Reset/mode control lives in `tab1a-dongle-reset.py` (the USB-TTL clip's EN/BOOT
lines), not here.

  tab1a-usj-bootlog.py                     # listen for a while
  tab1a-usj-bootlog.py -w 6 -s crash -s "ui status"
  tab1a-usj-bootlog.py -t 60 -s 8:ui_psram -s 20:"ui_psram f" -s 40:crash
  tab1a-usj-bootlog.py -t 30 --mark        # annotate every gap in the stream
"""

import argparse
import errno
import fcntl
import glob
import os
import re
import select
import sys
import termios
import time
import tty

try:
    from serial.tools import list_ports
except ImportError:
    sys.exit("pyserial required (the zmk/.venv has it)")

TAB_VID = 0xCB3A  # Coban app, only if the image kept the USB device stack
USJ_VIDPID = (0x303A, 0x1001)  # ESP32-S3 USB-Serial-JTAG CDC

RESET_RE = re.compile(rb"rst:0x[0-9a-fA-F]+ \(([^)]*)\)")


def find_console():
    """Console node: the USJ CDC, or the app's own CDC if it owns the PHY."""
    for p in list_ports.comports():
        if (p.vid, p.pid) == USJ_VIDPID or p.vid == TAB_VID:
            return p.device
    return None


def open_quiet(node):
    """Open without the modem-line pulse that would reset the chip."""
    fd = os.open(node, os.O_RDWR | os.O_NONBLOCK | os.O_NOCTTY)
    try:
        tty.setraw(fd)
        # 115200 for the record: irrelevant to a CDC device, but it keeps
        # `stty -f` on the node honest for anyone inspecting it by hand.
        attrs = termios.tcgetattr(fd)
        attrs[4] = attrs[5] = termios.B115200
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
    except OSError:
        pass
    flags = fcntl.fcntl(fd, fcntl.F_GETFL)
    fcntl.fcntl(fd, fcntl.F_SETFL, flags | os.O_NONBLOCK)
    return fd


def collect(fds, secs, out, mark, quiet_secs=1.0):
    """Pump every fd in `fds` until `secs` of total silence. Returns the set of
    fds that died (device re-enumerated) and whether anything arrived."""
    dead = set()
    last = time.time()
    end = time.time() + secs

    while time.time() < end:
        try:
            r, _, _ = select.select(list(fds) or [sys.stdin.fileno()], [], [], 0.05)
        except (OSError, ValueError):
            break
        if not r:
            if time.time() - last > quiet_secs:
                break
            continue
        for fd in r:
            try:
                data = os.read(fd, 4096)
            except OSError as exc:
                if exc.errno in (errno.EIO, errno.ENXIO, errno.EBADF, errno.EAGAIN):
                    if exc.errno != errno.EAGAIN:
                        dead.add(fd)
                    continue
                raise
            if not data:
                dead.add(fd)
                continue
            last = time.time()
            end = max(end, last + quiet_secs)
            if mark:
                for m in RESET_RE.finditer(data):
                    print(f"\n# ---- reset: {m.group(1).decode()} ----",
                          file=sys.stderr, flush=True)
            out.write(data.decode("utf-8", "replace"))
            out.flush()

    return dead, last > end - secs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-w", "--quiet", type=float, default=5.0,
                    help="stop after this many seconds of silence")
    ap.add_argument("-t", "--timeout", type=float, default=20.0,
                    help="overall time budget")
    ap.add_argument("-s", "--send", action="append", default=[],
                    help="shell command to run (repeatable); prefix with SECONDS: to send "
                         "it that long after the first console byte, so one run can drive "
                         "a staged bench sequence (-s 8:ui_psram -s 30:'ui_psram f')")
    ap.add_argument("--at", type=float, default=6.0,
                    help="seconds after the first console byte before sending")
    ap.add_argument("--mark", action="store_true",
                    help="note each reset cause in the log on stderr")
    ap.add_argument("--prime", action="store_true",
                    help="send a newline on open, to read a console that is already "
                         "booted and silent (commands are sent after the first byte)")
    args = ap.parse_args()

    # A staged run needs per-command timing: the P0.5 probe answers on a 2 s work
    # cycle, so a single burst cannot drive it. `SECONDS:` gives each command its
    # own delay; without the prefix the old fire-once-after---at behaviour stands.
    scheduled = []
    for cmd in args.send:
        m = re.match(r"^(\d+(?:\.\d+)?):(.*)$", cmd)
        if m:
            scheduled.append((float(m.group(1)), m.group(2)))
        else:
            scheduled.append((args.at, cmd))
    scheduled.sort(key=lambda item: item[0])

    deadline = time.time() + args.timeout
    fds = {}
    got_any = False
    first_byte = None
    pending = scheduled[:]
    node = None

    while time.time() < deadline:
        if not fds:
            found = find_console()
            if found is None:
                time.sleep(0.2)
                continue
            if found != node:
                print(f"# {found}", file=sys.stderr, flush=True)
                node = found
            try:
                fd = open_quiet(node)
                fds[fd] = node
                if args.prime:
                    os.write(fd, b"\r\n")
            except OSError as exc:
                print(f"# cannot open {node}: {exc}", file=sys.stderr)
                time.sleep(0.3)
                continue

        dead, got = collect(fds, args.quiet, sys.stdout, args.mark)
        got_any = got_any or got
        for fd in dead:
            print(f"\n# ---- {fds[fd]} disappeared (reset or re-enumeration) ----",
                  file=sys.stderr, flush=True)
            os.close(fd)
            del fds[fd]
            node = None

        if got_any and first_byte is None:
            first_byte = time.time()

        if first_byte is not None and fds:
            due = [item for item in pending if first_byte + item[0] <= time.time()]
            for _, cmd in due:
                pending.remove((_, cmd))
                for fd in list(fds):
                    try:
                        os.write(fd, (cmd + "\r\n").encode())
                    except OSError:
                        pass
                time.sleep(0.4)
                break  # re-entered next loop iteration; one command per 0.4 s

    for fd in fds:
        os.close(fd)
    sys.stdout.write("\n")
    return 0 if got_any else 1


if __name__ == "__main__":
    sys.exit(main())
