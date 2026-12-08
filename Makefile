CROSS ?= riscv64-unknown-elf-
RVCC := $(CROSS)gcc
RVFLAGS := -march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany \
	-mno-relax -msmall-data-limit=0 -O2 -std=gnu11 -ffreestanding \
	-fno-builtin -fno-tree-loop-distribute-patterns -fno-stack-protector \
	-fno-pic -fno-pie -fno-unwind-tables -fno-asynchronous-unwind-tables
RVLINK := -nostdlib -static -no-pie -Wl,--build-id=none

.PHONY: all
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

build/sdk/storage-check: tests/storage.c cairn.c build/user.ld
	mkdir -p build/sdk
	$(RVCC) $(RVFLAGS) $(RVLINK) -Wl,-T,build/user.ld,-s $< -lgcc -o $@

build/checks.tar: build/sdk/storage-check
	tar --format=ustar -C build/sdk -cf $@ storage-check
