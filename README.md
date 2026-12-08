# Cairn RV64

[![Build and boot Cairn](https://github.com/SHOOP111/CairnRV64/actions/workflows/verify.yml/badge.svg)](https://github.com/SHOOP111/CairnRV64/actions/workflows/verify.yml)

Cairn is a freestanding RISC-V operating system for QEMU `virt`. [One C file](cairn.c) builds the SMP supervisor, the native shell, the ELF linker scripts, the application SDK, and the tools that read its disks. The shell boots without an initrd, a disk, or a host filesystem.

## Boot a release

Download `cairn-rv64.tar.gz` from [Releases](https://github.com/SHOOP111/CairnRV64/releases/latest). It contains the bootable RV64 ELF and the Linux x86-64 host utilities. The Windows x64 ZIP supplies native versions of both host utilities. Neither kit requires a compiler. QEMU with RISC-V system emulation and OpenSBI firmware are separate prerequisites.

```sh
tar -xzf cairn-rv64.tar.gz
cd cairn-rv64
qemu-system-riscv64 -machine virt -m 256M -smp 4 -nographic \
  -bios default -kernel build/cairn.elf
```

At `cairn$`, try `cpu`, `maps`, or `profile 500 treehash /bin/sh 4`. Use `help` for shell commands and `halt` for an orderly shutdown.

## Try a vault

Create a **new, dedicated image**. Cairn never formats a disk at boot, and the formatter refuses to overwrite an existing path.

```sh
build/mkvol work.cairn 64
qemu-system-riscv64 -machine virt -m 256M -smp 4 -nographic \
  -bios default -kernel build/cairn.elf \
  -global virtio-mmio.force-legacy=false \
  -drive if=none,id=work,format=raw,file=work.cairn \
  -device virtio-blk-device,drive=work
```

In the guest, write a record after a hole, take a copy-on-write clone, and publish a replacement:

```sh
echo first | writeat /vault/live 8192
resize /vault/live 16384
sync
clone /vault/live /vault/staged
echo second | writeat /vault/staged 8192
swap /vault/live /vault/staged
sync && scrub
extents /vault/live
halt
```

With QEMU stopped, the two commits above are generations 2 and 3 on a fresh image. Inspect them or export the old file without mounting or modifying the disk:

```sh
build/vaultctl inspect work.cairn
build/vaultctl diff work.cairn 2 3
build/vaultctl extract work.cairn /vault/live before.bin 2
```

[Storage and ABI guide](docs/storage.md): sparse ranges, atomic multi-file moves, file-change notifications, durability, and offline recovery.

[Performance report](docs/performance.md): same-runner comparisons with v2.1.0, including sparse and crowded dispatch, private memory consumption, pipe throughput, and disk requests checked by QEMU itself.

## Machine and software

| Area | Contract |
| --- | --- |
| Platform | Little-endian RV64IMAC + Zicsr + Zifencei, Sv39, OpenSBI TIME; 1 to 8 harts. FDT discovers memory and devices. |
| Processes | Native static ELF, fork/exec, copy-on-write VM, demand paging, shared mappings, futexes, and optional first-use floating-point context. Not the Linux syscall ABI. |
| Scheduling | Weighted tasks, per-hart admitted CPU reservations, affinity, timers, and per-task sampling. Not a hard real-time system. |
| I/O | Serial console, pipes, poll, event/timer descriptors, and named IPC ports that can transfer open descriptions. |
| Storage | Embedded shell, optional read-only ustar initrd, volatile `/tmp`, optional two-bank `/vault`. Mutable files are at most 2 MiB each. |

This is a single-operator system for the specified virtual machine, not a multi-user or general-purpose hardware target.

## Build and SDK

The [Actions workflow](.github/workflows/verify.yml) builds every target and boots the kernel on GitHub-hosted runners. For a source build on a POSIX host with GNU Make, a C11 compiler, and `riscv64-unknown-elf-gcc` with suitable binutils, `make -j2` builds the kernel and both host tools; `make kit` packages them.

For a native application, define `CAIRN_NATIVE` and include `cairn.c`. Define `CAIRN_NATIVE_ENTRY` in exactly one translation unit and implement `int cairn_main(int argc, char **argv)`. Link with the RV64 flags in the [Makefile](Makefile) and `build/user.ld`. Place the ELF in an uncompressed ustar archive and pass it to QEMU with `-initrd`. The separately linked [storage client](tests/storage.c) is a working SDK example.

CI exercises one- and four-hart boots, the SDK through actual user-mode syscalls, a power cut after sync, and recovery after a bad payload in the newest bank. A Windows runner extracts the guest's saved executable and compares it byte for byte with the Linux cross-build. Serial transcripts and boot kits are attached to the workflow run.
