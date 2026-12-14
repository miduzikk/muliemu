#!/usr/bin/env python3
"""Smoke test for the virtual UART PTY bridge.

Starts muliemu with a PTY, waits for the device node, writes a shell line to
it and verifies that the emulator stays alive (it may not have reached the
interactive shell yet, so no reply is required).
"""
import os, subprocess, sys, time, signal

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
bin = os.path.join(root, "build", "muliemu")
link = "/tmp/muliemu-uart-test"
try:
    os.unlink(link)
except FileNotFoundError:
    pass

proc = subprocess.Popen([bin, "--no-stdin", "--pty-link", link],
                        cwd=root, stdout=subprocess.DEVNULL,
                        stderr=subprocess.DEVNULL)
try:
    for _ in range(200):
        if os.path.exists(link):
            break
        time.sleep(0.01)
    else:
        raise SystemExit("PTY link did not appear")

    fd = os.open(link, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    os.write(fd, b"version\r\n")

    data = b""
    deadline = time.time() + 5.0
    while time.time() < deadline:
        try:
            chunk = os.read(fd, 4096)
        except BlockingIOError:
            chunk = b""
        if chunk:
            data += chunk
        if b"v1.0.0_k1" in data:
            break
        time.sleep(0.02)
    os.close(fd)
    if proc.poll() is not None:
        raise SystemExit("emulator exited unexpectedly")
    if b"v1.0.0_k1" not in data:
        raise SystemExit("version command did not return the firmware banner: "
                         + repr(data[-200:]))
    print("pty: ok (version -> v1.0.0_k1)")
finally:
    proc.send_signal(signal.SIGINT)
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
    try:
        os.unlink(link)
    except FileNotFoundError:
        pass
