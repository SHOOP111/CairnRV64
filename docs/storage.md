# Storage and native ABI 2.1

The native ABI adds eight syscalls after the 2.0 operations. Existing syscall numbers, the `CairnAbi` layout, and the on-disk **volume v2** format are unchanged. Use `cairn_abi()` to check `ABI_FILE_RANGES`, `ABI_MOVESET`, and `ABI_WATCH`; `ABI_DISK` alone does not mean a writable volume is mounted.

## Sparse files

| Shell | SDK | Behavior |
| --- | --- | --- |
| `writeat FILE OFFSET < INPUT` | `cairn_pwrite`, `cairn_pread` | Explicit byte offset on a regular file or memfd. Leaves the open description's shared seek position unchanged. For pwrite, the explicit offset wins even on an append descriptor. |
| `resize FILE BYTES` | `cairn_resize` | Grow without allocating pages, or truncate. Removed bytes read as zero on regrowth. Does not move a descriptor's offset. |
| `punch FILE OFFSET BYTES` | `cairn_punch` | Zero a range, clipped at EOF, without changing length. Fully covered data pages are freed; partial edges retain unaffected bytes. |
| `extents FILE` | `cairn_extent` | Walk contiguous data/hole runs. Returns 1 with `[start,end)`, 0 at or past EOF, or a negative errno. The first run starts at the exact byte requested. |
| `clone [-f] SOURCE DEST` | `cairn_clone` | Share the data pages of a mutable file, including across `/tmp` and `/vault`. The default requires a new name; `CLONE_REPLACE` atomically replaces it. |

Reads and writes can be short. Read and write permission checks apply to the descriptor, not the name. A hole reads as zeros; an allocated page containing zeros is still **data**. The kernel prepares private copies of both shared edge pages before punching a range, so an allocation failure does not publish a partially punched file.

A clone has its own page table for file contents, length, and name. Later writes, truncation, punching and unlink do not modify an older clone or an existing file mapping. Handles opened before replacement still refer to the old inode. Clones share **RAM**, not persistent quota: each named file must fit independently in the next bank. A failed clone, including a quota failure on replacement, leaves the destination unchanged.

`cp` uses the clone path for mutable files and streams other sources, including files in the immutable boot archive, through a temporary file before renaming. `clone` itself never silently copies an unsupported source.

## Atomic namespace updates

`swap A B` exchanges two names. `mvset [-f] FROM TO [FROM TO ...]` publishes a set of renames in one operation. All names are resolved in the **original** namespace. Sources and destinations must each be unique, all moves must belong to the same mutable namespace, and a destination outside the source set must not exist unless replacement is requested.

Cycles do not need a spare filename, inode or data page. An error in any pair publishes none of them. Other tasks never see an intermediate namespace; handles and mappings keep their original identity. Like a write, a successful moveset is visible immediately but not durable until `sync` succeeds.

```c
MovePair promote[] = {
    {"/vault/next", "/vault/live"},
    {"/vault/live", "/vault/previous"},
    {"/vault/previous", "/vault/next"}
};
i64 rc = cairn_moveset(promote, 3, 0);
if (!rc) rc = cairn_sync();
```

The SDK accepts 1 to 8 pairs. The shell's 16-argument limit allows up to 7 pairs on one command line. A flat canonical pathname identifies a file; common prefixes are not directory inodes.

## Watching changes

`fswatch /vault [COUNT]` streams changes after subscription. A count of zero or no count means continuous. To integrate with an event loop, use `cairn_watch(path, mask, flags)` and poll for `P_IN`. A successful read transfers exactly one `FsEvent`. `O_NONBLOCK` returns `-E_AGAIN` when empty. Forked, duplicated, or transferred references share the same cursor; separately opened watches are independent.

The filter matches the exact path or a slash-delimited descendant, on either side of a rename or clone. A watch on `/tmp/a` therefore does not match `/tmp/abc`. Use `/` for the whole namespace. Do not redirect continuous watch output into its own watched subtree.

| Event | `path`, `other` | `offset`, `length` |
| --- | --- | --- |
| `FS_CREATE`, `FS_REMOVE` | Name, empty | Zero, zero |
| `FS_WRITE`, `FS_PUNCH` | Name, empty | Affected byte range; a large write can yield several events |
| `FS_RESIZE` | Name, empty | Old length, new length |
| `FS_CLONE` | Destination, linked source if any | Zero, file length |
| `FS_RENAME` | Old and new names | Zero, file length; one event per changed name in a moveset |
| `FS_COMMIT` | `/vault`, empty | Generation, durable mutation counter; emitted after the final device flush |
| `FS_OVERFLOW` | Both empty | First missing sequence, count of discarded global records |

Up to 32 open watch descriptions share a bounded 64-record journal. Overflow is reported regardless of mask. Its count can include unrelated paths. After a gap, rescan current state rather than treating the remaining events as a complete history. Poll does not consume a matching event, and failed delivery does not acknowledge it.

## Recovery

Each bank contains a seal, a manifest of names and sparse page indices, then the allocated data pages. A commit invalidates the other bank, flushes, writes its payload and manifest, flushes, then seals and flushes again. In-flight commits pin pages so concurrent mutations belong to a later generation. Boot, commit, and scrub can combine up to four adjacent blocks in one virtio request using the existing 32 KiB DMA pool. Limited devices retain single-block segments. The public volume counters count blocks, not descriptor chains. Boot drains every accepted request before switching banks.

Every page still has its own checksum. If a grouped read reports a media I/O error, the driver rereads the window a page at a time to distinguish a transient error from an unreadable page. Failed writes and flushes are not retried. Online scrub still identifies the bad block and disables writes on failure.

The reader checks geometry, CRC32C, names, page ordering, and every referenced payload before accepting a generation. The kernel can fall back to an older complete bank. If it cannot determine whether a newer bank is usable because of a read or resource failure, it does not mount the fallback writable. CRC32C detects corruption, not deliberate forgery. Two alternating generations are not a substitute for separate backups.

Run the host utility on a **detached image or stable snapshot**:

```text
vaultctl inspect IMAGE
vaultctl verify IMAGE [GENERATION]
vaultctl ls IMAGE [GENERATION]
vaultctl diff IMAGE FROM_GENERATION TO_GENERATION
vaultctl extract IMAGE /vault/NAME NEW-OUTPUT [GENERATION]
```

`inspect` reports both banks independently. Without a generation, the other read commands select the highest valid seal; a bad manifest or payload in that bank is an error, not a silent rollback. Specify the older generation explicitly to recover from it. An ambiguous generation number is rejected. `ls` prints logical bytes, allocated pages, and the pathname. `diff` reports added, deleted and modified names by comparing sizes, page indices, and page checksums, not a cryptographic content identity.

`extract` creates one new output exclusively. Sparse runs are exported by seeking rather than materializing zero buffers; physical allocation of the result depends on the host filesystem. The source image is always opened read-only. Verification streams contiguous disk payloads in 64 KiB windows and checks each page separately. On supported x86-64 hosts it selects CRC32C instructions at runtime; other hosts use the portable implementation. Never attach the same writable image to multiple running guests.
