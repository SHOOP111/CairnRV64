# Performance against v2.1.0

[Recorded GitHub Actions comparison](https://github.com/SHOOP111/CairnRV64/actions/runs/48161584347). Both kernels were cross-built with the same toolchain on the same runner. Neither the native ABI, the vault format, the 2 KiB pipe capacity, nor the 512-byte atomic-write guarantee changed.

| Workload | v2.1.0 | Optimized | Old / new |
| --- | ---: | ---: | ---: |
| 8,192 opens and closes across 144 names | 937,614 us | 207,801 us | 4.51x |
| 12,000 getpid calls | 143,918 us | 93,897 us | 1.53x |
| 40 runnable workers, 64 yields each | 55,436 us | 45,369 us | 1.22x |
| 2,048 unaligned 4 KiB positioned reads | 365,070 us | 98,568 us | 3.70x |
| Transfer and check 1 MiB through a pipe | 175,299 us | 97,000 us | 1.81x |
| Read one byte per page of an untouched 16 MiB mapping | 114,222 us | 2,964 us | 38.54x |
| Read and subsequently write every page of that mapping | 114,365 us | 64,219 us | 1.78x |

These are **virtual microseconds**, the median of three runs of one unchanged native ELF under one-hart QEMU with fixed instruction counting (`shift=3`). They measure guest and firmware work, not physical RISC-V wall time. The crowded case exercises ASID eviction as well as scheduling. The one- and four-hart correctness boots use normal QEMU time.

| Resource | v2.1.0 | Optimized |
| --- | ---: | ---: |
| Additional physical frames for the 16 MiB read pass | 4,104 | 8 |
| Successful reads for the 1 MiB pipe transfer | 2,048 | 512 |
| Device write requests for the 16 MiB vault commit | 4,107 | 1,029 |
| Device read requests for a full scrub | 4,106 | 1,028 |
| Device flushes per commit | 3 | 3 |

QMP measures disk requests with backend merging disabled. Both versions wrote exactly 16,822,272 bytes, read 16,818,176 bytes for scrub, and produced byte-identical 64 MiB images. On the same runner, warm-cache Linux `vaultctl verify` took **18.793 ms vs 4.659 ms**, median of nine alternating measured runs. Host timings vary with the machine and are not a CI pass criterion.

## Where the savings come from

- The scheduler skips holes in the runnable set and strides through adjacent active tasks. Running tasks still contribute to fair-share accounting; EDF, affinity, and slot-order ties retain their policies. Per-hart ASID hints are checked against the full address-space identity before reuse.
- Private read faults can map a dedicated read-only zero frame. For anonymous ranges, nearby zero translations can be installed in the same leaf table; a first write still allocates private storage. Shared mappings retain their original physical identity. The eight frames in the table above are page tables, not 16 MiB of zero-filled data. A resident mapping count includes installed zero translations.
- Canonical filenames use a collision-checked index. Enumeration and vault manifest order still follow inode slots. Large pipe transfers use available ring space without changing small-write atomicity. Bulk copies use aligned RV64 words even when input and output have different alignments, without fetching outside the caller's range.
- Storage combines adjacent blocks without enlarging its DMA pool. Host recovery streams the data and selects hardware CRC32C only when the CPU supports it. No checksum, allocation check, flush, or recovery pass is omitted.

The [workflow](../.github/workflows/verify.yml) builds the pinned reference, runs [the comparison](../tests/compare.py), and uploads `performance.json`. A new commit gets a new measurement rather than inheriting these numbers.
