#!/usr/bin/env python3
"""Type and move the mouse at an x86-64 boot, and count what a subscriber gets.

#1057: ps2.so and ps2_mouse.so reach the 8042 through the kernel, and on
x86-64 nothing had ever subscribed to them.  input_test (uros/src/tests/
input_test) subscribes to the keyboard and the mouse, and says on the line
that says so how far one move of the mouse is to go.  This reads that line,
sends through qemu's monitor `mouse_move DX DY' and `sendkey a', ROUNDS of
each, then Esc, and compares input_test's last line with what it sent.

    cmake -S uros -B uros/build-x86_64-ps2 -C uros/cmake/presets/x86_64.cmake \\
          -DOSFMK_BUILD_CHAR_SERVER=ON -DUROS_BUNDLE_PS2=ON
    ninja -C uros/build-x86_64-ps2
    scripts/ps2-input-x86_64.py --build uros/build-x86_64-ps2 --kvm

Another build is refused, by the next line, which scripts/ablate.sh reads too:
Needs: -DOSFMK_BUILD_CHAR_SERVER=ON -DUROS_BUNDLE_PS2=ON

By default each round sends a move and then a key, so that a key comes while
the mouse's bytes are in the controller's one output buffer: qemu loads the
keyboard's byte before the mouse's (hw/input/pckbd.c, kbd_update_irq), and
the keyboard's handler then looks at the buffer again (#1042).  --apart
sends every key first and every move after them.

The board this boots always has a keyboard and a mouse on its 8042, so one
that input_test did not find is WRONG (#1120): it was not asked, and the run
passed on the other alone.  --without kbd|mouse is for a build that takes one
away, as ablations/1057-widen-keyboard-gives-up.patch does: that one has to be
missing, and only the other is asked.  Without a keyboard there is no Esc
either, and input_test ends on five seconds of quiet.  On every WRONG the
modules' own lines that say why -- a refusal, an attach that failed, a widen's
line -- follow, for an Expect to read.

--revoke kbd|mouse|tty (#895): after the rounds, `r', `m' or `t' has
input_test revoke the keyboard's, the mouse's or uart.so's tty's capability,
the one its subscription was granted on, and the rounds are sent again --
with --revoke tty each round puts a byte on the serial line as well, which
wakes the tty's subscribers.  Nothing of the revoked plane may come after
the revocation, and everything of the others, which are still subscribed
and say input_test was listening.  No Esc: input_test ends on its silence.

It drives qemu itself, for scripts/ush-x86_64.py's reason, and takes the same
lock.

Exit status: 0 every key and the whole of the motion arrived as sent · 1
something sent did not arrive, or arrived otherwise, or input_test said WRONG,
or char_server ended · 2 this script could not ask: it refused to start, or the boot never
subscribed.
"""

import argparse
import fcntl
import os
import re
import socket
import subprocess
import sys
import time

sys.dont_write_bytecode = True		# nothing left in scripts/
import run_lock				# noqa: E402

REPO = os.path.realpath(os.path.join(os.path.dirname(__file__), ".."))

SUBSCRIBED = re.compile(
    r"input_test: subscribed to the keyboard \((?:device (\d+)|none)\) and "
    r"the mouse \((?:device (\d+)|none)\); one move is \((-?\d+), (-?\d+)\)")
COUNTED = re.compile(
    r"input_test: a pressed (\d+) and released (\d+), (\d+) other key "
    r"events; the mouse (\d+) events moving \((-?\d+), (-?\d+)\), wheel "
    r"(-?\d+), buttons 0x([0-9a-f]+), (\d+) of them not a whole number of "
    r"moves; (\d+) other messages(; no Esc came)? \(#1057\)")
WRONG = re.compile(r"input_test: WRONG[^\n]*")
# #895: the revocation, and what came after it.
REVOKED = re.compile(
    r"input_test: revoked the (keyboard|mouse|tty)'s capability \(kr=(-?\d+)\); "
    r"(\d+) events that came before it drained \(#895\)")
AFTER = re.compile(
    r"input_test: after the (keyboard|mouse|tty)'s revocation, a pressed "
    r"(\d+) and released (\d+), (\d+) other key events; the mouse (\d+) "
    r"events moving \((-?\d+), (-?\d+)\), (\d+) of them not a whole number of "
    r"moves; the tty woke it (\d+) times before and (\d+) after \(#895\)")
TTY = re.compile(r"input_test: subscribed to the tty of uart\.so \(device "
                 r"(\d+)\) as well \(#895\)")
# How long input_test listens after a revocation (QUIET_REVOKED_MS), less a
# margin: a second round that takes longer could end after it stopped.
LISTENS = 8.0
# #1057: char_server ended -- before it, at the first `in' of a module of its
# own -- and input_test never had anything to subscribe to.
DIED = re.compile(r"bootstrap: '[^']*char_server' task terminated")
# The modules' own lines that say why a boot went as it did (#1057).
MODULES = re.compile(r"^(?:ps2|ps2_mouse|char|char_server): [^\n]*"
                     r"(?:refused|failed|not attaching|gives up|given back|"
                     r"\[widen\])[^\n]*$", re.M)


class Monitor:
    """qemu's human monitor on a unix socket, one connection for every
    command, each answered up to the next prompt."""

    def __init__(self, path, budget):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        end = time.time() + budget
        while True:
            try:
                self.s.connect(path)
                break
            except OSError:
                if time.time() > end:
                    raise
                time.sleep(0.1)
        self.s.settimeout(5)
        self.prompt()

    def prompt(self):
        got = b""
        while b"(qemu) " not in got:
            chunk = self.s.recv(65536)
            if not chunk:
                raise OSError("the monitor closed")
            got += chunk
        return got.decode(errors="replace")

    def say(self, command):
        self.s.sendall(command.encode() + b"\n")
        return self.prompt()

    def close(self):
        self.s.close()


def main():
    sys.stdout.reconfigure(line_buffering=True)
    ap = argparse.ArgumentParser()
    # ablate.sh runs a Script: with the arm's build in UROS_BUILD_DIR (#948).
    ap.add_argument("--build",
                    default=os.environ.get("UROS_BUILD_DIR")
                    or os.path.join(REPO, "uros/build-x86_64-ps2"),
                    help="a build configured with UROS_BUNDLE_PS2 (default "
                         "UROS_BUILD_DIR, else uros/build-x86_64-ps2)")
    ap.add_argument("--entry", type=int, default=14,
                    help="GRUB entry to boot (default 14)")
    ap.add_argument("--kvm", action="store_true", help="boot under KVM")
    ap.add_argument("--tcg", action="store_true",
                    help="boot under TCG, the default, as ablate.sh says of a TCG arm (#1118)")
    ap.add_argument("--smp", type=int, default=2)
    ap.add_argument("--rounds", type=int, default=50,
                    help="keys, and moves, sent (default 50)")
    ap.add_argument("--apart", action="store_true",
                    help="every key first, every move after them")
    ap.add_argument("--pace", type=float, default=0.1,
                    help="seconds between rounds (default 0.1)")
    ap.add_argument("--revoke", choices=("kbd", "mouse", "tty"),
                    help="revoke that plane's capability after the rounds, "
                         "then send them again (#895); tty is uart.so's, "
                         "woken by a byte on the serial line each round")
    ap.add_argument("--without", choices=("kbd", "mouse"),
                    help="the build takes this device away: it has to be "
                         "missing, and the other is asked alone (#1120)")
    ap.add_argument("--budget", type=float, default=300.0,
                    help="seconds to wait for input_test to subscribe")
    ap.add_argument("--wait", type=float, default=60.0,
                    help="seconds to wait for input_test's count after Esc")
    ap.add_argument("--log", help="where to keep what the line carried "
                                  "(default UROS_X86_64_LOG, else "
                                  "ps2-input-x86_64.log in the build)")
    a = ap.parse_args()

    build = os.path.realpath(a.build)
    kernel = os.path.join(build, "export/uros/boot/mach_kernel")
    if not os.path.exists(kernel):
        print(f"ps2-input-x86_64: no kernel at {kernel}", file=sys.stderr)
        return 2
    if not run_lock.built_as_needed(build, __doc__, "ps2-input-x86_64"):	# #988
        return 2
    if a.rounds < 1:
        print("ps2-input-x86_64: --rounds is at least 1", file=sys.stderr)
        return 2
    if a.revoke and a.apart:
        print("ps2-input-x86_64: --revoke sends each round together",
              file=sys.stderr)
        return 2
    if a.revoke and a.without:
        print("ps2-input-x86_64: --revoke asks a keyboard and a mouse, one "
              "revoked or both still subscribed", file=sys.stderr)
        return 2

    run_lock.stop_like_ctrl_c()
    mine = run_lock.take("ps2-input-x86_64")
    if mine is None:
        return 2
    try:
        return session(a, build)
    finally:
        run_lock.give_back(mine, "ps2-input-x86_64")


def session(a, build):
    env = dict(os.environ, UROS_BUILD_DIR=build,
               UROS_X86_64_BOOT_ENTRY=str(a.entry))
    if not run_lock.make_disk(REPO, env, "ps2-input-x86_64"):	# #1120: 2, not a traceback
        return 2

    fifo = os.path.join(build, f"ps2-serial-{os.getpid()}.fifo")
    for end in (".in", ".out"):
        try:
            os.unlink(fifo + end)
        except FileNotFoundError:
            pass
        os.mkfifo(fifo + end)
        run_lock.remove_at_end(fifo + end)
    log = (a.log or os.environ.get("UROS_X86_64_LOG")
           or os.path.join(build, "ps2-input-x86_64.log"))
    # In /tmp, as ush-x86_64.py's: a socket's path has 108 bytes.
    mon_path = run_lock.remove_at_end(
        f"/tmp/uros-ps2-input-x86_64-{os.getpid()}.mon")

    argv = ["qemu-system-x86_64", "-cpu", "max", "-m", "512M",
            "-smp", str(a.smp),
            "-drive", f"file={build}/disk-x86_64.img,if=none,id=urosdisk,"
                      f"format=raw",
            "-device", "virtio-blk-pci,drive=urosdisk,bootindex=0",
            "-device", "ich9-ahci,id=ahci0",
            "-drive", f"file={build}/disk-x86_64-ahci.img,if=none,"
                      f"id=ahcidisk0,format=raw",
            "-device", "ide-hd,drive=ahcidisk0,bus=ahci0.0,bootindex=1",
            "-drive", f"file={build}/disk-x86_64-ahci2.img,if=none,"
                      f"id=ahcidisk1,format=raw",
            "-device", "ide-hd,drive=ahcidisk1,bus=ahci0.1",
            "-vga", "std", "-display", "none",
            "-serial", f"pipe:{fifo}",
            "-monitor", f"unix:{mon_path},server=on,wait=off", "-no-reboot"]
    if a.kvm:
        argv.insert(1, "-enable-kvm")

    fd_out = os.open(fifo + ".out", os.O_RDONLY | os.O_NONBLOCK)
    fcntl.fcntl(fd_out, 1031, 1 << 20)          # F_SETPIPE_SZ: a whole boot
    fd_in = os.open(fifo + ".in", os.O_RDWR | os.O_NONBLOCK)

    q = run_lock.start_qemu(argv, stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE, text=True)
    raw = bytearray()
    mon = None

    def pump():
        try:
            while True:
                chunk = os.read(fd_out, 65536)
                if not chunk:
                    break
                raw.extend(chunk)
        except (BlockingIOError, OSError):
            pass
        return raw.decode(errors="replace")

    def wait_for(pattern, budget):
        end = time.time() + budget
        while time.time() < end:
            text = pump()
            m = pattern.search(text)
            if m:
                return m
            # char_server's end first: input_test may have reached it in
            # time to be told nothing, and its WRONG is the consequence.
            for bad in (DIED, WRONG):
                w = bad.search(text)
                if w:
                    return w
            if q.poll() is not None:
                return None
            time.sleep(0.1)
        return None

    def modules_said(why):
        """The modules' own lines that say why, for an Expect to read: a
        refusal, an attach that failed, a widen's line."""
        for line in MODULES.findall(pump()):
            print(f"ps2-input-x86_64: | {line.strip()}")
        return why

    try:
        m = wait_for(SUBSCRIBED, a.budget)
        if m is None:
            err = (q.stderr.read() if q.poll() is not None else "").strip()
            print(f"ps2-input-x86_64: input_test never said it had "
                  f"subscribed, in {a.budget:.0f}s"
                  + (f": {err}" if err else ""), file=sys.stderr)
            return 2
        if m.re is WRONG:
            print(f"ps2-input-x86_64: WRONG -- {m.group(0)} (#1057)")
            return modules_said(1)
        if m.re is DIED:
            w = WRONG.search(pump())
            print(f"ps2-input-x86_64: WRONG -- char_server ended before "
                  f"input_test subscribed: {m.group(0)} (#1057)"
                  + (f"; and {w.group(0)}" if w else ""))
            return modules_said(1)
        kbd, mouse = m.group(1), m.group(2)
        mx, my = int(m.group(3)), int(m.group(4))
        print(f"ps2-input-x86_64: input_test subscribed to the keyboard "
              f"({'device ' + kbd if kbd else 'none'}) and the mouse "
              f"({'device ' + mouse if mouse else 'none'}); one move is "
              f"({mx}, {my})")

        # #1120: both are on the board, but for one that the build takes away.
        # That one is not asked: no key without a keyboard, nor an Esc.
        gone = a.without or ""
        for name, plane, device in (("keyboard", "kbd", kbd),
                                    ("mouse", "mouse", mouse)):
            if device and gone == plane:
                print(f"ps2-input-x86_64: WRONG -- input_test found the "
                      f"{name}, which --without {plane} says this build has "
                      f"not (#1120)")
                return modules_said(1)
            if not device and gone != plane:
                print(f"ps2-input-x86_64: WRONG -- input_test found no "
                      f"{name}, and this board always has one (#1120)")
                return modules_said(1)
        mon = Monitor(mon_path, 10)
        t0 = time.time()
        if a.apart:
            for _ in range(a.rounds if kbd else 0):
                mon.say("sendkey a 20")
                time.sleep(a.pace)
            for _ in range(a.rounds if mouse else 0):
                mon.say(f"mouse_move {mx} {my}")
                time.sleep(a.pace)
        else:
            for _ in range(a.rounds):
                if mouse:
                    mon.say(f"mouse_move {mx} {my}")
                if kbd:
                    mon.say("sendkey a 20")
                if a.revoke == "tty":
                    os.write(fd_in, b"u")       # wakes the tty's subscribers
                time.sleep(a.pace)
        plane = {"kbd": "keyboard", "mouse": "mouse",
                 "tty": "tty"}.get(a.revoke)
        if plane:
            # #895: one plane revoked, the others still subscribed -- the
            # ones that say input_test was listening.
            if a.revoke == "tty" and not TTY.search(pump()):
                print("ps2-input-x86_64: --revoke tty asks uart.so's tty, "
                      "and input_test subscribed to none", file=sys.stderr)
                return 2
            # The first round's last events reach input_test before the key.
            time.sleep(1.0)
            mon.say({"kbd": "sendkey r 20", "mouse": "sendkey m 20",
                     "tty": "sendkey t 20"}[a.revoke])
            r = wait_for(REVOKED, 30)
            if r is None:
                print(f"ps2-input-x86_64: WRONG -- input_test never said it "
                      f"had revoked the {plane}'s capability (#895)")
                return modules_said(1)
            if r.re is not REVOKED:
                print(f"ps2-input-x86_64: WRONG -- {r.group(0)} (#895)")
                return modules_said(1)
            print(f"ps2-input-x86_64: | {r.group(0)}")
            if int(r.group(2)) != 0:
                print(f"ps2-input-x86_64: WRONG -- the {plane}'s capability "
                      f"was not revoked: kr={r.group(2)} (#895)")
                return modules_said(1)
            t1 = time.time()
            for _ in range(a.rounds):
                mon.say(f"mouse_move {mx} {my}")
                mon.say("sendkey a 20")
                if a.revoke == "tty":
                    os.write(fd_in, b"u")
                time.sleep(a.pace)
            took = time.time() - t1
            if took >= LISTENS:
                print(f"ps2-input-x86_64: the second round took {took:.1f}s, "
                      f"and input_test listens {LISTENS:.0f}s after the "
                      f"revocation: what it did not see says nothing",
                      file=sys.stderr)
                return 2
            print(f"ps2-input-x86_64: sent {a.rounds} moves of ({mx}, {my}) "
                  f"and {a.rounds} keys `a', together each round, before the "
                  f"{plane}'s revocation and again after it, in {took:.1f}s; "
                  f"then nothing, for input_test to end on its silence")
        else:
            # Room for the last round's release before Esc ends the count.
            time.sleep(max(a.pace, 0.2))
            if kbd:
                mon.say("sendkey esc 20")
            sent = [f"{a.rounds} moves of ({mx}, {my})" if mouse else None,
                    f"{a.rounds} keys `a'" if kbd else None]
            print(f"ps2-input-x86_64: sent "
                  f"{' and '.join(x for x in sent if x)}, "
                  f"{'apart' if a.apart else 'together each round'}, in "
                  f"{time.time() - t0:.1f}s, "
                  f"{'then Esc' if kbd else 'then nothing, for input_test to end on the quiet'}")

        c = wait_for(COUNTED, a.wait)
        if c is None:
            print(f"ps2-input-x86_64: WRONG -- input_test never said its "
                  f"count, {a.wait:.0f}s after the last it was sent (#1057)")
            return modules_said(1)
        if c.re is not COUNTED:
            print(f"ps2-input-x86_64: WRONG -- {c.group(0)} (#1057)")
            return modules_said(1)
        for line in pump().splitlines():
            if line.startswith("input_test: mouse event"):
                print(f"ps2-input-x86_64: | {line.strip()}")
        print(f"ps2-input-x86_64: | {c.group(0)}")
        pressed, released, other = (int(c.group(i)) for i in (1, 2, 3))
        events, dx, dy, wheel = (int(c.group(i)) for i in (4, 5, 6, 7))
        buttons, off, msgs = int(c.group(8), 16), int(c.group(9)), \
            int(c.group(10))
        keys = a.rounds if kbd else 0
        moves = a.rounds if mouse else 0
        wrong = []
        if pressed != keys or released != keys:
            wrong.append(f"the key a pressed {pressed} and released "
                         f"{released} times, of {keys} sent")
        if other:
            wrong.append(f"{other} key events of keys not sent")
        if (dx, dy) != (moves * mx, moves * my):
            wrong.append(f"the mouse moved ({dx}, {dy}), of "
                         f"({moves * mx}, {moves * my}) sent")
        if off:
            wrong.append(f"{off} of its {events} events not a whole number "
                         f"of moves")
        if wheel or buttons:
            wrong.append(f"a wheel of {wheel} and buttons 0x{buttons:x}, of "
                         f"none sent")
        if msgs:
            wrong.append(f"{msgs} messages that were neither")
        if kbd and c.group(11) and not plane:
            wrong.append("the Esc sent never came")
        if wrong:
            for w in wrong:
                print(f"ps2-input-x86_64: WRONG -- {w} (#1057)")
            return modules_said(1)
        said = [f"{keys} keys" if kbd else "no key, this build having no keyboard",
                f"{moves} moves" if mouse else "no move, this build having no mouse"]
        print(f"ps2-input-x86_64: {said[0]} and {said[1]}: what was sent "
              f"arrived as sent, the mouse's in {events} events (#1057)")
        if not plane:
            return 0

        # #895: after the revocation.
        f = wait_for(AFTER, 10)
        if f is None or f.re is not AFTER:
            print(f"ps2-input-x86_64: WRONG -- input_test never said what "
                  f"came after the {plane}'s revocation (#895)")
            return modules_said(1)
        print(f"ps2-input-x86_64: | {f.group(0)}")
        p2, r2, o2 = (int(f.group(i)) for i in (2, 3, 4))
        e2, dx2, dy2, off2 = (int(f.group(i)) for i in (5, 6, 7, 8))
        tty1, tty2 = int(f.group(9)), int(f.group(10))
        after = []
        if plane == "tty":
            if tty1 == 0:
                print("ps2-input-x86_64: the serial line's bytes woke "
                      "input_test 0 times before the tty's revocation: its "
                      "silence after it would say nothing", file=sys.stderr)
                return 2
            if tty2:
                after.append(f"after the tty's revocation it woke input_test "
                             f"{tty2} times, where it may not")
            if p2 != a.rounds or r2 != a.rounds or o2:
                after.append(f"after the tty's revocation the keyboard, still "
                             f"subscribed, gave the key a pressed {p2} and "
                             f"released {r2} times, {o2} other key events, of "
                             f"{a.rounds} keys sent")
            if (dx2, dy2) != (a.rounds * mx, a.rounds * my) or off2:
                after.append(f"after the tty's revocation the mouse, still "
                             f"subscribed, moved ({dx2}, {dy2}) in {e2} "
                             f"events, {off2} of them not whole moves, of "
                             f"({a.rounds * mx}, {a.rounds * my}) sent")
        elif plane == "keyboard":
            if p2 + r2 + o2:
                after.append(f"after the keyboard's revocation {p2 + r2 + o2} "
                             f"key events came, where none may")
            if (dx2, dy2) != (a.rounds * mx, a.rounds * my) or off2:
                after.append(f"after the keyboard's revocation the mouse, "
                             f"still subscribed, moved ({dx2}, {dy2}) in {e2} "
                             f"events, {off2} of them not whole moves, of "
                             f"({a.rounds * mx}, {a.rounds * my}) sent")
        else:
            if e2:
                after.append(f"after the mouse's revocation {e2} mouse events "
                             f"came, moving ({dx2}, {dy2}), where none may")
            if p2 != a.rounds or r2 != a.rounds or o2:
                after.append(f"after the mouse's revocation the keyboard, "
                             f"still subscribed, gave the key a pressed {p2} "
                             f"and released {r2} times, {o2} other key "
                             f"events, of {a.rounds} keys sent")
        if after:
            for w in after:
                print(f"ps2-input-x86_64: WRONG -- {w} (#895)")
            return modules_said(1)
        if plane == "tty":
            print(f"ps2-input-x86_64: after the tty's revocation the serial "
                  f"line's {a.rounds} bytes woke input_test no more -- "
                  f"{tty1} times before it -- and the keyboard and the mouse, "
                  f"still subscribed, gave all that was sent: the "
                  f"subscription ended with its capability (#895)")
        elif plane == "keyboard":
            print(f"ps2-input-x86_64: after the keyboard's revocation no key "
                  f"came of the {a.rounds} sent, and the mouse, still "
                  f"subscribed, moved ({dx2}, {dy2}) as sent: the "
                  f"subscription ended with its capability (#895)")
        else:
            print(f"ps2-input-x86_64: after the mouse's revocation no move "
                  f"came of the {a.rounds} sent, and the keyboard, still "
                  f"subscribed, gave the {a.rounds} keys as sent: the "
                  f"subscription ended with its capability (#895)")
        return 0
    finally:
        print(f"ps2-input-x86_64: log: {log}")
        try:
            open(log, "w").write(pump())
        except OSError:
            pass
        if mon is not None:
            mon.close()
        if q.poll() is None:
            q.terminate()
            try:
                q.wait(timeout=10)
            except subprocess.TimeoutExpired:
                q.kill()
        os.close(fd_in)
        os.close(fd_out)
        for end in (".in", ".out"):
            try:
                os.unlink(fifo + end)
            except FileNotFoundError:
                pass


if __name__ == "__main__":
    sys.exit(main())
