"""A/B on one hosted runner: identical user ELF, firmware, disk contents and QEMU."""
import filecmp
import json
import os
from pathlib import Path
import re
import socket
import statistics
import subprocess
import tempfile
import time

from boot import BUILD, Guest


def blockstats(path):
    with socket.socket(socket.AF_UNIX) as sock:
        sock.connect(str(path))
        with sock.makefile("rwb", buffering=0) as stream:
            assert "QMP" in json.loads(stream.readline())
            def command(name):
                stream.write(json.dumps({"execute": name}).encode() + b"\n")
                while True:
                    msg = json.loads(stream.readline())
                    if "return" in msg:
                        return msg["return"]
                    if "error" in msg:
                        raise RuntimeError(msg["error"])
            command("qmp_capabilities")
            return next(d["stats"] for d in command("query-blockstats") if d.get("device") == "v")


def measure(root, name, build):
    disk = root / (name + ".cairn")
    subprocess.run([build / "mkvol", disk, "64"], check=True)
    with Guest("bench-" + name, 1, initrd=BUILD / "bench.tar", kernel=build / "cairn.elf", icount=True) as vm:
        vm.proc.stdin.write(b"/bench && /bench && /bench && echo benchmark-ok ; halt\n")
        out = vm.until(b"\nbenchmark-ok\r\n", timeout=60)
        if vm.proc.wait(timeout=12) != 0:
            raise RuntimeError("icount guest did not halt cleanly")
        samples = [{}]
        for k, v in re.findall(r"^(\w+)=(\d+)$", out, re.M):
            if k in samples[-1]:
                samples.append({})
            samples[-1][k] = int(v)
        expected = {"dispatch_us", "lookup_us", "pipe_us", "pipe_reads", "zero_read_us", "zero_frames",
                    "read_then_write_us", "unaligned_read_us", "crowded_us"}
        if len(samples) != 3 or any(s.keys() != expected for s in samples):
            raise AssertionError(samples)
        result = {k: statistics.median(s[k] for s in samples) for k in expected}
    qmp = root / (name + ".sock")
    with Guest("disk-" + name, 1, disk, BUILD / "bench.tar", kernel=build / "cairn.elf", qmp=qmp) as vm:
        before = blockstats(qmp)
        vm.command("/bench disk")
        after = blockstats(qmp)
        vm.command("scrub")
        scrub = blockstats(qmp)
        for field in ("wr_operations", "wr_bytes", "flush_operations"):
            result[field] = after[field] - before[field]
        for field in ("rd_operations", "rd_bytes"):
            result[field] = scrub[field] - after[field]
    return result, disk


def main(root):
    versions = {"v2.1.0": Path("reference/build"), "candidate": BUILD}
    results, disks = {}, {}
    for name, build in versions.items():
        results[name], disks[name] = measure(root, name, build)
    if not filecmp.cmp(*disks.values(), shallow=False):
        raise AssertionError("same guest mutations produced different v2 disk images")
    times = {k: [] for k in versions}
    for lap in range(10):
        for name in (list(versions) if lap % 2 == 0 else list(reversed(versions))):
            start = time.perf_counter_ns()
            subprocess.run([versions[name] / "vaultctl", "verify", disks["v2.1.0"]],
                           check=True, stdout=subprocess.DEVNULL)
            if lap:
                times[name].append((time.perf_counter_ns()-start)/1e6)
    for name in versions:
        results[name]["host_verify_ms"] = round(statistics.median(times[name]), 3)
    old, new = results.values()
    for k in ("wr_bytes", "rd_bytes", "flush_operations"):
        if not old[k] or new[k] != old[k]:
            raise AssertionError(f"storage contract changed: {k}: {old[k]} -> {new[k]}")
    # Gate structural savings on this fixed machine, not noisy host wall time.
    for k in ("pipe_reads", "rd_operations", "wr_operations"):
        if new[k] > old[k] / 2:
            raise AssertionError(f"lost batching in {k}: {old[k]} -> {new[k]}")
    if new["zero_frames"] > 16:
        raise AssertionError(f"private zero reads allocated {new['zero_frames']} frames")
    for k in ("dispatch_us", "crowded_us", "read_then_write_us"):
        if new[k] > old[k] * 1.10:
            raise AssertionError(f"icount workload regression in {k}: {old[k]} -> {new[k]}")
    (BUILD / "performance.json").write_text(json.dumps(results, indent=2, sort_keys=True) + "\n")
    lines = ["### Same-runner comparison", "", "| Workload | v2.1.0 | Candidate | Old / new |",
             "| --- | ---: | ---: | ---: |"]
    for k in sorted(old):
        lines.append(f"| {k} | {old[k]} | {new[k]} | {old[k]/max(new[k], 0.001):.2f} |")
    lines += ["", "Guest us: one hart under fixed QEMU icount, not hardware wall time. Host verify: median elapsed ms.",
              "Disk: identical 16 MiB payload, byte-identical images, backend merging disabled."]
    report = "\n".join(lines) + "\n"
    print(report)
    if os.getenv("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as summary:
            summary.write(report)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp))
