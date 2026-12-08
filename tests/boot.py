"""End-to-end checks via the real OpenSBI boot and serial shell. No host mocks."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import selectors
import shutil
import struct
import subprocess
import tempfile
import time


BUILD = Path("build")
PROMPT = b"cairn$ "


class Guest:
    def __init__(self, name, harts, disk=None, initrd=None, readonly=False, *,
                 kernel=BUILD / "cairn.elf", icount=False, qmp=None):
        args = ["qemu-system-riscv64", "-machine", "virt", "-m", "128M",
                "-smp", str(harts), "-display", "none", "-monitor", "none",
                "-serial", "stdio", "-bios", "default", "-kernel", str(kernel)]
        if icount:
            args += ["-icount", "shift=3,sleep=on"]
        if qmp:
            args += ["-qmp", f"unix:{qmp},server=on,wait=off"]
        if disk:
            args += ["-global", "virtio-mmio.force-legacy=false",
                     "-drive", f"if=none,id=v,format=raw,file={disk},readonly={'on' if readonly else 'off'}",
                     "-device", "virtio-blk-device,drive=v" + (",request-merging=off" if qmp else "")]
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
            if exc is None and self.proc.poll() is None:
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
        guest.command("/runtime-check")


def tool(*args, status=0):
    result = subprocess.run([BUILD / "vaultctl", *map(str, args)], capture_output=True, text=True)
    if result.returncode != status:
        raise AssertionError(f"vaultctl {args}: {result.returncode}\n{result.stdout}{result.stderr}")
    return result.stdout + result.stderr


def check_disk(root):
    disk = root / "volume.cairn"
    subprocess.run([BUILD / "mkvol", disk, "8"], check=True)
    with Guest("write", 1, disk, BUILD / "checks.tar") as guest:
        expect_line(guest.command("volume"), "/vault: read/write")
        guest.command("/storage-check quota")
        guest.command("echo before > /vault/file && echo old > /vault/gone")
        guest.command("echo alpha | writeat /tmp/draft 8192")
        guest.command("resize /tmp/draft 16384 && clone /tmp/draft /vault/sparse")
        guest.command("cp /bin/sh /vault/shell")
        guest.command("/storage-check commit && scrub")
        guest.command("echo after > /vault/next && swap /vault/file /vault/next && rm /vault/next && rm /vault/gone")
        guest.command("cp /vault/sparse /vault/copy && echo bravo | writeat /vault/copy 8192")
        guest.command("/storage-check commit && scrub")
        guest.command("echo uncommitted > /vault/file")
        # Cut power without running the shell's normal sync-before-halt.
        guest.proc.kill()
        guest.proc.wait(timeout=5)

    sparse = bytes(8192) + b"alpha\n" + bytes(8192 - 6)
    modified = sparse.replace(b"alpha", b"bravo")
    with Guest("remount", 1, disk, readonly=True) as guest:
        expect_line(guest.command("volume"), "/vault: read-only")
        expect_line(guest.command("cat /vault/file"), "after")
        expect_line(guest.command("/vault/shell -c 'echo vault-exec'"), "vault-exec")
        for name, content in [("sparse", sparse), ("copy", modified)]:
            path = "/vault/" + name
            expect_line(guest.command("sha256 " + path), f"{hashlib.sha256(content).hexdigest()}  {path}")
        guest.command("echo changed > /vault/file", status=1)

    original = hashlib.sha256(disk.read_bytes()).digest()
    expect_line(tool("ls", disk), "16384\t1\t/vault/sparse")
    delta = set(tool("diff", disk, 2, 3).splitlines())
    if delta != {"M\t/vault/file", "D\t/vault/gone", "A\t/vault/copy"}:
        raise AssertionError(delta)
    exported = root / "export"
    tool("extract", disk, "/vault/sparse", exported)
    tool("extract", disk, "/vault/file", exported, 2, status=1)
    if exported.read_bytes() != sparse or original != hashlib.sha256(disk.read_bytes()).digest():
        raise AssertionError("offline recovery changed the image, clobbered output, or lost a hole")

    # Damage one payload in the newest sealed bank, not the older bank.
    damaged = root / "damaged.cairn"
    shutil.copyfile(disk, damaged)
    with damaged.open("rb") as f:
        label = f.read(4096)
        bank_blocks, = struct.unpack_from("<Q", label, 24)
        seals = []
        for start in (1, 1 + bank_blocks):
            f.seek(start * 4096)
            gen, files, pages = struct.unpack_from("<QII", f.read(4096), 16)
            seals.append((gen, start, files, pages))
        gen, start, files, pages = max(seals)
        if gen != 3 or not pages:
            raise AssertionError(seals)
        # Hit an interior request of a multi-page virtio read window.
        f.seek((start + 1) * 4096)
        records = [f.read(176) for _ in range(files)]
        shell = next(r for r in records if r.startswith(b"/vault/shell\0"))
        first_page, count = struct.unpack_from("<II", shell, 168)
        if count < 8:
            raise AssertionError("fixture does not exercise a full read window")
        payload = start + 1 + (176 * files + 8 * pages + 4095) // 4096 + first_page + 5
    # Simulate a media bit flip *after* mount on a disposable, idle image.
    # Scrub must reread the device, identify the exact page, and stop writes.
    with Guest("live-scrub", 1, damaged) as guest:
        with damaged.open("r+b") as f:
            f.seek(payload * 4096)
            first = f.read(1)[0]
            f.seek(payload * 4096)
            f.write(bytes([first ^ 1]))
        guest.command("scrub", status=1)
        status = guest.command("scrub status")
        if f"errno 5  block {payload}" not in status:
            raise AssertionError(status)
        expect_line(guest.command("volume"), "/vault: failed")
        guest.command("echo no > /vault/file", status=1)
    if f"payload checksum mismatch at block {payload}" not in tool("verify", damaged, status=1):
        raise AssertionError("offline verification did not identify the bad block")
    # A device EIO is not a CRC mismatch. Localize a failed multi-page
    # request: a transient error recovers, a persistent one protects the
    # unreadable newer bank by allowing only a read-only fallback.
    for once in (True, False):
        config = root / "blkdebug.conf"
        once_flag = "on" if once else "off"
        config.write_text('[inject-error]\nevent = "read_aio"\nerrno = "5"\n'
                          f'sector = "{payload*8}"\nonce = "{once_flag}"\n')
        with Guest("media-once" if once else "media-persistent", 1,
                   f"blkdebug:{config}:{disk}") as guest:
            volume = guest.command("volume")
            if once:
                expect_line(volume, "/vault: read/write")
                expect_line(guest.command("cat /vault/file"), "after")
            else:
                expect_line(volume, "/vault: read-only")
                expect_line(guest.command("cat /vault/file"), "before")
                guest.command("echo no > /vault/file", status=1)
    recovered = root / "recovered"
    tool("extract", damaged, "/vault/file", recovered, 2)
    if recovered.read_bytes() != b"before\n":
        raise AssertionError("wrong offline recovery generation")
    with Guest("fallback", 4, damaged) as guest:
        volume = guest.command("volume")
        if "generation 2  used fallback 1" not in volume:
            raise AssertionError(volume)
        expect_line(guest.command("cat /vault/file"), "before")
        guest.command("stat /vault/copy", status=1)
        guest.command("echo repaired > /vault/file && sync && scrub")
    repaired = root / "repaired"
    tool("extract", damaged, "/vault/file", repaired)
    if repaired.read_bytes() != b"repaired\n":
        raise AssertionError("could not commit after discarding a damaged bank")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--keep-volume", type=Path, help="retain the clean guest image for host-tool interop")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        check_smp()
        check_disk(Path(tmp))
        if args.keep_volume:
            shutil.copyfile(Path(tmp) / "volume.cairn", args.keep_volume)
