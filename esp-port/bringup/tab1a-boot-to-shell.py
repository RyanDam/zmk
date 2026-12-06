#!/usr/bin/env python3
"""a19/c06 bench helper: how long from a reset until the tab serves a command.

The whole point of c06 is boot-to-responsive, and "the tab is unusable for ~20 s"
is only a number if something measures it the same way every time. This does, in
two numbers: when the shell *prompt* appears (the thread exists) and when a
command is *served* (the system can do work). They are not the same measurement —
the prompt arrives while `main()` is still grinding through the settings load,
because the shell is a thread of its own.

The reset is the USB-TTL clip's EN line (`tab1a-dongle-reset.py boot`), which is
the only reset on this rig that leaves a usable console. Asserting DTR on the
USB-JTAG port also resets the chip (`rst:0x15 USB_UART_CHIP_RESET`) and needs no
clip — kept as `--usj` — but while a host holds the CDC open it leaves that boot
printing without serving input, so it cannot be the default for this instrument.
The clip's contact is marginal, which is why the run insists on *observing* the
reset instead of trusting the pulse.

Four ways this instrument lied before it checked for itself, all seen on the
bench, all of which produce a plausible-looking wrong number rather than an
error — so it verifies each one:

  - the USB-JTAG hands a fresh host the *previous* boot's idle prompt, and a
    newline while the old image still runs is answered instantly and
    legitimately (0.01 s). So nothing counts until the reset is *observed*: the
    console node vanishing, or a boot marker with enough fresh log around it.
  - the reply format is `Uptime: 20969 ms`, not the "Seconds since boot" the
    Zephyr docs suggest, so match what the build actually prints.
  - the console can be *wedged*: boot log and log lines flow, both cores sit in
    `arch_cpu_idle`, and input is simply never served — see WEDGE below. A run
    through it reads like firmware behaviour and is bench state, so each run
    pre-checks the boot it is about to reset.
  - a `boot` pulse that the clip did not actually deliver looks like a slow boot.

Node discovery comes from `tab1a-usj-bootlog.py`, which owns the (subtle) way the
port is opened without touching modem lines.

  ./tab1a-boot-to-shell.py                # reset, measure once
  ./tab1a-boot-to-shell.py -n 3           # three resets
  ./tab1a-boot-to-shell.py --check        # only verify the console serves
  ./tab1a-boot-to-shell.py --usj          # reset by DTR instead (wedges RX here)
"""

import argparse
import importlib.util
import os
import re
import select
import subprocess
import sys
import time

import serial

HERE = os.path.dirname(os.path.abspath(__file__))
RESET_CLIP = os.path.join(HERE, "tab1a-dongle-reset.py")
BOOTLOG = os.path.join(HERE, "tab1a-usj-bootlog.py")

# Load the reader's helpers rather than duplicating the (subtle) way the USJ port
# is found and opened without touching modem lines.
_spec = importlib.util.spec_from_file_location("tab1a_usj_bootlog", BOOTLOG)
bootlog = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(bootlog)

PROMPT = re.compile(rb"uart:~\$")
ASK = b"kernel uptime\r"                    # the question whose answer proves service
SERVED = re.compile(rb"Uptime: \d+ ms")     # what this build actually answers
# Something only a boot prints. Without this requirement a stale prompt, or the
# *old* boot happily serving the pre-reset question, both pass as a measurement.
BOOT_MARK = re.compile(rb"\((?:boot|cache|spi_flash|amp|esp_psram|octal_psram|flash_init)\)")

WEDGE = ("the console prints but does not serve commands — the bench wedge this rig "
         "reproduces after repeated opens/resets. Recover it by forcing the USB device "
         "to re-enumerate: `tab1a-dongle-reset.py download` then `boot` (a chip reset "
         "alone is not enough), or replug. Never time through a console that does not "
         "serve: the numbers look like firmware behaviour but are bench state.")


class Wedged(Exception):
    """The console is printing but ignoring input."""


def open_quiet_pyserial(node: str) -> serial.Serial:
    """A port handle that does not reset the chip on its way in."""
    ser = serial.Serial()
    ser.port = node
    ser.baudrate = 115200
    ser.dtr = False
    ser.rts = False
    ser.timeout = 0
    ser.open()
    return ser


def reset_usj() -> float:
    """Ask the chip to reset over its own USB-JTAG; returns the instant of the edge."""
    node = bootlog.find_console()
    if node is None:
        raise RuntimeError("no USB-JTAG console node — is the tab plugged in?")
    ser = open_quiet_pyserial(node)
    try:
        t_reset = time.time()
        ser.dtr = True  # rising edge with RTS low == chip reset
        time.sleep(0.1)
    finally:
        ser.close()  # DTR low again; the reset is on the assert edge, not the release
    return t_reset


def reset_clip() -> float:
    """Reset through the USB-TTL clip (the EN line), for firmware that owns the PHY.

    Two pulses, because on this clip a lone `boot` silently does nothing about half
    the time (the instrument then refuses to report, which is how it was caught).
    Going in through `download` first is what makes the pair reliable, and it also
    forces the USB device to re-enumerate, which is the console-recovery step. The
    clock starts at the `boot` pulse, since the `download` half is preparation.
    """
    subprocess.run([sys.executable, RESET_CLIP, "download"], check=True,
                   stdout=subprocess.DEVNULL)
    time.sleep(1.0)
    t_reset = time.time()
    subprocess.run([sys.executable, RESET_CLIP, "boot"], check=True, stdout=subprocess.DEVNULL)
    return t_reset


def pump(t0: float, timeout: float, min_log: int, fresh: bool,
         want_served: bool = True) -> tuple[float, float, int, bytes]:
    """Ask for service until it answers; return (prompt s, served s, bytes, head).

    Everything is timed from `t0` (the reset), because that is what a person at the
    bench waits for, USB re-enumeration included. `prompt_s` is 0.0 if the prompt was
    never seen but service arrived anyway (a quiet boot).
    """
    t_end = t0 + timeout
    fd = None
    seen = 0
    head = b""
    buf = b""
    prompt_s = 0.0
    last_ask = 0.0
    reset_seen = fresh
    boot_seen = False

    while time.time() < t_end:
        node = bootlog.find_console()
        if node is None:  # the console vanishing is proof the chip went down
            reset_seen = True
            if fd is not None:
                os.close(fd)
                fd = None
            time.sleep(0.05)
            continue

        if fd is None:
            try:
                fd = bootlog.open_quiet(node)
            except OSError:
                time.sleep(0.05)
                continue

        if reset_seen and time.time() - last_ask > 1.0:
            try:
                os.write(fd, ASK)
            except OSError:
                pass  # re-enumeration: the next read drops the fd and reopens
            last_ask = time.time()

        ready, _, _ = select.select([fd], [], [], 0.1)
        if not ready:
            continue
        try:
            chunk = os.read(fd, 4096)
        except OSError:
            # The fd dying IS the re-enumeration: the chip went down while we held it.
            # Missing the boot text this way is exactly how a real reset was once
            # misread as "no post-reset activity".
            reset_seen = True
            os.close(fd)
            fd = None
            continue
        if not chunk:
            reset_seen = True
            os.close(fd)
            fd = None
            continue

        seen += len(chunk)
        if BOOT_MARK.search(chunk):
            boot_seen = True
        if len(head) < 64:
            head += chunk[:64 - len(head)]
        if not reset_seen:
            if boot_seen and seen >= min_log:
                reset_seen = True  # a boot marker plus enough of it: this is the new boot
                buf = b""
            elif len(buf) > 4096:
                buf = buf[-2048:]
        buf += chunk

        if prompt_s == 0.0 and reset_seen and PROMPT.search(buf):
            prompt_s = time.time() - t0
        match = SERVED.search(buf) if want_served else None
        if match:
            if fd is not None:
                os.close(fd)
            if prompt_s == 0.0:
                prompt_s = time.time() - t0
            return prompt_s, time.time() - t0, seen, head

    if fd is not None:
        os.close(fd)
    if prompt_s > 0.0 and want_served:
        raise Wedged(WEDGE)
    raise TimeoutError(f"no post-reset console activity within {timeout:.0f} s "
                       f"(reset observed: {reset_seen}, {seen} bytes, first {head!r})")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", "--runs", type=int, default=1)
    ap.add_argument("-t", "--timeout", type=float, default=120.0)
    ap.add_argument("--min-log", type=int, default=500,
                    help="bytes of fresh console output that count as proof of a new boot")
    ap.add_argument("--usj", action="store_true",
                    help="reset by asserting DTR on the USB-JTAG port. Fast and needs no "
                         "clip, but on this rig it leaves that boot's console printing "
                         "without serving input, so it cannot be the default here")
    ap.add_argument("--check", action="store_true",
                    help="only verify the console serves a command; no reset")
    args = ap.parse_args()

    if args.check:
        now = time.time()
        try:
            prompt_s, served, _, _ = pump(now, 15.0, 0, fresh=True)
        except (Wedged, TimeoutError) as exc:
            print(f"console does NOT serve: {exc}", file=sys.stderr)
            return 1
        print(f"console serves: command answered {served:.2f} s after asking")
        return 0

    for run in range(1, args.runs + 1):
        # A console that does not serve makes every number below meaningless, so
        # check the running boot before disturbing it.
        now = time.time()
        try:
            pump(now, 15.0, 0, fresh=True)
        except Wedged as exc:
            print(f"run {run}: pre-check failed — {exc}", file=sys.stderr)
            return 1
        except TimeoutError:
            print(f"run {run}: pre-check got no console output at all — is the tab up?",
                  file=sys.stderr)
            return 1

        t_reset = reset_usj() if args.usj else reset_clip()
        try:
            prompt_s, served, seen, head = pump(t_reset, args.timeout, args.min_log, False)
        except (Wedged, TimeoutError) as exc:
            print(f"run {run}: FAILED — {exc}", file=sys.stderr)
            return 1
        print(f"run {run}: prompt {prompt_s:.2f} s, command served {served:.2f} s after reset "
              f"({seen} bytes of boot log, starts {head[:24]!r})")

    return 0


if __name__ == "__main__":
    sys.exit(main())
