CROSS ?= riscv64-unknown-elf-
RVCC := $(CROSS)gcc
RVFLAGS := -march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany \
	-mno-relax -msmall-data-limit=0 -O2 -std=gnu11 -ffreestanding \
	-fno-builtin -fno-tree-loop-distribute-patterns -fno-stack-protector \
	-fno-pic -fno-pie -fno-unwind-tables -fno-asynchronous-unwind-tables
RVLINK := -nostdlib -static -no-pie -Wl,--build-id=none

.PHONY: all kit
.DELETE_ON_ERROR:
all: build/cairn.elf build/mkvol build/vaultctl

build:
	mkdir -p $@

build/kernel.ld: cairn.c | build
	$(RVCC) -E -P -x c -DCAIRN_KERNEL_LD $< -o $@

build/user.ld: cairn.c | build
	$(RVCC) -E -P -x c -DCAIRN_USER_LD $< -o $@

build/init.elf: cairn.c build/user.ld
	$(RVCC) $(RVFLAGS) $(RVLINK) -DCAIRN_USER -Wl,-T,build/user.ld,-s $< -lgcc -o $@

build/cairn.elf: cairn.c build/init.elf build/kernel.ld
	$(RVCC) $(RVFLAGS) $(RVLINK) -Wl,-T,build/kernel.ld $< -lgcc -o $@

build/mkvol: cairn.c | build
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -DCAIRN_MKVOL $< -o $@

build/vaultctl: cairn.c | build
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -DCAIRN_VAULTCTL $< -o $@

build/vaultctl-portable: cairn.c | build
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -DCAIRN_VAULTCTL -DCAIRN_PORTABLE_CRC $< -o $@

build/sdk/storage-check: tests/storage.c
build/sdk/runtime-check: tests/runtime.c
build/sdk/bench: tests/workload.c
build/sdk/storage-check build/sdk/runtime-check build/sdk/bench: cairn.c build/user.ld
	mkdir -p build/sdk
	$(RVCC) $(RVFLAGS) $(RVLINK) -Wl,-T,build/user.ld,-s $(filter tests/%.c,$^) -lgcc -o $@

build/checks.tar: build/sdk/storage-check build/sdk/runtime-check
	tar --format=ustar -C build/sdk -cf $@ storage-check runtime-check

build/bench.tar: build/sdk/bench
	tar --format=ustar -C build/sdk -cf $@ bench

KIT := README.md docs/storage.md docs/performance.md cairn.c Makefile build/cairn.elf build/init.elf \
	build/mkvol build/vaultctl build/user.ld build/kernel.ld tests/storage.c \
	tests/runtime.c tests/workload.c tests/compare.py tests/boot.py tests/host_interop.py .github/workflows/verify.yml
kit: build/cairn-rv64.tar.gz
build/cairn-rv64.tar.gz: $(KIT)
	tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner \
	    --transform='s,^,cairn-rv64/,' -czf $@ $(KIT)
