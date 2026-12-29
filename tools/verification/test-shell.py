#!/usr/bin/env python3
"""Exercise the guest over a PTY. Run from the repository root with FS set."""
import os
import sys

import pexpect


def check(*cmd):
    child = pexpect.spawn(cmd[0], list(cmd[1:]), encoding="utf-8",
                          codec_errors="replace", echo=False, timeout=8)
    try:
        child.expect_exact("Malou RV64  |  BusyBox shell", timeout=90)
        if "OS COMP TEST GROUP" in child.before:
            raise AssertionError("unexpected contest output")
        child.expect_exact("malou:/$ ")
        prompt = "malou:/$ "

        def run(line, expected):
            child.send(line + "\r")
            child.expect_exact(expected)
            child.expect_exact(prompt)

        run("echo helx\x7flo", "\nhello\r")
        run("\x1b[A", "\nhello\r")  # history
        run("uname -m", "\nriscv64\r")
        prompt = "malou:/tmp$ "
        run("cd /tmp && pwd", "\n/tmp\r")
        run("echo hello > msg && cat msg | wc -c", "\n6\r")
        run("busybox cat < msg", "\nhello\r")
        # The shell must relinquish the terminal to a child and regain it.
        child.send("cat\r")
        child.expect_exact("cat\r")
        child.send("abx\x7fc\r")
        child.expect_exact("\nabc\r")
        child.sendcontrol("d")
        child.expect_exact(prompt)
        child.send("echo cancelled")
        child.expect_exact("cancelled")
        child.sendcontrol("c")
        child.expect_exact(prompt)
        # Synchronize on output from the foreground process, not the echoed input.
        child.send("sh -c 'echo running && exec sleep 30'\r")
        child.expect_exact("\nrunning\r")
        child.sendcontrol("c")
        child.expect_exact(prompt, timeout=4)
        run("echo resumed", "\nresumed\r")
        child.send("exit\r" if not os.getenv("SHELL_TEST_EOF") else "\x04")
        child.expect_exact("Malou: shell ended, shutting down.")
        child.expect(pexpect.EOF)
        child.close()
        if child.exitstatus != 0:
            raise AssertionError(f"emulator exited with {child.exitstatus}")
    except Exception:
        print("Last terminal output:", repr(child.before[-1200:]), file=sys.stderr)
        raise
    finally:
        if child.isalive():
            child.send("\x01x")
        child.close(force=True)
    print("PASS: interactive input, history, cwd, pipeline, file I/O, Ctrl-C/D and shutdown")


if __name__ == "__main__":
    check(*(sys.argv[1:] or ["make", "-s", "-j4", "shell"]))
