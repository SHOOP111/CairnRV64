"""End-to-end checks via the real OpenSBI boot and serial shell. No host mocks."""

import hashlib
import os
from pathlib import Path
import re
import selectors
import subprocess
import tempfile
import time


BUILD = Path("build")
PROMPT = b"cairn$ "


class Guest:
    def __init__(self, name, harts, disk=None, initrd=None, readonly=False):
        args = ["qemu-system-riscv64", "-machine", "virt", "-m", "128M",
                "-smp", str(harts), "-display", "none", "-monitor", "none",
                "-serial", "stdio", "-bios", "default", "-kernel", str(BUILD / "cairn.elf")]
        if disk:
            args += ["-global", "virtio-mmio.force-legacy=false",
                     "-drive", f"if=none,id=v,format=raw,file={disk},readonly={'on' if readonly else 'off'}",
                     "-device", "virtio-blk-device,drive=v"]
        if initrd:
            args += ["-initrd", str(initrd)]
        logs = BUILD / "logs"
        logs.mkdir(exist_ok=True)
        self.log = (logs / f"{name}.txt").open("wb", buffering=0)
        self.proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT, bufsize=0)
        self.sel = selectors.DefaultSelector()
        self.sel.register(self.proc.stdout, selectors.EVENT_READ)
        self.pending = b""

    def until(self, marker, timeout=35):
        end = time.monotonic() + timeout
        while marker not in self.pending:
            if not self.sel.select(max(0, end - time.monotonic())):
                raise TimeoutError(f"waiting for {marker!r}: {self.pending[-2000:]!r}")
            chunk = os.read(self.proc.stdout.fileno(), 65536)
            if not chunk:
                raise RuntimeError(f"unexpected QEMU exit: {self.pending[-2000:]!r}")
            self.log.write(chunk)
            self.pending += chunk
        data, _, self.pending = self.pending.partition(marker)
        return data.replace(b"\r", b"").decode(errors="replace")

    def line(self, cmd):
        self.proc.stdin.write(cmd.encode() + b"\n")
        return self.until(PROMPT)

    def command(self, cmd, status=0):
        out = self.line(cmd)
        rc = self.line("echo $?").splitlines()
        if not rc or rc[-1] != str(status):
            raise AssertionError(f"{cmd!r}: expected {status}, got {rc!r}\n{out}")
        return out

    def __enter__(self):
        try:
            self.until(PROMPT)
        except BaseException:
            self.close()
            raise
        return self

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.wait()
        self.sel.close()
        self.proc.stdin.close()
        self.proc.stdout.close()
        self.log.close()

    def __exit__(self, exc, value, tb):
        try:
            if exc is None:
                self.proc.stdin.write(b"halt\n")
                if self.proc.wait(timeout=12) != 0:
                    raise RuntimeError("firmware shutdown failed")
        finally:
            self.close()


def expect_line(output, line):
    if line not in output.splitlines():
        raise AssertionError(f"missing output line {line!r}:\n{output}")


def check_smp():
    with Guest("smp", 4, initrd=BUILD / "checks.tar") as guest:
        mem = guest.command("mem")
        if not re.search(r"online mask 0xf\b", mem):
            raise AssertionError(mem)
        digest = hashlib.sha256((BUILD / "init.elf").read_bytes()).hexdigest()
        expect_line(guest.command("cat /bin/sh | sha256"), f"{digest}  -")
        expect_line(guest.command("volume"), "/vault: absent")
        expect_line(guest.command("/storage-check"), "storage and notification contracts passed")


def check_disk(root):
    disk = root / "volume.cairn"
    subprocess.run([BUILD / "mkvol", disk, "8"], check=True)
    with Guest("write", 1, disk) as guest:
        expect_line(guest.command("volume"), "/vault: read/write")
        guest.command("echo persistent > /vault/file && sync && scrub")
    with Guest("remount", 1, disk, readonly=True) as guest:
        expect_line(guest.command("volume"), "/vault: read-only")
        expect_line(guest.command("cat /vault/file"), "persistent")
        guest.command("echo changed > /vault/file", status=1)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check_smp()
        check_disk(Path(tmp))
