"""Check the Windows CRT tools against an image produced by the Linux QEMU job."""
from pathlib import Path
import subprocess
import tempfile


build = Path("build").resolve()
with tempfile.TemporaryDirectory() as tmp:
    out = Path(tmp) / "shell.elf"
    disk = build / "verified.cairn"
    recover = [build / "vaultctl.exe", "extract", disk, "/vault/shell", out, "3"]
    subprocess.run(recover, check=True)
    if out.read_bytes() != (build / "init.elf").read_bytes():
        raise AssertionError("the Windows export differs from the booted RV64 ELF")
    # Exclusive creation is a host-runtime guarantee, not an on-disk flag.
    if subprocess.run(recover).returncode == 0:
        raise AssertionError("recovery replaced an existing Windows file")
    new = Path(tmp) / "formatted.cairn"
    subprocess.run([build / "mkvol.exe", new, "8"], check=True)
    subprocess.run([build / "vaultctl.exe", "verify", new, "1"], check=True)
    if subprocess.run([build / "mkvol.exe", out, "8"]).returncode == 0:
        raise AssertionError("formatter replaced an existing Windows file")
    if out.read_bytes() != (build / "init.elf").read_bytes():
        raise AssertionError("a failed exclusive create altered its target")
