#!/usr/bin/env python3
"""Boot to ush on x86-64 and type at it.

#414's box "ush reaches its prompt" and #501's "ush$ with a command that runs":
a shell that prints a prompt has shown its start-up, and only a command typed at
it shows the rest -- the line discipline, fork, execve through exec_server, the
new image's stdout on the controlling terminal, and waitpid bringing the prompt
back.  So this waits for the prompt, types, and reads what comes back.

    cmake -S uros -B uros/build-x86_64-ush -C uros/cmake/presets/x86_64.cmake \\
          -DOSFMK_BUILD_CHAR_SERVER=ON -DUROS_BUNDLE_USH=ON
    ninja -C uros/build-x86_64-ush
    scripts/ush-x86_64.py --build uros/build-x86_64-ush --kvm

Another build is refused, by the next line, which scripts/ablate.sh reads too:
Needs: -DOSFMK_BUILD_CHAR_SERVER=ON -DUROS_BUNDLE_USH=ON

It drives QEMU directly for the reason scripts/char-roundtrip.py does, and takes
the same lock: nothing in run-x86_64.sh can write to the serial line.

Exit status: 0 every command did what it should · 1 the machine answered wrongly,
or at its prompt never said its root disk was ready · 2 this script refused to
start, or the boot never reached the prompt.
"""

import argparse
import array
import fcntl
import os
import re
import socket
import subprocess
import sys
import termios
import time

sys.dont_write_bytecode = True		# nothing left in scripts/
import run_lock				# noqa: E402

REPO = os.path.realpath(os.path.join(os.path.dirname(__file__), ".."))

PROMPT = "ush$ "

# ext2 says this once, when the root disk and the one beside it are mounted.
# ush starts from the bundle at the same time, and either may print first: on
# GitHub's runners ext2 did in 8 of 36 KVM boots of 16/11.  So the line is
# looked for in all the boot printed (#958).  A command typed before it is
# answered ENOENT, correctly.
ROOT_MOUNTED = "ext2: ready, entering message loop"

# What is typed, and the lines each command must print, in order, before the
# next prompt.
# ⚠️ A whole line: `hello' alone is found in the shell's own
# "execve(/hello_world) failed", and a test passed on that.  The line ends as
# this line discipline ends it, with a bare newline.
COMMANDS = (
    ("/hello_world", "\nhello\n"),
    ("/hello_dyn_world", "\nhello\n"),
    # #948: a forked child's write on the terminal it inherited.  The child's
    # own line first, then its parent's verdict: a write that says it took the
    # line is not the line arriving.  Both texts are the program's own, which
    # the echo of the command cannot pass for.
    ("/fork_tty_test",
     "fork_tty_test: the child's line, on the terminal it inherited (#948)",
     "fork_tty_test: 1 of 1 arms passed"),
    # #904: a | b, the shell's pipe between two programs it exec'd.  The
    # reader's own count, of the writer's 200 lines, and end of file once the
    # writer and the shell have both let the write end go.
    ("/musl_test pipe-out | /musl_test pipe-count",
     "musl_test (pipe-count): 7400 bytes, 200 lines as written, "
     "then end of file"),
    # #904: EPIPE when the reader has gone.  The reader's line first, then
    # the writer's, on stderr, once nothing holds the read end: not the
    # reader, which went, nor the shell.
    ("/musl_test pipe-yes | /musl_test pipe-head",
     "musl_test (pipe-head): one line read, and gone",
     "musl_test (pipe-yes): write answered EPIPE once the reader had gone"),
    # #1171: a thousand processes, one after another, that each leave a child
    # behind, a command that took every entry of proc_server's table with it:
    # the shell had no fork() then, for the command below or any other.
    ("/musl_test leave-children",
     "musl_test (leave-children): 1000 processes left a child each, and "
     "fork() answers"),
    # #1165: a foreground job's first command asks, at its start, whether its
    # group is its terminal's foreground one.  ush starts it with
    # posix_spawn(), and the child's tcsetpgrp action has made it so before
    # main(); a child the shell gave the terminal only later would read it
    # from the background.
    ("/musl_test fg-probe",
     "musl_test (fg-probe): its terminal's foreground group its own from "
     "its start"),
)


def unread(fd):
    """Bytes still in the pipe `fd' is an end of: typed, and not yet taken by
    qemu."""
    n = array.array("i", [0])
    fcntl.ioctl(fd, termios.FIONREAD, n)
    return n[0]


def to_the_prompt(s):
    got = b""
    while b"(qemu) " not in got:
        chunk = s.recv(65536)
        if not chunk:
            break
        got += chunk
    return got


def monitor_ask(path, command):
    """What qemu's monitor at `path' answers to `command', up to its next
    prompt."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(3)
    try:
        s.connect(path)
        to_the_prompt(s)                        # the banner
        s.sendall(command.encode() + b"\n")
        return to_the_prompt(s).decode(errors="replace")
    finally:
        s.close()


def irq4_at_the_ioapic(mon, kvm):
    """#1034: how the I/O APIC holds IRQ 4, from `info pic': its pin's
    trigger and mask, and whether the line is high.  The 16550's INTR is a
    level, high while any interrupt it has enabled is pending (PC16550D,
    SNLS378C, the INTR pin), and an edge pin delivers on a rise alone: a
    line that stays high gives nothing more.  KVM's I/O APIC keeps that
    level in IRR for an edge pin; qemu's own, under TCG, clears it once it
    has delivered, so there IRR says nothing of the line."""
    try:
        text = monitor_ask(mon, "info pic")
    except OSError as e:
        return f"the monitor did not answer: {e}"
    pin = re.search(r"^\s*pin 4\s+0x[0-9a-f]+ .*?\b(edge|level)\b(.*)$",
                    text, re.M)
    irr = re.search(r"^\s*IRR\s+(.*?)\s*$", text, re.M)
    if pin is None or irr is None:
        return "no pin 4 and IRR in what the monitor said to `info pic'"
    held = "4" in irr.group(1).split()
    how = pin.group(1) + (", masked" if "masked" in pin.group(2) else "")
    if not kvm:
        return (f"pin 4 {how}; under TCG its IRR keeps no level for an edge "
                f"pin, so the line is not read")
    return (f"pin 4 {how}, the line {'HIGH' if held else 'low'} in its IRR"
            + (" -- held, so no rise is left to deliver" if held else ""))


def said_why(command, want, typed, left, irq4):
    """#1034: a command that did not answer, and where its bytes stopped.
    qemu hands the 16550 the next byte of the pipe only once the guest has
    read the one before it (the receive FIFO's trigger is one byte, which
    serial_can_receive() honours), so bytes left in the pipe mean the
    machine stopped reading its serial line: the last one it was handed is
    in the UART, unread."""
    took = len(typed) - left
    if left == 0:
        print(f"ush-x86_64: {command!r} never said {want!r}; all "
              f"{len(typed)} bytes typed were taken from the pipe; IRQ 4: "
              f"{irq4}", file=sys.stderr)
    elif took == 0:
        print(f"ush-x86_64: {command!r} was never read: none of its "
              f"{len(typed)} bytes left the pipe, the UART taking none; "
              f"IRQ 4: {irq4}", file=sys.stderr)
    else:
        print(f"ush-x86_64: {command!r} was never read: {took} of its "
              f"{len(typed)} bytes reached the UART and {left} are still in "
              f"the pipe, the last one handed over unread -- the machine "
              f"stopped reading its serial line; IRQ 4: {irq4}",
              file=sys.stderr)


def main():
    # #958: a line at a time, as stderr goes.  Written to a file, stdout was
    # held until the exit: "the prompt is there", printed first, came after
    # the reason printed on stderr once the wait gave up, and the merge test,
    # which quotes the last line here, quoted it as the reason.
    sys.stdout.reconfigure(line_buffering=True)
    ap = argparse.ArgumentParser()
    # ablate.sh runs a Script: with the arm's build in UROS_BUILD_DIR (#948).
    ap.add_argument("--build",
                    default=os.environ.get("UROS_BUILD_DIR")
                    or os.path.join(REPO, "uros/build-x86_64-ush"),
                    help="a build configured with UROS_BUNDLE_USH (default "
                         "UROS_BUILD_DIR, else uros/build-x86_64-ush)")
    ap.add_argument("--entry", type=int, default=14,
                    help="GRUB entry to boot (default 14)")
    ap.add_argument("--kvm", action="store_true", help="boot under KVM")
    ap.add_argument("--tcg", action="store_true",
                    help="boot under TCG, the default, as ablate.sh says of a TCG arm (#1118)")
    ap.add_argument("--smp", type=int, default=2)
    ap.add_argument("--budget", type=float, default=300.0,
                    help="seconds to wait for the prompt")
    # #952: the merge test runs this under TCG on slower hosts as well, where
    # a fixed minute for a line would be a WRONG about the host.
    ap.add_argument("--wait", type=float, default=60.0,
                    help="seconds to wait for each line a command prints, "
                         "and for the prompt after it (default 60)")
    ap.add_argument("--log", help="where to keep what the line carried "
                                  "(default UROS_X86_64_LOG, else "
                                  "ush-x86_64.log in the build)")
    a = ap.parse_args()

    build = os.path.realpath(a.build)
    kernel = os.path.join(build, "export/uros/boot/mach_kernel")
    if not os.path.exists(kernel):
        print(f"ush-x86_64: no kernel at {kernel}", file=sys.stderr)
        return 2
    if not run_lock.built_as_needed(build, __doc__, "ush-x86_64"):	# #988
        return 2

    run_lock.stop_like_ctrl_c()
    mine = run_lock.take("ush-x86_64")
    if mine is None:
        return 2
    try:
        return session(a, build)
    finally:
        run_lock.give_back(mine, "ush-x86_64")


def session(a, build):
    env = dict(os.environ, UROS_BUILD_DIR=build,
               UROS_X86_64_BOOT_ENTRY=str(a.entry))
    if not run_lock.make_disk(REPO, env, "ush-x86_64"):	# #1120: 2, not a traceback
        return 2

    fifo = os.path.join(build, f"ush-serial-{os.getpid()}.fifo")
    for end in (".in", ".out"):
        try:
            os.unlink(fifo + end)
        except FileNotFoundError:
            pass
        os.mkfifo(fifo + end)
        run_lock.remove_at_end(fifo + end)  # #1016: gone with the run, however it ends

    # ablate.sh names each boot's log in UROS_X86_64_LOG (#591).  Without it
    # every boot of an arm wrote the one file in its build, and only the last
    # was left to read (#958).
    log = (a.log or os.environ.get("UROS_X86_64_LOG")
           or os.path.join(build, "ush-x86_64.log"))
    # #1034: asked how IRQ 4 stands when a command is not answered.  In
    # /tmp, as uart-stall.py's: a socket's path has 108 bytes, and an arm's
    # build under ablate.sh can be deeper than that.
    mon = run_lock.remove_at_end(f"/tmp/uros-ush-x86_64-{os.getpid()}.mon")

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
            "-monitor", f"unix:{mon},server=on,wait=off", "-no-reboot"]
    if a.kvm:
        argv.insert(1, "-enable-kvm")

    fd_out = os.open(fifo + ".out", os.O_RDONLY | os.O_NONBLOCK)
    fcntl.fcntl(fd_out, 1031, 1 << 20)          # F_SETPIPE_SZ: a whole boot
    fd_in = os.open(fifo + ".in", os.O_RDWR | os.O_NONBLOCK)

    q = run_lock.start_qemu(argv, stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE, text=True)
    raw = bytearray()
    seen = 0
    rc = 2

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

    def wait_for(text, budget, start=None):
        """Wait for `text' from character `start' of what the boot printed,
        or after what has been read already, and move past it if it lies
        beyond that."""
        nonlocal seen
        frm = seen if start is None else start
        end = time.time() + budget
        while time.time() < end:
            at = pump().find(text, frm)
            if at >= 0:
                seen = max(seen, at + len(text))
                return True
            if q.poll() is not None:
                return False
            time.sleep(0.1)
        return False

    try:
        if not wait_for(PROMPT, a.budget):
            err = (q.stderr.read() if q.poll() is not None else "").strip()
            print(f"ush-x86_64: the boot never reached {PROMPT!r} in "
                  f"{a.budget:.0f}s" + (f": {err}" if err else ""),
                  file=sys.stderr)
            return 2
        prompt_at = seen - len(PROMPT)
        prompt_t = time.time()
        print("ush-x86_64: the prompt is there")

        # #958: from the boot's first character -- ext2's line may have come
        # before the prompt.  Not finding it is the machine's answer, which
        # is at its prompt, and no run this script could not make.
        frm = 0
        if not wait_for(ROOT_MOUNTED, a.budget, start=frm):
            print(f"ush-x86_64: {ROOT_MOUNTED!r} is not in what the boot "
                  f"printed from character {frm} on, {a.budget:.0f}s after "
                  f"the prompt: the root disk is not known to be mounted, and "
                  f"no command is typed", file=sys.stderr)
            return 1
        ready_at = pump().find(ROOT_MOUNTED, frm)
        print(f"ush-x86_64: ext2 is ready, its line at character {ready_at} "
              f"and the prompt at {prompt_at}: "
              f"{'before' if ready_at < prompt_at else 'after'} it")

        rc = 0
        answered = 0
        for command, *wants in COMMANDS:
            typed_at = seen
            typed = (command + "\r").encode("latin-1")
            os.write(fd_in, typed)
            # #1034: what was written, and when, beside what came back.
            print(f"ush-x86_64: typed {command!r}, {len(typed)} bytes, with "
                  f"the log at character {len(raw)}, "
                  f"{time.time() - prompt_t:.1f}s after the prompt")
            # Not the echo.  It comes a character at a time and the kernel's
            # own lines can land in the middle of it: "/hello_", a census,
            # "dyn_world", and the command read as one that never answered
            # when it had.  Each `want' is a whole line, so the echo cannot
            # pass for it.
            for want in wants:
                if not wait_for(want, a.wait):
                    said_why(command, want, typed, unread(fd_in),
                             irq4_at_the_ioapic(mon, a.kvm))
                    rc = 1
                    break
            if rc:
                # What it said instead, so that a verdict the program printed
                # is read where this script's output is: ablate.sh matches an
                # Expect against it (#948).
                for line in pump()[typed_at:].replace("\r", "").splitlines():
                    print(f"ush-x86_64: | {line}", file=sys.stderr)
                break
            if not wait_for(PROMPT, a.wait):
                print(f"ush-x86_64: {command!r} ran and the prompt did not "
                      f"come back", file=sys.stderr)
                rc = 1
                break
            answered += 1
            print(f"ush-x86_64: {command} printed its line, and the prompt "
                  f"came back")
        # #952: one line that says the whole of it, which the merge test's
        # judge asks for: how many commands answered, of all of them, so that
        # a session that stopped at one is never read as one that passed.
        print(f"ush-x86_64: {answered} of {len(COMMANDS)} commands answered")
        print(f"ush-x86_64: log: {log}")
    finally:
        try:
            open(log, "w").write(pump())
        except OSError:
            pass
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

    return rc


if __name__ == "__main__":
    sys.exit(main())
