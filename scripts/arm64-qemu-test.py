#!/usr/bin/env python3
"""Boot the arm64 image under QEMU and verify it reached a working console.

Two passes:
  1. bootargs "spiral.selftest=1" makes the kernel run its checks and power off
     through PSCI; the output must contain "selftest: PASS" and QEMU must exit 0.
  2. an interactive pass waits for the shell prompt, types commands over the
     serial console and powers off, proving RX interrupts and the shell work.

The PTY matters: if commands were piped in before the PL011 was initialised the
16-byte FIFO could drop them, and the test would be measuring timing instead of
the kernel.
"""

import os
import pty
import re
import select
import struct
import subprocess
import sys
import time

QEMU = os.environ.get("QEMU", "qemu-system-aarch64")
QEMU_DATA = os.environ.get("QEMU_DATA")
TIMEOUT = float(os.environ.get("ARM64_TEST_TIMEOUT", "60"))


def qemu_command(image, extra):
    command = [
        QEMU,
        "-M", "virt,gic-version=2",
        "-cpu", "cortex-a53",
        "-m", "256M",
        "-smp", "1",
        "-net", "none",
        "-display", "none",
        "-monitor", "none",
        "-serial", "stdio",
        "-no-reboot",
        "-kernel", image,
    ]
    if QEMU_DATA:
        command += ["-L", QEMU_DATA]
    return command + extra


class Session:
    def __init__(self, image, extra=()):
        self.master, self.slave = pty.openpty()
        self.process = subprocess.Popen(
            qemu_command(image, list(extra)),
            stdin=self.slave,
            stdout=self.slave,
            stderr=self.slave,
            close_fds=True,
        )
        os.close(self.slave)
        self.output = b""
        self.deadline = time.time() + TIMEOUT

    def _pump(self):
        ready, _, _ = select.select([self.master], [], [], 0.2)
        if not ready:
            return
        try:
            chunk = os.read(self.master, 4096)
        except OSError:
            chunk = b""
        if chunk:
            self.output += chunk

    def expect(self, needle):
        if isinstance(needle, str):
            needle = needle.encode()
        while needle not in self.output:
            if self.process.poll() is not None:
                # Drain whatever is still buffered before deciding.
                while True:
                    ready, _, _ = select.select([self.master], [], [], 0.1)
                    if not ready:
                        break
                    try:
                        chunk = os.read(self.master, 4096)
                    except OSError:
                        chunk = b""
                    if not chunk:
                        break
                    self.output += chunk
                if needle in self.output:
                    return
                raise RuntimeError(
                    "timed out waiting for %r; exit=%r\n%s"
                    % (needle, self.process.returncode, self.text())
                )
            if time.time() > self.deadline:
                raise RuntimeError("timed out waiting for %r\n%s" % (needle, self.text()))
            self._pump()

    def send(self, text):
        os.write(self.master, text.encode())

    def wait(self):
        while self.process.poll() is None:
            if time.time() > self.deadline:
                self.process.kill()
                raise RuntimeError("QEMU did not exit after poweroff\n%s" % self.text())
            self._pump()
        # Collect the final bytes.
        for _ in range(10):
            if not select.select([self.master], [], [], 0.05)[0]:
                break
            try:
                chunk = os.read(self.master, 4096)
            except OSError:
                break
            if not chunk:
                break
            self.output += chunk
        return self.process.wait()

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()
        os.close(self.master)

    def text(self):
        return self.output.decode("utf-8", "replace")


def fail(message):
    print("FAIL: " + message, file=sys.stderr)
    return 1


def check_image(path, expected_image_size=None):
    """The output must be a loadable arm64 Image, not just a flat binary."""
    with open(path, "rb") as f:
        header = f.read(64)
        body = f.read()
    if len(header) != 64:
        return "%s is shorter than the 64-byte Image header" % path
    code0, code1, text_offset, image_size, flags = struct.unpack_from("<IIQQQ", header)
    magic = struct.unpack_from("<I", header, 56)[0]
    if code0 != 0x14000010 or code1 != 0:
        return "%s: code0/code1 are not 'b #0x40' and zero" % path
    if text_offset != 0x80000:
        return "%s: text_offset is 0x%x, expected 0x80000" % (path, text_offset)
    if image_size < 64 + len(body):
        return ("%s: image_size %d is smaller than the %d-byte file"
                % (path, image_size, 64 + len(body)))
    if expected_image_size is not None and image_size != expected_image_size:
        return ("%s: image_size %d, expected %d from _kernel_end"
                % (path, image_size, expected_image_size))
    if image_size > 0x200000:
        return "%s: image_size %d exceeds the 2 MiB kernel mapping" % (path, image_size)
    if flags != 0:
        return "%s: flags 0x%x, expected little-endian/4 KiB pages" % (path, flags)
    if magic != 0x644D5241:
        return "%s: missing ARM\\x64 magic" % path
    return None


def main():
    if len(sys.argv) not in (2, 3):
        print("usage: arm64-qemu-test.py <arm64 image> [expected image size]",
              file=sys.stderr)
        return 2
    image = sys.argv[1]
    expected_image_size = int(sys.argv[2], 0) if len(sys.argv) == 3 else None
    problem = check_image(image, expected_image_size)
    if problem:
        return fail(problem)

    # Pass 1: self-test, then PSCI SYSTEM_OFF.
    session = Session(image, ["-append", "spiral.selftest=1"])
    try:
        session.expect("selftest: PASS")
        if re.search(r"selftest: \d+ checks, [1-9]\d* failed", session.text()):
            return fail("self-test reported a failure\n" + session.text())
        exit_code = session.wait()
        output = session.text()
        if exit_code != 0:
            return fail("QEMU exited %d after PSCI SYSTEM_OFF\n%s" % (exit_code, output))
        for marker in (
            "  -  arm64 bring-up  -  a compatibility-first operating system",
            "mmu: 39-bit identity map",
            "gic: GICv2",
            "timer: ",
            "exceptions: brk #0x5350",
        ):
            if marker not in output:
                return fail("missing %r in boot log\n%s" % (marker, output))
    finally:
        session.close()

    # Pass 2: interactive console.
    session = Session(image)
    try:
        session.expect("spiral-arm64>")
        session.send("version\r")
        session.expect("(arm64)")
        session.send("mem\r")
        session.expect("pages:")
        session.send("selftest\r")
        session.expect("selftest: PASS")
        session.send("poweroff\r")
        exit_code = session.wait()
        if exit_code != 0:
            return fail("QEMU exited %d after interactive poweroff\n%s"
                        % (exit_code, session.text()))
    finally:
        session.close()

    print("arm64: boot, self-test, serial input and PSCI poweroff verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
