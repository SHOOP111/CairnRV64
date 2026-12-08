/*
 * CAIRN / RV64
 * A freestanding SMP supervisor and its native userland, in one source file.
 *
 * Machine contract: little-endian QEMU virt, RV64IMAC + Zicsr + Zifencei,
 * Sv39, OpenSBI with TIME, one to eight harts numbered 0..7, NS16550A,
 * and up to 1 GiB in the identity-mapped RAM bank containing the kernel.
 * HSM and IPI enable secondary harts. A supervisor PLIC context enables
 * interrupt-driven input; without one the boot hart polls the UART on a timer.
 * The FDT selects the RAM bank, reservations, harts, clock and devices.
 * The kernel itself uses the soft-float ABI. When all participating harts
 * advertise D, userspace also gets first-use F/D activation, dirty-only
 * saves and versioned register residency across dispatch and migration.
 *
 * Reproduction recipe (POSIX shell, GNU RISC-V toolchain, binutils 2.42+, from
 * this directory). Both linker scripts and the embedded ELF are derived
 * from THIS file. The kernel itself needs neither libc nor a host runtime.
 *
 *   mkdir -p build
 *   cc=riscv64-unknown-elf-gcc
 *   flags='-march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany -mno-relax -msmall-data-limit=0 -O2 -std=gnu11 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -fno-stack-protector -fno-pic -fno-pie -fno-unwind-tables -fno-asynchronous-unwind-tables -nostdlib -static -no-pie -Wl,--build-id=none'
 *   $cc -E -P -x c -DCAIRN_USER_LD cairn.c -o build/user.ld
 *   $cc -E -P -x c -DCAIRN_KERNEL_LD cairn.c -o build/kernel.ld
 *   $cc $flags -DCAIRN_USER -Wl,-T,build/user.ld,-s cairn.c -lgcc -o build/init.elf
 *   $cc $flags -Wl,-T,build/kernel.ld cairn.c -lgcc -o build/cairn.elf
 *   qemu-system-riscv64 -machine virt -m 256M -smp 4 -nographic -bios default -kernel build/cairn.elf
 *
 * Optional: add -initrd root.tar for an uncompressed POSIX ustar filesystem.
 * It can contain data or statically linked RV64 executables using the ABI
 * below. This is not the Linux syscall ABI. The archive is immutable;
 * /tmp is volatile. /vault is an optional transactional persistent volume.
 * To provision a NEW, dedicated image (the formatter refuses existing files):
 *
 *   cc -std=c11 -O2 -DCAIRN_MKVOL cairn.c -o build/mkvol
 *   build/mkvol build/work.cairn 64
 *
 * Add these options to the QEMU command to attach that image:
 *   -global virtio-mmio.force-legacy=false
 *   -drive if=none,id=work,format=raw,file=build/work.cairn
 *   -device virtio-blk-device,drive=work
 *
 * A successful sync publishes a whole /vault generation. An interrupted
 * sync leaves the previous generation available. The driver never formats
 * media, ignores foreign labels, and requires device FLUSH for writable
 * mounts. If a potentially newer bank cannot be read or loaded, a usable
 * fallback is read-only. RAM-only boot still works without a disk or archive.
 * Up to 128 named vault files, 2 MiB per file, and 8192 allocated data pages fit in
 * a generation, subject to the bank size. Holes cost no disk blocks.
 * ABI 2.1 adds positioned I/O, sparse ranges, copy-on-write file clones,
 * atomic rename sets and pollable filesystem watches. Volume v2 remains
 * unchanged. For offline recovery, compile this file with -DCAIRN_VAULTCTL;
 * it verifies, compares and exports generations without writing the image.
 *
 * Native SDK: define CAIRN_NATIVE and include this file in an RV64
 * translation unit. Define CAIRN_NATIVE_ENTRY in exactly one such unit;
 * it supplies the entry assembly and freestanding memory primitives.
 * Implement int cairn_main(int argc,char **argv), link with build/user.ld
 * using the same RV flags, and put the ELF in the optional ustar archive.
 * CAIRN_NATIVE alone brings in no kernel, shell, libc, or volume utility.
 *
 * Operator workflows:
 *   cp /bin/sh /vault/sh && sync && scrub
 *   profile 500 treehash /bin/sh 4
 *   rt 0 1000 10000 sample 100 20 > /tmp/hart.csv
 *   take builds /tmp/received &
 * Once ports lists the receiver, share builds /bin/sh sends it the file.
 *   clone /vault/live /tmp/work && echo revision | writeat /tmp/work 8192
 *   clone /tmp/work /vault/staged && swap /vault/staged /vault/live && sync
 *   fswatch /vault
 *
 * Kernel invariants:
 *   - One running hart per address space. Kernel stacks belong to harts,
 *     not tasks. Blocking records a wait condition, never a kernel stack.
 *   - The supervisor runs with interrupts masked except at the idle gate.
 *     A single fair ticket lock covers process, VM, VFS and queue mutation.
 *   - A hart switches to the permanent kernel root before giving up a task.
 *     User mappings are accessed through checked physical translations;
 *     SUM stays clear. No unlocked pointer into another task's VM survives.
 *   - User roots share supervisor mappings, never user page tables. A
 *     private writable leaf becomes read-only in BOTH roots before dispatch.
 *     Explicitly shared leaves keep their identity across fork.
 *   - ASID 0 is the permanent kernel root. A hart's other ASIDs name
 *     (space identity, page-table revision), not PIDs or physical roots.
 *     Recycling an ASID fences that ASID before sret. A fresh identity
 *     also fences instructions locally, as does publication of another
 *     executable page. Harts without ASID bits retain the full-flush path.
 */

#ifndef CAIRN_SOURCE_INCLUDED
#define CAIRN_SOURCE_INCLUDED
#if defined(CAIRN_KERNEL_LD)
OUTPUT_ARCH(riscv)
ENTRY(_start)
PHDRS { text PT_LOAD FLAGS(5); ro PT_LOAD FLAGS(4); rw PT_LOAD FLAGS(6); }
SECTIONS {
  . = 0x80200000;
  __image_begin = .;
  .text : { KEEP(*(.text.entry)) *(.text .text.*) } :text
  . = ALIGN(4096); __ro_begin = .;
  .rodata : { *(.rodata .rodata.* .srodata .srodata.*) KEEP(*(.initelf)) } :ro
  . = ALIGN(4096); __rw_begin = .;
  .data : { *(.data .data.* .sdata .sdata.* .got .got.*) } :rw
  PROVIDE(__global_pointer$ = __rw_begin + 0x800);
  . = ALIGN(16);
  .bss (NOLOAD) : { __bss_begin = .; *(.bss .bss.* .sbss .sbss.*) *(COMMON) __bss_end = .; } :rw
  . = ALIGN(4096);
  .stacks (NOLOAD) : { __stacks = .; . += 8 * 32768; __stacks_end = .; } :rw
  __image_end = ALIGN(4096);
  /DISCARD/ : { *(.eh_frame .eh_frame.* .comment .note.*) }
}
#elif defined(CAIRN_USER_LD)
OUTPUT_ARCH(riscv)
ENTRY(_user_start)
PHDRS { text PT_LOAD FLAGS(5); ro PT_LOAD FLAGS(4); rw PT_LOAD FLAGS(6); }
SECTIONS {
  . = 0x10000;
  .text : { KEEP(*(.text.entry)) *(.text .text.*) } :text
  . = ALIGN(4096);
  .rodata : { *(.rodata .rodata.* .srodata .srodata.*) } :ro
  . = ALIGN(4096);
  .data : { *(.data .data.* .sdata .sdata.* .got .got.*) } :rw
  PROVIDE(__global_pointer$ = ADDR(.data) + 0x800);
  .bss (NOLOAD) : { *(.bss .bss.* .sbss .sbss.*) *(COMMON) } :rw
  /DISCARD/ : { *(.eh_frame .eh_frame.* .comment .note.*) }
}
#else

#if defined(CAIRN_MKVOL) || defined(CAIRN_VAULTCTL)
#define CAIRN_HOST
#if defined(CAIRN_VAULTCTL) && !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t i32;
typedef uint64_t u64;
typedef int64_t i64;
typedef size_t usize;
#else
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef signed int i32;
typedef unsigned long u64;
typedef signed long i64;
typedef __SIZE_TYPE__ usize;
#endif
#define NIL ((void *)0)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define NORETURN __attribute__((noreturn))
#define PAGE 4096UL
#define OBJECT_BYTES (512UL*PAGE)
#define PATH_CAP 160
#define ARG_CAP 96
#define ARG_COUNT 16
#define TASK_COUNT 64
#define FD_COUNT 24
#define HART_COUNT 8
#define IO_CHUNK 512

/* Native ABI: ecall; a7 = operation, a0..a3 = arguments, a0 = result.
 * Negative results are -E_*. All times exported to userspace are in us,
 * except S_SLEEP's duration, which is in ms. File offsets are bytes. */
enum {
    S_READ, S_WRITE, S_OPEN, S_CLOSE, S_DUP2, S_PIPE, S_SEEK, S_UNLINK,
    S_FORK, S_EXEC, S_EXIT, S_WAIT, S_GETPID, S_SLEEP, S_YIELD, S_CLOCK,
    S_BRK, S_TASKS, S_MEM, S_DIRENT, S_TRACE, S_KILL, S_WEIGHT, S_PIN,
    S_FOREGROUND, S_RESET, S_ISATTY, S_TASKNAME, S_HARTS,
    S_MEMFD, S_MAP, S_UNMAP, S_PROTECT, S_MAPS, S_FUTEX, S_STATFD,
    S_RESERVE, S_CONTRACTS, S_VOLUME, S_SYNC, S_RENAME,
    S_EVENTFD, S_TIMERFD, S_POLL, S_FDCTL, S_PORT, S_SEND, S_RECV, S_PORTS,
    S_PROFCTL, S_PROFILE, S_MMU, S_SCRUB, S_SCRUBINFO, S_BANDWIDTH, S_ABI,
    S_PREAD, S_PWRITE, S_RESIZE, S_PUNCH, S_EXTENT, S_CLONE, S_WATCH, S_MOVESET, S_COUNT
};
enum {
    E_PERM=1, E_NOENT=2, E_SRCH=3, E_IO=5, E_2BIG=7, E_NOEXEC=8,
    E_BADF=9, E_CHILD=10, E_AGAIN=11, E_NOMEM=12, E_FAULT=14, E_BUSY=16,
    E_INVAL=22, E_NFILE=23, E_MFILE=24, E_FBIG=27, E_NOSPC=28,
    E_SPIPE=29, E_ROFS=30, E_PIPE=32, E_NAMELONG=36, E_NOSYS=38,
    E_EXIST=17, E_NODEV=19, E_XDEV=18, E_NOTSUP=95, E_TIMEDOUT=110
};
enum { O_READ=1, O_WRITE=2, O_CREATE=4, O_TRUNC=8, O_APPEND=16, O_CLOEXEC=32, O_NONBLOCK=64, O_EXCL=128 };
enum { T_UNUSED, T_READY, T_RUNNING, T_WAITING, T_SLEEPING, T_ZOMBIE };
enum { EV_BOOT, EV_ONLINE, EV_FORK, EV_EXEC, EV_EXIT, EV_SWITCH, EV_COW,
       EV_PAGE, EV_FAULT, EV_SIGNAL, EV_DROP, EV_FP, EV_MAP, EV_UNMAP, EV_FUTEX,
       EV_RESERVE, EV_THROTTLE, EV_SNAP, EV_COMMIT, EV_DISKERR, EV_SCRUB };
enum { M_READ=1, M_WRITE=2, M_SHARED=4 };
enum { MAP_EXEC=8,MAP_IMAGE=16,MAP_HEAP=32,MAP_STACK=64 }; /* inspection flags */
enum { FX_WAIT, FX_WAKE };
enum { P_IN=1, P_OUT=2, P_HUP=4, P_ERR=8, P_INVALID=16 };
enum { K_REG=1,K_TERM,K_DISCARD,K_PIPE,K_MEMORY,K_COUNTER,K_TIMER,K_PORT,K_WATCH };
enum { VOL_ABSENT,VOL_FOREIGN,VOL_DAMAGED,VOL_READONLY,VOL_WRITABLE,VOL_FAILED };
enum { TX_IDLE,TX_ERASE,TX_BARRIER0,TX_DATA,TX_INDEX,TX_BARRIER1,TX_SEAL,TX_BARRIER2 };
#define VMA_CAP 32
#define POLL_CAP 16
#define FOREVER_US ((u64)-1)
typedef struct { i32 fd; u16 events,revents; } PollItem;
typedef struct { u64 address,length,offset,flags; i64 fd; } MapRequest;
typedef struct { u64 bytes,kind,flags; } FileStat;
enum { EXT_HOLE, EXT_DATA };
enum { CLONE_REPLACE=1 };
#define MOVE_CAP 8
enum { MOVE_REPLACE=1 };
typedef struct { const char *from,*to; } MovePair;
typedef struct { u64 start,end,kind; } FileExtent;
enum { FS_CREATE=1,FS_WRITE=2,FS_RESIZE=4,FS_PUNCH=8,FS_CLONE=16,FS_RENAME=32,
       FS_REMOVE=64,FS_COMMIT=128,FS_ALL=255,FS_OVERFLOW=256 };
typedef struct { u64 seq,kind,offset,length; char path[PATH_CAP],other[PATH_CAP]; } FsEvent;
typedef struct { u64 start,end,offset,flags,object,resident; } MapInfo;
enum { PORT_BIND,PORT_CONNECT };
#define PORT_NAME 48
#define PORT_RIGHTS 4
#define PORT_BYTES 192
typedef struct { u32 len,nfds; i32 sender,fd[PORT_RIGHTS]; u8 data[PORT_BYTES]; } Message;
typedef struct { char name[PORT_NAME]; u32 depth,capacity,writers; u64 sent,received; } PortInfo;
typedef struct { u64 pc,hits,error; } HotSpot;
typedef struct { u64 hart,slots,hits,installs,selective,full,ifences; } TranslationInfo;
typedef struct { u64 hart,window_us,capacity_us,left_us,admitted_ppm,charged_us,exhaustions; } BudgetInfo;
typedef struct { u64 interval_us,samples,lost,entries; HotSpot top[32]; } ProfileInfo;
typedef struct { u64 pid,hart,budget_us,period_us,left_us,deadline_us,throttles,ppm; } ContractInfo;
typedef struct {
    u64 state,phase,generation,changes,durable,capacity,bank_blocks,files,pages,
        completed,total,reads,writes,flushes,recovered,error;
} VolumeInfo;
typedef struct { u64 phase,generation,verified,total,last_good,bad_block,error; } ScrubInfo;
typedef struct { u32 size,major,minor,syscalls; u64 page_size,online,fd_limit,region_limit,features; } CairnAbi;
enum { ABI_VM=1,ABI_PORTS=2,ABI_EDF=4,ABI_PROFILE=8,ABI_DISK=16,ABI_FD_REGS=32,
       ABI_FILE_RANGES=64,ABI_WATCH=128,ABI_MOVESET=256 };
typedef struct {
    i32 pid, parent, group;
    u32 state, weight, last_hart;
    u64 affinity, cpu_us;
    char name[32];
} TaskInfo;
typedef struct {
    u64 managed, free, reserved, online, retired_us, switches, cows, demand,
        tty_lost, uptime_us;
} MemInfo;
typedef struct { u64 size; u32 writable; char path[PATH_CAP]; } DirInfo;
typedef struct { u64 seq, us, value; i32 pid; u16 hart, event; } Event;
typedef struct {
    u64 hart,pid,dispatches,migrations,timers,ipis,external,user_us,idle_us,
        fp_loads,fp_saves,fp_enabled;
} HartInfo;

#ifndef CAIRN_HOST
_Static_assert(sizeof(usize)==8 && sizeof(void *)==8 && sizeof(u64)==8,"RV64 LP64 ABI required");
_Static_assert(sizeof(PollItem)==8 && sizeof(MapRequest)==40 && sizeof(Message)==220,"native IPC/VM layout");
_Static_assert(sizeof(Event)==32 && sizeof(CairnAbi)==56,"native inspection layout");
_Static_assert(sizeof(FileExtent)==24 && sizeof(FsEvent)==352 && sizeof(MovePair)==16,"native storage layout");
#endif

/* Native program interface, in register order. Pointers below are user VAs.
 * read/write(fd,buf,len) -> byte count; zero from read means EOF. Short
 *   transfers are normal. Pipe writes of at most 512 bytes are indivisible.
 * open(path,flags), dup2(old,new) -> fd; close(fd), pipe(int pair[2]) -> 0.
 * seek(fd,absolute_offset) -> new offset; unlink(path) -> 0.
 * fork(group) -> child pid, or 0 in child: group 0 inherits, -1 creates a
 *   new group, a positive value joins a group of an existing child.
 * exec(path,argv) -> only on error. argv is NULL-terminated (1..16 args).
 * exit(code) does not return. wait(pid_or_minus_one,int *status,flags)
 *   returns a PID, or 0 if bit 0 (nohang) and a matching child is alive.
 *   Bit 1 observes a zombie without reaping it, for post-exit profiling.
 * brk(0) queries the break; brk(new_end) changes it and returns new_end.
 * getpid(), yield(), sleep(ms), clock() -> monotonic microseconds for clock.
 * tasks(TaskInfo*,capacity), harts(HartInfo*,capacity), trace(Event*,cap,after)
 *   return records copied. Trace cursor 0 means tail; otherwise records
 *   follow the supplied sequence. A sequence gap reports a ring overrun.
 *   mem(MemInfo*) returns 0. dirent(cursor,DirInfo*)
 *   starts at cursor 0 and returns the next cursor, or 0 at exhaustion.
 * weight(pid,64..8192), pin(pid,online_mask), kill(pid), taskname(name).
 * foreground(group) and reset(0=halt,1=reboot) are reserved for PID 1.
 * isatty(fd) returns 1 or 0. O_CLOEXEC belongs to the descriptor, not
 *   to its shared open-file description. All failures return -E_*.
 *
 * VM: map(MapRequest*) returns a user VA or a negative errno; address 0
 *   selects a gap, a nonzero address must be free. Byte offsets are page
 *   aligned. fd -1 gives zero-filled private or shared memory. A memfd is
 *   mapped shared. A regular file is mapped privately as a stable snapshot
 *   (max 2 MiB per window). Protect and unmap can split a region but cannot
 *   cross holes or modify ELF text. Anonymous mappings are never executable.
 *   maps(pid_or_0,MapInfo*,cap) reports ELF, heap, mappings, and bounded stack.
 * IPC: futex(va,WAIT,expected,timeout_us) compares and parks on a shared
 *   aligned u32; WAKE takes a max count. FOREVER_US disables the timer.
 *   poll(PollItem*,count,timeout_us) is level-triggered. Eventfd transfers
 *   u64 counters; timerfd(delay_us,period_us,flags) reads expiration counts.
 *   port(name,BIND_or_CONNECT,flags), send(fd,Message*), recv(fd,Message*).
 *   Received descriptors default to CLOEXEC and share original offsets.
 * CPU: reserve(pid_or_0,hart,budget_us,period_us); zeros release a contract.
 *   Budgets are not inherited by fork. A reserved yield gives up the rest
 *   of this period. A partition admits at most 750000 ppm and has its own
 *   75% wall-time server. Long kernel entries preclude hard deadlines.
 *   profctl(pid_or_0,interval_us) controls per-task sampling, profile(pid,
 *   ProfileInfo*) reads 64-byte PC buckets. Histograms reset on exec.
 * Storage: rename(from,to) is atomic inside one mutable namespace. sync()
 *   parks until all preceding changes have crossed a device flush barrier.
 *   Concurrent writers may produce a later dirty generation. scrub() reads
 *   the committed bank from the device, not from RAM. scrubinfo() reports
 *   progress. A failed integrity check disables further volume writes.
 *   reset(mode,1) explicitly abandons dirty state. abi(out,capacity) returns
 *   the supported record size; a zero-capacity query requires no pointer.
 */

#if defined(CAIRN_NATIVE) || defined(CAIRN_USER)
static inline i64 cairn_call4(u64 nr,u64 x,u64 y,u64 z,u64 w) {
    register u64 a0 __asm__("a0")=x,a1 __asm__("a1")=y,a2 __asm__("a2")=z;
    register u64 a3 __asm__("a3")=w,a7 __asm__("a7")=nr;
    __asm__ volatile("ecall":"+r"(a0):"r"(a1),"r"(a2),"r"(a3),"r"(a7):"memory");
    return (i64)a0;
}
#define CAIRN_START(fn) __asm__(".pushsection .text.entry,\"ax\",@progbits\n.balign 4\n" \
    ".globl _user_start\n_user_start:\n.option push\n.option norelax\nla gp,__global_pointer$\n.option pop\n" \
    "call " #fn "\nli a7,10\necall\n1: j 1b\n.popsection\n")
_Static_assert(S_EXIT==10,"entry ABI");
#endif
#if !defined(CAIRN_HOST) && (!defined(CAIRN_NATIVE) || defined(CAIRN_NATIVE_ENTRY))
typedef usize MemWord __attribute__((__may_alias__));
#define WORD_MASK (sizeof(MemWord)-1)
void *memset(void *dst, int c, usize n) {
    u8 *d=dst;
    if(n>=sizeof(MemWord)) {
        while((usize)d&WORD_MASK) { *d++=(u8)c; --n; }
        MemWord fill=((MemWord)-1/255)*(u8)c;
        while(n>=8*sizeof(fill)) {
            MemWord *w=(MemWord *)d;
            w[0]=fill; w[1]=fill; w[2]=fill; w[3]=fill;
            w[4]=fill; w[5]=fill; w[6]=fill; w[7]=fill;
            d+=8*sizeof(fill); n-=8*sizeof(fill);
        }
        while(n>=sizeof(fill)) { *(MemWord *)d=fill; d+=sizeof(fill); n-=sizeof(fill); }
    }
    while(n--) *d++=(u8)c;
    return dst;
}
static void copy_forward(u8 *d,const u8 *s,usize n) {
    if(n>=sizeof(MemWord) && !(((usize)d^(usize)s)&WORD_MASK)) {
        while((usize)d&WORD_MASK) { *d++=*s++; --n; }
        while(n>=8*sizeof(MemWord)) {
            MemWord *w=(MemWord *)d; const MemWord *v=(const MemWord *)s;
            w[0]=v[0]; w[1]=v[1]; w[2]=v[2]; w[3]=v[3];
            w[4]=v[4]; w[5]=v[5]; w[6]=v[6]; w[7]=v[7];
            d+=8*sizeof(*w); s+=8*sizeof(*w); n-=8*sizeof(*w);
        }
        while(n>=sizeof(MemWord)) {
            *(MemWord *)d=*(const MemWord *)s;
            d+=sizeof(MemWord); s+=sizeof(MemWord); n-=sizeof(MemWord);
        }
    } else if(n>=64) {
        /* RV64 does not require fast or even supported unaligned LD/SD.
         * Peel into the source range before aligning down. Keep one word
         * of lookahead inside the range, even next to an unmapped page. */
        while((usize)d&WORD_MASK) { *d++=*s++; --n; }
        for(usize i=0;i<sizeof(MemWord);++i) *d++=*s++;
        n-=sizeof(MemWord);
        usize skew=(usize)s&WORD_MASK,shift=8*skew;
        const MemWord *r=(const MemWord *)((usize)s-skew);
        MemWord low=*r++;
        while(n>=2*sizeof(MemWord)) {
            MemWord high=*r++;
            *(MemWord *)d=(low>>shift)|(high<<(8*sizeof(MemWord)-shift));
            low=high; d+=sizeof(MemWord); s+=sizeof(MemWord); n-=sizeof(MemWord);
        }
    }
    while(n--) *d++=*s++;
}
void *memcpy(void *dst, const void *src, usize n) {
    copy_forward(dst,src,n); return dst;
}
void *memmove(void *dst,const void *src,usize n) {
    u8 *d=dst; const u8 *s=src;
    if(!n || d==s) return dst;
    if((usize)d<(usize)s || (usize)d-(usize)s>=n) copy_forward(d,s,n);
    else {
        d+=n; s+=n;
        if(n>=sizeof(MemWord) && !(((usize)d^(usize)s)&WORD_MASK)) {
            while((usize)d&WORD_MASK) { *--d=*--s; --n; }
            while(n>=sizeof(MemWord)) {
                d-=sizeof(MemWord); s-=sizeof(MemWord); n-=sizeof(MemWord);
                *(MemWord *)d=*(const MemWord *)s;
            }
        }
        while(n--) *--d=*--s;
    }
    return dst;
}
#undef WORD_MASK
int memcmp(const void *left,const void *right,usize n) {
    const u8 *a=left,*b=right;
    for(usize i=0;i<n;++i) if(a[i]!=b[i]) return (int)a[i]-(int)b[i];
    return 0;
}
#endif
#ifdef CAIRN_NATIVE
extern void *memcpy(void *,const void *,usize),*memmove(void *,const void *,usize),*memset(void *,int,usize);
extern int memcmp(const void *,const void *,usize);
#ifdef CAIRN_NATIVE_ENTRY
extern int cairn_main(int,char **);
CAIRN_START(cairn_main);
#endif
static inline i64 cairn_open(const char *path,u32 flags) { return cairn_call4(S_OPEN,(u64)path,flags,0,0); }
static inline i64 cairn_close(i32 fd) { return cairn_call4(S_CLOSE,fd,0,0,0); }
static inline i64 cairn_read(i32 fd,void *p,usize n) { return cairn_call4(S_READ,fd,(u64)p,n,0); }
static inline i64 cairn_write(i32 fd,const void *p,usize n) { return cairn_call4(S_WRITE,fd,(u64)p,n,0); }
/* Positioned I/O never changes the shared cursor. pwrite uses its explicit
 * offset even on O_APPEND. Short transfers, including at a page boundary,
 * are normal. Extents start at the requested byte and exclude their end. */
static inline i64 cairn_pread(i32 fd,void *p,usize n,u64 off) { return cairn_call4(S_PREAD,fd,(u64)p,n,off); }
static inline i64 cairn_pwrite(i32 fd,const void *p,usize n,u64 off) { return cairn_call4(S_PWRITE,fd,(u64)p,n,off); }
static inline i64 cairn_seek(i32 fd,u64 off) { return cairn_call4(S_SEEK,fd,off,0,0); }
static inline i64 cairn_stat(i32 fd,FileStat *s) { return cairn_call4(S_STATFD,fd,(u64)s,0,0); }
static inline i64 cairn_resize(i32 fd,u64 bytes) { return cairn_call4(S_RESIZE,fd,bytes,0,0); }
static inline i64 cairn_punch(i32 fd,u64 off,u64 bytes) { return cairn_call4(S_PUNCH,fd,off,bytes,0); }
static inline i64 cairn_extent(i32 fd,u64 off,FileExtent *x) { return cairn_call4(S_EXTENT,fd,off,(u64)x,0); }
static inline i64 cairn_clone(i32 fd,const char *to,u32 flags) { return cairn_call4(S_CLONE,fd,(u64)to,flags,0); }
static inline i64 cairn_watch(const char *path,u32 mask,u32 flags) { return cairn_call4(S_WATCH,(u64)path,mask,flags,0); }
static inline i64 cairn_rename(const char *a,const char *b) { return cairn_call4(S_RENAME,(u64)a,(u64)b,0,0); }
static inline i64 cairn_moveset(const MovePair *moves,usize n,u32 flags) { return cairn_call4(S_MOVESET,(u64)moves,n,flags,0); }
static inline i64 cairn_unlink(const char *p) { return cairn_call4(S_UNLINK,(u64)p,0,0,0); }
static inline i64 cairn_volume(VolumeInfo *v) { return cairn_call4(S_VOLUME,(u64)v,0,0,0); }
static inline i64 cairn_fork(i64 group) { return cairn_call4(S_FORK,(u64)group,0,0,0); }
static inline i64 cairn_exec(const char *p,char *const argv[]) { return cairn_call4(S_EXEC,(u64)p,(u64)argv,0,0); }
static inline i64 cairn_wait(i64 pid,i32 *status,u32 flags) { return cairn_call4(S_WAIT,pid,(u64)status,flags,0); }
static inline i64 cairn_memfd(usize n,u32 flags) { return cairn_call4(S_MEMFD,n,flags,0,0); }
static inline i64 cairn_map(const MapRequest *m) { return cairn_call4(S_MAP,(u64)m,0,0,0); }
static inline i64 cairn_unmap(void *p,usize n) { return cairn_call4(S_UNMAP,(u64)p,n,0,0); }
static inline i64 cairn_protect(void *p,usize n,u32 flags) { return cairn_call4(S_PROTECT,(u64)p,n,flags,0); }
static inline i64 cairn_futex(u32 *p,u32 op,u32 value,u64 timeout) { return cairn_call4(S_FUTEX,(u64)p,op,value,timeout); }
static inline i64 cairn_poll(PollItem *p,usize n,u64 us) { return cairn_call4(S_POLL,(u64)p,n,us,0); }
static inline i64 cairn_eventfd(u64 n,u32 flags) { return cairn_call4(S_EVENTFD,n,flags,0,0); }
static inline i64 cairn_timerfd(u64 delay,u64 period,u32 flags) { return cairn_call4(S_TIMERFD,delay,period,flags,0); }
static inline i64 cairn_port(const char *name,u32 op,u32 flags) { return cairn_call4(S_PORT,(u64)name,op,flags,0); }
static inline i64 cairn_send(i32 fd,const Message *m) { return cairn_call4(S_SEND,fd,(u64)m,0,0); }
static inline i64 cairn_recv(i32 fd,Message *m) { return cairn_call4(S_RECV,fd,(u64)m,0,0); }
static inline i64 cairn_reserve(u32 hart,u64 budget,u64 period) { return cairn_call4(S_RESERVE,0,hart,budget,period); }
static inline i64 cairn_sync(void) { return cairn_call4(S_SYNC,0,0,0,0); }
static inline i64 cairn_abi(CairnAbi *a) { return cairn_call4(S_ABI,(u64)a,sizeof(*a),0,0); }
static inline NORETURN void cairn_exit(i32 code) { cairn_call4(S_EXIT,code,0,0,0); __builtin_unreachable(); }

/* Place this zero-initialized word in a shared mapping. Not owner-death
 * robust: a service needing crash recovery must add an application lease. */
typedef struct { u32 word; } CairnMutex;
static inline i64 cairn_mutex_lock(CairnMutex *m) {
    u32 zero=0;
    if(__atomic_compare_exchange_n(&m->word,&zero,1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) return 0;
    while(__atomic_exchange_n(&m->word,2,__ATOMIC_ACQUIRE)) {
        i64 r=cairn_futex(&m->word,FX_WAIT,2,FOREVER_US);
        if(r<0 && r!=-E_AGAIN) return r;
    }
    return 0;
}
static inline void cairn_mutex_unlock(CairnMutex *m) {
    if(__atomic_exchange_n(&m->word,0,__ATOMIC_RELEASE)==2) (void)cairn_futex(&m->word,FX_WAKE,1,0);
}
#else /* implementation, not an SDK include */
#ifndef CAIRN_MKVOL
#ifndef CAIRN_VAULTCTL
static usize slen(const char *s) { usize n=0; while (s[n]) ++n; return n; }
#endif
static inline usize nlen(const char *s,usize n) { usize i=0; while(i<n && s[i]) ++i; return i; }
static int same(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; } return *a == *b;
}
static int prefix(const char *s, const char *p) {
    while (*p) if (*s++ != *p++) return 0;
    return 1;
}
#if !defined(CAIRN_USER)
static u32 path_hash(const char *s) {
    u32 h=2166136261U;
    while(*s) h=(h^(u8)*s++)*16777619U;
    return h;
}
#endif
#ifndef CAIRN_VAULTCTL
static void strput(char *d, usize cap, const char *s) {
    if (!cap) return;
    while (--cap && *s) *d++ = *s++;
    *d = 0;
}
#endif
static u64 smaller(u64 a, u64 b) { return a<b?a:b; }
static inline u64 larger(u64 a, u64 b) { return a>b?a:b; }

static int canonical(const char *s,char out[PATH_CAP]) {
    usize n=0;
    while(*s) {
        while(*s=='/') ++s;
        if(!*s) break;
        const char *a=s;
        while(*s && *s!='/') { if((u8)*s<32 || *s==127) return -E_INVAL; ++s; }
        usize k=(usize)(s-a);
        if(k==1 && a[0]=='.') continue;
        if(k==2 && a[0]=='.' && a[1]=='.') return -E_INVAL;
        if(k>=PATH_CAP-1-n) return -E_NAMELONG;
        out[n++]='/'; memcpy(out+n,a,k); n+=k;
    }
    if(!n) return -E_INVAL;
    out[n]=0; return 0;
}
#endif

/* Cairn volume v2. All wire integers are little-endian, no host structs
 * are written. Block 0 is immutable. Two equal banks each contain a seal,
 * a compact manifest, then only the non-hole pages of each named file.
 * CRC32C detects damage, not hostile forgery. Device flush ordering, not
 * CRC alone, is what makes the previous bank survive an interrupted sync. */
#ifndef CAIRN_USER
#define VOL_FILES 128U
#define VOL_PAGES 8192U
#define NAME_REC (PATH_CAP+16U)
#define PAGE_REC 8U
#define INDEX_MAX (VOL_FILES*NAME_REC+VOL_PAGES*PAGE_REC)
#define INDEX_ROOM ((INDEX_MAX+4095U)&~4095U)
typedef struct { u64 gen; u32 nf,np,crc; } Seal;
static u32 get32(const u8 *p) {
    return (u32)p[0]|(u32)p[1]<<8|(u32)p[2]<<16|(u32)p[3]<<24;
}
#ifndef CAIRN_MKVOL
static u64 get64(const u8 *p) { return (u64)get32(p)|((u64)get32(p+4)<<32); }
#endif
#ifndef CAIRN_VAULTCTL
static void put32(u8 *p,u32 v) { for(unsigned i=0;i<4;++i) p[i]=(u8)(v>>(8*i)); }
static void put64(u8 *p,u64 v) { put32(p,(u32)v); put32(p+4,(u32)(v>>32)); }
#endif
#if defined(CAIRN_HOST) && !defined(CAIRN_PORTABLE_CRC) && (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(_M_X64))
#define CAIRN_X86_CRC
#include <nmmintrin.h>
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <cpuid.h>
#endif
static int crc_hw;
__attribute__((target("sse4.2"))) static u32 crc32c_x86(const u8 *p,usize n) {
    u64 v=0xffffffffU;
    while(n>=8) { u64 word; memcpy(&word,p,8); v=_mm_crc32_u64(v,word); p+=8; n-=8; }
    while(n--) v=_mm_crc32_u8((u32)v,*p++);
    return ~(u32)v;
}
#endif
static u32 crc_table[8][256];
static void crc_init(void) {
#ifdef CAIRN_X86_CRC
#ifdef _MSC_VER
    int cpu[4]; __cpuid(cpu,1); crc_hw=!!(cpu[2]&(1U<<20));
#else
    unsigned a,b,c,d; crc_hw=__get_cpuid(1,&a,&b,&c,&d) && (c&bit_SSE4_2);
#endif
    if(crc_hw) return;
#endif
    for(u32 i=0;i<256;++i) {
        u32 x=i;
        for(u32 j=0;j<8;++j) x=(x>>1)^(0x82f63b78U & (0U-(x&1)));
        crc_table[0][i]=x;
    }
    for(u32 k=1;k<COUNT(crc_table);++k) for(u32 i=0;i<256;++i) {
        u32 x=crc_table[k-1][i]; crc_table[k][i]=crc_table[0][x&255]^(x>>8);
    }
}
static u32 crc32c(const void *buf,usize n) {
    const u8 *p=buf; u32 v=~0U;
#ifdef CAIRN_X86_CRC
    if(crc_hw) return crc32c_x86(p,n);
#endif
#ifndef CAIRN_HOST
    while(n && ((usize)p&7)) { v=crc_table[0][(v^*p++)&255]^(v>>8); --n; }
#endif
    while(n>=8) {
#ifdef CAIRN_HOST
        u32 a=get32(p)^v,b=get32(p+4);
#else
        u64 word=*(const MemWord *)p; u32 a=(u32)word^v,b=(u32)(word>>32);
#endif
        v=crc_table[7][a&255]^crc_table[6][(a>>8)&255]^crc_table[5][(a>>16)&255]^crc_table[4][a>>24]^
          crc_table[3][b&255]^crc_table[2][(b>>8)&255]^crc_table[1][(b>>16)&255]^crc_table[0][b>>24];
        p+=8; n-=8;
    }
    while(n--) v=crc_table[0][(v^*p++)&255]^(v>>8);
    return ~v;
}
#ifndef CAIRN_MKVOL
static int wire_ok(const u8 *s,const char *magic) {
    return !memcmp(s,magic,8) && get32(s+8)==2 && get32(s+(PAGE-4))==crc32c(s,PAGE-4);
}
static u32 index_bytes(u32 nf,u32 np) { return nf*NAME_REC+np*PAGE_REC; }
static u64 index_blocks(u32 nf,u32 np) { return (index_bytes(nf,np)+PAGE-1)/PAGE; }
static int bank_fits(u64 bank,u32 nf,u32 np) {
    return nf<=VOL_FILES && np<=VOL_PAGES && 1+index_blocks(nf,np)+np<=bank;
}
static int volume_label(const u8 *s,u64 capacity,u64 *blocks,u64 *bank) {
    if(!wire_ok(s,"CRNVOL02") || get32(s+12)!=PAGE) return 0;
    *blocks=get64(s+16); *bank=get64(s+24);
    return *blocks>=3 && *blocks<=capacity && *bank==(*blocks-1)/2;
}
static Seal decode_seal(const u8 *s,u64 bank) {
    Seal bad={0}; if(!wire_ok(s,"CRNSEAL2")) return bad;
    Seal v={get64(s+16),get32(s+24),get32(s+28),get32(s+32)};
    return v.gen && bank_fits(bank,v.nf,v.np)?v:bad;
}
/* Same structural validation for offline recovery, boot, and live scrub.
 * Only a geometry-checked seal may supply counts to this decoder. */
static int valid_manifest(const u8 *manifest,Seal s) {
    if(crc32c(manifest,index_bytes(s.nf,s.np))!=s.crc) return 0;
    u8 seen[256]={0}; u32 cursor=0; const u8 *pages=manifest+s.nf*NAME_REC;
    _Static_assert(VOL_FILES<COUNT(seen) && VOL_FILES<=255,"bounded manifest name index");
    for(u32 i=0;i<s.nf;++i) {
        const u8 *f=manifest+i*NAME_REC; char path[PATH_CAP];
        u64 len=get64(f+PATH_CAP); u32 nr=get32(f+PATH_CAP+12);
        if(nlen((const char *)f,PATH_CAP)==PATH_CAP || canonical((const char *)f,path)<0 ||
           !same(path,(const char *)f) || !prefix(path,"/vault/") || len>OBJECT_BYTES ||
           get32(f+PATH_CAP+8)!=cursor || nr>s.np-cursor || nr>(len+PAGE-1)/PAGE) return 0;
        u32 slot=path_hash(path)%COUNT(seen);
        while(seen[slot]) {
            if(same(path,(const char *)manifest+(seen[slot]-1)*NAME_REC)) return 0;
            slot=(slot+1)%COUNT(seen);
        }
        seen[slot]=(u8)(i+1);
        u32 previous=0;
        for(u32 j=0;j<nr;++j,++cursor) {
            u32 index=get32(pages+cursor*PAGE_REC);
            if(index>=(len+PAGE-1)/PAGE || (j && index<=previous)) return 0;
            previous=index;
        }
    }
    return cursor==s.np;
}
#endif
#ifndef CAIRN_VAULTCTL
static void finish_sector(u8 *s) { put32(s+(PAGE-4),crc32c(s,PAGE-4)); }
static void make_seal(u8 *s,Seal v) {
    memset(s,0,PAGE); memcpy(s,"CRNSEAL2",8); put32(s+8,2); put64(s+16,v.gen);
    put32(s+24,v.nf); put32(s+28,v.np); put32(s+32,v.crc); finish_sector(s);
}
#endif
#endif

#if defined(CAIRN_MKVOL)
int main(int argc,char **argv) {
    char *end=0;
    if(argc!=3) { fputs("usage: mkvol NEW-IMAGE SIZE-MiB (8..1024)\n",stderr); return 2; }
    for(const char *p=argv[2];*p;++p) if(*p<'0' || *p>'9') {
        fputs("invalid capacity\n",stderr); return 2;
    }
    unsigned long mib=strtoul(argv[2],&end,10);
    if(!*argv[2] || *end || mib<8 || mib>1024) { fputs("invalid capacity\n",stderr); return 2; }
    FILE *f=fopen(argv[1],"wbx");
    if(!f) { perror("cannot exclusively create image"); return 1; }
    u64 blocks=(u64)mib*256; u8 s[4096]; crc_init();
    memset(s,0,sizeof(s)); memcpy(s,"CRNVOL02",8); put32(s+8,2); put32(s+12,PAGE);
    put64(s+16,blocks); put64(s+24,(blocks-1)/2); finish_sector(s);
    int ok=fwrite(s,1,sizeof(s),f)==sizeof(s);
    make_seal(s,(Seal){.gen=1}); /* CRC32C of the empty manifest is zero. */
    ok=ok && fwrite(s,1,sizeof(s),f)==sizeof(s) &&
       fseek(f,(long)(blocks*PAGE-1),SEEK_SET)==0 && fputc(0,f)!=EOF;
    if(fclose(f)!=0) ok=0;
    if(!ok) { fputs("incomplete new image; do not attach it\n",stderr); return 1; }
    printf("created %lu MiB, two banks, generation 1\n",mib); return 0;
}
#elif defined(CAIRN_VAULTCTL)
/* Offline reader for detached images. The image is never opened writable.
 * A valid seal is not proof of a valid bank: check the manifest and every
 * referenced page before listing, comparing or exporting a generation. */
#ifdef _WIN32
#define host_seek _fseeki64
#define host_tell _ftelli64
#else
#define host_seek fseeko
#define host_tell ftello
#endif
typedef struct {
    Seal seal;
    u64 start,data,bad;
    const char *problem;
    u8 index[INDEX_ROOM];
} HostBank;
static HostBank banks[2];
static int host_at(FILE *in,u64 block) {
    return block<=(u64)INT64_MAX/PAGE && !host_seek(in,(i64)(block*PAGE),SEEK_SET);
}
static int host_read(FILE *in,u64 block,u8 *buf) {
    return host_at(in,block) && fread(buf,1,PAGE,in)==PAGE;
}
static void bank_open(FILE *in,HostBank *b,u64 start,u64 capacity) {
    u8 page[PAGE]; b->bad=b->start=start;
    if(!host_read(in,start,page)) { b->problem="seal read failed"; return; }
    b->seal=decode_seal(page,capacity);
    if(!b->seal.gen) {
        u32 i=0; while(i<PAGE && !page[i]) ++i;
        b->problem=i==PAGE?"unsealed":"invalid seal"; return;
    }
    u64 n=index_blocks(b->seal.nf,b->seal.np); b->data=start+1+n;
    for(u64 j=0;j<n;++j) if(!host_read(in,start+1+j,b->index+j*PAGE)) {
        b->problem="manifest read failed"; b->bad=start+1+j; return;
    }
    if(!valid_manifest(b->index,b->seal)) { b->problem="invalid manifest"; b->bad=start+1; }
}
static const u8 *file_rec(const HostBank *b,u32 i) { return b->index+i*NAME_REC; }
static const u8 *page_rec(const HostBank *b,u32 i) { return b->index+b->seal.nf*NAME_REC+i*PAGE_REC; }
static const u8 *find_rec(const HostBank *b,const char *path) {
    for(u32 i=0;i<b->seal.nf;++i)
        if(same((const char *)file_rec(b,i),path)) return file_rec(b,i);
    return NIL;
}
/* Wire payloads are contiguous even for sparse files. Seek once and
 * stream; retain per-page validation and precise failure locations. */
static int scan_payload(FILE *in,HostBank *b,u32 first,u32 n,FILE *out,u64 len) {
    static u8 window[16*PAGE]; u64 written=0; u32 i=first,end=first+n;
    if(n && !host_at(in,b->data+i)) goto unreadable;
    while(i<end) {
        usize want=(usize)smaller(end-i,sizeof(window)/PAGE),got=fread(window,PAGE,want,in);
        for(usize j=0;j<got;++j,++i) {
            const u8 *rec=page_rec(b,i),*page=window+j*PAGE;
            if(crc32c(page,PAGE)!=get32(rec+4)) {
                b->problem="payload checksum mismatch"; b->bad=b->data+i; return 0;
            }
            if(out) {
                u64 off=(u64)get32(rec)*PAGE,k=smaller(PAGE,len-off);
                if((written!=off && host_seek(out,(i64)off,SEEK_SET)) || fwrite(page,1,(usize)k,out)!=k) return 0;
                written=off+k;
            }
        }
        if(got<want) goto unreadable;
    }
    if(out && written<len) return !host_seek(out,(i64)(len-1),SEEK_SET) && fputc(0,out)!=EOF;
    return 1;
unreadable:
    b->problem="payload read failed"; b->bad=b->data+i; return 0;
}
static int verify_bank(FILE *in,HostBank *b) {
    return !b->problem && scan_payload(in,b,0,b->seal.np,NIL,0);
}
static void bank_report(FILE *out,const HostBank *b) {
    fprintf(out,"bank %u  generation %" PRIu64 "  ",(unsigned)(b-banks),b->seal.gen);
    if(b->problem) fprintf(out,"%s at block %" PRIu64 "\n",b->problem,b->bad);
    else fprintf(out,"verified  %" PRIu32 " files  %" PRIu32 " data pages\n",b->seal.nf,b->seal.np);
}
static HostBank *select_generation(FILE *in,const char *arg) {
    u64 gen=0;
    if(arg) {
        for(const char *p=arg;*p;++p) {
            u32 d=(u8)*p-'0'; if(d>9 || gen>(UINT64_MAX-d)/10) { gen=0; break; }
            gen=gen*10+d;
        }
    } else gen=larger(banks[0].seal.gen,banks[1].seal.gen);
    HostBank *b=NIL;
    for(u32 i=0;gen && i<2;++i) if(banks[i].seal.gen==gen) {
        if(b) { fputs("ambiguous generation: both banks claim it\n",stderr); return NIL; }
        b=&banks[i];
    }
    if(!b) fputs("generation not found; inspect the image to see both banks\n",stderr);
    else if(!verify_bank(in,b)) { bank_report(stderr,b); return NIL; }
    return b;
}
static int extract_file(FILE *in,HostBank *b,const char *name,const char *dest) {
    const u8 *f=find_rec(b,name);
    if(!f) { fprintf(stderr,"no such file in generation: %s\n",name); return 1; }
    FILE *out=fopen(dest,"wbx"); if(!out) { perror("cannot exclusively create output"); return 1; }
    int ok=scan_payload(in,b,get32(f+PATH_CAP+8),get32(f+PATH_CAP+12),out,get64(f+PATH_CAP));
    if(b->problem) bank_report(stderr,b);
    if(fclose(out)) ok=0;
    if(!ok) { fputs("incomplete export\n",stderr); (void)remove(dest); }
    return !ok;
}
static void diff_banks(const HostBank *a,const HostBank *b) {
    for(u32 i=0;i<a->seal.nf;++i) {
        const u8 *x=file_rec(a,i),*y=find_rec(b,(const char *)x);
        if(!y) { printf("D\t%s\n",(const char *)x); continue; }
        u32 n=get32(x+PATH_CAP+12);
        if(get64(x+PATH_CAP)!=get64(y+PATH_CAP) || n!=get32(y+PATH_CAP+12) ||
           memcmp(page_rec(a,get32(x+PATH_CAP+8)),page_rec(b,get32(y+PATH_CAP+8)),n*PAGE_REC))
            printf("M\t%s\n",(const char *)x);
    }
    for(u32 i=0;i<b->seal.nf;++i) {
        const char *name=(const char *)file_rec(b,i);
        if(!find_rec(a,name)) printf("A\t%s\n",name);
    }
}
static int host_command(FILE *in,int argc,char **argv) {
    u8 label[PAGE]; u64 blocks,bank;
    if(host_seek(in,0,SEEK_END)) { perror("image is not seekable"); return 1; }
    i64 bytes=host_tell(in);
    if(bytes<0 || !host_read(in,0,label) || !volume_label(label,(u64)bytes/PAGE,&blocks,&bank)) {
        fputs("not a complete Cairn v2 volume\n",stderr); return 1;
    }
    bank_open(in,&banks[0],1,bank); bank_open(in,&banks[1],1+bank,bank);
    const char *op=argv[1];
    if(same(op,"inspect")) {
        printf("Cairn v2  %" PRIu64 " blocks  %" PRIu64 " blocks per bank\n",blocks,bank);
        int good=0;
        for(u32 i=0;i<2;++i) { good+=verify_bank(in,&banks[i]); bank_report(stdout,&banks[i]); }
        return !good;
    }
    int diff=same(op,"diff"),extract=same(op,"extract");
    const char *gen=diff?argv[3]:extract?(argc==6?argv[5]:NIL):(argc==4?argv[3]:NIL);
    HostBank *b=select_generation(in,gen); if(!b) return 1;
    if(diff) {
        HostBank *to=select_generation(in,argv[4]); if(!to) return 1;
        diff_banks(b,to);
    } else if(extract) return extract_file(in,b,argv[3],argv[4]);
    else if(same(op,"verify")) bank_report(stdout,b);
    else for(u32 i=0;i<b->seal.nf;++i) {
        const u8 *f=file_rec(b,i);
        printf("%" PRIu64 "\t%" PRIu32 "\t%s\n",get64(f+PATH_CAP),get32(f+PATH_CAP+12),(const char *)f);
    }
    return 0;
}
int main(int argc,char **argv) {
    if(argc<3 || !((same(argv[1],"inspect") && argc==3) ||
       ((same(argv[1],"verify") || same(argv[1],"ls")) && (argc==3 || argc==4)) ||
       (same(argv[1],"diff") && argc==5) || (same(argv[1],"extract") && (argc==5 || argc==6)))) {
        fputs("usage: vaultctl inspect IMAGE\n"
              "       vaultctl verify|ls IMAGE [GENERATION]\n"
              "       vaultctl diff IMAGE FROM_GENERATION TO_GENERATION\n"
              "       vaultctl extract IMAGE /vault/NAME NEW-OUTPUT [GENERATION]\n",stderr);
        return 2;
    }
    FILE *in=fopen(argv[2],"rb"); if(!in) { perror("cannot open image"); return 1; }
    crc_init(); int rc=host_command(in,argc,argv);
    if(fclose(in) || fflush(stdout) || ferror(stdout)) rc=1;
    return rc;
}
#elif defined(CAIRN_USER)

CAIRN_START(user_main);
#define sc cairn_call4
#define U(n,a,b,c) sc((n),(u64)(a),(u64)(b),(u64)(c),0)
static void uexit(int v) NORETURN;
static void uexit(int v) { U(S_EXIT,v,0,0); for (;;) {} }
static i64 stdout_error;
static struct { u8 data[IO_CHUNK]; usize used; int enabled; } text_out;
static i64 write_all(int fd, const void *buf, usize n) {
    const char *p=buf; usize done=0;
    while (done<n) {
        i64 k=U(S_WRITE,fd,p+done,n-done);
        if (k<=0) { i64 e=k<0?k:-E_IO; if(fd==1) stdout_error=e; return e; }
        done+=(usize)k;
    }
    return (i64)done;
}
static void flush_text(void) {
    usize n=text_out.used; text_out.used=0;
    if(n && !stdout_error) (void)write_all(1,text_out.data,n);
}
static i64 output(int fd,const void *buf,usize n) {
    if(fd==1 && text_out.enabled) {
        flush_text(); if(stdout_error) return stdout_error;
    }
    return write_all(fd,buf,n);
}
/* Batch formatted stdout by line, never raw payloads, prompts or stderr. */
static void text_write(int fd,const char *s,usize n) {
    if(fd!=1 || !text_out.enabled) { (void)output(fd,s,n); return; }
    while(n && !stdout_error) {
        usize k=0,room=smaller(n,sizeof(text_out.data)-text_out.used);
        do { ++k; } while(k<room && s[k-1]!='\n');
        memcpy(text_out.data+text_out.used,s,k); text_out.used+=k;
        s+=k; n-=k;
        if(text_out.used==sizeof(text_out.data) || s[-1]=='\n') flush_text();
    }
}
static void say(int fd, const char *s) { text_write(fd,s,slen(s)); }
static void number(int fd, u64 v, unsigned base) {
    char b[32]; usize i=sizeof(b);
    do { b[--i]="0123456789abcdef"[v%base]; v/=base; } while(v);
    text_write(fd,b+i,sizeof(b)-i);
}
static int error(const char *where, i64 e) {
    static const char *const why[] = {
        [E_PERM]="permission denied", [E_NOENT]="not found", [E_SRCH]="no such task",
        [E_IO]="I/O failure", [E_2BIG]="argument list too large", [E_NOEXEC]="not a Cairn ELF",
        [E_BADF]="bad descriptor", [E_CHILD]="no matching child", [E_AGAIN]="try again",
        [E_NOMEM]="out of memory", [E_FAULT]="bad address", [E_BUSY]="busy",
        [E_INVAL]="invalid argument", [E_NFILE]="file table full", [E_MFILE]="descriptor table full",
        [E_FBIG]="file too large", [E_NOSPC]="no space", [E_SPIPE]="not seekable",
        [E_ROFS]="read-only filesystem", [E_PIPE]="broken pipe", [E_NAMELONG]="name too long",
        [E_NOSYS]="operation unavailable", [E_EXIST]="already exists", [E_XDEV]="different namespaces",
        [E_NODEV]="device not mounted", [E_NOTSUP]="unsupported file type", [E_TIMEDOUT]="timed out"
    };
    u64 n=0-(u64)e; say(2,where); say(2,": ");
    if (n<COUNT(why) && why[n]) say(2,why[n]); else { say(2,"errno "); number(2,n,10); }
    say(2,"\n"); return 1;
}
static int parse_num(const char *s, u64 *out) {
    unsigned base=10; u64 v=0;
    if (prefix(s,"0x") || prefix(s,"0X")) { s+=2; base=16; }
    if (!*s) return 0;
    while (*s) {
        int d=*s>='0'&&*s<='9'?*s-'0':*s>='a'&&*s<='f'?*s-'a'+10:
              *s>='A'&&*s<='F'?*s-'A'+10:-1;
        if (d<0 || (unsigned)d>=base || v>(~0UL-(unsigned)d)/base) return 0;
        v=v*base+(unsigned)d; ++s;
    }
    *out=v; return 1;
}
static void field(const char *key, u64 v) { say(1,key); number(1,v,10); }
static int stream(int fd, int count_only) {
    u8 b[PAGE]; u64 bytes=0, lines=0, words=0; int inside=0;
    for (;;) {
        i64 n=U(S_READ,fd,b,sizeof(b));
        if (n<0) return error("read",n);
        if (!n) break;
        if (!count_only) {
            i64 w=output(1,b,(usize)n); if (w<0) return w==-E_PIPE?1:error("write",w);
        } else for (i64 i=0;i<n;++i) {
            int blank=b[i]==' ' || (b[i]>=9 && b[i]<=13);
            lines+=b[i]=='\n'; words+=!blank&&!inside; inside=!blank;
        }
        bytes+=(u64)n;
    }
    if (count_only) { field("",lines); field("\t",words); field("\t",bytes); say(1,"\n"); }
    return 0;
}
static void run_argv(int ac,char **av) NORETURN;
typedef struct { u32 h[8],used; u64 bytes; u8 block[64]; } Sha256;
static u32 ror32(u32 x,int n) { return (x>>n)|(x<<(32-n)); }
static void sha_block(Sha256 *s,const u8 *p) {
    static const u32 k[64]={
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    u32 w[64];
    for(u32 i=0;i<16;++i) w[i]=(u32)p[4*i]<<24|(u32)p[4*i+1]<<16|(u32)p[4*i+2]<<8|p[4*i+3];
    for(u32 i=16;i<64;++i) {
        u32 a=w[i-15],b=w[i-2];
        w[i]=(ror32(a,7)^ror32(a,18)^(a>>3))+w[i-16]+w[i-7]+(ror32(b,17)^ror32(b,19)^(b>>10));
    }
    u32 a=s->h[0],b=s->h[1],c=s->h[2],d=s->h[3],e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    for(u32 i=0;i<64;++i) {
        u32 t=h+(ror32(e,6)^ror32(e,11)^ror32(e,25))+((e&f)^(~e&g))+k[i]+w[i];
        u32 j=(ror32(a,2)^ror32(a,13)^ror32(a,22))+((a&b)^(a&c)^(b&c));
        h=g; g=f; f=e; e=d+t; d=c; c=b; b=a; a=t+j;
    }
    s->h[0]+=a; s->h[1]+=b; s->h[2]+=c; s->h[3]+=d;
    s->h[4]+=e; s->h[5]+=f; s->h[6]+=g; s->h[7]+=h;
}
static void sha_begin(Sha256 *s) {
    *s=(Sha256){.h={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                     0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19}};
}
static void sha_add(Sha256 *s,const void *data,usize n) {
    const u8 *p=data; s->bytes+=n;
    while(n) {
        if(!s->used && n>=64) { sha_block(s,p); p+=64; n-=64; continue; }
        u32 k=(u32)smaller(n,64-s->used); memcpy(s->block+s->used,p,k);
        s->used+=k; p+=k; n-=k;
        if(s->used==64) { sha_block(s,s->block); s->used=0; }
    }
}
static void sha_end(Sha256 *s,u8 out[32]) {
    u64 bits=s->bytes*8; s->block[s->used++]=0x80;
    if(s->used>56) { memset(s->block+s->used,0,64-s->used); sha_block(s,s->block); s->used=0; }
    memset(s->block+s->used,0,56-s->used);
    for(u32 i=0;i<8;++i) s->block[63-i]=(u8)(bits>>(8*i));
    sha_block(s,s->block);
    for(u32 i=0;i<32;++i) out[i]=(u8)(s->h[i/4]>>(24-8*(i%4)));
}
static void print_hash(const u8 h[32],const char *name) {
    static const char hex[]="0123456789abcdef"; char buf[66];
    for(u32 i=0;i<32;++i) { buf[2*i]=hex[h[i]>>4]; buf[2*i+1]=hex[h[i]&15]; }
    buf[64]=buf[65]=' '; output(1,buf,sizeof(buf)); say(1,name); say(1,"\n");
}
static int sha_files(int ac,char **av) {
    for(int i=1;i<ac || (i==1 && ac==1);++i) {
        const char *name=ac==1?"-":av[i]; int stdin_=same(name,"-");
        i64 fd=stdin_?0:U(S_OPEN,name,O_READ,0); if(fd<0) return error(name,fd);
        u8 b[PAGE],digest[32]; Sha256 hash; sha_begin(&hash); i64 n;
        while((n=U(S_READ,fd,b,sizeof(b)))>0) sha_add(&hash,b,(usize)n);
        if(!stdin_) U(S_CLOSE,fd,0,0);
        if(n<0) return error(name,n);
        sha_end(&hash,digest); print_hash(digest,name);
    }
    return 0;
}

/* Tree256: 4096-byte leaves H(00 || data), internal H(01 || left ||
 * right), promote an unpaired node. Empty input has one empty leaf.
 * Immutable mapping windows and a shared work table avoid sending file
 * data through pipes. A dead worker's unfinished leaf can be reclaimed. */
#define TREE_WINDOW (512*PAGE)
typedef struct { u8 digest[32]; u32 ready; } Leaf;
typedef struct { u32 next; Leaf leaf[]; } TreeWork;
typedef struct { const u8 *window[16]; u64 size; u32 count; } TreeInput;
static void make_leaf(TreeWork *w,const TreeInput *in,u32 i) {
    u64 off=(u64)i*PAGE,n=smaller(PAGE,in->size-off); Sha256 s; u8 domain=0;
    sha_begin(&s); sha_add(&s,&domain,1);
    if(n) sha_add(&s,in->window[off/TREE_WINDOW]+off%TREE_WINDOW,n);
    sha_end(&s,w->leaf[i].digest); __atomic_store_n(&w->leaf[i].ready,1,__ATOMIC_RELEASE);
}
static void work_leaves(TreeWork *w,const TreeInput *in) {
    for(;;) {
        u32 i=__atomic_fetch_add(&w->next,1,__ATOMIC_RELAXED); if(i>=in->count) break;
        make_leaf(w,in,i);
    }
}
static int treehash(int ac,char **av) {
    u64 jobs=HART_COUNT;
    if(ac<2 || ac>3 || (ac==3 && (!parse_num(av[2],&jobs) || !jobs || jobs>HART_COUNT)))
        return error("treehash FILE [1..8]",-E_INVAL);
    if(ac==2) { HartInfo h[HART_COUNT]; i64 n=U(S_HARTS,h,HART_COUNT,0); if(n>0) jobs=(u64)n; }
    i64 fd=U(S_OPEN,av[1],O_READ,0); if(fd<0) return error(av[1],fd);
    FileStat st; i64 e=U(S_STATFD,fd,&st,0); TreeInput in={0}; TreeWork *w=NIL; u64 bytes=0;
    if(e<0) goto cleanup;
    if(st.kind!=K_REG || st.bytes>COUNT(in.window)*TREE_WINDOW) { e=-E_FBIG; goto cleanup; }
    in.size=st.bytes; in.count=(u32)larger(1,(in.size+PAGE-1)/PAGE);
    jobs=smaller(jobs,in.count);
    for(u64 off=0;off<in.size;off+=TREE_WINDOW) {
        MapRequest m={0,smaller(in.size-off,TREE_WINDOW),off,M_READ,fd};
        e=U(S_MAP,&m,0,0); if(e<0) goto cleanup;
        in.window[off/TREE_WINDOW]=(const u8 *)e;
    }
    bytes=sizeof(*w)+in.count*sizeof(Leaf);
    MapRequest m={0,bytes,0,M_READ|M_WRITE|(jobs>1?M_SHARED:0),-1};
    e=U(S_MAP,&m,0,0); if(e<0) goto cleanup;
    w=(TreeWork *)e;
    int kids[HART_COUNT],nk=0;
    for(u32 i=1;i<jobs;++i) {
        if(__atomic_load_n(&w->next,__ATOMIC_RELAXED)>=in.count) break;
        i64 child=U(S_FORK,0,0,0); if(child<0) break;
        if(!child) { work_leaves(w,&in); uexit(0); }
        kids[nk++]=(int)child;
    }
    work_leaves(w,&in);
    for(int i=0;i<nk;++i) {
        e=U(S_WAIT,kids[i],0,0); if(e<0) goto cleanup;
    }
    for(u32 i=0;i<in.count;++i)
        if(!__atomic_load_n(&w->leaf[i].ready,__ATOMIC_ACQUIRE)) make_leaf(w,&in,i);
    for(u32 n=in.count;n>1;n=(n+1)/2) for(u32 i=0;i<n;i+=2) {
        if(i+1==n) memmove(w->leaf[i/2].digest,w->leaf[i].digest,32);
        else {
            Sha256 s; u8 domain=1; sha_begin(&s); sha_add(&s,&domain,1);
            sha_add(&s,w->leaf[i].digest,32); sha_add(&s,w->leaf[i+1].digest,32);
            sha_end(&s,w->leaf[i/2].digest);
        }
    }
    print_hash(w->leaf[0].digest,av[1]); e=0;
cleanup:
    if(w) U(S_UNMAP,w,bytes,0);
    for(u32 i=0;i<COUNT(in.window);++i) if(in.window[i])
        U(S_UNMAP,in.window[i],smaller(TREE_WINDOW,in.size-i*TREE_WINDOW),0);
    U(S_CLOSE,fd,0,0); return e<0?error("treehash",e):0;
}
static char *decimal(char *p,u64 v) {
    char b[24]; u32 n=0; do { b[n++]=(char)('0'+v%10); v/=10; } while(v);
    while(n) *p++=b[--n]; *p=0; return p;
}
static int copy_fd(int in,const char *path) {
    char dest[PATH_CAP]; int e=canonical(path,dest);
    if(e<0) return error(path,e);
    const char *dir=prefix(dest,"/tmp/")?"/tmp/":prefix(dest,"/vault/")?"/vault/":NIL;
    if(!dir) return error(dest,-E_ROFS);
    char tmp[PATH_CAP]; i64 out=-E_EXIST; u64 me=(u64)U(S_GETPID,0,0,0);
    for(u32 i=0;i<32 && out==-E_EXIST;++i) {
        strput(tmp,sizeof(tmp),dir); char *p=tmp+slen(tmp);
        strput(p,32,".cairn-copy-"); p=decimal(p+slen(p),me); *p++='.'; decimal(p,i);
        if(same(tmp,dest)) continue;
        out=U(S_OPEN,tmp,O_WRITE|O_CREATE|O_EXCL|O_CLOEXEC,0);
    }
    if(out<0) return error(dest,out);
    u8 b[PAGE]; i64 n;
    while((n=U(S_READ,in,b,sizeof(b)))>0) { n=output((int)out,b,(usize)n); if(n<0) break; }
    U(S_CLOSE,out,0,0);
    if(!n) n=U(S_RENAME,tmp,dest,0);
    if(n<0) { U(S_UNLINK,tmp,0,0); return error(dest,n); }
    return 0;
}
static int copy_file(const char *source,const char *dest) {
    i64 fd=U(S_OPEN,source,O_READ,0); if(fd<0) return error(source,fd);
    i64 e=U(S_CLONE,fd,dest,CLONE_REPLACE);
    int rc=e==-E_NOTSUP?copy_fd((int)fd,dest):e<0?error(dest,e):0;
    U(S_CLOSE,fd,0,0); return rc;
}
static int range_cmd(int ac,char **av) {
    const char *cmd=av[0]; int ext=same(cmd,"extents"),put=same(cmd,"writeat"),punch=same(cmd,"punch");
    u64 off=0,len=0;
    if(ac!=(ext?2:punch?4:3) || (!ext && !parse_num(av[2],&off)) ||
       (punch && !parse_num(av[3],&len))) return error(cmd,-E_INVAL);
    i64 fd=U(S_OPEN,av[1],ext?O_READ:O_WRITE|(put?O_CREATE:0),0);
    if(fd<0) return error(av[1],fd);
    i64 e=0;
    if(ext) {
        FileExtent x;
        while((e=U(S_EXTENT,fd,off,&x))>0) {
            say(1,x.kind==EXT_DATA?"data ":"hole "); field("",x.start); field("..",x.end); say(1,"\n");
            off=x.end; if(stdout_error) break;
        }
    } else if(put) {
        u8 buf[PAGE];
        for(;;) {
            i64 n=U(S_READ,0,buf,sizeof(buf)); if(n<=0) { e=n; break; }
            for(i64 done=0;done<n;) {
                e=sc(S_PWRITE,fd,(u64)(buf+done),n-done,off);
                if(e<=0) { if(!e) e=-E_IO; break; }
                done+=e; off+=(u64)e;
            }
            if(e<0) break;
        }
    } else e=punch?U(S_PUNCH,fd,off,len):U(S_RESIZE,fd,off,0);
    U(S_CLOSE,fd,0,0); return e<0?error(cmd,e):0;
}
static int clone_cmd(int ac,char **av) {
    int replace=ac==4 && same(av[1],"-f");
    if(ac!=3 && !replace) return error("clone [-f] SOURCE DEST",-E_INVAL);
    i64 fd=U(S_OPEN,av[1+replace],O_READ,0); if(fd<0) return error(av[1+replace],fd);
    i64 e=U(S_CLONE,fd,av[2+replace],replace?CLONE_REPLACE:0);
    U(S_CLOSE,fd,0,0); return e<0?error("clone",e):0;
}
static int move_cmd(int ac,char **av) {
    MovePair moves[MOVE_CAP]; int n,replace=0;
    if(same(av[0],"swap")) {
        if(ac!=3) return error("swap A B",-E_INVAL);
        moves[0]=(MovePair){av[1],av[2]}; moves[1]=(MovePair){av[2],av[1]}; n=2;
    } else {
        replace=ac>1 && same(av[1],"-f"); int at=1+replace;
        if(ac<=at || (ac-at)%2 || (ac-at)/2>MOVE_CAP) return error("mvset [-f] FROM TO ...",-E_INVAL);
        n=(ac-at)/2;
        for(int i=0;i<n;++i) moves[i]=(MovePair){av[at+2*i],av[at+2*i+1]};
    }
    i64 e=U(S_MOVESET,moves,n,replace?MOVE_REPLACE:0); return e<0?error(av[0],e):0;
}
static int fswatch_cmd(int ac,char **av) {
    u64 count=0;
    if(ac<2 || ac>3 || (ac==3 && !parse_num(av[2],&count))) return error("fswatch PATH [COUNT]",-E_INVAL);
    i64 fd=U(S_WATCH,av[1],FS_ALL,O_CLOEXEC); if(fd<0) return error(av[1],fd);
    i64 r=0;
    for(u64 i=0;!count || i<count;++i) {
        FsEvent e; r=U(S_READ,fd,&e,sizeof(e)); if(r<0) break;
        static const char *const kinds[]={"create","write","resize","punch","clone","rename","remove","commit","overflow"};
        u32 k=0; while(k<COUNT(kinds) && (1UL<<k)!=e.kind) ++k;
        field("",e.seq); say(1,"\t"); say(1,k<COUNT(kinds)?kinds[k]:"?");
        field("\t",e.offset); field("\t",e.length); say(1,"\t"); say(1,e.path);
        if(e.other[0]) { say(1,"\t"); say(1,e.other); } say(1,"\n");
        if(stdout_error) break;
    }
    U(S_CLOSE,fd,0,0); return r<0?error("fswatch",r):0;
}
static int sample_cpu(u64 ms,u64 count) {
    if(!ms || ms>3600000) return error("sample", -E_INVAL);
    i64 fd=U(S_TIMERFD,ms*1000,ms*1000,O_CLOEXEC); if(fd<0) return error("timerfd",fd);
    say(1,"time_us,expirations,hart,pid,dispatches,migrations,timer_irqs,ipis,user_us,idle_us\n");
    for(u64 i=0;!count || i<count;++i) {
        u64 expirations=0; i64 r=U(S_READ,fd,&expirations,8); if(r<0) { U(S_CLOSE,fd,0,0); return error("timer",r); }
        HartInfo h[HART_COUNT]; r=U(S_HARTS,h,HART_COUNT,0); u64 now=(u64)U(S_CLOCK,0,0,0);
        if(r<0) { U(S_CLOSE,fd,0,0); return error("cpu",r); }
        for(i64 j=0;j<r;++j) {
            char line[256],*at=line; u64 col[]={now,expirations,h[j].hart,h[j].pid,h[j].dispatches,
                h[j].migrations,h[j].timers,h[j].ipis,h[j].user_us,h[j].idle_us};
            for(u32 k=0;k<COUNT(col);++k) { if(k) *at++=','; at=decimal(at,col[k]); }
            *at++='\n'; if(output(1,line,(usize)(at-line))<0) { U(S_CLOSE,fd,0,0); return 1; }
        }
    }
    U(S_CLOSE,fd,0,0); return 0;
}
static int profile_cmd(int ac,char **av) {
    u64 cadence;
    if(ac<3 || !parse_num(av[1],&cadence) || cadence<100 || cadence>1000000)
        return error("profile USEC COMMAND ...",-E_INVAL);
    i64 pid=U(S_FORK,0,0,0); if(pid<0) return error("fork",pid);
    if(!pid) {
        i64 e=U(S_PROFCTL,0,cadence,0); if(e<0) uexit(error("profiler",e));
        run_argv(ac-2,av+2);
    }
    int status=1; i64 e=U(S_WAIT,pid,&status,2);
    if(e<0) return error("wait",e);
    ProfileInfo info; e=U(S_PROFILE,pid,&info,0); U(S_WAIT,pid,0,0);
    if(e<0) return error("profiler",e);
    say(2,"samples "); number(2,info.samples,10); say(2,"  missed "); number(2,info.lost,10);
    say(2,"\n64-byte PC bucket\tcount lower..upper\n");
    for(u32 i=0;i<info.entries;++i) {
        HotSpot *h=&info.top[i]; say(2,"0x"); number(2,h->pc,16); say(2,"\t");
        number(2,h->hits-h->error,10); say(2,".."); number(2,h->hits,10); say(2,"\n");
    }
    return status;
}
static int mailbox_cmd(int ac,char **av) {
    int receive=same(av[0],"inbox") || same(av[0],"take"),take=same(av[0],"take"),share=same(av[0],"share");
    u64 count=1;
    if((take || share) && ac!=3) return error(av[0],-E_INVAL);
    if(receive && !take && (ac<2 || ac>3 || (ac==3 && !parse_num(av[2],&count)))) return error(av[0],-E_INVAL);
    if(!receive && !share && ac<3) return error(av[0],-E_INVAL);
    i64 port=U(S_PORT,av[1],receive?PORT_BIND:PORT_CONNECT,O_CLOEXEC);
    if(port<0) return error(av[1],port);
    int rc=0;
    if(receive) {
        for(u64 i=0;!count || i<count;++i) {
            Message m; i64 e=U(S_RECV,port,&m,0); if(e<0) { rc=error(av[1],e); break; }
            if(take) {
                FileStat st;
                if(!m.nfds || U(S_STATFD,m.fd[0],&st,0)<0 || (st.kind!=K_REG && st.kind!=K_MEMORY))
                    rc=error("expected a file or memory descriptor",-E_INVAL);
                else rc=copy_fd(m.fd[0],av[2]);
            } else {
                field("from ",(u32)m.sender); field("  fds ",m.nfds); say(1,"\t");
                output(1,m.data,m.len); say(1,"\n");
            }
            for(u32 j=0;j<m.nfds;++j) U(S_CLOSE,m.fd[j],0,0);
            if(rc || stdout_error) break;
        }
    } else {
        Message m={0}; i64 file=-1;
        for(int i=2;i<ac;++i) {
            usize n=slen(av[i]); if(m.len+(i>2)+n>sizeof(m.data)) { rc=error("message",-E_2BIG); break; }
            if(i>2) m.data[m.len++]=' ';
            memcpy(m.data+m.len,av[i],n); m.len+=(u32)n;
        }
        if(!rc && share) {
            file=U(S_OPEN,av[2],O_READ|O_CLOEXEC,0);
            if(file<0) rc=error(av[2],file); else { m.fd[0]=(i32)file; m.nfds=1; }
        }
        if(!rc) { i64 e=U(S_SEND,port,&m,0); if(e<0) rc=error(av[1],e); }
        if(file>=0) U(S_CLOSE,file,0,0);
    }
    U(S_CLOSE,port,0,0); return rc;
}
static int show_volume(void) {
    static const char *const states[]={"absent","foreign label","unrecoverable","read-only","read/write","failed"};
    static const char *const phases[]={"idle","invalidate","flush-invalidate","write-pages","write-index","flush-data","seal","flush-seal"};
    VolumeInfo v; i64 r=U(S_VOLUME,&v,0,0); if(r<0) return error("volume",r);
    say(1,"/vault: "); say(1,states[v.state]); say(1,"\n");
    if(v.state==VOL_ABSENT) return 0;
    field("device KiB ",v.capacity/1024); field("  bank blocks ",v.bank_blocks);
    field("  generation ",v.generation); field("  used fallback ",v.recovered);
    field("\nfiles ",v.files); field("  allocated pages ",v.pages);
    field("  mutation ",v.changes); field("  durable ",v.durable);
    say(1,"\ntransaction "); say(1,phases[v.phase]); field(" ",v.completed); field("/",v.total);
    field("\nblock reads ",v.reads); field("  writes ",v.writes); field("  flushes ",v.flushes);
    field("  last errno ",v.error); say(1,"\n"); return 0;
}
static int builtin(int ac, char **av) {
    const char *cmd=av[0]; u64 x=0,y=0; i64 r;
    if (same(cmd,"help")) {
        say(1,"Files: ls [prefix], stat FILE, cat, wc, echo, cp FROM TO, mv FROM TO, rm FILE\n"
              "Storage: volume, sync, scrub [status]; /tmp is volatile, /vault is committed by sync\n"
              "Sparse files: extents FILE, resize FILE BYTES, punch FILE OFFSET BYTES, writeat FILE OFFSET < INPUT\n"
              "Snapshots: clone [-f] SOURCE DEST; changes: fswatch PATH [COUNT]\n"
              "Atomic names: swap A B, mvset [-f] FROM TO [FROM TO ...]\n"
              "Hash: sha256 [FILE...], treehash FILE [WORKERS]\n"
              "CPU: ps, cpu, mmu, mem, uptime, maps [PID], trace [SEQ], contracts\n"
              "Scheduling: rt HART BUDGET_US PERIOD_US CMD..., weight PID N, pin PID MASK\n"
              "Measure: profile SAMPLE_US CMD..., sample INTERVAL_MS COUNT (CSV; 0=continuous)\n"
              "Mail: ports, inbox NAME [COUNT], post NAME WORD..., take NAME DEST, share NAME FILE\n"
              "Session: sleep MS, kill PID, wait, sh FILE, sh -c PIPELINE, exit [STATUS], halt, reboot\n"
              "Shell: | < > >> & ; && ||   Arguments: $0..$9 $# $$ $?   Interrupt: ^C\n");
    } else if(same(cmd,"fswatch")) return fswatch_cmd(ac,av);
    else if(same(cmd,"clone")) return clone_cmd(ac,av);
    else if(same(cmd,"swap") || same(cmd,"mvset")) return move_cmd(ac,av);
    else if(same(cmd,"extents") || same(cmd,"punch") || same(cmd,"writeat") || same(cmd,"resize")) return range_cmd(ac,av);
    else if(same(cmd,"cp") || same(cmd,"mv")) {
        if(ac!=3) return error(cmd,-E_INVAL);
        if(same(cmd,"cp")) return copy_file(av[1],av[2]);
        r=U(S_RENAME,av[1],av[2],0); if(r<0) return error(av[1],r);
    } else if(same(cmd,"true") || same(cmd,"false")) return same(cmd,"false");
    else if(same(cmd,"volume")) return show_volume();
    else if(same(cmd,"sync")) { r=U(S_SYNC,0,0,0); if(r<0) return error(cmd,r); }
    else if(same(cmd,"scrub")) {
        if(ac==1) { r=U(S_SCRUB,0,0,0); if(r<0) return error(cmd,r); }
        else if(ac!=2 || !same(av[1],"status")) return error(cmd,-E_INVAL);
        ScrubInfo v; r=U(S_SCRUBINFO,&v,0,0); if(r<0) return error(cmd,r);
        static const char *const steps[]={"idle","seal","manifest","data"};
        say(1,steps[v.phase]); field("  generation ",v.generation); field("  checked ",v.verified);
        field("/",v.total); field(" blocks  last good ",v.last_good);
        if(v.error) { field("  errno ",v.error); field("  block ",v.bad_block); } say(1,"\n");
    }
    else if(same(cmd,"mmu")) {
        TranslationInfo m[HART_COUNT]; r=U(S_MMU,m,COUNT(m),0); if(r<0) return error(cmd,r);
        say(1,"HART\tASIDS\tREUSE\tINSTALL\tLOCAL FLUSH\tFULL FLUSH\tFENCE.I\n");
        for(i64 i=0;i<r;++i) {
            field("",m[i].hart); field("\t",m[i].slots); field("\t",m[i].hits); field("\t",m[i].installs);
            field("\t",m[i].selective); field("\t",m[i].full); field("\t",m[i].ifences); say(1,"\n");
        }
    }
    else if(same(cmd,"sha256")) return sha_files(ac,av);
    else if(same(cmd,"treehash")) return treehash(ac,av);
    else if(same(cmd,"profile")) return profile_cmd(ac,av);
    else if(same(cmd,"sample")) {
        if(ac!=3 || !parse_num(av[1],&x) || !parse_num(av[2],&y)) return error(cmd,-E_INVAL);
        return sample_cpu(x,y);
    } else if(same(cmd,"post") || same(cmd,"inbox") || same(cmd,"share") || same(cmd,"take"))
        return mailbox_cmd(ac,av);
    else if(same(cmd,"ports")) {
        static PortInfo v[32]; r=U(S_PORTS,v,COUNT(v),0); if(r<0) return error(cmd,r);
        say(1,"NAME\tQUEUED/CAP\tWRITERS\tSENT\tRECEIVED\n");
        for(i64 i=0;i<r;++i) {
            say(1,v[i].name); field("\t",v[i].depth); field("/",v[i].capacity); field("\t",v[i].writers);
            field("\t",v[i].sent); field("\t",v[i].received); say(1,"\n");
        }
    } else if(same(cmd,"stat")) {
        if(ac!=2) return error(cmd,-E_INVAL);
        i64 fd=U(S_OPEN,av[1],O_READ,0); if(fd<0) return error(av[1],fd);
        FileStat s; r=U(S_STATFD,fd,&s,0); U(S_CLOSE,fd,0,0); if(r<0) return error(cmd,r);
        say(1,av[1]); field("  bytes ",s.bytes); field("  type ",s.kind); say(1,"\n");
    } else if(same(cmd,"maps")) {
        if(ac>2 || (ac==2 && !parse_num(av[1],&x))) return error(cmd,-E_INVAL);
        static MapInfo m[VMA_CAP+34]; r=U(S_MAPS,x,m,COUNT(m)); if(r<0) return error(cmd,r);
        say(1,"START..END\tACCESS\tKIND\tOBJECT\tRESIDENT PAGES\n");
        for(i64 i=0;i<r;++i) {
            number(1,m[i].start,16); say(1,".."); number(1,m[i].end,16); say(1,"\t");
            say(1,m[i].flags&M_READ?"r":"-"); say(1,m[i].flags&M_WRITE?"w":"-");
            say(1,m[i].flags&MAP_EXEC?"x":"-"); say(1,m[i].flags&M_SHARED?"s\t":"p\t");
            say(1,m[i].flags&MAP_IMAGE?"image":m[i].flags&MAP_HEAP?"heap":m[i].flags&MAP_STACK?"stack":"mapping");
            field("\t",m[i].object); field("\t",m[i].resident); say(1,"\n");
        }
    } else if(same(cmd,"contracts")) {
        static ContractInfo ct[TASK_COUNT]; r=U(S_CONTRACTS,ct,COUNT(ct),0); if(r<0) return error(cmd,r);
        say(1,"PID\tHART\tBUDGET(us)\tPERIOD(us)\tLEFT(us)\tDEADLINE(us)\tTHROTTLES\n");
        for(i64 i=0;i<r;++i) {
            field("",ct[i].pid); field("\t",ct[i].hart); field("\t",ct[i].budget_us);
            field("\t",ct[i].period_us); field("\t",ct[i].left_us); field("\t",ct[i].deadline_us);
            field("\t",ct[i].throttles); say(1,"\n");
        }
        BudgetInfo b[HART_COUNT]; r=U(S_BANDWIDTH,b,COUNT(b),0); if(r<0) return error(cmd,r);
        say(1,"HART\tPOOL(us)\tWINDOW(us)\tADMITTED(ppm)\tRT CHARGED(us)\tEXHAUSTIONS\n");
        for(i64 i=0;i<r;++i) {
            field("",b[i].hart); field("\t",b[i].capacity_us); field("\t",b[i].window_us);
            field("\t",b[i].admitted_ppm); field("\t",b[i].charged_us); field("\t",b[i].exhaustions); say(1,"\n");
        }
    } else if (same(cmd,"echo")) {
        for(int i=1;i<ac;++i) { if(i>1) say(1," "); say(1,av[i]); } say(1,"\n");
    } else if (same(cmd,"cat") || same(cmd,"wc")) {
        int wc=same(cmd,"wc"); if(ac==1) return stream(0,wc);
        for(int i=1;i<ac;++i) {
            r=U(S_OPEN,av[i],O_READ,0); if(r<0) return error(av[i],r);
            int rc=stream((int)r,wc); U(S_CLOSE,r,0,0); if(rc) return rc;
        }
    } else if (same(cmd,"ls")) {
        DirInfo d; u64 cursor=0;
        while ((r=U(S_DIRENT,cursor,&d,0))>0) {
            cursor=(u64)r; if(ac>1 && !prefix(d.path,av[1])) continue;
            say(1,d.writable?"rw\t":"ro\t"); number(1,d.size,10); say(1,"\t"); say(1,d.path); say(1,"\n");
        }
        if(r<0) return error(cmd,r);
    } else if (same(cmd,"ps")) {
        static TaskInfo ts[TASK_COUNT];
        static const char *const states[]={"free","ready","run","wait","sleep","zombie"};
        r=U(S_TASKS,ts,COUNT(ts),0); if(r<0) return error(cmd,r);
        say(1,"PID\tPPID\tGROUP\tSTATE\tHART\tCPU(us)\tWEIGHT\tIMAGE\n");
        for(i64 i=0;i<r;++i) {
            TaskInfo *t=&ts[i]; field("",t->pid); field("\t",t->parent); field("\t",t->group);
            say(1,"\t"); say(1,t->state<COUNT(states)?states[t->state]:"?");
            field("\t",t->last_hart); field("\t",t->cpu_us); field("\t",t->weight);
            say(1,"\t"); say(1,t->name); say(1,"\n");
        }
    } else if (same(cmd,"cpu")) {
        static HartInfo hs[HART_COUNT]; r=U(S_HARTS,hs,COUNT(hs),0); if(r<0) return error(cmd,r);
        say(1,"HART\tPID\tRUNS\tMIG-IN\tTIMER\tIPI\tEXT\tUSER(us)\tIDLE(us)\n");
        for(i64 i=0;i<r;++i) {
            HartInfo *h=&hs[i]; field("",h->hart); field("\t",h->pid); field("\t",h->dispatches);
            field("\t",h->migrations); field("\t",h->timers); field("\t",h->ipis);
            field("\t",h->external); field("\t",h->user_us); field("\t",h->idle_us); say(1,"\n");
        }
        if(r && hs[0].fp_enabled) {
            say(1,"F/D restore:save per hart");
            for(i64 i=0;i<r;++i) { field("  ",hs[i].fp_loads); field(":",hs[i].fp_saves); }
            say(1,"\n");
        }
    } else if (same(cmd,"mem") || same(cmd,"uptime")) {
        MemInfo m; r=U(S_MEM,&m,0,0); if(r<0) return error(cmd,r);
        field("up ",m.uptime_us/1000000); say(1,"s");
        if(same(cmd,"mem")) {
            field("  RAM KiB ",m.managed*4); field("  free ",m.free*4); field("  reserved ",m.reserved*4);
            say(1,"\nonline mask 0x"); number(1,m.online,16); field("  dispatches ",m.switches);
            field("  COW copies/resolutions ",m.cows); field("  demand faults ",m.demand);
            field("  lost input bytes ",m.tty_lost); field("\nexited tasks CPU(us) ",m.retired_us);
        }
        say(1,"\n");
    } else if (same(cmd,"trace")) {
        static Event events[32];
        static const char *const names[]={"boot","online","fork","exec","exit","switch","cow","page","fault","signal","rx-drop","fp-first",
            "map","unmap","futex","reserve","throttle","snapshot","commit","disk-error","scrub"};
        if(ac>2 || (ac==2 && !parse_num(av[1],&x))) return error(cmd,-E_INVAL);
        r=U(S_TRACE,events,COUNT(events),x); if(r<0) return error(cmd,r);
        say(1,"SEQ\tTIME(us)\tHART\tPID\tEVENT\tVALUE(hex)\n");
        for(i64 i=0;i<r;++i) {
            Event *e=&events[i]; field("",e->seq); field("\t",e->us); field("\t",e->hart);
            field("\t",e->pid); say(1,"\t"); say(1,e->event<COUNT(names)?names[e->event]:"?");
            say(1,"\t"); number(1,e->value,16); say(1,"\n");
        }
    } else if (same(cmd,"rm")) {
        if(ac!=2) return error(cmd,-E_INVAL);
        r=U(S_UNLINK,av[1],0,0); if(r<0) return error(cmd,r);
    } else if (same(cmd,"sleep") || same(cmd,"kill") || same(cmd,"pin") || same(cmd,"weight")) {
        int two=same(cmd,"pin") || same(cmd,"weight");
        if(ac!=(two?3:2) || !parse_num(av[1],&x) || (two&&!parse_num(av[2],&y))) return error(cmd,-E_INVAL);
        r=U(same(cmd,"sleep")?S_SLEEP:same(cmd,"kill")?S_KILL:same(cmd,"pin")?S_PIN:S_WEIGHT,x,y,0);
        if(r<0) return error(cmd,r);
    } else return -1;
    return 0;
}

/* Operators live in a separate token stream so quoted "|" is never a pipe. */
#define STAGES 8
typedef struct {
    char *av[ARG_COUNT+1], *in, *out;
    int ac, append;
} Command;
typedef struct { Command s[STAGES]; int n, background; char words[512]; } Pipeline;
enum { SEP_END,SEP_NEXT,SEP_AND,SEP_OR };
static struct { const char *zero; char **args; u32 n; u64 pid; } shell_args;
static int shell_op(char c) { return c=='|' || c=='<' || c=='>' || c=='&' || c==';'; }
static int parse_clause(const char **input,Pipeline *p,int *separator,int status) {
    const char *s=*input; *separator=SEP_END;
    memset(p,0,sizeof(*p)); p->n=1; usize used=0; int dest=0;
    while (*s) {
        while (*s==' ' || *s=='\t' || *s=='\r') ++s;
        if(*s=='#') while(*s && *s!='\n') ++s;
        if(!*s) break;
        Command *c=&p->s[p->n-1];
        if(*s=='\n') {
            ++s; if(dest) return 0;
            if(c->ac) { *separator=SEP_NEXT; break; }
            continue;
        }
        if(shell_op(*s)) {
            int op=*s++; if(dest) return 0;
            if(op==';' || op=='&' || (op=='|' && *s=='|')) {
                if(!c->ac) return 0;
                if(op=='|' || (op=='&' && *s=='&')) { ++s; *separator=op=='|'?SEP_OR:SEP_AND; }
                else { p->background=op=='&'; *separator=SEP_NEXT; }
                break;
            }
            if(op=='|') { if(!c->ac || p->n==STAGES) return 0; ++p->n; }
            else {
                if ((op=='<' && c->in) || (op=='>' && c->out)) return 0;
                dest=op; if(op=='>' && *s=='>') { ++s; c->append=1; }
            }
            continue;
        }
        usize begin=used; char quote=0;
        while (*s && (quote || (!shell_op(*s) && *s!=' ' && *s!='\t' && *s!='\r' && *s!='\n'))) {
            char ch=*s++;
            if(!quote && (ch=='\'' || ch=='"')) { quote=ch; continue; }
            if(quote && ch==quote) { quote=0; continue; }
            if(ch=='\\' && quote!='\'') { if(!*s) return 0; ch=*s++; }
            else if(ch=='$' && quote!='\'') {
                char num[24]; const char *v=NIL;
                if(*s=='?' || *s=='$' || *s=='#') {
                    decimal(num,*s=='?'?(u32)status:*s=='$'?shell_args.pid:shell_args.n); v=num;
                } else if(*s=='0') v=shell_args.zero;
                else if(*s>='1' && *s<='9') {
                    u32 pos=(u32)(*s-'1'); v=pos<shell_args.n?shell_args.args[pos]:"";
                }
                if(v) {
                    usize k=slen(v); if(k>=sizeof(p->words)-used) return 0;
                    memcpy(p->words+used,v,k); used+=k; ++s; continue;
                }
            }
            if(used+1>=sizeof(p->words)) return 0;
            p->words[used++]=ch;
        }
        if(quote || used>=sizeof(p->words) || used-begin>=ARG_CAP) return 0;
        p->words[used++]=0; char *word=p->words+begin;
        if(dest=='<') c->in=word; else if(dest=='>') c->out=word;
        else { if(c->ac==ARG_COUNT) return 0; c->av[c->ac++]=word; }
        dest=0;
    }
    *input=s; return !dest && (p->s[p->n-1].ac || (p->n==1 && !used));
}
static void install_fd(int from, int to) {
    i64 r=U(S_DUP2,from,to,0); if(r<0) uexit(error("dup2",r));
    if(from!=to) U(S_CLOSE,from,0,0);
}
static void redirect(const char *path, int fd, int flags) {
    i64 r=U(S_OPEN,path,flags,0); if(r<0) uexit(error(path,r));
    install_fd((int)r,fd);
}
static void run_cmd(Command *c) NORETURN;
static void run_cmd(Command *c) {
    if(c->in) redirect(c->in,0,O_READ);
    if(c->out) redirect(c->out,1,O_WRITE|O_CREATE|(c->append?O_APPEND:O_TRUNC));
    run_argv(c->ac,c->av);
}
static void run_argv(int ac,char **av) {
    if(same(av[0],"rt")) {
        u64 hart,budget,period;
        if(ac<5 || !parse_num(av[1],&hart) || !parse_num(av[2],&budget) || !parse_num(av[3],&period))
            uexit(error("rt HART BUDGET_US PERIOD_US CMD",-E_INVAL));
        i64 e=sc(S_RESERVE,0,hart,budget,period); if(e<0) uexit(error("admission",e));
        av+=4; ac-=4;
    }
    U(S_TASKNAME,av[0],0,0);
    stdout_error=0; text_out.used=0; text_out.enabled=1;
    int rc=builtin(ac,av);
    flush_text(); text_out.enabled=0;
    if(rc>=0) {
        if(!rc && stdout_error<0) rc=stdout_error==-E_PIPE?1:error("stdout",stdout_error);
        uexit(rc);
    }
    char path[PATH_CAP]; const char *name=av[0]; int slash=0;
    for(const char *s=name;*s;++s) slash|=*s=='/';
    if(!slash) { strput(path,sizeof(path),"/bin/"); strput(path+5,sizeof(path)-5,name); name=path; }
    i64 r=U(S_EXEC,name,av,0); error(name,r); uexit(r==-E_NOENT?127:126);
}
static int launch(Pipeline *p,int session_owner) {
    int ids[STAGES], started=0, group=0, prev=-1;
    for(int i=0;i<p->n;++i) {
        int f[2]={-1,-1};
        if(i+1<p->n) { i64 r=U(S_PIPE,f,0,0); if(r<0) { error("pipe",r); break; } }
        i64 pid=U(S_FORK,(session_owner || p->background)?(group?group:-1):0,0,0);
        if(pid<0) {
            error("fork",pid); if(f[0]>=0) { U(S_CLOSE,f[0],0,0); U(S_CLOSE,f[1],0,0); } break;
        }
        if(!pid) {
            if(f[0]>=0) U(S_CLOSE,f[0],0,0);
            if(prev>=0) install_fd(prev,0);
            else if(p->background && !p->s[i].in) redirect("/dev/null",0,O_READ);
            if(f[1]>=0) install_fd(f[1],1);
            run_cmd(&p->s[i]);
        }
        ids[started++]=(int)pid;
        if(!group) { group=(int)pid; if(session_owner && !p->background) U(S_FOREGROUND,group,0,0); }
        if(prev>=0) U(S_CLOSE,prev,0,0);
        if(f[1]>=0) U(S_CLOSE,f[1],0,0);
        prev=f[0];
    }
    if(prev>=0) U(S_CLOSE,prev,0,0);
    if(p->background && started==p->n) { field("[group ",group); say(1,"]\n"); return 0; }
    if(started!=p->n) for(int i=0;i<started;++i) U(S_KILL,ids[i],0,0);
    int status=1;
    for(int i=0;i<started;++i) {
        i64 r=U(S_WAIT,ids[i],&status,0); if(r<0) status=error("wait",r);
    }
    if(session_owner && !p->background) U(S_FOREGROUND,1,0,0);
    return started==p->n?status:1;
}
typedef struct { int fd,shared_input; usize at,n; char block[IO_CHUNK]; } Reader;
static i64 shell_line(Reader *r,char line[512],int terminal) {
    if(terminal) {
        i64 n=U(S_READ,r->fd,line,511); if(n<=0) return n;
        if(line[n-1]=='\n') --n;
        line[n]=0; return 1;
    }
    usize n=0; int err=0,any=0;
    for(;;) {
        if(r->at==r->n) {
            /* A command may read from this very stdin after fork. Do not
             * take bytes belonging to it into the shell's private buffer. */
            i64 k=U(S_READ,r->fd,r->block,r->shared_input?1:sizeof(r->block));
            if(k<0) return k;
            if(!k) break;
            r->at=0; r->n=(usize)k;
        }
        char ch=r->block[r->at++]; any=1; if(ch=='\n') break;
        if(!ch) err=-E_INVAL; else if(n<511) line[n++]=ch; else err=-E_2BIG;
    }
    if(n && line[n-1]=='\r') --n;
    line[n]=0; return err?err:any;
}
static int eval_pipeline(Pipeline *p,int owner,int *leave,int last) {
    Command *c=&p->s[0]; if(!c->ac) return last;
    if(p->n==1 && !c->in && !c->out && !p->background) {
        const char *s=c->av[0];
        if(same(s,"wait") && c->ac==1) {
            int status=0; i64 r;
            do { r=U(S_WAIT,-1,&status,0); } while(r>0);
            return r==-E_CHILD?status:error(s,r);
        }
        if(same(s,"halt") || same(s,"reboot")) {
            int force=c->ac==2 && same(c->av[1],"--discard");
            if(!owner) return error(s,-E_PERM);
            if(c->ac!=1 && !force) return error(s,-E_INVAL);
            VolumeInfo v;
            if(!force && U(S_VOLUME,&v,0,0)==0 && v.changes!=v.durable) {
                i64 e=U(S_SYNC,0,0,0); if(e<0) return error("sync before reset",e);
            }
            return error(s,U(S_RESET,same(s,"reboot"),force,0));
        }
        if(same(s,"exit")) {
            u64 code=(u32)last;
            if(c->ac>2 || (c->ac==2 && (!parse_num(c->av[1],&code) || code>255))) return error(s,-E_INVAL);
            if(owner) { say(2,"init owns the serial session; use halt or reboot\n"); return 1; }
            *leave=1; return (int)code;
        }
    }
    return launch(p,owner);
}
static int evaluate(const char *line,int owner,int *leave,int last) {
    Pipeline p;
    /* Validate syntax before executing the list. The actual width of $?
     * is only known when its clause runs. Expansions remain word data. */
    for(int execute=0;execute<=1;++execute) {
        const char *at=line; int previous=SEP_NEXT;
        for(;;) {
            int next;
            int run=execute && (previous==SEP_NEXT || (previous==SEP_AND && !last) || (previous==SEP_OR && last));
            if(!parse_clause(&at,&p,&next,run?last:0) ||
               (!p.s[0].ac && (previous==SEP_AND || previous==SEP_OR))) {
                say(2,"syntax error or command limit exceeded\n"); return 2;
            }
            if(run) last=eval_pipeline(&p,owner,leave,last);
            if(*leave || next==SEP_END) break;
            previous=next;
        }
    }
    return last;
}
int user_main(int argc, char **argv) {
    shell_args.pid=U(S_GETPID,0,0,0); shell_args.zero=argv[0];
    int owner=shell_args.pid==1,leave=0,last=0;
    if(argc>=2 && same(argv[1],"-c")) {
        if(argc<3) { say(2,"usage: sh -c LIST [NAME ARG...]\n"); return 2; }
        if(argc>=4) { shell_args.zero=argv[3]; shell_args.args=argv+4; shell_args.n=(u32)argc-4; }
        return evaluate(argv[2],owner,&leave,0);
    }
    Reader r={.shared_input=argc<2};
    if(argc>=2) {
        shell_args.zero=argv[1]; shell_args.args=argv+2; shell_args.n=(u32)argc-2;
        i64 fd=U(S_OPEN,argv[1],O_READ|O_CLOEXEC,0); if(fd<0) return error(argv[1],fd);
        r.fd=(int)fd;
    }
    int terminal=argc<2 && U(S_ISATTY,0,0,0)>0;
    if(owner) say(1,"\nCairn RV64  |  serial session  |  type help\n");
    while(!leave) {
        while(U(S_WAIT,-1,0,1)>0) {}
        if(terminal) say(1,"cairn$ ");
        char line[512]; i64 n=shell_line(&r,line,terminal);
        if(n<0) { last=error("sh: input",n); if(n==-E_2BIG || n==-E_INVAL) continue; break; }
        if(!n) { if(owner && terminal) { say(1,"\n"); continue; } break; }
        last=evaluate(line,owner,&leave,last);
    }
    if(argc>=2) U(S_CLOSE,r.fd,0,0);
    return last;
}

#else /* supervisor */

#define HSTACK 32768UL
#define BIT(n) (1UL<<(n))
#define UMIN 0x10000UL
#define UTOP 0x40000000UL
#define ELF_TOP 0x20000000UL
#define STACK_TOP (UTOP-PAGE)
#define STACK_LOW (STACK_TOP-256*1024UL)
#define HEAP_SPAN (64*1024*1024UL)
#define IO_BASE 0xffffffc000000000UL
#define DOWN(a) ((a)&~(PAGE-1))
#define UP(a) (((a)+PAGE-1)&~(PAGE-1))
#define TIME_FOREVER (~0UL)
#define SSTATUS_SPP BIT(8)
#define SSTATUS_USER (BIT(33)|BIT(5))
#define FS_MASK (3UL<<13)
#define FS_CLEAN (2UL<<13)
#define CSR_R(r) ({u64 v_; __asm__ volatile("csrr %0," #r:"=r"(v_)); v_;})
#define CSR_W(r,v) __asm__ volatile("csrw " #r ",%0"::"r"((u64)(v)):"memory")

typedef struct { u64 x[32], pc, status, cause, bad; } Frame;
typedef struct { u64 f[32],fcsr; } FpFile;
_Static_assert(sizeof(FpFile)==264,"F/D register layout");
extern void rv_fp_store(FpFile *),rv_fp_load(const FpFile *);
_Static_assert(sizeof(Frame)==288 && __builtin_offsetof(Frame,pc)==256,"trap layout");
_Static_assert(sizeof(u64)==8 && sizeof(void *)==8,"LP64 required");
_Static_assert(HART_COUNT==8 && HSTACK==(1UL<<15),"assembly stack geometry");
_Static_assert(FD_COUNT<=32,"descriptor flag word");
extern u8 __bss_begin[],__bss_end[],__image_begin[],__image_end[],__ro_begin[],__rw_begin[];
extern u8 __stacks[],__stacks_end[],__init_begin[],__init_end[];
extern void _secondary(void), rv_vector(void);
extern void rv_enter_user(const Frame *,u64) NORETURN;

#define SAVE_X(n) "sd x" #n "," #n "*8(sp)\n"
#define LOAD_X(n) "ld x" #n "," #n "*8(t6)\n"
__asm__(
    ".pushsection .text.entry,\"ax\",@progbits\n.option push\n.option norelax\n"
    ".balign 4\n.globl _start\n_start:\nla t2,boot_main\nj .Lcairn_start\n"
    ".balign 4\n.globl _secondary\n_secondary:\nla t2,secondary_main\n"
    ".Lcairn_start:\ncsrci sstatus,2\ncsrw sie,zero\ncsrw sscratch,zero\n"
    "li t0,8\nbgeu a0,t0,.Lcairn_park\nla gp,__global_pointer$\n"
    "addi t0,a0,1\nslli t0,t0,15\nla sp,__stacks\nadd sp,sp,t0\naddi sp,sp,-16\njr t2\n"
    ".Lcairn_park:\nwfi\nj .Lcairn_park\n.option pop\n.popsection\n"
    ".pushsection .text.trap,\"ax\",@progbits\n.balign 4\n.globl rv_vector\nrv_vector:\n"
    "csrrw sp,sscratch,sp\nbnez sp,.Lfrom_user\n"
    "csrrw sp,sscratch,sp\naddi sp,sp,-288\nsd t0,40(sp)\naddi t0,sp,288\nsd t0,16(sp)\nj .Lsave\n"
    ".Lfrom_user:\naddi sp,sp,-288\nsd t0,40(sp)\ncsrr t0,sscratch\nsd t0,16(sp)\ncsrw sscratch,zero\n"
    ".Lsave:\nsd zero,0(sp)\n"
    SAVE_X(1) SAVE_X(3) SAVE_X(4) SAVE_X(6) SAVE_X(7) SAVE_X(8) SAVE_X(9)
    SAVE_X(10) SAVE_X(11) SAVE_X(12) SAVE_X(13) SAVE_X(14) SAVE_X(15)
    SAVE_X(16) SAVE_X(17) SAVE_X(18) SAVE_X(19) SAVE_X(20) SAVE_X(21)
    SAVE_X(22) SAVE_X(23) SAVE_X(24) SAVE_X(25) SAVE_X(26) SAVE_X(27)
    SAVE_X(28) SAVE_X(29) SAVE_X(30) SAVE_X(31)
    "csrr t0,sepc\nsd t0,256(sp)\ncsrr t0,sstatus\nsd t0,264(sp)\nandi t0,t0,256\n"
    "bnez t0,.Lhave_tp\nld tp,288(sp)\n.Lhave_tp:\n"
    ".option push\n.option norelax\nla gp,__global_pointer$\n.option pop\n"
    "csrr t0,scause\nsd t0,272(sp)\ncsrr t0,stval\nsd t0,280(sp)\n"
    "mv a0,sp\ncall rv_trap_c\nmv t6,sp\nj .Lrestore\n"
    ".balign 4\n.globl rv_enter_user\nrv_enter_user:\ncsrw sscratch,a1\nmv t6,a0\n"
    ".Lrestore:\nld t0,256(t6)\ncsrw sepc,t0\nld t0,264(t6)\ncsrw sstatus,t0\n"
    LOAD_X(1) LOAD_X(2) LOAD_X(3) LOAD_X(4) LOAD_X(5) LOAD_X(6)
    LOAD_X(7) LOAD_X(8) LOAD_X(9) LOAD_X(10) LOAD_X(11) LOAD_X(12)
    LOAD_X(13) LOAD_X(14) LOAD_X(15) LOAD_X(16) LOAD_X(17) LOAD_X(18)
    LOAD_X(19) LOAD_X(20) LOAD_X(21) LOAD_X(22) LOAD_X(23) LOAD_X(24)
    LOAD_X(25) LOAD_X(26) LOAD_X(27) LOAD_X(28) LOAD_X(29) LOAD_X(30) LOAD_X(31)
    "sret\n.popsection\n"
    ".pushsection .initelf,\"a\",@progbits\n.balign 8\n.globl __init_begin\n"
    "__init_begin:\n.incbin \"build/init.elf\"\n.globl __init_end\n__init_end:\n.popsection\n"
);

/* Local assembler ISA selection: unused D instructions do not raise the
 * baseline ISA of the kernel image. Kernel C never uses these registers. */
#define STORE_F(n) "fsd f" #n "," #n "*8(a0)\n"
#define LOAD_F(n)  "fld f" #n "," #n "*8(a0)\n"
#define ALL_F(op) op(0) op(1) op(2) op(3) op(4) op(5) op(6) op(7) \
                  op(8) op(9) op(10) op(11) op(12) op(13) op(14) op(15) \
                  op(16) op(17) op(18) op(19) op(20) op(21) op(22) op(23) \
                  op(24) op(25) op(26) op(27) op(28) op(29) op(30) op(31)
__asm__(".pushsection .text.fp,\"ax\",@progbits\n.option push\n.option arch,+d\n"
        ".balign 4\n.globl rv_fp_store\nrv_fp_store:\n"
        ALL_F(STORE_F) "frcsr t0\nsd t0,256(a0)\nret\n"
        ".balign 4\n.globl rv_fp_load\nrv_fp_load:\nli t0,0x6000\ncsrs sstatus,t0\n"
        ALL_F(LOAD_F) "ld t0,256(a0)\nfscsr t0\nret\n.option pop\n.popsection\n");

typedef struct { i64 error; u64 value; } SbiRet;
static SbiRet sbi(u64 ext,u64 fid,u64 x,u64 y,u64 z) {
    register u64 a0 __asm__("a0")=x,a1 __asm__("a1")=y,a2 __asm__("a2")=z;
    register u64 a6 __asm__("a6")=fid,a7 __asm__("a7")=ext;
    __asm__ volatile("ecall":"+r"(a0),"+r"(a1):"r"(a2),"r"(a6),"r"(a7):"memory");
    return (SbiRet){(i64)a0,a1};
}
enum { SBI_TIME=0x54494d45, SBI_IPI=0x735049, SBI_HSM=0x48534d, SBI_RESET=0x53525354 };
static int sbi_has(u64 ext) { SbiRet s=sbi(0x10,3,ext,0,0); return !s.error && s.value; }
static void timer_at(u64 t) { (void)sbi(SBI_TIME,0,t,0,0); }
static int ipi(u64 mask) { return !mask || !sbi(SBI_IPI,0,mask,0,0).error; }
static u64 ticks(void) { u64 t; __asm__ volatile("rdtime %0":"=r"(t)); return t; }
static void switch_root(u64 root) {
    __asm__ volatile("csrw satp,%0\nsfence.vma zero,zero"::"r"(BIT(63)|(root>>12)):"memory");
}
static volatile u8 *uart;
static void rawchar(u8 c) {
    if(!uart) { (void)sbi(1,0,c,0,0); return; }
    while(!(uart[5]&0x20)) {}
    uart[0]=c;
}
static void kchar(u8 c) { if(c=='\n') rawchar('\r'); rawchar(c); }
static void kputs(const char *s) { while(*s) kchar((u8)*s++); }
static void khex(u64 v) {
    kputs("0x"); for(int n=60;n>=0;n-=4) rawchar("0123456789abcdef"[(v>>n)&15]);
}
static void panic(const char *s) NORETURN;
static void panic(const char *s) {
    __asm__ volatile("csrci sstatus,2":::"memory");
    kputs("\nCAIRN PANIC: "); kputs(s); kputs("  scause="); khex(CSR_R(scause));
    kputs("  sepc="); khex(CSR_R(sepc)); kputs("  stval="); khex(CSR_R(stval)); kputs("\n");
    (void)sbi(SBI_RESET,0,0,1,0);
    for(;;) __asm__ volatile("wfi");
}
static struct { u32 next,owner; } world;
static void lock(void) {
    u32 ticket=__atomic_fetch_add(&world.next,1,__ATOMIC_RELAXED);
    while(__atomic_load_n(&world.owner,__ATOMIC_ACQUIRE)!=ticket) __asm__ volatile("nop");
}
static void unlock(void) {
    u32 t=__atomic_load_n(&world.owner,__ATOMIC_RELAXED);
    __atomic_store_n(&world.owner,t+1,__ATOMIC_RELEASE);
}
static u32 be32(const u8 *p) {
    return (u32)p[0]<<24 | (u32)p[1]<<16 | (u32)p[2]<<8 | p[3];
}
static u64 be64(const u8 *p) { return (u64)be32(p)<<32 | be32(p+4); }
static int fits(u64 off,u64 n,u64 size) { return off<=size && n<=size-off; }
static int cells(const u8 *p,unsigned n,u64 *v) {
    if(n>2) return 0;
    *v=n==2?be64(p):n==1?be32(p):0; return 1;
}
typedef struct { u64 lo,hi; } Span;
static struct {
    u64 ram,ram_end,hz,uart_pa,plic_pa,plic_len,harts,dharts,dtb,dtb_len,rd_lo,rd_hi;
    u32 irq,ndev,intc[HART_COUNT],ctx[HART_COUNT],nres;
    Span res[96];
    struct { u64 pa; u32 irq; } vmmio[16];
    u32 nmmio;
} hw;
static int reserve_span(u64 lo,u64 len) {
    if(!len) return 1;
    if(len>~lo || hw.nres==COUNT(hw.res)) return 0;
    hw.res[hw.nres++]=(Span){lo,lo+len}; return 1;
}
static int strlist(const u8 *p,u32 len,const char *want) {
    for(u32 i=0;i<len;) {
        usize n=nlen((const char *)p+i,len-i);
        if(n==len-i) return 0;
        if(same((const char *)p+i,want)) return 1;
        i+=(u32)n+1;
    }
    return 0;
}
static int legacy_d(const u8 *v,u32 len) {
    if(len<6 || nlen((const char *)v,len)==len || !prefix((const char *)v,"rv64")) return 0;
    const char *s=(const char *)v+4;
    while(*s && *s!='_' && *s!='z' && *s!='x' && *s!='s') {
        char ch=*s++; if(ch=='d' || ch=='g') return 1;
    }
    for(;*s;++s) if(*s=='_' && s[1]=='d' &&
        (!s[2] || s[2]=='_' || (s[2]>='0' && s[2]<='9'))) return 1;
    return 0;
}
typedef struct {
    const char *name;
    const u8 *reg,*ext;
    u32 rl,el,ac,sc,pac,psc,ph,irq,ndev;
    int enabled,children,cpus,cpu,intc,memory,resbus,reserved,chosen,serial,plic,shift,width,has_d,virtio;
} DtNode;
static int dt_reg(const DtNode *n,u32 off,u64 *pa,u64 *len) {
    if(n->pac>2 || n->psc>2) return 0;
    u32 step=4*(n->pac+n->psc);
    return n->reg && step && fits(off,step,n->rl) && cells(n->reg+off,n->pac,pa)
        && cells(n->reg+off+4*n->pac,n->psc,len);
}
static int dt_read(u64 addr) {
    const u8 *b=(const u8 *)addr,*ext=NIL; u32 extlen=0;
    if(!b || (addr&7) || addr>~0UL-40 || be32(b)!=0xd00dfeed) return 0;
    u32 total=be32(b+4);
    if(total<40 || total>4*1024*1024 || addr>~0UL-total) return 0;
    u32 so=be32(b+8),no=be32(b+12),mo=be32(b+16);
    u32 nl=be32(b+32),sl=be32(b+36);
    if(be32(b+20)<17 || be32(b+24)>17 ||
       so<40 || (so&3) || no<40 || mo<40 || (mo&7) || !fits(so,sl,total) ||
       !fits(no,nl,total) || (so<no+nl && no<so+sl) || !fits(mo,16,total)) return 0;
    hw.dtb=addr; hw.dtb_len=total;
    for(unsigned h=0;h<HART_COUNT;++h) hw.ctx[h]=~0U;
    for(u32 m=mo;;m+=16) {
        if(!fits(m,16,total) || (m<so+sl && so<m+16) || (m<no+nl && no<m+16)) return 0;
        u64 a=be64(b+m),l=be64(b+m+8);
        if(!a&&!l) break;
        if(!reserve_span(a,l)) return 0;
    }
    DtNode ns[24]; u32 at=0,depth=0; int ended=0,root_seen=0;
    while(fits(at,4,sl)) {
        u32 tag=be32(b+so+at); at+=4;
        if(tag==1) {
            if(depth==COUNT(ns)) return 0;
            DtNode *p=depth?&ns[depth-1]:NIL,*n=&ns[depth++];
            memset(n,0,sizeof(*n)); n->name=(const char *)b+so+at;
            usize len=nlen(n->name,sl-at); if(len==sl-at) return 0;
            if(!p) { if(root_seen || len) return 0; root_seen=1; }
            else p->children=1;
            at=(u32)((at+len+4)&~3UL);
            n->enabled=!p || p->enabled; n->ac=2; n->sc=1; n->width=1;
            n->pac=p?p->ac:2; n->psc=p?p->sc:1;
            n->cpus=depth==2 && same(n->name,"cpus");
            n->cpu=p && p->cpus && prefix(n->name,"cpu@");
            n->resbus=depth==2 && same(n->name,"reserved-memory");
            n->reserved=p && p->resbus; n->chosen=depth==2 && same(n->name,"chosen");
        } else if(tag==3) {
            if(!depth || ns[depth-1].children || !fits(at,8,sl)) return 0;
            u32 len=be32(b+so+at),key=be32(b+so+at+4); at+=8;
            if(!fits(at,len,sl) || key>=nl || nlen((const char *)b+no+key,nl-key)==nl-key) return 0;
            DtNode *n=&ns[depth-1]; const u8 *v=b+so+at; const char *k=(const char *)b+no+key;
            at=(at+len+3)&~3U;
            if(same(k,"#address-cells")) { if(len!=4) return 0; n->ac=be32(v); }
            else if(same(k,"#size-cells")) { if(len!=4) return 0; n->sc=be32(v); }
            else if(n->resbus && same(k,"ranges") && len) return 0;
            else if(same(k,"reg")) { n->reg=v; n->rl=len; }
            else if(same(k,"status")) n->enabled &= strlist(v,len,"okay") || strlist(v,len,"ok");
            else if(same(k,"device_type")) n->memory=strlist(v,len,"memory");
            else if(n->cpu && same(k,"riscv,isa")) n->has_d|=legacy_d(v,len);
            else if(n->cpu && same(k,"riscv,isa-extensions")) n->has_d|=strlist(v,len,"d");
            else if(same(k,"compatible")) {
                n->serial=strlist(v,len,"ns16550a"); n->intc=strlist(v,len,"riscv,cpu-intc");
                n->plic=strlist(v,len,"riscv,plic0") || strlist(v,len,"sifive,plic-1.0.0");
                n->virtio=strlist(v,len,"virtio,mmio");
            } else if(same(k,"phandle") && len==4) n->ph=be32(v);
            else if(same(k,"interrupts") && len>=4) n->irq=be32(v);
            else if(same(k,"riscv,ndev") && len==4) n->ndev=be32(v);
            else if(same(k,"interrupts-extended")) { n->ext=v; n->el=len; }
            else if(same(k,"reg-shift") && len==4) n->shift=(int)be32(v);
            else if(same(k,"reg-io-width") && len==4) n->width=(int)be32(v);
            else if(n->cpus && same(k,"timebase-frequency") && len==4) hw.hz=be32(v);
            else if(n->chosen && same(k,"linux,initrd-start") && (len==4 || len==8)) cells(v,len/4,&hw.rd_lo);
            else if(n->chosen && same(k,"linux,initrd-end") && (len==4 || len==8)) cells(v,len/4,&hw.rd_hi);
        } else if(tag==2) {
            if(!depth) return 0;
            DtNode *n=&ns[--depth],*p=depth?&ns[depth-1]:NIL; u64 pa=0,len=0;
            if(!n->enabled) continue;
            if(n->intc && p && p->cpu && dt_reg(p,0,&pa,&len) && pa<HART_COUNT) hw.intc[pa]=n->ph;
            if((n->reserved || n->memory) && (!n->reg || !n->rl || !n->pac || n->pac>2 ||
               !n->psc || n->psc>2 || n->rl%(4*(n->pac+n->psc)))) return 0;
            if(n->pac>2 || n->psc>2) continue;
            for(u32 off=0;dt_reg(n,off,&pa,&len);off+=4*(n->pac+n->psc)) {
                if(len>~pa) return 0;
                if(n->memory && pa<=(u64)__image_begin && (u64)__image_end<=pa+len) {
                    hw.ram=pa; hw.ram_end=pa+len;
                }
                if(n->reserved && !reserve_span(pa,len)) return 0;
                if(off) continue;
                if(n->cpu && pa<HART_COUNT) { hw.harts|=BIT(pa); if(n->has_d) hw.dharts|=BIT(pa); }
                if(n->serial && !n->shift && n->width==1 && len>=8) { hw.uart_pa=pa; hw.irq=n->irq; }
                if(n->plic) { hw.plic_pa=pa; hw.plic_len=len; hw.ndev=n->ndev; ext=n->ext; extlen=n->el; }
                if(n->virtio && !(pa&3) && pa<BIT(30) && len>=0x108 && len<=BIT(30)-pa &&
                   hw.nmmio<COUNT(hw.vmmio)) {
                    hw.vmmio[hw.nmmio].pa=pa; hw.vmmio[hw.nmmio++].irq=n->irq;
                }
            }
        } else if(tag==4) continue;
        else if(tag==9) { ended=root_seen && !depth; break; }
        else return 0;
    }
    if(!ended || !hw.ram_end || !hw.uart_pa || hw.uart_pa>BIT(30)-8 ||
       hw.hz<1000 || hw.hz>1000000000) return 0;
    for(u32 j=0;!(extlen%8) && j<extlen;j+=8) if(be32(ext+j+4)==9)
        for(u32 h=0;h<HART_COUNT;++h) if(hw.intc[h] && hw.intc[h]==be32(ext+j)) hw.ctx[h]=j/8;
    if(!reserve_span(addr,total)) return 0;
    if(hw.rd_lo || hw.rd_hi) {
        if(hw.rd_hi<=hw.rd_lo || hw.rd_lo<hw.ram || hw.rd_hi>hw.ram_end ||
           (hw.rd_lo<(u64)__image_end && hw.rd_hi>(u64)__image_begin) ||
           (hw.rd_lo<addr+total && hw.rd_hi>addr) ||
           !reserve_span(hw.rd_lo,hw.rd_hi-hw.rd_lo)) return 0;
    }
    return 1;
}

/* Three bitmap levels cover 64^3 frames. Allocation has a fixed search
 * cost independent of fragmentation. Reserved frames cannot be released. */
#define MAX_PAGES (64U*64U*64U)
#define PINNED 0xffffU
static struct {
    u16 refs[MAX_PAGES];
    u64 leaf[MAX_PAGES/64], mid[64], top, pages, free, reserved;
} phys;
static unsigned firstbit(u64 v) {
    /* All callers supply a nonempty mask. RV64IMAC has MUL but not CTZ;
     * this de Bruijn index avoids six narrowing branches or a libcall. */
    static const u8 pos[64]={
        0,1,48,2,57,49,28,3,61,58,50,42,38,29,17,4,62,55,59,36,53,51,43,22,45,39,33,30,24,18,12,5,
        63,47,56,27,60,41,37,16,54,35,52,21,44,32,23,11,46,26,40,15,34,20,31,10,25,14,19,9,13,8,7,6
    };
    return pos[((v&-v)*0x03f79d71b4cb0a89UL)>>58];
}
static void mark_free(u32 i) {
    u32 word=i>>6, group=word>>6;
    phys.leaf[word]|=BIT(i&63); phys.mid[group]|=BIT(word&63); phys.top|=BIT(group);
    ++phys.free;
}
static void boot_free_run(u32 first,u32 end) {
    while(first<end) {
        u32 word=first>>6,group=word>>6,bit=first&63;
        u32 n=(u32)smaller(end-first,64-bit);
        phys.leaf[word]|=(~0UL>>(64-n))<<bit;
        phys.mid[group]|=BIT(word&63); phys.top|=BIT(group);
        phys.free+=n; first+=n;
    }
}
static void phys_boot(void) {
    if((hw.ram&(PAGE-1)) || (hw.ram_end&(PAGE-1)) || hw.ram<UTOP ||
       hw.ram_end>BIT(38) || hw.ram_end-hw.ram>(u64)MAX_PAGES*PAGE)
        panic("unsupported RAM bank: need aligned RAM of at most 1 GiB");
    phys.pages=(hw.ram_end-hw.ram)/PAGE;
    for(u32 i=1;i<hw.nres;++i) {
        Span s=hw.res[i]; u32 j=i;
        while(j && hw.res[j-1].lo>s.lo) { hw.res[j]=hw.res[j-1]; --j; }
        hw.res[j]=s;
    }
    u32 at=(u32)(((u64)__image_end-hw.ram)/PAGE);
    memset(phys.refs,0xff,at*sizeof(*phys.refs));
    for(u32 i=0;i<hw.nres;++i) {
        u64 lo=larger(hw.ram,hw.res[i].lo),hi=smaller(hw.ram_end,hw.res[i].hi);
        if(lo>=hi) continue;
        u32 start=(u32)((lo-hw.ram)/PAGE),end=(u32)((UP(hi)-hw.ram)/PAGE);
        if(end<=at) continue;
        if(at<start) { boot_free_run(at,start); at=start; }
        memset(phys.refs+at,0xff,(end-at)*sizeof(*phys.refs)); at=end;
    }
    boot_free_run(at,(u32)phys.pages); phys.reserved=phys.pages-phys.free;
}
static int reclaim_cache_page(void);
/* Raw frames are private until their caller has overwritten every byte. */
static u64 page_alloc_raw(void) {
    if(!phys.top && !reclaim_cache_page()) return 0;
    unsigned g=firstbit(phys.top), w=g*64+firstbit(phys.mid[g]), b=firstbit(phys.leaf[w]);
    u32 i=w*64+b;
    phys.leaf[w]&=~BIT(b);
    if(!phys.leaf[w]) { phys.mid[g]&=~BIT(w&63); if(!phys.mid[g]) phys.top&=~BIT(g); }
    if(phys.refs[i] || !phys.free) panic("physical allocator invariant");
    phys.refs[i]=1; --phys.free;
    return hw.ram+(u64)i*PAGE;
}
static u64 page_alloc(void) {
    u64 pa=page_alloc_raw(); if(pa) memset((void *)pa,0,PAGE); return pa;
}
static u16 *page_refs(u64 pa) {
    if((pa&(PAGE-1)) || pa<hw.ram || pa>=hw.ram_end) panic("non-frame reference");
    u16 *r=&phys.refs[(pa-hw.ram)/PAGE];
    if(!*r || *r==PINNED) panic("reference to free or reserved frame");
    return r;
}
static void page_get(u64 pa) {
    u16 *r=page_refs(pa); if(*r==PINNED-1) panic("frame reference overflow"); ++*r;
}
static void page_put(u64 pa) {
    u16 *r=page_refs(pa); if(!--*r) mark_free((u32)((pa-hw.ram)/PAGE));
}

enum { V_V=1, V_R=2, V_W=4, V_X=8, V_U=16, V_G=32, V_A=64, V_D=128, V_COW=256, V_SHARED=512 };
#define V_LEAF (V_R|V_W|V_X)
static u64 kroot;
/* This dedicated, kernel-read-only page is never part of the allocator.
 * No number of zero aliases or forks consumes a finite frame refcount. */
static const u8 demand_zero[PAGE] __attribute__((aligned(PAGE)));
static u64 pte_pa(u64 e) { return (e>>10)<<12; }
static void leaf_put(u64 e) { u64 pa=pte_pa(e); if(pa!=(u64)demand_zero) page_put(pa); }
static u64 pte(u64 pa,u64 flags) { return (pa>>12)<<10 | flags; }
static u64 *pt_slot(u64 root,u64 va,int level,int create) {
    u64 *tab=(u64 *)root,*new_link=NIL;
    for(int l=2;l>level;--l) {
        u64 *s=tab+((va>>(12+9*l))&511);
        if(!(*s&V_V)) {
            if(!create) return NIL;
            u64 child=page_alloc();
            if(!child) {
                /* Sv39 has at most two intermediate allocations per walk. */
                if(new_link) { page_put(pte_pa(*new_link)); *new_link=0; }
                return NIL;
            }
            *s=pte(child,V_V);
            new_link=s;
        } else if(*s&V_LEAF) return NIL;
        tab=(u64 *)pte_pa(*s);
    }
    return tab+((va>>(12+9*level))&511);
}
static void kspan(u64 va,u64 pa,u64 end,u64 flags) {
    while(pa<end) {
        int l=0;
        if(!((pa|va)&(BIT(30)-1)) && end-pa>=BIT(30)) l=2;
        else if(!((pa|va)&(BIT(21)-1)) && end-pa>=BIT(21)) l=1;
        u64 *s=pt_slot(kroot,va,l,1); if(!s || *s) panic("kernel mapping collision or OOM");
        *s=pte(pa,V_V|V_A|V_D|V_G|flags);
        u64 step=BIT(12+9*l); va+=step; pa+=step;
    }
}
static void vm_boot(void) {
    kroot=page_alloc(); if(!kroot) panic("no frame for kernel root");
    kspan(hw.ram,hw.ram,(u64)__image_begin,V_R|V_W);
    kspan((u64)__image_begin,(u64)__image_begin,(u64)__ro_begin,V_R|V_X);
    kspan((u64)__ro_begin,(u64)__ro_begin,(u64)__rw_begin,V_R);
    kspan((u64)__rw_begin,(u64)__rw_begin,(u64)__stacks,V_R|V_W);
    for(u32 h=0;h<HART_COUNT;++h) {
        u64 base=(u64)__stacks+(u64)h*HSTACK;
        kspan(base+PAGE,base+PAGE,base+HSTACK,V_R|V_W);
    }
    kspan((u64)__stacks_end,(u64)__stacks_end,hw.ram_end,V_R|V_W);
    kspan(IO_BASE,0,BIT(30),V_R|V_W);
    switch_root(kroot);
    uart=(volatile u8 *)(IO_BASE+hw.uart_pa);
    if(CSR_R(satp)>>60!=8) panic("Sv39 unavailable");
}
static u64 user_root(void) {
    u64 r=page_alloc_raw(); if(r) memcpy((void *)r,(void *)kroot,PAGE); return r;
}
static void drop_tree(u64 pa,int level) {
    u64 *t=(u64 *)pa;
    for(unsigned i=0;i<512;++i) if(t[i]&V_V) {
        if(!level) {
            if(!(t[i]&V_U) || !(t[i]&V_LEAF)) panic("bad private leaf");
            leaf_put(t[i]);
        } else {
            if(t[i]&V_LEAF) panic("superpage in private tree");
            drop_tree(pte_pa(t[i]),level-1);
        }
    }
    page_put(pa);
}
static void user_drop(u64 root) {
    if(!root) return;
    u64 e=*(u64 *)root;
    if(e&V_V) drop_tree(pte_pa(e),1);
    page_put(root);
}
static int map_taken(u64 root,u64 va,u64 pa,u64 flags) {
    if(va<UMIN || va>=UTOP || ((va|pa)&(PAGE-1))) panic("bad user map");
    u64 *s=pt_slot(root,va,0,1);
    if(!s || *s) return 0;
    *s=pte(pa,flags|V_V|V_U|V_A|V_D); return 1;
}
static u64 map_zero(u64 root,u64 va,u64 flags) {
    u64 pa=page_alloc(); if(!pa) return 0;
    if(!map_taken(root,va,pa,flags)) { page_put(pa); return 0; }
    return pa;
}
static int map_private_zero(u64 root,u64 base,u64 limit,u64 flags,u64 perm) {
    if(perm==V_W || (flags&V_X)) return map_zero(root,base,flags)?0:-E_NOMEM;
    u64 *s=pt_slot(root,base,0,1); if(!s) return -E_NOMEM;
    u64 leaf=pte((u64)demand_zero,V_V|V_U|V_A|V_R|((flags&V_W)?V_COW:0));
    /* Stay inside this VMA and leaf table; never replace an existing
     * private page. No speculative data frames are needed. */
    u64 end=larger(base+PAGE,DOWN(limit));
    u32 n=(u32)smaller(16,smaller((end-base)/PAGE,512-(base/PAGE%512)));
    for(u32 i=0;i<n;++i) if(!s[i]) s[i]=leaf;
    return 0;
}
static u64 clone_cow(u64 src,int *changed) {
    *changed=0;
    u64 dst=user_root(); if(!dst) return 0;
    u64 l2=*(u64 *)src; if(!(l2&V_V)) return dst;
    u64 *mid=(u64 *)pte_pa(l2),*child=(u64 *)page_alloc();
    if(!child) { page_put(dst); return 0; }
    *(u64 *)dst=pte((u64)child,V_V);
    /* Reserve all page tables before taking references or revoking writes.
     * After that, cloning and downgrading need just one pass over leaves. */
    for(u32 i=0;i<512;++i) if(mid[i]&V_V) {
        u64 tab=page_alloc(); if(!tab) { user_drop(dst); return 0; }
        child[i]=pte(tab,V_V);
    }
    for(u32 i=0;i<512;++i) if(mid[i]&V_V) {
        u64 *tab=(u64 *)pte_pa(mid[i]),*copy=(u64 *)pte_pa(child[i]);
        for(u32 j=0;j<512;++j) if(tab[j]&V_V) {
            u64 e=tab[j];
            if((e&(V_W|V_SHARED))==V_W) { e=tab[j]=(e&~V_W)|V_COW; *changed=1; }
            if(pte_pa(e)!=(u64)demand_zero) page_get(pte_pa(e));
            copy[j]=e;
        }
    }
    return dst;
}

typedef struct File File;
#define MAP_BASE 0x28000000UL
#define MAP_END  0x38000000UL
_Static_assert(OBJECT_BYTES/PAGE==PAGE/sizeof(u64),"one page of object frame pointers");
typedef struct {
    u64 id,len,table,origin;
    const u8 *image;
    u32 refs;
} VmObject;
typedef struct { u64 lo,hi,offset,flags; VmObject *obj; } Region;
typedef struct { u64 lo,hi,offset,flags,first_byte,file_end; } LoadRange;
typedef struct { u64 sid,revision,code; u32 recent; } AsidSlot;
typedef struct {
    u64 content,length;
    const u8 *bytes;
    VmObject *frozen;
    u32 refs;
} ExecView;
static ExecView views[TASK_COUNT+1];
typedef struct { u64 budget,period,left,end,ppm,hart,throttles; } Contract;
enum { W_NONE,W_REPLAY,W_FUTEX,W_POLL,W_SYNC,W_SCRUB };
static VmObject objects[128];
static u64 object_serial;
static VmObject *object_new(u64 bytes) {
    if(!bytes || bytes>OBJECT_BYTES) return NIL;
    for(u32 i=0;i<COUNT(objects);++i) if(!objects[i].refs) {
        if(!++object_serial) panic("VM object id exhausted");
        VmObject *o=&objects[i]; *o=(VmObject){.id=object_serial,.len=bytes,.refs=1}; return o;
    }
    return NIL;
}
static void object_put(VmObject *o) {
    if(!o) return;
    if(!o->refs) panic("bad VM object reference");
    if(--o->refs) return;
    u64 *t=(u64 *)o->table;
    if(t) {
        for(u32 i=0;i<UP(o->len)/PAGE;++i) if(t[i]) page_put(t[i]);
        page_put(o->table);
    }
    memset(o,0,sizeof(*o));
}
static u64 object_resident(const VmObject *o,u64 offset) {
    return o->table?((const u64 *)o->table)[offset/PAGE]:0;
}
static u64 object_copy_page(const VmObject *o,u64 offset) {
    u64 backing=object_resident(o,offset);
    const u8 *src=backing?(const u8 *)backing:o->image?o->image+offset:NIL;
    u64 n=backing?PAGE:src?smaller(PAGE,o->len-offset):0;
    u64 pa=n==PAGE?page_alloc_raw():page_alloc();
    if(pa && n) memcpy((void *)pa,src,n);
    return pa;
}
static u64 object_page(VmObject *o,u64 offset) {
    if(offset>=o->len) return 0;
    int new_table=!o->table;
    if(new_table && !(o->table=page_alloc())) return 0;
    u64 *slot=(u64 *)o->table+(offset>>12);
    if(!*slot) {
        u64 pa=object_copy_page(o,offset);
        if(!pa) {
            if(new_table) { page_put(o->table); o->table=0; }
            return 0;
        }
        *slot=pa;
    }
    return *slot;
}
static void view_put(ExecView *v) {
    if(!v) return;
    if(!v->refs) panic("bad executable view reference");
    if(!--v->refs) { object_put(v->frozen); memset(v,0,sizeof(*v)); }
}
static void view_read(ExecView *v,u64 off,void *dst,u64 n) {
    if(!fits(off,n,v->length)) panic("ELF slice outside validated view");
    if(v->bytes) { memcpy(dst,v->bytes+off,n); return; }
    u8 *d=dst; u64 *pages=(u64 *)v->frozen->table;
    while(n) {
        u64 delta=off&(PAGE-1),k=smaller(n,PAGE-delta),pa=pages?pages[off/PAGE]:0;
        if(pa) memcpy(d,(void *)(pa+delta),k); else memset(d,0,k);
        d+=k; off+=k; n-=k;
    }
}

/* Cache keys include the exact valid span within the page: the prefix
 * before p_vaddr and the BSS suffix must never expose neighboring file
 * bytes. Cache references are independent of both PTEs and inode names. */
#define TEXT_SETS 64
#define TEXT_WAYS 8
typedef struct { u64 content,offset,pa; u16 begin,n; u8 recent; } TextPage;
static struct {
    TextPage pages[TEXT_SETS][TEXT_WAYS];
    u8 hand[TEXT_SETS];
    u32 scan;
} text_cache;
static void cache_release(TextPage *e) {
    u64 pa=e->pa; e->pa=0; page_put(pa);
}
static int reclaim_cache_page(void) {
    for(u32 n=0;n<2*TEXT_SETS*TEXT_WAYS;++n) {
        u32 i=text_cache.scan++%(TEXT_SETS*TEXT_WAYS);
        TextPage *e=&text_cache.pages[i/TEXT_WAYS][i%TEXT_WAYS];
        if(!e->pa || *page_refs(e->pa)!=1) continue;
        if(e->recent) { e->recent=0; continue; }
        cache_release(e); return 1;
    }
    return 0;
}
static u64 text_template(ExecView *v,u64 offset,u32 first,u32 n) {
    u64 hash=v->content*0x9e3779b97f4a7c15UL^(offset>>12)*0xbf58476d1ce4e5b9UL^offset^((u64)first<<9)^n;
    u32 set=(u32)(hash^(hash>>32))&(TEXT_SETS-1); TextPage *ways=text_cache.pages[set];
    for(u32 j=0;j<TEXT_WAYS;++j) {
        TextPage *e=ways+j;
        if(e->pa && e->content==v->content && e->offset==offset && e->begin==first && e->n==n) {
            e->recent=1; page_get(e->pa); return e->pa;
        }
    }
    u64 pa=n==PAGE?page_alloc_raw():page_alloc(); if(!pa) return 0;
    view_read(v,offset,(void *)(pa+first),n);
    TextPage *victim=NIL;
    for(u32 j=0;j<TEXT_WAYS;++j) if(!ways[j].pa) { victim=ways+j; break; }
    while(!victim) {
        TextPage *e=ways+(text_cache.hand[set]++%TEXT_WAYS);
        if(!e->recent) victim=e; else e->recent=0;
    }
    if(victim->pa) cache_release(victim);
    *victim=(TextPage){v->content,offset,pa,(u16)first,(u16)n,1};
    page_get(pa); return pa;
}
static int load_image_page(u64 root,ExecView *v,const LoadRange *r,u64 base,u64 perm) {
    u64 flags=(r->flags&M_READ?V_R:0)|(r->flags&M_WRITE?V_W:0)|(r->flags&MAP_EXEC?V_X:0);
    if(!(flags&perm)) return -E_FAULT;
    u64 from=larger(base,r->first_byte),end=smaller(base+PAGE,r->file_end);
    if(end<=from) return map_private_zero(root,base,base+PAGE,flags,perm);
    u32 begin=(u32)(from-base),n=(u32)(end-from); u64 off=r->offset+(from-r->lo),pa;
    if(perm==V_W) {
        pa=n==PAGE?page_alloc_raw():page_alloc(); if(pa) view_read(v,off,(void *)(pa+begin),n);
    } else {
        pa=text_template(v,off,begin,n);
        if(flags&V_W) flags=(flags&~V_W)|V_COW;
    }
    if(!pa) return -E_NOMEM;
    if(!map_taken(root,base,pa,flags)) { page_put(pa); return -E_NOMEM; }
    return 0;
}
typedef struct Task {
    Frame f;
    FpFile fp;
    u64 root,heap_base,brk,vr,cpu_ticks,affinity,wake,fp_tag,runs;
    File *fds[FD_COUNT];
    Region region[VMA_CAP];
    LoadRange image[32];
    ExecView *executable;
    u64 space_id,vm_revision,code_revision;
    u8 asid_hint[HART_COUNT];
    u32 images;
    Contract rt;
    ProfileInfo profile;
    u64 prof_period,prof_left,rt_hold;
    PollItem poll[POLL_CAP];
    u64 wait_key,poll_user,poll_limit;
    u32 regions,wait_kind,timer_slot,poll_n;
    void *channel;
    i32 pid,parent,group,exit_code,killed;
    u32 state,weight,last_hart,cloexec;
    char name[32];
} Task;
typedef struct {
    Task *running;
    u64 id,landing,started,turns,migrations,user_ticks,idle_ticks,idle_since,
        timers,ipis,external,fp_tag,fp_loads,fp_saves;
    i32 last_pid;
    u32 run_weight;
    AsidSlot translation[32];
    u32 asids,hand;
    u64 tlb_hits,tlb_installs,tlb_selective,tlb_full,i_fences;
    u64 armed,pool_end,pool_left,pool_spent,pool_empty;
} Cpu;
static Task tasks[TASK_COUNT];
static Cpu cpus[HART_COUNT];
static u64 boot_hart,boot_tick,online,idle,nudged,vr_floor,dispatches,cow_count,lazy_count,retired_ticks;
static u32 boot_gate;
static int ipi_ok,fp_ok;
static u64 fp_serial;
static u64 space_serial;
static Cpu *local(void) { Cpu *p; __asm__ volatile("mv %0,tp":"=r"(p)); return p; }
static void bind_cpu(u64 h) {
    Cpu *c=&cpus[h]; c->id=h; c->landing=(u64)__stacks+(h+1)*HSTACK-16;
    *(Cpu **)c->landing=c;
    __asm__ volatile("mv tp,%0"::"r"(c):"memory");
}
static void new_space(Task *p) {
    if(!++space_serial) panic("address-space identity exhausted");
    p->space_id=space_serial; p->vm_revision=p->code_revision=1;
}
static void vm_changed(Task *p) { if(!++p->vm_revision) new_space(p); }
static void probe_asids(Cpu *c) {
    u64 saved=CSR_R(satp),mask=0xffffUL<<44;
    CSR_W(satp,saved|mask); u64 accepted=(CSR_R(satp)>>44)&0xffff;
    CSR_W(satp,saved); __asm__ volatile("sfence.vma zero,zero":::"memory");
    c->asids=(u32)smaller(accepted,COUNT(c->translation));
}
typedef struct { u64 satp,asid; int flush,insn; } SwitchPlan;
static SwitchPlan translation_plan(Cpu *c,Task *p) {
    SwitchPlan a={BIT(63)|(p->root>>12),0,1,1};
    if(!c->asids) { ++c->tlb_full; ++c->i_fences; return a; }
    /* A space can have only one slot on this hart. Eviction need not
     * update another task: validate its hint against the full identity. */
    u32 i=p->asid_hint[c->id];
    if(i>=c->asids || c->translation[i].sid!=p->space_id) {
        for(;;) {
            i=c->hand; c->hand=(c->hand+1)%c->asids;
            if(!c->translation[i].sid || !c->translation[i].recent) break;
            c->translation[i].recent=0;
        }
        c->translation[i].sid=p->space_id; p->asid_hint[c->id]=(u8)i;
        ++c->tlb_installs; ++c->i_fences;
    } else {
        a.insn=c->translation[i].code!=p->code_revision;
        if(a.insn) ++c->i_fences;
        a.flush=c->translation[i].revision!=p->vm_revision;
        if(!a.flush) ++c->tlb_hits;
    }
    c->translation[i].recent=1; c->translation[i].revision=p->vm_revision; c->translation[i].code=p->code_revision;
    a.asid=i+1; a.satp|=a.asid<<44; if(a.flush) ++c->tlb_selective; return a;
}
static void translation_enter(SwitchPlan a) {
    CSR_W(satp,a.satp);
    if(a.flush) {
        if(a.asid) __asm__ volatile("sfence.vma zero,%0"::"r"(a.asid):"memory");
        else __asm__ volatile("sfence.vma zero,zero":::"memory");
    }
    if(a.insn) __asm__ volatile("fence.i":::"memory");
}
static void translation_kernel(Cpu *c) {
    if(c->asids) CSR_W(satp,BIT(63)|(kroot>>12));
    else switch_root(kroot);
}
static u64 to_us(u64 t) { return t/hw.hz*1000000+(t%hw.hz)*1000000/hw.hz; }
static u64 ms_ticks(u64 ms) { return (ms*hw.hz+999)/1000; }
static u64 us_ticks(u64 us) {
    return us/1000000*hw.hz+((us%1000000)*hw.hz+999999)/1000000;
}
static int valid_timeout(u64 us) { return us==FOREVER_US || us<=86400000000UL; }
static Event journal[256];
static u64 event_seq;
static void record(u16 ev,i32 pid,u64 value) {
    u64 s=event_seq++; Event *e=&journal[s%COUNT(journal)];
    *e=(Event){s+1,to_us(ticks()-boot_tick),value,pid,(u16)local()->id,ev};
}
static int user_span(u64 va,u64 n) { return va>=UMIN && va<UTOP && n<=UTOP-va; }
static u64 fresh_fp_tag(void) {
    if(fp_serial==~0UL) panic("floating-point version space exhausted");
    return ++fp_serial;
}
static int fetch_insn_half(Task *p,u64 pc,u16 *half) {
    if((pc&1) || !user_span(pc,2)) return 0;
    u64 *slot=pt_slot(p->root,pc,0,0),need=V_V|V_U|V_X;
    if(!slot || (*slot&need)!=need) return 0;
    /* Even halfword addresses never straddle pages. Two independent fetches
     * handle a 32-bit instruction spanning discontiguous physical frames. */
    const u8 *b=(const u8 *)(pte_pa(*slot)+(pc&(PAGE-1)));
    *half=(u16)((u16)b[1]<<8|b[0]); return 1;
}
static int activate_fp(Task *p) {
    u16 lo,hi; int allowed=0;
    if(!fp_ok || p->fp_tag || !fetch_insn_half(p,p->f.pc,&lo)) return 0;
    if((lo&3)!=3) {
        unsigned q=lo&3,f=lo>>13;
        allowed=(q==0 || q==2) && (f==1 || f==5); /* C.FLD/FSD, including SP forms */
    } else {
        if(!fetch_insn_half(p,p->f.pc+2,&hi)) return 0;
        u32 ins=(u32)hi<<16|lo,op=ins&127,f3=(ins>>12)&7,fmt=(ins>>25)&3;
        if(op==0x07 || op==0x27) allowed=f3==2 || f3==3;
        else if(op==0x43 || op==0x47 || op==0x4b || op==0x4f || op==0x53) allowed=fmt<=1;
        else if(op==0x73 && f3 && f3!=4) { u32 csr=ins>>20; allowed=csr>=1 && csr<=3; }
    }
    if(!allowed) return 0;
    memset(&p->fp,0,sizeof(p->fp)); p->fp_tag=fresh_fp_tag();
    record(EV_FP,p->pid,p->f.pc); return 1;
}
static Region *region_at(Task *p,u64 va) {
    for(u32 i=0;i<p->regions && p->region[i].lo<=va;++i)
        if(va<p->region[i].hi) return &p->region[i];
    return NIL;
}
static void region_drop(Task *p) {
    for(u32 i=0;i<p->regions;++i) object_put(p->region[i].obj);
    p->regions=0;
}
static int region_fault(Task *p,Region *r,u64 base,u64 perm) {
    if(perm==V_X || (perm==V_W && !(r->flags&M_WRITE))) return -E_FAULT;
    u64 flags=V_R,pa;
    if(!r->obj) return map_private_zero(p->root,base,r->hi,flags|(r->flags&M_WRITE?V_W:0),perm);
    u64 offset=r->offset+(base-r->lo);
    if(perm==V_R && !(r->flags&M_SHARED) && !r->obj->image && !object_resident(r->obj,offset))
        return map_private_zero(p->root,base,base+PAGE,flags|(r->flags&M_WRITE?V_W:0),perm);
    if(perm==V_W && !(r->flags&M_SHARED)) {
        pa=object_copy_page(r->obj,offset); if(!pa) return -E_NOMEM;
        if(!map_taken(p->root,base,pa,V_R|V_W)) { page_put(pa); return -E_NOMEM; }
        return 0;
    }
    pa=object_page(r->obj,offset); if(!pa) return -E_NOMEM;
    if(r->flags&M_SHARED) flags|=V_SHARED|(r->flags&M_WRITE?V_W:0);
    else if(r->flags&M_WRITE) flags|=V_COW;
    if(!map_taken(p->root,base,pa,flags)) return -E_NOMEM;
    page_get(pa); return 0;
}
static int resolve(Task *p,u64 va,u64 perm,u64 *out) {
    if(!user_span(va,1)) return -E_FAULT;
    u64 base=DOWN(va),*s=pt_slot(p->root,base,0,0);
    if(!s || !(*s&V_V)) {
        Region *r=region_at(p,va); LoadRange *image=NIL;
        if(!r && va<ELF_TOP) for(u32 i=0;i<p->images;++i)
            if(base>=p->image[i].lo && base<p->image[i].hi) { image=&p->image[i]; break; }
        if(r) { int e=region_fault(p,r,base,perm); if(e<0) return e; }
        else if(image) {
            int e=load_image_page(p->root,p->executable,image,base,perm); if(e<0) return e;
            if((image->flags&MAP_EXEC) && !++p->code_revision) new_space(p);
        }
        else {
            if(perm==V_X || !((va>=p->heap_base && va<p->brk) || (va>=STACK_LOW && va<STACK_TOP)))
                return -E_FAULT;
            int e=map_private_zero(p->root,base,va>=STACK_LOW?STACK_TOP:p->brk,V_R|V_W,perm);
            if(e<0) return e;
        }
        vm_changed(p); ++lazy_count; record(EV_PAGE,p->pid,base);
        s=pt_slot(p->root,base,0,0);
    }
    if(!(*s&V_U) || !(*s&V_LEAF)) return -E_FAULT;
    if(perm==V_W && (*s&V_COW)) {
        u64 old=pte_pa(*s),fresh=old;
        if(old==(u64)demand_zero) {
            fresh=page_alloc(); if(!fresh) return -E_NOMEM;
        } else if(*page_refs(old)>1) {
            fresh=page_alloc_raw(); if(!fresh) return -E_NOMEM;
            memcpy((void *)fresh,(void *)old,PAGE); page_put(old);
        }
        *s=pte(fresh,((*s&0x3ff)|V_W|V_D)&~V_COW);
        vm_changed(p); ++cow_count; record(EV_COW,p->pid,base);
    }
    if(!(*s&perm)) return -E_FAULT;
    *out=pte_pa(*s)+(va-base); return 0;
}
static int user_copy(Task *p,u64 va,void *buf,u64 n,int to_user) {
    if(!n) return 0;
    if(!user_span(va,n)) return -E_FAULT;
    u8 *b=buf;
    while(n) {
        u64 pa,step=smaller(n,PAGE-(va&(PAGE-1)));
        int r=resolve(p,va,to_user?V_W:V_R,&pa); if(r<0) return r;
        if(to_user) memcpy((void *)pa,b,step); else memcpy(b,(void *)pa,step);
        va+=step; b+=step; n-=step;
    }
    return 0;
}
static int copyin(Task *p,void *dst,u64 va,u64 n) { return user_copy(p,va,dst,n,0); }
/* Validate a result spanning multiple pages before publishing its first
 * byte. With the world lock held, resolved writable PTEs stay writable. */
static int prepare_output(Task *p,u64 va,u64 n) {
    if(n<=PAGE-(va&(PAGE-1))) return 0; /* the transfer itself checks this page */
    if(!user_span(va,n)) return -E_FAULT;
    for(u64 a=va;a<va+n;a=DOWN(a)+PAGE) {
        u64 pa; int e=resolve(p,a,V_W,&pa); if(e<0) return e;
    }
    return 0;
}
static int copyout(Task *p,u64 va,const void *src,u64 n) {
    int e=prepare_output(p,va,n);
    return e<0?e:user_copy(p,va,(void *)src,n,1);
}
static int copystr(Task *p,u64 va,char *buf,usize cap) {
    usize n=0;
    while(n<cap) {
        u64 pa; int r=resolve(p,va,V_R,&pa); if(r<0) return r;
        usize k=smaller(cap-n,PAGE-(va&(PAGE-1)));
        for(usize i=0;i<k;++i) if(!(buf[n++]=((const char *)pa)[i])) return 0;
        va+=k;
    }
    return -E_NAMELONG;
}
static int empty_table(const u64 *t) {
    for(u32 i=0;i<512;++i) if(t[i]&V_V) return 0;
    return 1;
}
static int unmap_private(u64 root,u64 first,u64 limit) {
    u64 *top=(u64 *)root;
    if(first>=limit || !(top[0]&V_V)) return 0;
    int changed=0;
    u64 *mid=(u64 *)pte_pa(top[0]);
    while(first<limit) {
        u32 i=(first>>21)&511;
        u64 next=smaller(limit,((first>>21)+1)<<21);
        if(mid[i]&V_V) {
            u64 *tab=(u64 *)pte_pa(mid[i]);
            u32 lo=(first>>12)&511,hi=lo+(u32)((next-first)>>12);
            for(u32 j=lo;j<hi;++j) if(tab[j]&V_V) { leaf_put(tab[j]); tab[j]=0; changed=1; }
            if(hi-lo==512 || empty_table(tab)) { mid[i]=0; page_put((u64)tab); changed=1; }
        }
        first=next;
    }
    if(empty_table(mid)) { top[0]=0; page_put((u64)mid); changed=1; }
    return changed;
}
static i64 set_break(Task *p,u64 end) {
    if(!end) return (i64)p->brk;
    if(end<p->heap_base || end>p->heap_base+HEAP_SPAN) return -E_NOMEM;
    if(unmap_private(p->root,UP(end),UP(p->brk))) vm_changed(p);
    p->brk=end; return (i64)end;
}

/* Build a replacement region list before touching a single PTE. Both
 * partial unmap and partial protect can split a mapping into three. */
static int region_joins(const Region *a,const Region *b) {
    return a->hi==b->lo && a->obj==b->obj && a->flags==b->flags &&
           (!a->obj || a->offset+(a->hi-a->lo)==b->offset);
}
static int append_region(Region *v,u32 *n,Region r) {
    if(r.hi<=r.lo) return 1;
    if(*n) {
        Region *last=&v[*n-1];
        if(region_joins(last,&r)) { last->hi=r.hi; return 1; }
    }
    if(*n==VMA_CAP) return 0;
    v[(*n)++]=r; return 1;
}
static Region region_part(Region r,u64 lo,u64 hi) {
    if(r.obj) r.offset+=lo-r.lo;
    r.lo=lo; r.hi=hi; return r;
}
/* Walk contiguous leaf slots, skipping an absent 2 MiB table in one step. */
static u64 *next_slots(u64 root,u64 *at,u64 end,u32 *count) {
    u64 top=*(u64 *)root;
    if(!(top&V_V)) return NIL;
    const u64 *mid=(const u64 *)pte_pa(top);
    while(*at<end) {
        u64 a=*at,e=mid[(a>>21)&511];
        *at=smaller(end,((a>>21)+1)<<21);
        if(e&V_V) {
            *count=(u32)((*at-a)/PAGE);
            return (u64 *)pte_pa(e)+((a>>12)&511);
        }
    }
    return NIL;
}
static i64 region_edit(Task *p,u64 start,u64 len,u64 flags,int remove) {
    if((start&(PAGE-1)) || start<MAP_BASE || start>=MAP_END || !len || len>MAP_END-start ||
       (!remove && flags!=M_READ && flags!=(M_READ|M_WRITE))) return -E_INVAL;
    u64 end=UP(start+len),covered=0; Region out[VMA_CAP]; u32 n=0; int edit=0,changed=0;
    for(u32 i=0;i<p->regions;++i) {
        Region r=p->region[i]; u64 a=larger(start,r.lo),b=smaller(end,r.hi);
        if(a>=b) { if(!append_region(out,&n,r)) return -E_NOSPC; continue; }
        covered+=b-a;
        if(!append_region(out,&n,region_part(r,r.lo,a))) return -E_NOSPC;
        if(!remove) {
            Region m=region_part(r,a,b); m.flags=(r.flags&M_SHARED)|flags;
            edit|=m.flags!=r.flags;
            if(!append_region(out,&n,m)) return -E_NOSPC;
        }
        if(!append_region(out,&n,region_part(r,b,r.hi))) return -E_NOSPC;
    }
    if(covered!=end-start) return -E_INVAL;
    if(!remove && !edit) return 0;
    for(u32 i=0;i<n;++i) if(out[i].obj) ++out[i].obj->refs;
    if(remove) changed=unmap_private(p->root,start,end);
    else {
        u64 at=start,*s; u32 count;
        while((s=next_slots(p->root,&at,end,&count))) for(u32 j=0;j<count;++j) if(s[j]&V_V) {
            u64 e=s[j]&~(V_W|V_COW);
            if(flags&M_WRITE) e|=((e&V_SHARED) || (pte_pa(e)!=(u64)demand_zero && *page_refs(pte_pa(e))==1))?V_W:V_COW;
            if(s[j]!=e) { s[j]=e; changed=1; }
        }
    }
    region_drop(p); memcpy(p->region,out,n*sizeof(*out)); p->regions=n;
    if(changed) vm_changed(p);
    if(remove) record(EV_UNMAP,p->pid,start);
    return 0;
}
static u64 resident_pages(Task *p,u64 lo,u64 hi) {
    u64 resident=0,*s; u32 count;
    while((s=next_slots(p->root,&lo,hi,&count)))
        for(u32 j=0;j<count;++j) resident+=!!(s[j]&V_V);
    return resident;
}
static i64 region_list(Task *caller,Task *p,u64 dst,u64 cap) {
    MapInfo out[VMA_CAP+34]; u32 n=0;
    for(u32 i=0;i<p->images && n<cap;++i) {
        LoadRange *v=&p->image[i]; out[n++]=(MapInfo){v->lo,v->hi,v->offset,v->flags,0,0};
    }
    if(p->brk>p->heap_base && n<cap)
        out[n++]=(MapInfo){p->heap_base,UP(p->brk),0,M_READ|M_WRITE|MAP_HEAP,0,0};
    for(u32 i=0;i<p->regions && n<cap;++i) {
        Region *r=&p->region[i]; VmObject *o=r->obj;
        out[n++]=(MapInfo){r->lo,r->hi,r->offset+(o?o->origin:0),r->flags,o?o->id:0,0};
    }
    if(n<cap) out[n++]=(MapInfo){STACK_LOW,STACK_TOP,0,M_READ|M_WRITE|MAP_STACK,0,0};
    for(u32 i=0;i<n;++i) out[i].resident=resident_pages(p,out[i].start,out[i].end);
    int e=copyout(caller,dst,out,n*sizeof(*out)); return e<0?(i64)e:(i64)n;
}

#define KEEP_FRAME ((i64)BIT(63))
/* Indexed binary heap: cancelling a blocked task never leaves a pointer
 * to a recycled task slot, and an idle hart needs just the root deadline. */
static Task *alarm_heap[TASK_COUNT+1]; /* slot zero means not armed */
static u32 alarm_n;
_Static_assert(TASK_COUNT<=64,"task masks must cover every slot");
static u64 waiters[W_SCRUB+1],poll_pending,killed_tasks;
static u64 task_bit(Task *p) { return BIT((usize)(p-tasks)); }
/* Membership changes only at the runnable boundary. Trap/dispatch may
 * switch READY <-> RUNNING directly; reaping ZOMBIE -> UNUSED stays out. */
static u64 sched_members;
static void task_state(Task *p,u32 state) {
    if(state==T_READY || state==T_RUNNING) sched_members|=task_bit(p);
    else sched_members&=~task_bit(p);
    p->state=state;
}
static void leave_wait(Task *p) {
    if(p->wait_kind!=W_NONE) {
        u64 bit=task_bit(p);
        waiters[p->wait_kind]&=~bit;
        if(p->wait_kind==W_POLL) poll_pending&=~bit;
    }
    p->wait_kind=W_NONE; p->wait_key=0; p->channel=NIL;
}
static void enter_wait(Task *p,u32 kind,u64 key,void *channel) {
    p->wait_kind=kind; p->wait_key=key; p->channel=channel; task_state(p,T_WAITING);
    waiters[kind]|=task_bit(p);
}
static void alarm_place(u32 slot,Task *p) {
    alarm_heap[slot]=p; p->timer_slot=slot;
}
static void alarm_fix(u32 slot,Task *p) {
    while(slot>1 && p->wake<alarm_heap[slot/2]->wake) {
        alarm_place(slot,alarm_heap[slot/2]); slot/=2;
    }
    while(slot<=alarm_n/2) {
        u32 child=2*slot;
        if(child<alarm_n && alarm_heap[child+1]->wake<alarm_heap[child]->wake) ++child;
        if(p->wake<=alarm_heap[child]->wake) break;
        alarm_place(slot,alarm_heap[child]); slot=child;
    }
    alarm_place(slot,p);
}
static void disarm(Task *p) {
    u32 slot=p->timer_slot; if(!slot) return;
    if(slot>alarm_n || alarm_heap[slot]!=p) panic("bad timer slot");
    Task *tail=alarm_heap[alarm_n]; alarm_heap[alarm_n--]=NIL; p->timer_slot=0;
    if(slot<=alarm_n) alarm_fix(slot,tail);
}
static void alarm_at(Task *p,u64 at) {
    if(at==TIME_FOREVER) { disarm(p); return; }
    u32 slot=p->timer_slot;
    if(slot && at==p->wake) return;
    if(!slot) { if(alarm_n==TASK_COUNT) panic("timer heap overflow"); slot=++alarm_n; }
    p->wake=at; alarm_fix(slot,p);
}
static void ready(Task *p) {
    disarm(p); leave_wait(p);
    u64 bonus=ms_ticks(2),bottom=vr_floor>bonus?vr_floor-bonus:0;
    p->vr=larger(p->vr,bottom); task_state(p,T_READY);
}
static i64 block_again(Task *p,void *channel) {
    enter_wait(p,W_REPLAY,0,channel); p->f.pc-=4; return KEEP_FRAME;
}
static void wake_channel(void *channel) {
    poll_pending|=waiters[W_POLL];
    for(u64 m=waiters[W_REPLAY];m;m&=m-1) {
        Task *p=&tasks[firstbit(m)]; if(p->channel==channel) ready(p);
    }
}
static i64 park(Task *p,u32 kind,u64 key,u64 timeout) {
    enter_wait(p,kind,key,NIL);
    if(timeout!=FOREVER_US) alarm_at(p,ticks()+us_ticks(timeout));
    return KEEP_FRAME;
}
static void complete_wait(Task *p,i64 result) { p->f.x[10]=(u64)result; ready(p); }
static void complete_all(u32 kind,i64 result) {
    for(u64 m=waiters[kind];m;m&=m-1) complete_wait(&tasks[firstbit(m)],result);
}
static i64 futex_call(Task *p,u64 va,u64 op,u64 val,u64 timeout) {
    Region *r=region_at(p,va); u64 pa;
    if((va&3) || !r || !(r->flags&M_SHARED) || val>0xffffffffUL ||
       !valid_timeout(timeout) || (op!=FX_WAIT && op!=FX_WAKE)) return -E_INVAL;
    if(op==FX_WAIT) {
        int e=resolve(p,va,V_R,&pa); if(e<0) return e;
        if(__atomic_load_n((u32 *)pa,__ATOMIC_ACQUIRE)!=(u32)val) return -E_AGAIN;
        if(!timeout) return -E_TIMEDOUT;
        record(EV_FUTEX,p->pid,va); return park(p,W_FUTEX,pa,timeout);
    }
    /* A sleeping waiter pins its mapping. An untouched backing page cannot
     * have a waiter, so waking it never needs a frame or a page table. */
    if(!waiters[W_FUTEX] || !val) return 0;
    pa=object_resident(r->obj,r->offset+(va-r->lo)); if(!pa) return 0;
    pa+=va&(PAGE-1);
    u32 n=0;
    for(u64 m=waiters[W_FUTEX];m && n<val;m&=m-1) {
        Task *w=&tasks[firstbit(m)];
        if(w->wait_key==pa) { complete_wait(w,0); ++n; }
    }
    return n;
}
static void signal_task(Task *p,int status) {
    if(p->pid==1 || p->state==T_UNUSED || p->state==T_ZOMBIE) return;
    killed_tasks|=task_bit(p); p->killed=status; record(EV_SIGNAL,p->pid,(u64)status);
    if(p->state==T_RUNNING) {
        if(ipi_ok && p->last_hart!=local()->id) ipi(BIT(p->last_hart));
    } else ready(p);
}

/* Modern virtio-mmio split queue. Only these permanently allocated buffers
 * are DMA targets. No timeout or task exit can recycle device-owned memory.
 * Normal I/O never spins under the scheduler lock. Boot recovery alone
 * polls synchronously, before any secondary hart is released. */
#define VQ_SIZE 32
#define VQ_JOBS 8
#define VQ_BURST 4
enum { B_READ=0,B_WRITE=1,B_FLUSH=4 };
enum { Q_FREE,Q_FLY,Q_DONE,Q_TAIL };
enum { IO_BOOT,IO_COMMIT,IO_SCRUB };
typedef struct { u64 addr; u32 len; u16 flags,next; } VDesc;
typedef struct { u32 type,reserved; u64 sector; } BHeader;
typedef struct {
    BHeader head;
    volatile u8 status;
    u8 state,owner,count,probe;
    u32 index;
    i32 result;
    u64 issued;
} BReq;
static struct {
    VDesc d[VQ_SIZE] __attribute__((aligned(16)));
    struct { u16 flags,idx,ring[VQ_SIZE],event; } avail __attribute__((aligned(4)));
    struct { u16 flags,idx; struct { u32 id,len; } r[VQ_SIZE]; u16 event; } used __attribute__((aligned(4)));
    BReq req[VQ_JOBS];
    u8 buf[VQ_JOBS*PAGE] __attribute__((aligned(4096)));
    volatile u32 *mmio;
    u64 blocks,reads,writes,flushes;
    u32 size,slots,burst,irq,ro,flush,dead,irq_on;
    u16 consumed;
} disk;
_Static_assert(sizeof(VDesc)==16 && sizeof(BHeader)==16,"virtio wire layout");
_Static_assert(VQ_JOBS*3<=VQ_SIZE && !(VQ_SIZE&(VQ_SIZE-1)),"virtqueue geometry");
static void io_fence(void) { __asm__ volatile("fence iorw,iorw":::"memory"); }
static u32 vr_read(u32 off) { u32 x=disk.mmio[off/4]; io_fence(); return x; }
static void vr_write(u32 off,u32 value) { io_fence(); disk.mmio[off/4]=value; io_fence(); }
static void vr_addr(u32 off,const void *p) {
    u64 a=(u64)p; vr_write(off,(u32)a); vr_write(off+4,(u32)(a>>32));
}
static void block_dead(void) {
    disk.dead=1; vr_write(0x70,0);
    for(u32 i=0;i<disk.slots;++i) if(disk.req[i].state==Q_FLY) {
        disk.req[i].result=-E_IO; disk.req[i].state=Q_DONE;
    }
}
static void block_boot(void) {
    for(u32 i=0;i<hw.nmmio;++i) {
        disk.mmio=(volatile u32 *)(IO_BASE+hw.vmmio[i].pa);
        if(vr_read(0)!=0x74726976 || vr_read(4)!=2 || vr_read(8)!=2) continue;
        disk.irq=hw.vmmio[i].irq; vr_write(0x70,0);
        u64 start=ticks();
        while(vr_read(0x70) && ticks()-start<hw.hz) {}
        if(vr_read(0x70)) continue;
        vr_write(0x70,1); vr_write(0x70,3);
        vr_write(0x14,1); u32 hi=vr_read(0x10);
        vr_write(0x14,0); u32 lo=vr_read(0x10);
        if(!(hi&1)) { vr_write(0x70,128); continue; }
        disk.ro=!!(lo&BIT(5)); disk.flush=!!(lo&BIT(9));
        vr_write(0x24,0); vr_write(0x20,lo&(BIT(5)|BIT(9)));
        vr_write(0x24,1); vr_write(0x20,1); vr_write(0x70,11);
        if(!(vr_read(0x70)&8)) { vr_write(0x70,128); continue; }
        vr_write(0x30,0); u32 max=vr_read(0x34),n=VQ_SIZE;
        while(n>max) n>>=1;
        if(n<4 || vr_read(0x44)) { vr_write(0x70,128); continue; }
        u64 sectors=0; int stable=0;
        for(u32 k=0;k<32 && !stable;++k) {
            u32 g=vr_read(0xfc),a=vr_read(0x100),b=vr_read(0x104);
            sectors=(u64)b<<32|a; stable=g==vr_read(0xfc);
        }
        if(!stable || sectors<24) { vr_write(0x70,128); continue; }
        disk.size=n; disk.slots=(u32)smaller(n/3,VQ_JOBS); disk.blocks=sectors/8;
        /* With an advertised segment limit retain the original one-page
         * descriptor. Only unlimited devices get larger data segments. */
        disk.burst=(lo&BIT(1))?1:VQ_BURST;
        vr_write(0x38,n); vr_addr(0x80,disk.d); vr_addr(0x90,&disk.avail); vr_addr(0xa0,&disk.used);
        vr_write(0x44,1); vr_write(0x70,15); return;
    }
    disk.mmio=NIL; disk.slots=0;
}
static u8 *block_buf(u32 slot) { return disk.buf+slot*PAGE; }
static void block_offer(u32 i) {
    BReq *r=&disk.req[i]; r->issued=ticks(); r->status=0xff; r->state=Q_FLY;
    u16 a=disk.avail.idx; disk.avail.ring[a&(disk.size-1)]=(u16)(i*3);
    io_fence(); disk.avail.idx=(u16)(a+1);
}
static int block_submit(u8 owner,u32 index,u32 type,u64 block,u32 want,const void *data,const u64 *pages) {
    if(!disk.mmio || disk.dead) return -E_IO;
    if(!want || (type!=B_FLUSH && (block>=disk.blocks || want>disk.blocks-block))) return -E_IO;
    if(type!=B_READ && (disk.ro || !disk.flush)) return -E_ROFS;
    u32 i=0; while(i<disk.slots && disk.req[i].state!=Q_FREE) ++i;
    if(i==disk.slots) return -E_AGAIN;
    u32 n=1;
    while(n<want && n<disk.burst && i+n<disk.slots && disk.req[i+n].state==Q_FREE) ++n;
    for(u32 j=1;j<n;++j) disk.req[i+j].state=Q_TAIL;
    BReq *r=&disk.req[i]; u16 h=(u16)(i*3),s=h+2;
    r->head=(BHeader){type,0,type==B_FLUSH?0:block*8};
    r->owner=owner; r->index=index; r->count=(u8)n; r->probe=0;
    if(pages) for(u32 j=0;j<n;++j) memcpy(block_buf(i+j),(const void *)pages[j],PAGE);
    else if(type==B_WRITE) memcpy(block_buf(i),data,n*PAGE);
    disk.d[h]=(VDesc){(u64)&r->head,16,1,(u16)(type==B_FLUSH?s:h+1)};
    disk.d[h+1]=(VDesc){(u64)block_buf(i),n*PAGE,(u16)(1|(type==B_READ?2:0)),s};
    disk.d[s]=(VDesc){(u64)&r->status,1,2,0}; block_offer(i);
    if(type==B_READ) disk.reads+=n; else if(type==B_WRITE) disk.writes+=n; else ++disk.flushes;
    return (int)i;
}
/* All descriptors in a batch are visible before its single MMIO doorbell. */
static void block_kick(void) { vr_write(0x50,0); }
static void block_release(BReq *r,u8 owner) {
    if(r->state!=Q_DONE || r->owner!=owner) panic("block completion owner");
    for(u32 j=1;j<r->count;++j) {
        if(r[j].state!=Q_TAIL) panic("block window ownership");
        r[j].state=Q_FREE;
    }
    r->state=Q_FREE;
}
static void block_reap(void) {
    if(!disk.mmio || disk.dead) return;
    u32 irq=vr_read(0x60); if(irq) vr_write(0x64,irq);
    /* Geometry changes require a fresh mount; never commit under a stale
     * capacity or an unnoticed device reset. */
    if((irq&2) || (vr_read(0x70)&0xcf)!=0x0f) { block_dead(); return; }
    u16 end=*(volatile u16 *)&disk.used.idx; io_fence();
    if((u16)(end-disk.consumed)>disk.slots) { block_dead(); return; }
    while(disk.consumed!=end) {
        u32 j=disk.consumed++&(disk.size-1);
        u32 id=*(volatile u32 *)&disk.used.r[j].id,len=*(volatile u32 *)&disk.used.r[j].len;
        if(id%3 || id/3>=disk.slots || disk.req[id/3].state!=Q_FLY) { block_dead(); return; }
        BReq *r=&disk.req[id/3]; io_fence();
        r->result=!r->status && len==(r->head.type==B_READ?disk.d[id+1].len+1:1)?0:-E_IO;
        /* A media error on an aggregate read does not identify its page.
         * Replay that window singly, retaining every bounce slot until done.
         * Never retry writes or flushes, or accept a short successful read. */
        if(r->head.type==B_READ && r->count>1 &&
           ((!r->probe && r->status==1) || (r->probe && !r->result && r->probe<r->count))) {
            if(r->probe) r->head.sector+=PAGE/512;
            disk.d[id+1].addr=(u64)block_buf(id/3+r->probe);
            disk.d[id+1].len=PAGE; ++r->probe; ++disk.reads;
            block_offer(id/3); block_kick(); continue;
        }
        r->state=Q_DONE;
    }
    u64 now=ticks();
    for(u32 i=0;i<disk.slots;++i) if(disk.req[i].state==Q_FLY && now-disk.req[i].issued>5*hw.hz) {
        block_dead(); return;
    }
}
/* Fill a window with one doorbell. Drain every accepted request even
 * after an error; a fallback bank must inherit a completely idle queue. */
static int boot_read_batch(u64 block,u8 **dst,u32 n) {
    u32 slot[VQ_JOBS],jobs=0,sent=0; int err=0;
    if(!n || n>disk.slots) return -E_INVAL;
    while(sent<n) {
        int i=block_submit(IO_BOOT,sent,B_READ,block+sent,n-sent,NIL,NIL);
        if(i<0) { err=i; break; }
        slot[jobs++]=(u32)i; sent+=disk.req[i].count;
    }
    if(sent) block_kick();
    for(u32 j=0;j<jobs;++j) {
        u32 i=slot[j]; BReq *r=&disk.req[i];
        while(r->state==Q_FLY) block_reap();
        if(r->result<0) err=r->result;
        else for(u32 t=0;t<r->count;++t) memcpy(dst[r->index+t],block_buf(i+t),PAGE);
        block_release(r,IO_BOOT);
    }
    return err;
}
static int boot_read_block(u64 block,u8 *dst) { return boot_read_batch(block,&dst,1); }

enum { N_FREE,N_IMAGE,N_TMP,N_VAULT };
/* One journal, not a queue per subscriber. A dup, fork or port transfer
 * shares its open description's cursor. Lagging readers get an explicit
 * gap; a slow or dead subscriber never holds up a filesystem operation. */
#define FS_HISTORY 64
typedef struct { u64 next,mask; char path[PATH_CAP]; } Watch;
static Watch watches[32];
static struct { u64 seq; u32 readers; FsEvent ring[FS_HISTORY]; } changes;
static void fs_change(u64 kind,const char *path,const char *other,u64 off,u64 len) {
    if(!changes.readers) return;
    if(++changes.seq==~0UL) panic("file journal sequence exhausted");
    FsEvent *e=&changes.ring[(changes.seq-1)%FS_HISTORY];
    memset(e,0,sizeof(*e)); e->seq=changes.seq; e->kind=kind; e->offset=off; e->length=len;
    strput(e->path,sizeof(e->path),path);
    if(other) strput(e->other,sizeof(e->other),other);
    wake_channel(&changes);
}
static int watch_matches(const char *root,const char *path) {
    if(!*path) return 0;
    if(root[0]=='/' && !root[1]) return 1;
    while(*root && *root==*path) { ++root; ++path; }
    return !*root && (!*path || *path=='/');
}
static int watch_next(Watch *w,FsEvent *out) {
    u64 oldest=changes.seq>=FS_HISTORY?changes.seq-FS_HISTORY+1:1;
    if(w->next<oldest) {
        if(out) *out=(FsEvent){.seq=oldest-1,.kind=FS_OVERFLOW,.offset=w->next,.length=oldest-w->next};
        return 1;
    }
    while(w->next<=changes.seq) {
        FsEvent *e=&changes.ring[(w->next-1)%FS_HISTORY];
        if((e->kind&w->mask) && (watch_matches(w->path,e->path) || watch_matches(w->path,e->other))) {
            if(out) *out=*e;
            return 1;
        }
        ++w->next;
    }
    return 0;
}
typedef struct {
    const u8 *image;
    u64 len,indirect,content;
    u32 kind,linked,opens,npages,hash;
    u16 next_name;
    char path[PATH_CAP];
} Inode;
static Inode nodes[192];
static u16 name_buckets[256]; /* inode index + 1; enumeration still uses slot order */
static u64 content_serial;
static void new_content(Inode *n) {
    if(!++content_serial) panic("file content identity exhausted");
    n->content=content_serial;
}
static struct {
    u32 state,phase,active,target,indices,sent,done,outstanding,live_files,live_pages;
    u64 blocks,bank,changes,stable,capture,recovered;
    Seal committed,publishing;
    i32 error;
    u8 manifest[INDEX_ROOM],sector[PAGE];
    u64 pins[VOL_PAGES];
} vault;
static void vault_changed(void) {
    if(!++vault.changes) panic("volume mutation counter exhausted");
}
static int mutable_node(Inode *n) { return n->kind==N_TMP || n->kind==N_VAULT; }
static int vault_writable(void) {
    /* Once the last representable generation is captured no later writes
     * could ever be made durable, even while that commit is in flight. */
    return vault.state==VOL_WRITABLE && !(vault.phase && vault.publishing.gen==~0UL);
}
static int vault_fits(u32 nf,u32 np) {
    return bank_fits(vault.bank,nf,np);
}
static Inode *node_find(const char *path) {
    u32 h=path_hash(path);
    for(u16 id=name_buckets[h%COUNT(name_buckets)];id;) {
        Inode *n=&nodes[id-1]; if(n->hash==h && same(n->path,path)) return n;
        id=n->next_name;
    }
    return NIL;
}
static void name_insert(Inode *n) {
    n->hash=path_hash(n->path); u16 *head=&name_buckets[n->hash%COUNT(name_buckets)];
    n->next_name=*head; *head=(u16)(1+(n-nodes)); n->linked=1;
}
static void name_remove(Inode *n) {
    u16 id=(u16)(1+(n-nodes)),*at=&name_buckets[n->hash%COUNT(name_buckets)];
    while(*at!=id) {
        if(!*at) panic("missing inode name");
        at=&nodes[*at-1].next_name;
    }
    *at=n->next_name; n->next_name=0; n->linked=0;
}
static Inode *node_new(const char *path,int kind) {
    for(u32 i=0;i<COUNT(nodes);++i) if(!nodes[i].kind) {
        Inode *n=&nodes[i]; memset(n,0,sizeof(*n)); n->kind=(u32)kind;
        new_content(n); strput(n->path,sizeof(n->path),path); name_insert(n); return n;
    }
    return NIL;
}
/* Prepare both shared edge pages before modifying either. Full pages only
 * lose a reference. ENOMEM therefore cannot leave a half-punched range or
 * expose old tail bytes on regrowth. The caller has clipped hi to EOF. */
static int clear_range(Inode *n,u64 lo,u64 hi) {
    if(lo>=hi || !n->indirect) return 0;
    u64 *tab=(u64 *)n->indirect,edge[2]={lo/PAGE,(hi-1)/PAGE},fresh[2]={0};
    for(u32 k=0;k<2;++k) {
        u64 i=edge[k],base=i*PAGE;
        if((k && i==edge[0]) || !tab[i] || *page_refs(tab[i])==1 ||
           (lo<=base && hi>=smaller(n->len,base+PAGE))) continue;
        fresh[k]=page_alloc_raw();
        if(!fresh[k]) { if(fresh[0]) page_put(fresh[0]); return -E_NOMEM; }
        memcpy((void *)fresh[k],(void *)tab[i],PAGE);
    }
    for(u32 k=0;k<2;++k) if(fresh[k]) { page_put(tab[edge[k]]); tab[edge[k]]=fresh[k]; }
    int changed=0;
    for(u64 i=edge[0];i<=edge[1];++i) if(tab[i]) {
        u64 base=i*PAGE,a=larger(lo,base),b=smaller(hi,base+PAGE);
        if(a==base && b>=smaller(n->len,base+PAGE)) {
            page_put(tab[i]); tab[i]=0; --n->npages;
            if(n->kind==N_VAULT && n->linked) --vault.live_pages;
        } else memset((void *)(tab[i]+a-base),0,b-a);
        changed=1;
    }
    if(!n->npages) { page_put(n->indirect); n->indirect=0; }
    return changed;
}
static void truncate_node(Inode *n) {
    if(!mutable_node(n)) panic("truncate of immutable node");
    if(n->len) new_content(n);
    (void)clear_range(n,0,n->len); n->len=0;
}
static i64 resize_node(Inode *n,u64 end) {
    if(end>OBJECT_BYTES) return -E_FBIG;
    if(end==n->len) return 0;
    u64 old=n->len;
    int e=clear_range(n,end,old); if(e<0) return e;
    n->len=end; new_content(n);
    if(n->linked) {
        if(n->kind==N_VAULT) vault_changed();
        fs_change(FS_RESIZE,n->path,NIL,old,end);
    }
    return 0;
}
static i64 punch_node(Inode *n,u64 off,u64 len) {
    if(!len || off>=n->len) return 0;
    len=smaller(len,n->len-off);
    int e=clear_range(n,off,off+len); if(e<=0) return e;
    new_content(n);
    if(n->linked) {
        if(n->kind==N_VAULT) vault_changed();
        fs_change(FS_PUNCH,n->path,NIL,off,len);
    }
    return 0;
}
static void collect_node(Inode *n) {
    if(mutable_node(n) && !n->linked && !n->opens) { truncate_node(n); memset(n,0,sizeof(*n)); }
}
static void unlink_node(Inode *n) {
    if(n->kind==N_VAULT) { --vault.live_files; vault.live_pages-=n->npages; vault_changed(); }
    name_remove(n); collect_node(n);
}
static usize node_read(Inode *n,u64 off,void *dst,usize len) {
    if(off>=n->len) return 0;
    usize take=smaller(len,n->len-off);
    if(n->kind==N_IMAGE) { memcpy(dst,n->image+off,take); return take; }
    u64 *tab=(u64 *)n->indirect;
    for(usize done=0;done<take;) {
        u64 at=off+done,delta=at&(PAGE-1),k=smaller(take-done,PAGE-delta);
        u64 pa=tab?tab[at>>12]:0;
        if(pa) memcpy((u8 *)dst+done,(void *)(pa+delta),k); else memset((u8 *)dst+done,0,k);
        done+=k;
    }
    return take;
}
static i64 node_write(Inode *n,u64 off,const void *src,usize len) {
    if(!mutable_node(n) || (n->kind==N_VAULT && !vault_writable())) return -E_ROFS;
    if(!len) return 0;
    if(off>=512*PAGE) return -E_FBIG;
    if(!n->indirect && !(n->indirect=page_alloc())) return -E_NOMEM;
    u64 *tab=(u64 *)n->indirect; usize done=0; int err=-E_NOMEM;
    len=smaller(len,512*PAGE-off);
    while(done<len) {
        u64 at=off+done,idx=at>>12,delta=at&(PAGE-1),k=smaller(len-done,PAGE-delta);
        if(!tab[idx]) {
            if(n->kind==N_VAULT && n->linked && !vault_fits(vault.live_files,vault.live_pages+1)) {
                err=-E_NOSPC; break;
            }
            u64 pa=k==PAGE?page_alloc_raw():page_alloc(); if(!pa) break;
            tab[idx]=pa;
            ++n->npages; if(n->kind==N_VAULT && n->linked) ++vault.live_pages;
        } else if(*page_refs(tab[idx])>1) {
            u64 fresh=page_alloc_raw(); if(!fresh) break;
            if(k!=PAGE) memcpy((void *)fresh,(void *)tab[idx],PAGE);
            page_put(tab[idx]); tab[idx]=fresh;
        }
        memcpy((void *)(tab[idx]+delta),(const u8 *)src+done,k); done+=k;
    }
    if(!done) {
        if(!n->npages) { page_put(n->indirect); n->indirect=0; }
        return err;
    }
    if(n->kind==N_VAULT && n->linked) vault_changed();
    n->len=larger(n->len,off+done); new_content(n);
    if(n->linked) fs_change(FS_WRITE,n->path,NIL,off,done);
    return (i64)done;
}
static int octal(const u8 *s,usize n,u64 *out) {
    usize i=0; u64 v=0; int any=0;
    while(i<n && s[i]==' ') ++i;
    while(i<n && s[i]>='0' && s[i]<='7') {
        if(v>(~0UL>>3)) return 0;
        any=1; v=v*8+(s[i++]-'0');
    }
    while(i<n && (!s[i] || s[i]==' ')) ++i;
    *out=v; return any && i==n;
}
static int zero_block(const u8 *p) {
    for(u32 i=0;i<512;++i) if(p[i]) return 0;
    return 1;
}
static int mount_tar(const u8 *base,u64 size) {
    for(u64 off=0;fits(off,512,size);) {
        const u8 *h=base+off;
        if(zero_block(h)) return fits(off,1024,size) && zero_block(h+512);
        u64 wanted,bytes,sum=0;
        int posix=!memcmp(h+257,"ustar\0" "00",8);
        if((!posix && memcmp(h+257,"ustar  ",8)) || !octal(h+148,8,&wanted) ||
           !octal(h+124,12,&bytes)) return 0;
        for(u32 i=0;i<512;++i) sum+=(i>=148 && i<156)?32:h[i];
        if(sum!=wanted || bytes>~0UL-511 || !fits(off+512,(bytes+511)&~511UL,size)) return 0;
        if(h[156]=='x' || h[156]=='g' || h[156]=='K' || h[156]=='L' || h[156]=='S') return 0;
        if(!h[156] || h[156]=='0') {
            char raw[257],path[PATH_CAP]; usize p=posix?nlen((const char *)h+345,155):0;
            usize n=nlen((const char *)h,100);
            if(!n) return 0;
            memcpy(raw,h+345,p); if(p) raw[p++]='/';
            memcpy(raw+p,h,n); raw[p+n]=0;
            if(canonical(raw,path)<0) return 0;
            if(!node_find(path) && !prefix(path,"/dev/") && !prefix(path,"/tmp/") && !prefix(path,"/vault/")) {
                Inode *f=node_new(path,N_IMAGE); if(!f) return 0;
                f->image=h+512; f->len=bytes;
            }
        }
        off+=512+((bytes+511)&~511UL);
    }
    return 0;
}
static void fs_boot(void) {
    Inode *sh=node_new("/bin/sh",N_IMAGE);
    if(!sh) panic("no node for init");
    sh->image=__init_begin; sh->len=(u64)__init_end-(u64)__init_begin;
    if(hw.rd_hi && !mount_tar((const u8 *)hw.rd_lo,hw.rd_hi-hw.rd_lo)) {
        /* Boot is still usable, but never expose a partially validated archive. */
        for(u32 i=1;i<COUNT(nodes);++i) if(nodes[i].linked) {
            name_remove(&nodes[i]); memset(&nodes[i],0,sizeof(nodes[i]));
        }
        kputs("cairn: invalid or oversized ustar archive; not mounted\n");
    }
}

/* Recovery never publishes a partly loaded bank. A structurally sound seal
 * is only a candidate: names, sparse extents, manifest CRC, and every data
 * page must validate before the generation can be mounted. */
enum { BANK_INVALID=1 }; /* Definitely corrupt, as opposed to a read or resource failure. */
enum { SC_IDLE,SC_SEAL,SC_MANIFEST,SC_PAYLOAD };
static struct {
    Seal seal;
    u32 phase,bank,indices,sent,done,flight;
    u64 checked,total,last_good,bad_block;
    i32 error;
} scrub;
static u64 bank_start(u32 b) { return 1+(u64)b*vault.bank; }
static int read_seal(u32 b,Seal *out) {
    int e=boot_read_block(bank_start(b),vault.sector);
    if(!e) *out=decode_seal(vault.sector,vault.bank);
    return e;
}
static void discard_recovery(void) {
    for(u32 i=0;i<COUNT(nodes);++i) if(nodes[i].kind==N_VAULT) {
        truncate_node(&nodes[i]); name_remove(&nodes[i]); memset(&nodes[i],0,sizeof(nodes[i]));
    }
    vault.live_files=vault.live_pages=0;
}
static int load_bank(u32 bank,Seal seal) {
    u32 blocks=(u32)index_blocks(seal.nf,seal.np); u8 *dst[VQ_JOBS];
    u64 start=bank_start(bank)+1,payload=start+blocks;
    for(u32 j=0;j<blocks;) {
        u32 k=(u32)smaller(disk.slots,blocks-j);
        for(u32 t=0;t<k;++t) dst[t]=vault.manifest+(j+t)*PAGE;
        if(boot_read_batch(start+j,dst,k)<0) return -E_IO;
        j+=k;
    }
    if(!valid_manifest(vault.manifest,seal)) return BANK_INVALID;
    u32 slots=0,frames=seal.np;
    for(u32 i=0;i<COUNT(nodes);++i) slots+=nodes[i].kind==N_FREE;
    for(u32 i=0;i<seal.nf;++i) frames+=get32(vault.manifest+i*NAME_REC+PATH_CAP+12)!=0;
    if(seal.nf>slots) return -E_NOSPC;
    /* Leave working memory for init, its first fork and demand faults. */
    if(frames && frames+32>phys.free) return -E_NOMEM;
    u8 *pages=vault.manifest+seal.nf*NAME_REC; u32 cursor=0;
    for(u32 i=0;i<seal.nf;++i) {
        u8 *f=vault.manifest+i*NAME_REC;
        u64 len=get64(f+PATH_CAP); u32 nr=get32(f+PATH_CAP+12);
        if(node_find((char *)f)) return BANK_INVALID;
        Inode *n=node_new((char *)f,N_VAULT); if(!n) return -E_NOSPC;
        ++vault.live_files; n->len=len;
        if(nr && !(n->indirect=page_alloc())) return -E_NOMEM;
        u64 *tab=(u64 *)n->indirect;
        for(u32 j=0;j<nr;) {
            u32 k=(u32)smaller(disk.slots,nr-j);
            for(u32 t=0;t<k;++t) {
                u32 idx=get32(pages+(cursor+t)*PAGE_REC);
                u64 pa=page_alloc_raw(); if(!pa) return -E_NOMEM;
                dst[t]=(u8 *)pa; tab[idx]=pa; ++n->npages; ++vault.live_pages;
            }
            if(boot_read_batch(payload+cursor,dst,k)<0) return -E_IO;
            for(u32 t=0;t<k;++t) {
                const u8 *entry=pages+(cursor+t)*PAGE_REC;
                if(crc32c(dst[t],PAGE)!=get32(entry+4)) return BANK_INVALID;
                u64 tail=len-(u64)get32(entry)*PAGE;
                if(tail<PAGE) memset(dst[t]+tail,0,PAGE-tail);
            }
            cursor+=k; j+=k;
        }
    }
    return cursor==seal.np?0:BANK_INVALID;
}
static void vault_mount(void) {
    block_boot(); if(!disk.slots) return;
    crc_init();
    u8 *s=vault.sector;
    if(boot_read_block(0,s)<0) { vault.state=VOL_FAILED; vault.error=-E_IO; return; }
    vault.state=VOL_FOREIGN;
    if(memcmp(s,"CRNVOL02",8)) return;
    vault.state=VOL_DAMAGED; vault.error=-E_IO;
    if(!volume_label(s,disk.blocks,&vault.blocks,&vault.bank)) return;
    Seal h[2]={0}; int uncertain=0;
    for(u32 b=0;b<2;++b) {
        int e=read_seal(b,&h[b]); if(e<0) uncertain=e;
    }
    u32 newest=h[1].gen>h[0].gen;
    if(h[0].gen && h[0].gen==h[1].gen) uncertain=-E_IO;
    for(u32 pass=0;pass<2;++pass) {
        u32 b=newest^pass; if(!h[b].gen) continue;
        int e=load_bank(b,h[b]);
        if(e) { if(e<0) uncertain=e; discard_recovery(); continue; }
        /* An unreadable seal, or an image we lacked RAM/inodes to load, may
         * still be the newest good copy. Never recycle its bank on sync. */
        vault.active=b; vault.committed=h[b]; vault.recovered=pass;
        vault.error=uncertain?uncertain:pass?-E_IO:0;
        vault.state=disk.ro || !disk.flush || uncertain || h[b].gen==~0UL?VOL_READONLY:VOL_WRITABLE; return;
    }
    if(uncertain) { vault.state=VOL_FAILED; vault.error=uncertain; }
}
static void tx_phase(u32 phase) {
    vault.phase=phase; vault.sent=vault.done=vault.outstanding=0;
}
static int tx_begin(void) {
    if(vault.state!=VOL_WRITABLE) return vault.state==VOL_READONLY?-E_ROFS:-E_NODEV;
    if(vault.committed.gen==~0UL || !vault_fits(vault.live_files,vault.live_pages)) return -E_NOSPC;
    Seal s={vault.committed.gen+1,vault.live_files,vault.live_pages,0};
    vault.indices=(u32)(UP(index_bytes(s.nf,s.np))/PAGE);
    memset(vault.manifest,0,vault.indices*PAGE);
    u8 *entries=vault.manifest+s.nf*NAME_REC; u32 nf=0,np=0;
    for(u32 i=0;i<COUNT(nodes);++i) {
        Inode *n=&nodes[i]; if(n->kind!=N_VAULT || !n->linked) continue;
        if(nf>=s.nf) panic("volume file accounting");
        u8 *f=vault.manifest+nf++*NAME_REC;
        strput((char *)f,PATH_CAP,n->path); put64(f+PATH_CAP,n->len);
        put32(f+PATH_CAP+8,np); put32(f+PATH_CAP+12,n->npages);
        u64 *v=(u64 *)n->indirect;
        for(u32 j=0;v && j<UP(n->len)/PAGE;++j) if(v[j]) {
            if(np>=s.np) panic("volume page accounting");
            page_get(v[j]); vault.pins[np]=v[j]; put32(entries+np*PAGE_REC,j); ++np;
        }
    }
    if(nf!=s.nf || np!=s.np) panic("volume census mismatch");
    vault.publishing=s; vault.error=0; vault.capture=vault.changes; vault.target=vault.active^1;
    tx_phase(TX_ERASE); record(EV_SNAP,0,s.gen); return 0;
}
static void service_sync_waiters(int err) {
    for(u64 m=waiters[W_SYNC];m;m&=m-1) {
        Task *t=&tasks[firstbit(m)];
        if(err || t->wait_key<=vault.stable) complete_wait(t,err);
    }
    if(waiters[W_SYNC]) {
        int e=tx_begin(); if(e<0) complete_all(W_SYNC,e);
    }
}
static void tx_finish(int err) {
    for(u32 i=0;i<vault.publishing.np;++i) { page_put(vault.pins[i]); vault.pins[i]=0; }
    tx_phase(TX_IDLE);
    if(err) { vault.error=err; vault.state=VOL_FAILED; record(EV_DISKERR,0,(u64)-err); }
    else {
        vault.active=vault.target; vault.committed=vault.publishing; vault.stable=vault.capture;
        if(vault.committed.gen==~0UL) vault.state=VOL_READONLY;
        record(EV_COMMIT,0,vault.committed.gen);
        fs_change(FS_COMMIT,"/vault",NIL,vault.committed.gen,vault.stable);
    }
    service_sync_waiters(err);
}
static i64 sync_call(Task *p) {
    if(vault.state==VOL_FAILED || vault.state==VOL_DAMAGED) return -E_IO;
    if(vault.state!=VOL_WRITABLE) return vault.state==VOL_READONLY?0:-E_NODEV;
    if(vault.changes==vault.stable) return 0;
    if(!vault.phase && !scrub.phase) { int e=tx_begin(); if(e<0) return e; }
    if(local()->id!=boot_hart && ipi_ok) ipi(BIT(boot_hart));
    return park(p,W_SYNC,vault.changes,FOREVER_US);
}
static u32 tx_goal(void) {
    return vault.phase==TX_DATA?vault.publishing.np:vault.phase==TX_INDEX?vault.indices:1;
}
static int tx_submit(u32 idx) {
    u64 block=bank_start(vault.target); u32 type=B_WRITE,remain=tx_goal()-idx;
    const void *data=vault.sector;
    switch(vault.phase) {
    case TX_ERASE:
        memset(vault.sector,0,PAGE); break;
    case TX_BARRIER0: case TX_BARRIER1: case TX_BARRIER2: type=B_FLUSH; break;
    case TX_DATA: {
        block+=1+vault.indices+idx;
        int slot=block_submit(IO_COMMIT,idx,B_WRITE,block,remain,NIL,vault.pins+idx);
        if(slot<0) return slot;
        u8 *entry=vault.manifest+vault.publishing.nf*NAME_REC+idx*PAGE_REC;
        for(u32 j=0;j<disk.req[slot].count;++j)
            put32(entry+j*PAGE_REC+4,crc32c((const void *)vault.pins[idx+j],PAGE));
        return slot;
    }
    case TX_INDEX: block+=1+idx; data=vault.manifest+idx*PAGE; break;
    case TX_SEAL:
        vault.publishing.crc=crc32c(vault.manifest,index_bytes(vault.publishing.nf,vault.publishing.np));
        make_seal(vault.sector,vault.publishing);
        break;
    default: panic("invalid storage continuation");
    }
    return block_submit(IO_COMMIT,idx,type,block,remain,data,NIL);
}
static void vault_pump(void) {
    if(!vault.phase) return;
    block_reap();
    for(u32 i=0;i<disk.slots;++i) if(disk.req[i].state==Q_DONE) {
        if(disk.req[i].result<0) vault.error=disk.req[i].result;
        vault.done+=disk.req[i].count; block_release(&disk.req[i],IO_COMMIT); --vault.outstanding;
    }
    if(disk.dead) vault.error=-E_IO;
    if(vault.error) { if(!vault.outstanding) tx_finish(vault.error); return; }
    while(vault.done==tx_goal() && !vault.outstanding) {
        if(vault.phase==TX_BARRIER2) { tx_finish(0); return; }
        tx_phase(vault.phase+1);
    }
    u32 submitted=0;
    while(vault.sent<tx_goal() && vault.outstanding<disk.slots) {
        int e=tx_submit(vault.sent);
        if(e==-E_AGAIN) break;
        if(e<0) { vault.error=e; if(!vault.outstanding) tx_finish(e); break; }
        vault.sent+=disk.req[e].count; ++vault.outstanding; ++submitted;
    }
    if(submitted) block_kick();
}
static i64 volume_info(Task *p,u64 dest) {
    VolumeInfo v={vault.state,vault.phase,vault.committed.gen,vault.changes,vault.stable,
        disk.blocks>~0UL/PAGE?~0UL:disk.blocks*PAGE,vault.bank,vault.live_files,vault.live_pages,vault.done,vault.phase?tx_goal():0,
        disk.reads,disk.writes,disk.flushes,vault.recovered,(u64)(-vault.error)};
    return copyout(p,dest,&v,sizeof(v));
}

/* The scrubber reads the committed medium, not the inode cache. It owns
 * the queue and manifest workspace for the duration, but never blocks RAM
 * readers/writers. A sync arriving mid-scrub waits for its own generation. */
static u32 scrub_goal(void) {
    return scrub.phase==SC_SEAL?1:scrub.phase==SC_MANIFEST?scrub.indices:scrub.seal.np;
}
static u64 scrub_block(u32 index) {
    u64 b=bank_start(scrub.bank);
    return scrub.phase==SC_SEAL?b:scrub.phase==SC_MANIFEST?b+1+index:b+1+scrub.indices+index;
}
static void scrub_end(int err) {
    scrub.phase=SC_IDLE; scrub.error=err;
    if(err) { vault.error=err; vault.state=VOL_FAILED; record(EV_DISKERR,0,scrub.bad_block); }
    else { scrub.last_good=scrub.seal.gen; record(EV_SCRUB,0,scrub.seal.gen); }
    complete_all(W_SCRUB,err); service_sync_waiters(err);
}
static i64 scrub_call(Task *p) {
    if(vault.state==VOL_FAILED || vault.state==VOL_DAMAGED) return -E_IO;
    if(vault.state!=VOL_WRITABLE && vault.state!=VOL_READONLY) return -E_NODEV;
    if(vault.phase) return -E_BUSY;
    if(!scrub.phase) {
        scrub.phase=SC_SEAL; scrub.bank=vault.active; scrub.seal=vault.committed;
        scrub.error=0; scrub.bad_block=0;
        scrub.sent=scrub.done=scrub.flight=0; scrub.checked=0; scrub.total=1;
    }
    if(local()->id!=boot_hart && ipi_ok) ipi(BIT(boot_hart));
    return park(p,W_SCRUB,0,FOREVER_US);
}
static int scrub_check(u32 index,const u8 *page) {
    if(scrub.phase==SC_SEAL) {
        /* A self-consistent bank is not necessarily the one we committed. */
        Seal read=decode_seal(page,vault.bank),expected=scrub.seal;
        if(read.gen!=expected.gen || read.nf!=expected.nf || read.np!=expected.np ||
           read.crc!=expected.crc) return -E_IO;
        scrub.indices=(u32)(UP(index_bytes(scrub.seal.nf,scrub.seal.np))/PAGE);
        scrub.total=1+scrub.indices+scrub.seal.np;
    } else if(scrub.phase==SC_MANIFEST) memcpy(vault.manifest+index*PAGE,page,PAGE);
    else {
        u8 *rec=vault.manifest+scrub.seal.nf*NAME_REC+index*PAGE_REC;
        if(crc32c(page,PAGE)!=get32(rec+4)) return -E_IO;
    }
    return 0;
}
static void scrub_pump(void) {
    block_reap();
    for(u32 i=0;i<disk.slots;++i) if(disk.req[i].state==Q_DONE) {
        BReq *r=&disk.req[i]; u32 idx=r->index;
        if(r->owner!=IO_SCRUB || idx>=scrub_goal() || r->count>scrub_goal()-idx) panic("scrub completion index");
        if(r->result && !scrub.error) {
            scrub.error=r->result; scrub.bad_block=scrub_block(idx+(r->probe?r->probe-1:0));
        }
        for(u32 j=0;j<r->count && !scrub.error;++j) {
            int e=scrub_check(idx+j,block_buf(i+j));
            if(e) { scrub.error=e; scrub.bad_block=scrub_block(idx+j); }
            else ++scrub.checked;
        }
        scrub.done+=r->count; block_release(r,IO_SCRUB); --scrub.flight;
    }
    if(disk.dead && !scrub.error) scrub.error=-E_IO;
    if(scrub.error) { if(!scrub.flight) scrub_end(scrub.error); return; }
    while(scrub.done==scrub_goal() && !scrub.flight) {
        if(scrub.phase==SC_MANIFEST && !valid_manifest(vault.manifest,scrub.seal)) {
            scrub.bad_block=bank_start(scrub.bank)+1; scrub_end(-E_IO); return;
        }
        if(scrub.phase==SC_PAYLOAD) { scrub_end(0); return; }
        ++scrub.phase; scrub.done=scrub.sent=0;
    }
    u32 submitted=0;
    while(scrub.sent<scrub_goal() && scrub.flight<disk.slots) {
        u64 block=scrub_block(scrub.sent);
        int slot=block_submit(IO_SCRUB,scrub.sent,B_READ,block,scrub_goal()-scrub.sent,NIL,NIL);
        if(slot==-E_AGAIN) break;
        if(slot<0) {
            scrub.error=slot; scrub.bad_block=block; if(!scrub.flight) scrub_end(slot); break;
        }
        scrub.sent+=disk.req[slot].count; ++scrub.flight; ++submitted;
    }
    if(submitted) block_kick();
}

enum { F_NONE,F_NODE,F_TTY,F_NULL,F_PREAD,F_PWRITE,F_MEM,F_EVENT,F_TIMER,F_PORT_R,F_PORT_W,F_WATCH };
typedef struct { Message msg; File *rights[PORT_RIGHTS]; } Envelope;
typedef struct {
    char name[PORT_NAME];
    u32 readers,writers,head,used;
    u64 sent,received;
    Envelope mail[8];
} Port;
static Port ports[32];
typedef struct {
    u32 readers,writers,head,used;
    u8 data[2048];
} Pipe;
struct File {
    u32 refs,kind,flags;
    u64 offset,counter,due,interval;
    union { Inode *node; Pipe *pipe; VmObject *mem; Port *port; Watch *watch; };
};
static File files[256];
static Pipe pipes[48];
static File *file_new(void) {
    for(u32 i=0;i<COUNT(files);++i) if(!files[i].refs) {
        memset(&files[i],0,sizeof(files[i])); files[i].refs=1; return &files[i];
    }
    return NIL;
}
static void file_put(File *f) {
    if(!f || !f->refs) panic("bad open description");
    if(--f->refs) return;
    if(f->kind==F_NODE) { --f->node->opens; collect_node(f->node); }
    if(f->kind==F_MEM) object_put(f->mem);
    if(f->kind==F_WATCH) { f->watch->mask=0; --changes.readers; }
    if(f->kind==F_PORT_R || f->kind==F_PORT_W) {
        Port *q=f->port;
        if(f->kind==F_PORT_W) --q->writers;
        else if(!--q->readers) {
            q->name[0]=0;
            while(q->used) {
                Envelope *m=&q->mail[q->head];
                for(u32 i=0;i<m->msg.nfds;++i) file_put(m->rights[i]);
                --q->used; q->head=(q->head+1)%COUNT(q->mail);
            }
        }
        wake_channel(q);
    }
    if(f->kind==F_PREAD || f->kind==F_PWRITE) {
        Pipe *p=f->pipe;
        if(f->kind==F_PREAD) --p->readers; else --p->writers;
        wake_channel(p);
    }
    f->kind=F_NONE;
}
static int fd_free(Task *p,int start) {
    for(int i=start;i<FD_COUNT;++i) if(!p->fds[i]) return i;
    return -1;
}
static i64 fd_close(Task *p,u64 fd) {
    if(fd>=FD_COUNT || !p->fds[fd]) return -E_BADF;
    File *f=p->fds[fd]; p->fds[fd]=NIL; p->cloexec&=~(1U<<fd); file_put(f); return 0;
}
static i64 fd_dup(Task *p,u64 old,u64 dst) {
    if(old>=FD_COUNT || dst>=FD_COUNT || !p->fds[old]) return -E_BADF;
    if(old!=dst) {
        if(p->fds[dst]) fd_close(p,dst);
        File *f=p->fds[old]; ++f->refs; p->fds[dst]=f; p->cloexec&=~(1U<<dst);
    }
    return (i64)dst;
}
static i64 fd_open(Task *p,const char *path,u64 flags) {
    if((flags&~255UL) || !(flags&(O_READ|O_WRITE)) || ((flags&O_EXCL) && !(flags&O_CREATE)) ||
       ((flags&(O_APPEND|O_TRUNC|O_CREATE)) && !(flags&O_WRITE))) return -E_INVAL;
    int fd=fd_free(p,0); if(fd<0) return -E_MFILE;
    File *f=file_new(); if(!f) return -E_NFILE;
    if((flags&O_EXCL) && (same(path,"/dev/console") || same(path,"/dev/null"))) { file_put(f); return -E_EXIST; }
    if(same(path,"/dev/console")) f->kind=F_TTY;
    else if(same(path,"/dev/null")) f->kind=F_NULL;
    else {
        Inode *n=node_find(path); int err=0,in_vault=prefix(path,"/vault/");
        if(n && (flags&O_EXCL)) err=-E_EXIST;
        else if(in_vault && !vault_writable() && (flags&O_WRITE))
            err=vault.state==VOL_ABSENT || vault.state==VOL_FOREIGN?-E_NODEV:-E_ROFS;
        else if(!n && !(flags&O_CREATE)) err=-E_NOENT;
        else if(!n && !in_vault && !prefix(path,"/tmp/")) err=-E_ROFS;
        else if(!n && in_vault && !vault_fits(vault.live_files+1,vault.live_pages)) err=-E_NOSPC;
        else if(!n) {
            n=node_new(path,in_vault?N_VAULT:N_TMP);
            if(!n) err=-E_NOSPC;
            else {
                if(in_vault) { ++vault.live_files; vault_changed(); }
                fs_change(FS_CREATE,path,NIL,0,0);
            }
        } else if(n->kind==N_IMAGE && (flags&O_WRITE)) err=-E_ROFS;
        if(err) { file_put(f); return err; }
        if(flags&O_TRUNC) (void)resize_node(n,0);
        f->kind=F_NODE; f->node=n; ++n->opens;
    }
    if(flags&O_CLOEXEC) p->cloexec|=1U<<fd;
    f->flags=(u32)flags&~O_CLOEXEC; p->fds[fd]=f; return fd;
}
static i64 watch_open(Task *p,u64 name,u64 mask,u64 flags) {
    if(!mask || (mask&~(u64)FS_ALL) || (flags&~(u64)(O_CLOEXEC|O_NONBLOCK))) return -E_INVAL;
    char raw[PATH_CAP],path[PATH_CAP]; int e=copystr(p,name,raw,sizeof(raw));
    if(e<0) return e;
    if(same(raw,"/")) strput(path,sizeof(path),"/");
    else if((e=canonical(raw,path))<0) return e;
    int fd=fd_free(p,0); if(fd<0) return -E_MFILE;
    for(u32 i=0;i<COUNT(watches);++i) if(!watches[i].mask) {
        File *f=file_new(); if(!f) return -E_NFILE;
        Watch *w=&watches[i]; w->mask=mask; w->next=changes.seq+1; strput(w->path,sizeof(w->path),path);
        f->kind=F_WATCH; f->watch=w; f->flags=O_READ|(flags&O_NONBLOCK);
        if(flags&O_CLOEXEC) p->cloexec|=1U<<fd;
        p->fds[fd]=f; ++changes.readers; return fd;
    }
    return -E_NOSPC;
}
static i64 file_range(Task *p,u64 op,u64 fd,u64 a,u64 b) {
    File *f=fd<FD_COUNT?p->fds[fd]:NIL;
    if(!f || !(f->flags&(op==S_EXTENT?O_READ:O_WRITE))) return -E_BADF;
    if(f->kind!=F_NODE) return -E_NOTSUP;
    Inode *n=f->node;
    if(op==S_EXTENT) {
        if(a>=n->len) return 0;
        u64 end=n->len,kind=EXT_DATA;
        if(mutable_node(n)) {
            u64 *tab=(u64 *)n->indirect,idx=a/PAGE;
            kind=tab && tab[idx]?EXT_DATA:EXT_HOLE;
            if(tab) for(++idx;idx*PAGE<end;++idx)
                if(!!tab[idx]!=(kind==EXT_DATA)) { end=idx*PAGE; break; }
        }
        FileExtent x={a,end,kind}; int e=copyout(p,b,&x,sizeof(x)); return e<0?e:1;
    }
    if(!mutable_node(n) || (n->kind==N_VAULT && !vault_writable())) return -E_ROFS;
    return op==S_RESIZE?resize_node(n,a):punch_node(n,a,b);
}
static i64 file_clone(Task *p,u64 src,const char *path,u64 flags) {
    if(flags&~(u64)CLONE_REPLACE) return -E_INVAL;
    File *f=src<FD_COUNT?p->fds[src]:NIL; if(!f || !(f->flags&O_READ)) return -E_BADF;
    if(f->kind!=F_NODE || !mutable_node(f->node)) return -E_NOTSUP;
    Inode *from=f->node,*old=node_find(path); int vol=prefix(path,"/vault/");
    if(!vol && !prefix(path,"/tmp/")) return -E_ROFS;
    if(vol && !vault_writable())
        return vault.state==VOL_ABSENT || vault.state==VOL_FOREIGN?-E_NODEV:-E_ROFS;
    if(old && !(flags&CLONE_REPLACE)) return -E_EXIST;
    if(old==from) return 0;
    if(vol && !vault_fits(vault.live_files+!old,vault.live_pages-(old?old->npages:0)+from->npages))
        return -E_NOSPC;
    if(!old || old->opens) {
        u32 i=0; while(i<COUNT(nodes) && nodes[i].kind) ++i;
        if(i==COUNT(nodes)) return -E_NOSPC;
    }
    u64 table=0;
    if(from->npages) {
        table=page_alloc_raw(); if(!table) return -E_NOMEM;
        memcpy((void *)table,(void *)from->indirect,PAGE);
        for(u32 i=0;i<UP(from->len)/PAGE;++i) {
            u64 pa=((u64 *)table)[i]; if(pa) page_get(pa);
        }
    }
    /* No fallible operations below: readers of the old name or an open
     * handle see one complete version, including on replacement. */
    if(old) unlink_node(old);
    Inode *n=node_new(path,vol?N_VAULT:N_TMP); if(!n) panic("lost clone inode");
    n->indirect=table; n->len=from->len; n->npages=from->npages;
    if(vol) { ++vault.live_files; vault.live_pages+=n->npages; vault_changed(); }
    fs_change(FS_CLONE,path,from->linked?from->path:NIL,0,n->len);
    return 0;
}
static i64 special_fd(Task *p,u32 kind,u64 a,u64 b,u64 flags) {
    if(flags&~(u64)(O_CLOEXEC|O_NONBLOCK)) return -E_INVAL;
    int fd=fd_free(p,0); if(fd<0) return -E_MFILE;
    if(kind==F_MEM && (!a || a>OBJECT_BYTES)) return -E_INVAL;
    if(kind==F_EVENT && a>=~0UL) return -E_INVAL;
    if(kind==F_TIMER && (a>86400000000UL || b>86400000000UL)) return -E_INVAL;
    File *f=file_new(); if(!f) return -E_NFILE;
    if(kind==F_MEM && !(f->mem=object_new(a))) { file_put(f); return -E_NOMEM; }
    if(kind==F_EVENT) f->counter=a;
    if(kind==F_TIMER) { f->due=a?ticks()+us_ticks(a):0; f->interval=us_ticks(b); }
    f->kind=kind; f->flags=O_READ|(kind!=F_TIMER?O_WRITE:0)|(flags&O_NONBLOCK);
    if(flags&O_CLOEXEC) p->cloexec|=1U<<fd;
    p->fds[fd]=f; return fd;
}
static VmObject *file_snapshot(Inode *n,u64 offset,u64 len) {
    VmObject *o=object_new(len); if(!o) return NIL;
    o->origin=offset;
    if(n->kind==N_IMAGE) o->image=n->image+offset;
    else if(n->indirect) {
        u64 *src=(u64 *)n->indirect;
        for(u32 i=0;i<UP(len)/PAGE;++i) {
            u64 pa=src[offset/PAGE+i];
            if(pa) {
                if(!o->table && !(o->table=page_alloc())) { object_put(o); return NIL; }
                page_get(pa); ((u64 *)o->table)[i]=pa;
            }
        }
    }
    return o;
}
static ExecView *view_acquire(Inode *n) {
    ExecView *slot=NIL;
    for(u32 i=0;i<COUNT(views);++i) {
        ExecView *v=&views[i];
        if(v->refs && v->content==n->content) { ++v->refs; return v; }
        if(!slot && !v->refs) slot=v;
    }
    if(!slot) return NIL;
    VmObject *frozen=NIL;
    if(n->kind!=N_IMAGE && !(frozen=file_snapshot(n,0,n->len))) return NIL;
    *slot=(ExecView){.content=n->content,.length=n->len,.bytes=n->image,.frozen=frozen,.refs=1};
    return slot;
}
static i64 map_call(Task *p,u64 spec) {
    MapRequest m; int e=copyin(p,&m,spec,sizeof(m)); if(e<0) return e;
    if(!m.length || m.length>MAP_END-MAP_BASE || (m.flags&~7UL) || !(m.flags&M_READ) ||
       (m.address&(PAGE-1)) || (m.offset&(PAGE-1))) return -E_INVAL;
    u64 len=UP(m.length),lo=m.address?m.address:MAP_BASE;
    if(lo<MAP_BASE || lo>=MAP_END || len>MAP_END-lo) return -E_INVAL;
    u32 i=0;
    for(;i<p->regions;++i) {
        Region *r=&p->region[i]; if(r->hi<=lo) continue;
        if(lo<=r->lo && len<=r->lo-lo) break;
        if(m.address) return -E_BUSY;
        lo=r->hi; if(len>MAP_END-lo) return -E_NOMEM;
    }
    VmObject *o=NIL; u64 off=m.offset;
    if(m.fd==-1) {
        if(off) return -E_INVAL;
        if(m.flags&M_SHARED) {
            if(len>OBJECT_BYTES) return -E_FBIG;
            o=object_new(len); if(!o) return -E_NOMEM;
        }
    } else {
        File *f=(u64)m.fd<FD_COUNT?p->fds[m.fd]:NIL;
        if(!f || !(f->flags&O_READ)) return -E_BADF;
        if(f->kind==F_MEM) {
            o=f->mem;
            if(!(m.flags&M_SHARED) || off>=o->len || len>UP(o->len)-off) return -E_INVAL;
            ++o->refs;
        } else if(f->kind==F_NODE) {
            if((m.flags&M_SHARED) || off>=f->node->len || m.length>f->node->len-off ||
               len>OBJECT_BYTES) return -E_INVAL;
            o=file_snapshot(f->node,off,smaller(len,f->node->len-off)); if(!o) return -E_NOMEM;
            off=0;
        } else return -E_INVAL;
    }
    Region r={lo,lo+len,off,m.flags,o};
    int left=i && region_joins(&p->region[i-1],&r);
    int right=i<p->regions && region_joins(&r,&p->region[i]);
    if(left) {
        p->region[i-1].hi=right?p->region[i].hi:r.hi; object_put(o);
        if(right) {
            object_put(p->region[i].obj); --p->regions;
            memmove(p->region+i,p->region+i+1,(p->regions-i)*sizeof(r));
        }
    } else if(right) {
        p->region[i].lo=lo; p->region[i].offset=off; object_put(o);
    } else {
        if(p->regions==VMA_CAP) { object_put(o); return -E_NOSPC; }
        memmove(p->region+i+1,p->region+i,(p->regions-i)*sizeof(r));
        p->region[i]=r; ++p->regions;
    }
    record(EV_MAP,p->pid,lo);
    return (i64)lo;
}
static i64 fd_stat(Task *p,u64 fd,u64 dst) {
    File *f=fd<FD_COUNT?p->fds[fd]:NIL; if(!f) return -E_BADF;
    static const u8 kind[]={0,K_REG,K_TERM,K_DISCARD,K_PIPE,K_PIPE,K_MEMORY,K_COUNTER,K_TIMER,K_PORT,K_PORT,K_WATCH};
    FileStat s={f->kind==F_NODE?f->node->len:f->kind==F_MEM?f->mem->len:0,kind[f->kind],f->flags};
    return copyout(p,dst,&s,sizeof(s));
}
/* A port name advertises a receiver, not a permanent file. Sending an fd
 * delegates exactly that open description. Queues own references in flight;
 * port endpoints themselves cannot be attached, so queues cannot form an
 * unreachable reference cycle. On EMFILE or copyout failure nothing moves. */
static i64 port_open(Task *p,u64 uname,u64 op,u64 flags) {
    char name[PORT_NAME]; int e=copystr(p,uname,name,sizeof(name)); if(e<0) return e;
    if(!*name || op>PORT_CONNECT || (flags&~(u64)(O_CLOEXEC|O_NONBLOCK))) return -E_INVAL;
    for(const char *s=name;*s;++s) if(!((*s>='a' && *s<='z') || (*s>='A' && *s<='Z') ||
       (*s>='0' && *s<='9') || *s=='-' || *s=='_' || *s=='.')) return -E_INVAL;
    Port *found=NIL,*unused=NIL;
    for(u32 i=0;i<COUNT(ports);++i) {
        if(ports[i].readers && same(name,ports[i].name)) found=&ports[i];
        if(!ports[i].readers && !ports[i].writers && !unused) unused=&ports[i];
    }
    if(op==PORT_BIND && found) return -E_EXIST;
    if(op==PORT_BIND && !unused) return -E_NOSPC;
    if(op==PORT_CONNECT && !found) return -E_NOENT;
    int fd=fd_free(p,0); if(fd<0) return -E_MFILE;
    File *f=file_new(); if(!f) return -E_NFILE;
    if(op==PORT_BIND) {
        found=unused; memset(found,0,sizeof(*found)); strput(found->name,sizeof(found->name),name);
        found->readers=1; f->kind=F_PORT_R; f->flags=O_READ;
    } else { ++found->writers; f->kind=F_PORT_W; f->flags=O_WRITE; }
    f->port=found; f->flags|=flags&O_NONBLOCK; p->fds[fd]=f;
    if(flags&O_CLOEXEC) p->cloexec|=1U<<fd;
    return fd;
}
static i64 port_send(Task *p,u64 fd,u64 user) {
    File *f=fd<FD_COUNT?p->fds[fd]:NIL; if(!f || f->kind!=F_PORT_W) return -E_BADF;
    Port *q=f->port; if(!q->readers) return -E_PIPE;
    if(q->used==COUNT(q->mail)) return f->flags&O_NONBLOCK?-E_AGAIN:block_again(p,q);
    Message m; int e=copyin(p,&m,user,sizeof(m)); if(e<0) return e;
    if(m.len>PORT_BYTES || m.nfds>PORT_RIGHTS) return -E_2BIG;
    File *rights[PORT_RIGHTS];
    for(u32 i=0;i<m.nfds;++i) {
        if((u32)m.fd[i]>=FD_COUNT || !(rights[i]=p->fds[m.fd[i]])) return -E_BADF;
        if(rights[i]->kind==F_PORT_R || rights[i]->kind==F_PORT_W) return -E_PERM;
    }
    Envelope *v=&q->mail[(q->head+q->used)%COUNT(q->mail)]; memset(v,0,sizeof(*v));
    v->msg.sender=p->pid; v->msg.len=m.len; v->msg.nfds=m.nfds; memcpy(v->msg.data,m.data,m.len);
    for(u32 i=0;i<m.nfds;++i) { ++rights[i]->refs; v->rights[i]=rights[i]; }
    ++q->used; ++q->sent; wake_channel(q); return 0;
}
static i64 port_recv(Task *p,u64 fd,u64 user) {
    File *f=fd<FD_COUNT?p->fds[fd]:NIL; if(!f || f->kind!=F_PORT_R) return -E_BADF;
    Port *q=f->port; if(!q->used) return f->flags&O_NONBLOCK?-E_AGAIN:block_again(p,q);
    Envelope *v=&q->mail[q->head]; Message m=v->msg; int next=0;
    for(u32 i=0;i<m.nfds;++i) {
        int slot=fd_free(p,next); if(slot<0) return -E_MFILE; m.fd[i]=slot; next=slot+1;
    }
    int e=copyout(p,user,&m,sizeof(m)); if(e<0) return e;
    for(u32 i=0;i<m.nfds;++i) { p->fds[m.fd[i]]=v->rights[i]; p->cloexec|=1U<<m.fd[i]; }
    memset(v,0,sizeof(*v)); q->head=(q->head+1)%COUNT(q->mail); --q->used; ++q->received;
    wake_channel(q); return 0;
}
static i64 port_list(Task *p,u64 dst,u64 cap) {
    PortInfo out[COUNT(ports)]; u32 n=0;
    for(u32 i=0;i<COUNT(ports) && n<cap;++i) if(ports[i].readers) {
        Port *q=&ports[i]; PortInfo *v=&out[n++]; memset(v,0,sizeof(*v));
        strput(v->name,sizeof(v->name),q->name); v->depth=q->used; v->capacity=COUNT(q->mail);
        v->writers=q->writers; v->sent=q->sent; v->received=q->received;
    }
    int e=copyout(p,dst,out,n*sizeof(*out)); return e<0?(i64)e:(i64)n;
}
static i64 new_pipe(Task *p,u64 userfds) {
    int pair[2]; pair[0]=fd_free(p,0); pair[1]=pair[0]<0?-1:fd_free(p,pair[0]+1);
    if(pair[1]<0) return -E_MFILE;
    Pipe *q=NIL;
    for(u32 i=0;i<COUNT(pipes);++i) if(!pipes[i].readers && !pipes[i].writers) { q=&pipes[i]; break; }
    if(!q) return -E_NFILE;
    File *r=file_new(),*w=file_new();
    if(!r || !w) { if(r) file_put(r); if(w) file_put(w); return -E_NFILE; }
    int e=copyout(p,userfds,pair,sizeof(pair));
    if(e<0) { file_put(r); file_put(w); return e; }
    q->head=q->used=0; q->readers=q->writers=1;
    r->kind=F_PREAD; r->pipe=q; r->flags=O_READ;
    w->kind=F_PWRITE; w->pipe=q; w->flags=O_WRITE;
    p->fds[pair[0]]=r; p->fds[pair[1]]=w; return 0;
}

/* A terminal record ends on the final byte, not at the next caller's
 * buffer boundary. ^D can thus publish a short, unterminated record. */
enum { TTY_END=256, TTY_EOF=512, TTY_TOOLONG=1024 };
static struct {
    u16 q[2048];
    u8 edit[384];
    u32 head,used,nedit,cr;
    i32 foreground;
    u64 lost,excess;
} tty;
static void tty_commit(int newline) {
    u32 n=tty.nedit+(newline!=0),need=n?n:1;
    if(tty.excess) {
        u64 lost=n+tty.excess; tty.lost+=lost; record(EV_DROP,0,lost);
        if(tty.used<COUNT(tty.q)) {
            tty.q[(tty.head+tty.used++)%COUNT(tty.q)]=TTY_END|TTY_TOOLONG;
            wake_channel(&tty);
        }
    } else if(need>COUNT(tty.q)-tty.used) {
        tty.lost+=need; record(EV_DROP,0,need); rawchar(7);
    } else {
        for(u32 i=0;i<need;++i) {
            u16 v=!n?TTY_EOF:(i<tty.nedit?tty.edit[i]:'\n');
            if(i+1==need) v|=TTY_END;
            tty.q[(tty.head+tty.used++)%COUNT(tty.q)]=v;
        }
        wake_channel(&tty);
    }
    tty.nedit=0; tty.excess=0;
}
static void tty_erase(void) {
    if(tty.excess) --tty.excess;
    else if(tty.nedit) { --tty.nedit; rawchar(8); rawchar(' '); rawchar(8); }
}
static void tty_byte(u8 c) {
    if(c=='\n' && tty.cr) { tty.cr=0; return; }
    tty.cr=c=='\r';
    if(c=='\r' || c=='\n') { kchar('\n'); tty_commit(1); }
    else if(c==4) tty_commit(0);
    else if(c==3) {
        tty.nedit=tty.head=tty.used=0; tty.excess=0; kputs("^C\n");
        if(tty.foreground==1) tty_commit(1);
        else for(u32 i=0;i<TASK_COUNT;++i)
            if(tasks[i].group==tty.foreground) signal_task(&tasks[i],130);
    } else if(c==8 || c==127) tty_erase();
    else if(c==21) { tty.excess=0; while(tty.nedit) tty_erase(); }
    else if(c==23) {
        tty.excess=0;
        while(tty.nedit && tty.edit[tty.nedit-1]==' ') tty_erase();
        while(tty.nedit && tty.edit[tty.nedit-1]!=' ') tty_erase();
    } else if(c=='\t' || c>=32) {
        if(tty.nedit==sizeof(tty.edit)) { ++tty.excess; if(tty.excess==1) rawchar(7); }
        else { tty.edit[tty.nedit++]=c; rawchar(c); }
    }
}
static void uart_drain(void) {
    for(unsigned i=0;i<256 && (uart[5]&1);++i) tty_byte(uart[0]);
}
static i64 tty_read(Task *p,u64 dst,usize n) {
    if(!tty.used || p->group!=tty.foreground) return block_again(p,&tty);
    if(tty.q[tty.head]&TTY_TOOLONG) {
        tty.head=(tty.head+1)%COUNT(tty.q); --tty.used; return -E_2BIG;
    }
    u8 buf[IO_CHUNK]; usize k=0,consumed=0;
    while(consumed<tty.used && k<n) {
        u16 c=tty.q[(tty.head+consumed)%COUNT(tty.q)]; ++consumed;
        if(!(c&TTY_EOF)) buf[k++]=(u8)c;
        if(c&TTY_END) break;
    }
    if(k) { int e=copyout(p,dst,buf,k); if(e<0) return e; }
    tty.head=(tty.head+(u32)consumed)%COUNT(tty.q); tty.used-=(u32)consumed;
    return (i64)k;
}
/* Timer descriptors have no periodic interrupt when nobody is listening.
 * Expirations accumulate arithmetically; readers and pollers put only
 * their actual next deadline on the kernel alarm heap. */
static void timer_settle(File *f,u64 now) {
    if(!f->due || now<f->due) return;
    u64 n=f->interval?1+(now-f->due)/f->interval:1;
    f->counter+=smaller(n,(~0UL-1)-f->counter);
    if(f->interval) f->due+=n*f->interval; else f->due=0;
}
static i64 mem_io(Task *p,File *f,u64 va,u64 len,int write,u64 *pos) {
    VmObject *o=f->mem;
    if(*pos>=o->len) return write?-E_FBIG:0;
    u64 base=DOWN(*pos),delta=*pos-base,user;
    u64 n=smaller(smaller(len,o->len-*pos),PAGE-larger(delta,va&(PAGE-1)));
    int e=resolve(p,va,write?V_R:V_W,&user);
    if(e<0) return e;
    /* The user buffer can be another mapping of this very memfd. */
    if(write) {
        u64 pa=object_page(o,base); if(!pa) return -E_NOMEM;
        memmove((void *)(pa+delta),(const void *)user,n);
    } else {
        u64 pa=object_resident(o,base);
        if(pa) memmove((void *)user,(const void *)(pa+delta),n);
        else memset((void *)user,0,n);
    }
    *pos+=n; return (i64)n;
}
static i64 regular_io(Task *p,File *f,u64 va,u64 len,int write,u64 *position) {
    if(f->kind!=F_MEM && f->kind!=F_NODE) return -E_SPIPE;
    if(!len) return 0;
    u64 *pos=position?position:&f->offset;
    if(f->kind==F_MEM) return mem_io(p,f,va,len,write,pos);
    Inode *node=f->node;
    u64 off=!position && write && (f->flags&O_APPEND)?node->len:*pos,done=0;
    len=smaller(len,PAGE);
    while(done<len && (write || off<node->len)) {
        u64 user,n=smaller(len-done,PAGE-(va&(PAGE-1)));
        int e=resolve(p,va,write?V_R:V_W,&user); if(e<0) return done?(i64)done:e;
        i64 k=write?node_write(node,off,(const void *)user,n):(i64)node_read(node,off,(void *)user,n);
        if(k<=0) return done?(i64)done:k;
        done+=(u64)k; va+=(u64)k; off+=(u64)k; *pos=off;
        if((u64)k<n) break;
    }
    return (i64)done;
}
static i64 pipe_io(Task *p,File *f,u64 va,u64 len,int write) {
    Pipe *q=f->pipe; usize cap=sizeof(q->data),n=smaller(len,cap),at=q->head;
    if(write) {
        if(!q->readers) return -E_PIPE;
        usize room=cap-q->used;
        if(!room || (len<=IO_CHUNK && room<n)) return f->flags&O_NONBLOCK?-E_AGAIN:block_again(p,q);
        at=(at+q->used)%cap; n=smaller(n,room);
    } else {
        if(!q->used) return !q->writers?0:f->flags&O_NONBLOCK?-E_AGAIN:block_again(p,q);
        n=smaller(n,q->used);
    }
    usize first=smaller(n,cap-at);
    /* Only publish the new ring indices after both spans have transferred. */
    if(!write) { int e=prepare_output(p,va,n); if(e<0) return e; }
    int e=user_copy(p,va,q->data+at,first,!write);
    if(!e && first<n) e=user_copy(p,va+first,q->data,n-first,!write);
    if(e<0) return e;
    if(write) q->used+=(u32)n;
    else { q->head=(u32)((at+n)%cap); q->used-=(u32)n; }
    wake_channel(q); return (i64)n;
}
static i64 fd_read(Task *p,u64 fd,u64 dst,u64 len) {
    File *f=fd<FD_COUNT?p->fds[fd]:NIL;
    if(!f || !(f->flags&O_READ)) return -E_BADF;
    if(!len || f->kind==F_NULL) return 0;
    if(f->kind==F_MEM || f->kind==F_NODE) return regular_io(p,f,dst,len,0,NIL);
    if(f->kind==F_WATCH) {
        FsEvent e; if(len<sizeof(e)) return -E_INVAL;
        if(!watch_next(f->watch,&e)) return f->flags&O_NONBLOCK?-E_AGAIN:block_again(p,&changes);
        int err=copyout(p,dst,&e,sizeof(e)); if(err<0) return err;
        f->watch->next=e.seq+1; return sizeof(e);
    }
    if(f->kind==F_PREAD) return pipe_io(p,f,dst,len,0);
    if(f->kind==F_EVENT || f->kind==F_TIMER) {
        if(len<8) return -E_INVAL;
        if(f->kind==F_TIMER) timer_settle(f,ticks());
        if(!f->counter) {
            if(f->flags&O_NONBLOCK) return -E_AGAIN;
            i64 r=block_again(p,f); if(f->kind==F_TIMER && f->due) alarm_at(p,f->due);
            return r;
        }
        int e=copyout(p,dst,&f->counter,8); if(e<0) return e;
        f->counter=0; wake_channel(f); return 8;
    }
    if(f->kind==F_TTY) {
        if((f->flags&O_NONBLOCK) && (!tty.used || p->group!=tty.foreground)) return -E_AGAIN;
        return tty_read(p,dst,smaller(len,IO_CHUNK));
    }
    return -E_BADF;
}
static i64 fd_write(Task *p,u64 fd,u64 src,u64 len) {
    File *f=fd<FD_COUNT?p->fds[fd]:NIL;
    if(!f || !(f->flags&O_WRITE)) return -E_BADF;
    if(!len) return 0;
    if(f->kind==F_NULL) return (i64)smaller(len,0x7fffffffffffffffUL);
    if(f->kind==F_MEM || f->kind==F_NODE) return regular_io(p,f,src,len,1,NIL);
    if(f->kind==F_PWRITE) return pipe_io(p,f,src,len,1);
    if(f->kind==F_EVENT) {
        u64 add; if(len!=8) return -E_INVAL;
        int e=copyin(p,&add,src,8); if(e<0) return e;
        if(add==~0UL) return -E_INVAL;
        if(add>(~0UL-1)-f->counter) return f->flags&O_NONBLOCK?-E_AGAIN:block_again(p,f);
        if(add) { f->counter+=add; wake_channel(f); }
        return 8;
    }
    if(f->kind!=F_TTY) return -E_BADF;
    u8 b[IO_CHUNK]; usize n=smaller(len,sizeof(b));
    int e=copyin(p,b,src,n); if(e<0) return e;
    for(usize i=0;i<n;++i) kchar(b[i]);
    return (i64)n;
}

static u16 fd_events(Task *p,PollItem *it,u64 now,u64 *next) {
    if(it->fd<0) return 0;
    File *f=it->fd<FD_COUNT?p->fds[it->fd]:NIL; if(!f) return P_INVALID;
    u16 possible=0,extra=0;
    switch(f->kind) {
    case F_WATCH: possible=watch_next(f->watch,NIL)?P_IN:0; break;
    case F_TTY: possible=P_OUT|((tty.used && p->group==tty.foreground)?P_IN:0); break;
    case F_PREAD:
        if(f->pipe->used || !f->pipe->writers) possible=P_IN;
        if(!f->pipe->writers) extra=P_HUP;
        break;
    case F_PWRITE:
        if(!f->pipe->readers) extra=P_ERR|P_HUP;
        else if(f->pipe->used<sizeof(f->pipe->data)) possible=P_OUT;
        break;
    case F_TIMER:
        timer_settle(f,now);
        if(f->counter) possible=P_IN;
        else if(f->due && (it->events&P_IN)) *next=smaller(*next,f->due);
        break;
    case F_EVENT: possible=(f->counter?P_IN:0)|(f->counter<~0UL-1?P_OUT:0); break;
    case F_PORT_R: possible=f->port->used?P_IN:0; break;
    case F_PORT_W:
        if(!f->port->readers) extra=P_ERR|P_HUP;
        else if(f->port->used<COUNT(f->port->mail)) possible=P_OUT;
        break;
    default: possible=P_IN|P_OUT; break;
    }
    if(!(f->flags&O_READ)) possible&=~P_IN;
    if(!(f->flags&O_WRITE)) possible&=~P_OUT;
    return (possible&it->events)|extra;
}
static i64 poll_scan(Task *p,u64 now,int entering) {
    u64 next=p->poll_limit; u32 n=0;
    for(u32 i=0;i<p->poll_n;++i) {
        p->poll[i].revents=fd_events(p,&p->poll[i],now,&next); n+=!!p->poll[i].revents;
    }
    if(n || now>=p->poll_limit) {
        int e=copyout(p,p->poll_user,p->poll,p->poll_n*sizeof(PollItem));
        i64 result=e<0?(i64)e:(i64)n;
        if(!entering) complete_wait(p,result);
        return result;
    }
    if(entering) park(p,W_POLL,0,FOREVER_US);
    alarm_at(p,next);
    return KEEP_FRAME;
}
static i64 poll_call(Task *p,u64 ptr,u64 n,u64 timeout) {
    if(n>POLL_CAP || !valid_timeout(timeout)) return -E_INVAL;
    int e=copyin(p,p->poll,ptr,n*sizeof(PollItem)); if(e<0) return e;
    p->poll_n=(u32)n; p->poll_user=ptr; u64 now=ticks();
    p->poll_limit=timeout==FOREVER_US?TIME_FOREVER:now+us_ticks(timeout);
    return poll_scan(p,now,1);
}
static void service_waits(u64 now) {
    u64 pending=poll_pending; poll_pending=0;
    for(;pending;pending&=pending-1) poll_scan(&tasks[firstbit(pending)],now,0);
    while(alarm_n && alarm_heap[1]->wake<=now) {
        Task *p=alarm_heap[1]; disarm(p);
        if(p->wait_kind==W_FUTEX) complete_wait(p,-E_TIMEDOUT);
        else if(p->wait_kind==W_POLL) poll_scan(p,now,0);
        else ready(p);
    }
}

typedef struct {
    u8 ident[16]; u16 type,machine; u32 version;
    u64 entry,phoff,shoff; u32 flags; u16 ehsize,phentsize,phnum,shentsize,shnum,shstrndx;
} ElfHeader;
typedef struct { u32 type,flags; u64 offset,vaddr,paddr,filesz,memsz,align; } ElfProgram;
typedef struct { u32 n; char v[ARG_COUNT][ARG_CAP]; } Args;
_Static_assert(sizeof(ElfHeader)==64 && sizeof(ElfProgram)==56,"ELF64 layout");
static int fetch_args(Task *p,u64 va,Args *args) {
    if(!user_span(va,sizeof(u64))) return -E_FAULT;
    args->n=0;
    for(u32 i=0;i<=ARG_COUNT;++i) {
        u64 s; int e=copyin(p,&s,va+i*sizeof(s),sizeof(s));
        if(e<0) return e;
        if(!s) return args->n?0:-E_INVAL;
        if(i==ARG_COUNT) return -E_2BIG;
        e=copystr(p,s,args->v[i],ARG_CAP); if(e<0) return e==-E_NAMELONG?-E_2BIG:e;
        ++args->n;
    }
    return -E_2BIG;
}
static int exec_image(Task *p,Inode *node,const Args *args) {
    ElfHeader h; ElfProgram ph[32];
    if(node_read(node,0,&h,sizeof(h))!=sizeof(h) || h.ident[0]!=0x7f ||
       h.ident[1]!='E' || h.ident[2]!='L' || h.ident[3]!='F' || h.ident[4]!=2 ||
       h.ident[5]!=1 || h.ident[6]!=1 || h.type!=2 || h.machine!=243 || h.version!=1 ||
       h.ehsize!=sizeof(h) || h.phentsize!=sizeof(ph[0]) || !h.phnum || h.phnum>COUNT(ph) ||
       (h.flags&~7U) || ((h.flags&6) && (!fp_ok || (h.flags&6)==6)) ||
       (h.entry&1) || !fits(h.phoff,h.phnum*sizeof(ph[0]),node->len)) return -E_NOEXEC;
    node_read(node,h.phoff,ph,h.phnum*sizeof(ph[0]));
    LoadRange ranges[COUNT(ph)]; u32 nr=0,entry_slot=~0U;
    u64 high=0,npages=0;
    for(u32 i=0;i<h.phnum;++i) {
        ElfProgram *s=&ph[i];
        if(s->type==2 || s->type==3) return -E_NOEXEC; /* dynamic or interpreter */
        if(s->type!=1) continue;
        if(s->filesz>s->memsz || (s->filesz && !fits(s->offset,s->filesz,node->len))) return -E_NOEXEC;
        if(!s->memsz) continue;
        if(s->vaddr<UMIN || !fits(s->vaddr,s->memsz,ELF_TOP) ||
           (s->flags&~7U) || !(s->flags&5) || ((s->flags&2) && (s->flags&5)!=4) ||
           ((s->vaddr^s->offset)&(PAGE-1)) ||
           (s->align>1 && ((s->align&(s->align-1)) || ((s->vaddr^s->offset)&(s->align-1)))))
            return -E_NOEXEC;
        u64 lo=DOWN(s->vaddr),hi=UP(s->vaddr+s->memsz);
        for(u32 j=0;j<i;++j) if(ph[j].type==1 && ph[j].memsz &&
           lo<UP(ph[j].vaddr+ph[j].memsz) && hi>DOWN(ph[j].vaddr)) return -E_NOEXEC;
        npages+=(hi-lo)/PAGE; if(npages>8192) return -E_2BIG;
        high=larger(high,hi);
        if((s->flags&1) && h.entry>=s->vaddr && h.entry-s->vaddr<s->memsz) entry_slot=nr;
        ranges[nr++]=(LoadRange){lo,hi,DOWN(s->offset),
            MAP_IMAGE|(s->flags&4?M_READ:0)|(s->flags&2?M_WRITE:0)|(s->flags&1?MAP_EXEC:0),
            s->vaddr,s->vaddr+s->filesz};
    }
    if(entry_slot==~0U || !args->n || args->n>ARG_COUNT) return -E_NOEXEC;
    /* Commit only after the entry page and psABI stack exist. Subsequent
     * faults read this version of the file, even after a write or unlink. */
    ExecView *view=view_acquire(node); if(!view) return -E_NOMEM;
    u64 root=user_root(); int error=-E_NOMEM;
    if(!root) goto rollback;
    int loaded=load_image_page(root,view,&ranges[entry_slot],DOWN(h.entry),V_X);
    if(loaded<0) { error=loaded; goto rollback; }
    u64 stack=map_zero(root,STACK_TOP-PAGE,V_R|V_W); if(!stack) goto rollback;
    u64 sp=STACK_TOP,layout[ARG_COUNT+10],used=0;
    layout[used++]=args->n;
    for(u32 i=0;i<args->n;++i) {
        usize n=slen(args->v[i])+1; sp-=n;
        memcpy((void *)(stack+(sp-(STACK_TOP-PAGE))),args->v[i],n); layout[used++]=sp;
    }
    layout[used++]=0; layout[used++]=0;              /* argv[], envp[] */
    layout[used++]=6; layout[used++]=PAGE;            /* AT_PAGESZ */
    layout[used++]=9; layout[used++]=h.entry;         /* AT_ENTRY */
    layout[used++]=0; layout[used++]=0;               /* AT_NULL */
    sp=(sp-used*sizeof(u64))&~15UL;
    _Static_assert(ARG_COUNT*ARG_CAP+(ARG_COUNT+10)*8+16<PAGE,"initial stack capacity");
    memcpy((void *)(stack+(sp-(STACK_TOP-PAGE))),layout,used*sizeof(u64));
    u64 old=p->root; ExecView *previous=p->executable;
    region_drop(p); p->root=root; p->executable=view; p->heap_base=p->brk=high; p->fp_tag=0;
    new_space(p); p->images=nr; memcpy(p->image,ranges,nr*sizeof(*ranges));
    u64 cadence=p->profile.interval_us; memset(&p->profile,0,sizeof(p->profile));
    p->profile.interval_us=cadence; p->prof_left=p->prof_period;
    memset(&p->f,0,sizeof(p->f)); p->f.pc=h.entry; p->f.status=SSTATUS_USER;
    p->f.x[2]=sp; p->f.x[10]=args->n; p->f.x[11]=sp+8;
    strput(p->name,sizeof(p->name),node->path);
    for(u32 i=0;i<FD_COUNT;++i) if(p->cloexec&(1U<<i)) fd_close(p,i);
    user_drop(old); view_put(previous); record(EV_EXEC,p->pid,h.entry); return 0;
rollback:
    user_drop(root); view_put(view); return error;
}
static int fetch_path(Task *p,u64 va,char out[PATH_CAP]) {
    char raw[PATH_CAP]; int e=copystr(p,va,raw,sizeof(raw)); return e<0?e:canonical(raw,out);
}
static i64 exec_call(Task *p,u64 name,u64 argv) {
    char path[PATH_CAP]; Args args;
    int e=fetch_path(p,name,path); if(e<0) return e;
    Inode *n=node_find(path); if(!n) return -E_NOENT;
    e=fetch_args(p,argv,&args); if(e<0) return e;
    e=exec_image(p,n,&args); return e<0?e:KEEP_FRAME;
}

static i32 pid_serial=1;
static int pid_wrapped;
static Task *by_pid(i64 pid) {
    for(u32 i=0;i<TASK_COUNT;++i) if(tasks[i].state!=T_UNUSED && tasks[i].pid==pid) return &tasks[i];
    return NIL;
}
static Task *task_new(void) {
    for(u32 i=0;i<TASK_COUNT;++i) if(tasks[i].state==T_UNUSED) {
        Task *p=&tasks[i]; i32 pid;
        for(;;) {
            pid=pid_serial;
            int check=pid_wrapped;
            if(pid==0x7fffffff) { pid_serial=2; pid_wrapped=1; } else ++pid_serial;
            if(!check) break;
            int used=pid==tty.foreground;
            for(u32 j=0;j<TASK_COUNT && !used;++j)
                used=tasks[j].state!=T_UNUSED && (tasks[j].pid==pid || tasks[j].group==pid);
            if(!used) break;
        }
        memset(p,0,sizeof(*p)); p->pid=pid; p->group=pid; task_state(p,T_READY);
        p->weight=1024; p->affinity=hw.harts; p->vr=vr_floor; p->last_hart=(u32)local()->id;
        return p;
    }
    return NIL;
}
static i64 fork_task(Task *parent,i64 group) {
    if(group < -1 || group>0x7fffffff) return -E_INVAL;
    if(group>0 && group!=parent->group) {
        int allowed=0;
        for(u32 i=0;i<TASK_COUNT;++i) if(tasks[i].state!=T_UNUSED &&
            tasks[i].parent==parent->pid && tasks[i].group==group) allowed=1;
        if(!allowed) return -E_PERM;
    }
    Task *c=task_new(); if(!c) return -E_AGAIN;
    int changed; c->root=clone_cow(parent->root,&changed);
    if(!c->root) { task_state(c,T_UNUSED); return -E_NOMEM; }
    if(changed) vm_changed(parent);
    new_space(c);
    c->executable=parent->executable; ++c->executable->refs;
    c->images=parent->images; memcpy(c->image,parent->image,c->images*sizeof(LoadRange));
    c->regions=parent->regions; memcpy(c->region,parent->region,c->regions*sizeof(Region));
    for(u32 i=0;i<c->regions;++i) if(c->region[i].obj) ++c->region[i].obj->refs;
    c->heap_base=parent->heap_base; c->brk=parent->brk; c->f=parent->f; c->f.x[10]=0;
    c->fp_tag=parent->fp_tag; if(c->fp_tag) c->fp=parent->fp;
    c->parent=parent->pid; c->group=group<0?c->pid:group?(i32)group:parent->group;
    c->weight=parent->weight; c->affinity=parent->affinity; c->vr=larger(vr_floor,parent->vr);
    c->cloexec=parent->cloexec;
    strput(c->name,sizeof(c->name),parent->name);
    for(u32 i=0;i<FD_COUNT;++i) if((c->fds[i]=parent->fds[i])) ++c->fds[i]->refs;
    record(EV_FORK,parent->pid,(u64)c->pid); return c->pid;
}
static void finish(Task *p,i32 status) {
    if(p->pid==1) panic("init terminated");
    if(p->state==T_RUNNING || p->state==T_UNUSED || p->state==T_ZOMBIE) panic("bad exit transition");
    disarm(p); leave_wait(p); killed_tasks&=~task_bit(p);
    for(u32 i=0;i<FD_COUNT;++i) if(p->fds[i]) fd_close(p,i);
    region_drop(p); memset(&p->rt,0,sizeof(p->rt));
    user_drop(p->root); p->root=0; view_put(p->executable); p->executable=NIL;
    task_state(p,T_ZOMBIE);
    p->killed=0; p->exit_code=status; retired_ticks+=p->cpu_ticks;
    Task *init=by_pid(1);
    for(u32 i=0;i<TASK_COUNT;++i) if(tasks[i].state!=T_UNUSED && tasks[i].parent==p->pid) {
        tasks[i].parent=1; if(init && tasks[i].state==T_ZOMBIE) wake_channel(init);
    }
    Task *parent=by_pid(p->parent);
    if(!parent) { p->parent=1; parent=init; }
    if(parent) wake_channel(parent);
    record(EV_EXIT,p->pid,(u32)status);
}
static i64 wait_task(Task *p,i64 who,u64 status,u64 nohang) {
    if((who!=-1 && (who<=0 || who>0x7fffffff)) || nohang>3) return -E_INVAL;
    int any=0;
    for(u32 i=0;i<TASK_COUNT;++i) {
        Task *c=&tasks[i];
        if(c->state==T_UNUSED || c->parent!=p->pid || (who!=-1 && c->pid!=who)) continue;
        any=1;
        if(c->state==T_ZOMBIE) {
            if(status) { int e=copyout(p,status,&c->exit_code,sizeof(c->exit_code)); if(e<0) return e; }
            i32 id=c->pid; if(!(nohang&2)) c->state=T_UNUSED; return id;
        }
    }
    if(!any) return -E_CHILD;
    return (nohang&1)?0:block_again(p,p);
}
static void init_task(void) {
    Task *p=task_new(); if(!p || p->pid!=1) panic("cannot create init");
    Args args={.n=1,.v={"/bin/sh"}};
    if(fd_open(p,"/dev/console",O_READ)!=0 || fd_open(p,"/dev/console",O_WRITE)!=1 ||
       fd_dup(p,1,2)!=2) panic("init console setup failed");
    if(exec_image(p,node_find("/bin/sh"),&args)<0) panic("embedded init ELF rejected");
    tty.foreground=p->group;
}
static i64 list_tasks(Task *p,u64 dst,u64 count) {
    TaskInfo out[TASK_COUNT]; usize n=0; u64 now=ticks();
    for(u32 i=0;i<TASK_COUNT && n<count;++i) {
        Task *t=&tasks[i]; if(t->state==T_UNUSED) continue;
        u64 elapsed=t->cpu_ticks;
        if(t->state==T_RUNNING) elapsed+=now-cpus[t->last_hart].started;
        TaskInfo *v=&out[n++]; memset(v,0,sizeof(*v));
        v->pid=t->pid; v->parent=t->parent; v->group=t->group; v->state=t==p?T_RUNNING:t->state;
        v->weight=t->weight; v->last_hart=t->last_hart; v->affinity=t->affinity; v->cpu_us=to_us(elapsed);
        strput(v->name,sizeof(v->name),t->name);
    }
    int e=copyout(p,dst,out,n*sizeof(*out)); return e<0?e:(i64)n;
}
static i64 list_events(Task *p,u64 dst,u64 cap,u64 after) {
    /* Resolving the destination can itself generate a COW event. Snapshot
     * first so that copying out cannot overwrite the records being read. */
    Event buf[64]; u64 end=event_seq,limit=smaller(cap,COUNT(buf));
    u64 oldest=end-smaller(end,COUNT(journal));
    u64 first=after?larger(oldest,smaller(after,end)):end-smaller(end,limit);
    u64 n=smaller(limit,end-first);
    for(u64 i=0;i<n;++i) buf[i]=journal[(first+i)%COUNT(journal)];
    int e=copyout(p,dst,buf,n*sizeof(*buf)); return e<0?e:(i64)n;
}
static i64 list_harts(Task *p,u64 dst,u64 cap) {
    HartInfo out[HART_COUNT]; usize n=0; u64 now=ticks(); Cpu *here=local();
    for(u32 i=0;i<HART_COUNT && n<cap;++i) if(online&BIT(i)) {
        Cpu *h=&cpus[i]; HartInfo *v=&out[n++];
        u64 usr=h->user_ticks+(h->running?now-h->started:0);
        u64 off=h->idle_ticks+((idle&BIT(i))?now-h->idle_since:0);
        *v=(HartInfo){i,h==here?(u32)p->pid:h->running?(u32)h->running->pid:0,
                      h->turns,h->migrations,h->timers,h->ipis,h->external,to_us(usr),to_us(off),
                      h->fp_loads,h->fp_saves,(u64)fp_ok};
    }
    int e=copyout(p,dst,out,n*sizeof(*out)); return e<0?e:(i64)n;
}
/* Partitioned earliest-deadline-first service above the fair class.
 * Admission rounds utilization UP. Idle periods never bank future CPU.
 * This is soft real-time: firmware and nonpreemptible kernel sections
 * contribute to dispatch latency and can overrun a budget boundary. */
static void rt_refresh(Contract *r,u64 now) {
    if(r->period && now>=r->end) {
        r->end+=(1+(now-r->end)/r->period)*r->period; r->left=r->budget;
    }
}
/* Admission alone does not bound a stream of short-lived tasks that each
 * spend an initial budget and exit. The partition also has a non-banking
 * aggregate server, independent of PIDs and contract reconfiguration. */
static u64 pool_window(void) { return ms_ticks(10); }
static u64 pool_capacity(void) { return pool_window()*3/4; }
static void pool_refresh(Cpu *c,u64 now) {
    if(!c->pool_end || now>=c->pool_end) {
        u64 w=pool_window();
        c->pool_end=boot_tick+((now-boot_tick)/w+1)*w; c->pool_left=pool_capacity();
    }
}
static void pool_consume(Cpu *c,u64 used) {
    u64 had=c->pool_left; c->pool_left-=smaller(used,had);
    if(had && !c->pool_left) ++c->pool_empty;
}
static void pool_charge(Cpu *c,u64 begin,u64 end) {
    c->pool_spent+=end-begin;
    if(begin<c->pool_end) pool_consume(c,smaller(end,c->pool_end)-begin);
    if(end>=c->pool_end) {
        c->pool_empty+=(end-c->pool_end)/pool_window();
        pool_refresh(c,end); pool_consume(c,end-larger(begin,c->pool_end-pool_window()));
    }
}
static void rt_spend(Task *t,u64 used) {
    Contract *r=&t->rt; u64 before=r->left; r->left-=smaller(r->left,used);
    if(before && !r->left) { ++r->throttles; record(EV_THROTTLE,t->pid,r->hart); }
}
static void rt_account(Task *t,u64 start,u64 stop) {
    Contract *r=&t->rt; if(!r->period) return;
    if(start<r->end) rt_spend(t,smaller(stop,r->end)-start);
    if(stop>=r->end) {
        r->throttles+=(stop-r->end)/r->period;
        rt_refresh(r,stop); rt_spend(t,stop-larger(start,r->end-r->period));
    }
}
static i64 reserve_call(Task *self,u64 pid,u64 hart,u64 budget,u64 period) {
    Task *t=pid?by_pid((i64)pid):self;
    if(!t || t->state==T_ZOMBIE) return -E_SRCH;
    if(t->pid==1 && t!=self) return -E_PERM;
    if(t->state==T_RUNNING) return -E_BUSY;
    if(!budget && !period) {
        if(t->rt.period) t->rt_hold=t->rt.end;
        memset(&t->rt,0,sizeof(t->rt)); return 0;
    }
    if(hart>=HART_COUNT || !(online&t->affinity&BIT(hart)) || budget<100 ||
       period<1000 || period>10000000 || budget>period) return -E_INVAL;
    u64 b=us_ticks(budget),d=us_ticks(period),ppm=(b*1000000+d-1)/d,total=ppm;
    if(t->rt.period) return t->rt.budget==b && t->rt.period==d && t->rt.hart==hart?0:-E_BUSY;
    if(ticks()<t->rt_hold) return -E_BUSY;
    for(u32 i=0;i<TASK_COUNT;++i) if(&tasks[i]!=t && tasks[i].rt.period && tasks[i].rt.hart==hart)
        total+=tasks[i].rt.ppm;
    if(total>750000) return -E_BUSY;
    t->rt=(Contract){b,d,b,ticks()+d,ppm,hart,0}; record(EV_RESERVE,t->pid,ppm); return 0;
}
static i64 contract_list(Task *p,u64 dst,u64 cap) {
    ContractInfo out[TASK_COUNT]; u32 n=0; u64 now=ticks();
    for(u32 i=0;i<TASK_COUNT && n<cap;++i) {
        Task *t=&tasks[i]; if(!t->rt.period) continue;
        Contract r=t->rt; rt_refresh(&r,now);
        if(t->state==T_RUNNING)
            r.left-=smaller(r.left,now-larger(cpus[r.hart].started,r.end-r.period));
        out[n++]=(ContractInfo){(u32)t->pid,r.hart,to_us(r.budget),to_us(r.period),to_us(r.left),
                                to_us(r.end-boot_tick),r.throttles,r.ppm};
    }
    int e=copyout(p,dst,out,n*sizeof(*out)); return e<0?(i64)e:(i64)n;
}
/* Bounded Space-Saving histogram. When all buckets are occupied the
 * replacement carries its predecessor's count as an explicit error bound.
 * Delayed or coalesced samples are counted as lost, never fabricated. */
static void profile_charge(Task *p,u64 elapsed,u64 pc,int timer_irq) {
    if(!p->prof_period) return;
    if(elapsed<p->prof_left) { p->prof_left-=elapsed; return; }
    u64 extra=elapsed-p->prof_left,n=1+extra/p->prof_period;
    p->prof_left=p->prof_period-extra%p->prof_period;
    ProfileInfo *s=&p->profile;
    if(!timer_irq || !user_span(pc,1)) { s->lost+=n; return; }
    s->lost+=n-1; ++s->samples; pc&=~63UL;
    u32 min=0;
    for(u32 i=0;i<s->entries;++i) {
        if(s->top[i].pc==pc) { ++s->top[i].hits; return; }
        if(s->top[i].hits<s->top[min].hits) min=i;
    }
    if(s->entries<COUNT(s->top)) s->top[s->entries++]=(HotSpot){pc,1,0};
    else { u64 prior=s->top[min].hits; s->top[min]=(HotSpot){pc,prior+1,prior}; }
}
static i64 profile_call(Task *self,u64 pid,u64 arg,int configure) {
    Task *p=pid?by_pid((i64)pid):self; if(!p) return -E_SRCH;
    if(p!=self && self->pid!=1 && p->parent!=self->pid) return -E_PERM;
    if(configure) {
        if(p->state==T_RUNNING || p->state==T_ZOMBIE) return -E_BUSY;
        if(arg && (arg<100 || arg>1000000)) return -E_INVAL;
        p->prof_period=p->prof_left=us_ticks(arg);
        if(arg) memset(&p->profile,0,sizeof(p->profile));
        p->profile.interval_us=arg; return 0;
    }
    ProfileInfo s=p->profile;
    for(u32 i=1;i<s.entries;++i) {
        HotSpot h=s.top[i]; u32 j=i;
        while(j && s.top[j-1].hits<h.hits) { s.top[j]=s.top[j-1]; --j; }
        s.top[j]=h;
    }
    return copyout(self,arg,&s,sizeof(s));
}
typedef struct { Inode *node,*victim; char dest[PATH_CAP]; } MoveStep;
static int prepare_move(Task *p,MoveStep *s,u64 from,u64 to) {
    char src[PATH_CAP]; int e=fetch_path(p,from,src); if(e<0) return e;
    e=fetch_path(p,to,s->dest); if(e<0) return e;
    Inode *n=node_find(src); if(!n) return -E_NOENT;
    if(!mutable_node(n) || (n->kind==N_VAULT && !vault_writable())) return -E_ROFS;
    if(!prefix(s->dest,n->kind==N_VAULT?"/vault/":"/tmp/")) return -E_XDEV;
    s->node=n; s->victim=node_find(s->dest); return 0;
}
/* Resolve all names in the original namespace. A destination that is
 * itself moving is not a victim: cycles need neither a spare inode nor
 * a temporary name. The world lock spans validation and publication. */
static i64 publish_moves(MoveStep *m,u32 n,int replace) {
    for(u32 i=0;i<n;++i) {
        if(m[i].node->kind!=m[0].node->kind) return -E_XDEV;
        for(u32 j=0;j<i;++j)
            if(m[i].node==m[j].node || same(m[i].dest,m[j].dest)) return -E_INVAL;
        for(u32 j=0;j<n;++j) if(m[i].victim==m[j].node) { m[i].victim=NIL; break; }
        if(m[i].victim && !replace) return -E_EXIST;
        if(m[i].victim && m[i].victim->kind!=m[i].node->kind) return -E_ROFS;
    }
    for(u32 i=0;i<n;++i) if(m[i].victim) unlink_node(m[i].victim);
    int changed=0;
    for(u32 i=0;i<n;++i) {
        Inode *f=m[i].node; if(same(f->path,m[i].dest)) continue;
        fs_change(FS_RENAME,f->path,m[i].dest,0,f->len);
        name_remove(f); strput(f->path,sizeof(f->path),m[i].dest); name_insert(f); changed=1;
    }
    if(changed && m[0].node->kind==N_VAULT) vault_changed();
    return 0;
}
static i64 moveset_call(Task *p,u64 addr,u64 count,u64 flags) {
    if(!count || count>MOVE_CAP || (flags&~(u64)MOVE_REPLACE)) return -E_INVAL;
    MovePair pairs[MOVE_CAP]; MoveStep m[MOVE_CAP];
    int e=copyin(p,pairs,addr,count*sizeof(*pairs)); if(e<0) return e;
    for(u32 i=0;i<count;++i) {
        e=prepare_move(p,&m[i],(u64)pairs[i].from,(u64)pairs[i].to); if(e<0) return e;
    }
    return publish_moves(m,(u32)count,flags&MOVE_REPLACE);
}
static i64 system_call(Task *p) {
    u64 a=p->f.x[10],b=p->f.x[11],c=p->f.x[12],op=p->f.x[17];
    char path[PATH_CAP]; int e;
    switch(op) {
    case S_ABI: {
        CairnAbi v={sizeof(v),2,1,S_COUNT,PAGE,online,FD_COUNT,VMA_CAP,
            ABI_VM|ABI_PORTS|ABI_EDF|ABI_PROFILE|ABI_FILE_RANGES|ABI_WATCH|ABI_MOVESET|
            (disk.slots && !disk.dead?ABI_DISK:0)|(fp_ok?ABI_FD_REGS:0)};
        e=copyout(p,a,&v,smaller(b,sizeof(v))); return e<0?(i64)e:(i64)sizeof(v);
    }
    case S_READ: return fd_read(p,a,b,c);
    case S_WRITE: return fd_write(p,a,b,c);
    case S_PREAD: case S_PWRITE: {
        File *f=a<FD_COUNT?p->fds[a]:NIL; int write=op==S_PWRITE; u64 pos=p->f.x[13];
        if(!f || !(f->flags&(write?O_WRITE:O_READ))) return -E_BADF;
        return regular_io(p,f,b,c,write,&pos);
    }
    case S_EXTENT: case S_RESIZE: case S_PUNCH: return file_range(p,op,a,b,c);
    case S_CLONE: e=fetch_path(p,b,path); return e<0?e:file_clone(p,a,path,c);
    case S_WATCH: return watch_open(p,a,b,c);
    case S_OPEN:
        e=fetch_path(p,a,path); return e<0?e:fd_open(p,path,b);
    case S_CLOSE: return fd_close(p,a);
    case S_DUP2: return fd_dup(p,a,b);
    case S_PIPE: return new_pipe(p,a);
    case S_MEMFD: return special_fd(p,F_MEM,a,0,b);
    case S_EVENTFD: return special_fd(p,F_EVENT,a,0,b);
    case S_TIMERFD: return special_fd(p,F_TIMER,a,b,c);
    case S_POLL: return poll_call(p,a,b,c);
    case S_PORT: return port_open(p,a,b,c);
    case S_SEND: return port_send(p,a,b);
    case S_RECV: return port_recv(p,a,b);
    case S_PORTS: return port_list(p,a,b);
    case S_FUTEX: return futex_call(p,a,b,c,p->f.x[13]);
    case S_MAP: return map_call(p,a);
    case S_UNMAP: return region_edit(p,a,b,0,1);
    case S_PROTECT: return region_edit(p,a,b,c,0);
    case S_MAPS: {
        Task *t=a?by_pid((i64)a):p; if(!t || !t->root) return -E_SRCH;
        return region_list(p,t,b,c);
    }
    case S_STATFD: return fd_stat(p,a,b);
    case S_FDCTL: {
        if(a>=FD_COUNT || !p->fds[a]) return -E_BADF;
        if(b>1) return -E_INVAL;
        File *f=p->fds[a];
        if(b && !(f->flags&O_NONBLOCK)) {
            if(f->kind==F_TTY) wake_channel(&tty);
            else if(f->kind==F_PREAD || f->kind==F_PWRITE) wake_channel(f->pipe);
            else if(f->kind==F_PORT_R || f->kind==F_PORT_W) wake_channel(f->port);
            else if(f->kind==F_EVENT || f->kind==F_TIMER) wake_channel(f);
            else if(f->kind==F_WATCH) wake_channel(&changes);
        }
        f->flags=(f->flags&~O_NONBLOCK)|(b?O_NONBLOCK:0); return 0;
    }
    case S_RESERVE: return reserve_call(p,a,b,c,p->f.x[13]);
    case S_CONTRACTS: return contract_list(p,a,b);
    case S_PROFCTL: return profile_call(p,a,b,1);
    case S_PROFILE: return profile_call(p,a,b,0);
    case S_VOLUME: return volume_info(p,a);
    case S_SYNC: return sync_call(p);
    case S_SCRUB: return scrub_call(p);
    case S_SCRUBINFO: {
        ScrubInfo v={scrub.phase,scrub.seal.gen,scrub.checked,scrub.total,scrub.last_good,
                     scrub.bad_block,(u64)-scrub.error};
        return copyout(p,a,&v,sizeof(v));
    }
    case S_MOVESET: return moveset_call(p,a,b,c);
    case S_RENAME: {
        MoveStep m; e=prepare_move(p,&m,a,b); return e<0?e:publish_moves(&m,1,1);
    }
    case S_SEEK: {
        File *f=a<FD_COUNT?p->fds[a]:NIL; if(!f) return -E_BADF;
        if(f->kind!=F_NODE && f->kind!=F_MEM) return -E_SPIPE;
        if(b>(f->kind==F_MEM?f->mem->len:mutable_node(f->node)?OBJECT_BYTES:f->node->len)) return -E_INVAL;
        f->offset=b; return (i64)b;
    }
    case S_UNLINK: {
        e=fetch_path(p,a,path); if(e<0) return e;
        Inode *n=node_find(path); if(!n) return -E_NOENT;
        if(!mutable_node(n) || (n->kind==N_VAULT && !vault_writable())) return -E_ROFS;
        unlink_node(n); fs_change(FS_REMOVE,path,NIL,0,0); return 0;
    }
    case S_FORK: return fork_task(p,(i64)a);
    case S_EXEC: return exec_call(p,a,b);
    case S_EXIT: finish(p,(i32)(a&255)); return KEEP_FRAME;
    case S_WAIT: return wait_task(p,(i64)a,b,c);
    case S_GETPID: return p->pid;
    case S_SLEEP:
        if(a>86400000) return -E_INVAL;
        if(a) { alarm_at(p,ticks()+ms_ticks(a)); task_state(p,T_SLEEPING); }
        return 0;
    case S_YIELD: if(p->rt.period) p->rt.left=0; else p->vr+=ms_ticks(1); return 0;
    case S_CLOCK: return (i64)to_us(ticks()-boot_tick);
    case S_BRK: return set_break(p,a);
    case S_TASKS: return list_tasks(p,a,b);
    case S_HARTS: return list_harts(p,a,b);
    case S_MMU: {
        TranslationInfo info[HART_COUNT]; u32 n=0;
        for(u32 i=0;i<HART_COUNT && n<b;++i) if(online&BIT(i)) {
            Cpu *h=&cpus[i]; info[n++]=(TranslationInfo){i,h->asids,h->tlb_hits,h->tlb_installs,
                h->tlb_selective,h->tlb_full,h->i_fences};
        }
        e=copyout(p,a,info,n*sizeof(*info)); return e<0?(i64)e:(i64)n;
    }
    case S_BANDWIDTH: {
        BudgetInfo v[HART_COUNT]; u32 n=0;
        u64 admitted[HART_COUNT]={0},now=ticks(),window=pool_window(),capacity=pool_capacity();
        for(u32 j=0;j<TASK_COUNT;++j) if(tasks[j].rt.period) admitted[tasks[j].rt.hart]+=tasks[j].rt.ppm;
        for(u32 i=0;i<HART_COUNT && n<b;++i) if(online&BIT(i)) {
            Cpu *h=&cpus[i]; u64 left=now>=h->pool_end?capacity:h->pool_left,spent=h->pool_spent;
            if(h->running && h->running->rt.period) {
                u64 used=now-h->started; spent+=used;
                left-=smaller(left,smaller(used,(now-boot_tick)%window));
            }
            v[n++]=(BudgetInfo){i,to_us(window),to_us(capacity),to_us(left),
                               admitted[i],to_us(spent),h->pool_empty};
        }
        e=copyout(p,a,v,n*sizeof(*v)); return e<0?(i64)e:(i64)n;
    }
    case S_TRACE: return list_events(p,a,b,c);
    case S_ISATTY: return a<FD_COUNT && p->fds[a]?(p->fds[a]->kind==F_TTY):-E_BADF;
    case S_TASKNAME: {
        char name[sizeof(p->name)]; e=copystr(p,a,name,sizeof(name)); if(e<0) return e;
        if(!*name) return -E_INVAL;
        for(char *s=name;*s;++s) if((u8)*s<32 || *s==127) return -E_INVAL;
        strput(p->name,sizeof(p->name),name); return 0;
    }
    case S_MEM: {
        MemInfo m={phys.pages,phys.free,phys.reserved,online,to_us(retired_ticks),dispatches,
                   cow_count,lazy_count,tty.lost,to_us(ticks()-boot_tick)};
        return copyout(p,a,&m,sizeof(m));
    }
    case S_DIRENT: {
        for(;a<COUNT(nodes);++a) if(nodes[a].linked) {
            DirInfo d; memset(&d,0,sizeof(d)); d.size=nodes[a].len;
            d.writable=nodes[a].kind==N_TMP || (nodes[a].kind==N_VAULT && vault_writable());
            strput(d.path,sizeof(d.path),nodes[a].path);
            e=copyout(p,b,&d,sizeof(d)); return e<0?e:(i64)a+1;
        }
        return 0;
    }
    case S_KILL: case S_PIN: case S_WEIGHT: {
        Task *t=by_pid((i64)a); if(!t || t->state==T_ZOMBIE) return -E_SRCH;
        /* One operator session, not a multi-user security model. Init alone
         * owns the terminal and reset, and cannot be killed by a peer. */
        if(t->pid==1 && (op==S_KILL || p!=t)) return -E_PERM;
        if(op==S_KILL) signal_task(t,137);
        else if(op==S_WEIGHT) {
            if(b<64 || b>8192) return -E_INVAL;
            t->weight=(u32)b;
        } else {
            if(!b || (b&~online)) return -E_INVAL;
            if(t->rt.period && !(b&BIT(t->rt.hart))) return -E_BUSY;
            t->affinity=b;
            if(ipi_ok && t->state==T_RUNNING && !(b&BIT(t->last_hart))) ipi(BIT(t->last_hart));
        }
        return 0;
    }
    case S_FOREGROUND: {
        if(p->pid!=1) return -E_PERM;
        for(u32 i=0;i<TASK_COUNT;++i) if(tasks[i].state!=T_UNUSED && tasks[i].group==(i64)a) {
            tty.foreground=(i32)a; wake_channel(&tty); return 0;
        }
        return -E_SRCH;
    }
    case S_RESET:
        if(p->pid!=1) return -E_PERM;
        if(a>1 || b>1) return -E_INVAL;
        if(!b && (vault.phase || scrub.phase || vault.changes!=vault.stable)) return -E_BUSY;
        if(!sbi_has(SBI_RESET)) return -E_NOSYS;
        (void)sbi(SBI_RESET,0,a?1:0,0,0); return -E_IO;
    default: return -E_NOSYS;
    }
}

static u64 claim_addr,poll_due;
static void plic_boot(void) {
    uart[3]=3; uart[1]=0; uart[2]=1; /* 8N1, firmware baud divisor, receiver FIFO */
    u32 ctx=hw.ctx[boot_hart];
    if(!hw.plic_pa || (hw.plic_pa&3) || hw.plic_pa>=BIT(30) || hw.plic_len>BIT(30)-hw.plic_pa ||
       !hw.irq || hw.irq>=1024 || (hw.ndev && hw.ndev<hw.irq) || ctx==~0U) return;
    u32 words=(u32)smaller(hw.ndev?hw.ndev:larger(hw.irq,disk.irq),1023)/32+1;
    u64 enables=0x2000UL+0x80UL*ctx,control=0x200000UL+0x1000UL*ctx;
    if(!fits(enables,words*4,hw.plic_len) || !fits(control,8,hw.plic_len) ||
       !fits(hw.irq*4UL,4,hw.plic_len)) return;
    u64 base=IO_BASE+hw.plic_pa;
    volatile u32 *en=(volatile u32 *)(base+enables);
    for(u32 i=0;i<words;++i) en[i]=0;
    *(volatile u32 *)(base+hw.irq*4UL)=1;
    en[hw.irq/32]=1U<<(hw.irq&31);
    if(disk.slots && !disk.dead && disk.irq && disk.irq<words*32 &&
       (!hw.ndev || disk.irq<=hw.ndev) && fits(disk.irq*4UL,4,hw.plic_len)) {
        *(volatile u32 *)(base+disk.irq*4UL)=1;
        en[disk.irq/32]|=1U<<(disk.irq&31); disk.irq_on=1;
    }
    *(volatile u32 *)(base+control)=0; claim_addr=base+control+4;
    io_fence(); uart[1]=1; io_fence();
}
static void irq_locked(u64 cause) {
    switch(cause) {
    case 1: ++local()->ipis; nudged&=~BIT(local()->id); __asm__ volatile("csrci sip,2":::"memory"); return;
    case 5: ++local()->timers; local()->armed=TIME_FOREVER; timer_at(TIME_FOREVER); return;
    case 9: {
        if(!claim_addr || local()->id!=boot_hart) panic("unexpected external interrupt");
        ++local()->external;
        volatile u32 *claim=(volatile u32 *)claim_addr;
        for(u32 i=0;i<16;++i) {
            u32 irq=*claim; if(!irq) break;
            io_fence(); if(irq==hw.irq) uart_drain();
            if(disk.irq_on && irq==disk.irq) block_reap();
            io_fence(); *claim=irq; io_fence();
        }
        return;
    }
    default: panic("unexpected supervisor interrupt");
    }
}
static void local_vectors(void) {
    CSR_W(stvec,(u64)rv_vector); CSR_W(sscratch,0); CSR_W(scounteren,0);
    __asm__ volatile("csrc sstatus,%0"::"r"(BIT(1)|BIT(18)|BIT(19)|(3UL<<13)|(3UL<<9)):"memory");
}
static void local_irqs(void) {
    local()->armed=TIME_FOREVER; timer_at(TIME_FOREVER);
    __asm__ volatile("csrci sip,2":::"memory");
    CSR_W(sie,BIT(5)|(ipi_ok?BIT(1):0)|((claim_addr && local()->id==boot_hart)?BIT(9):0));
}
static u64 weighted_ticks(u64 elapsed,u32 weight) {
    if(weight==1024) return elapsed;
    return (elapsed/weight)*1024+(elapsed%weight)*1024/weight;
}
static void account(Cpu *c,Task *p,u64 stop) {
    u64 delta=stop-c->started; p->cpu_ticks+=delta;
    if(p->rt.period) { rt_account(p,c->started,stop); pool_charge(c,c->started,stop); }
    c->user_ticks+=delta;
    p->vr+=larger(1,weighted_ticks(delta,c->run_weight));
}
static u32 locality(Task *p,Cpu *c) {
    return (p->last_hart==c->id)+2U*(p->fp_tag && p->fp_tag==c->fp_tag);
}
static void maintenance(Cpu *c,u64 now) {
    if(c->id==boot_hart) {
        if(scrub.phase) scrub_pump(); else vault_pump();
        if(disk.dead && (vault.state==VOL_WRITABLE || vault.state==VOL_READONLY)) {
            vault.state=VOL_FAILED; vault.error=-E_IO;
        }
    }
    if(!claim_addr && c->id==boot_hart && now>=poll_due) {
        uart_drain(); poll_due=now+ms_ticks(10);
    }
    for(u64 m=killed_tasks;m;m&=m-1) {
        Task *p=&tasks[firstbit(m)]; if(p->state!=T_RUNNING) finish(p,p->killed);
    }
    if(poll_pending || alarm_n) service_waits(ticks());
}
static Task *choose(Cpu *c,u64 now,u64 *slice,u64 *deadline,u64 *runnable) {
    pool_refresh(c,now);
    Task *best=NIL,*earliest=NIL; u64 minimum=TIME_FOREVER,best_vr=0,weight=0,mask=BIT(c->id);
    /* Skip empty runs, but stride directly across populated slots. Dense
     * workloads do not pay a bit scan or index multiply per candidate. */
    u64 members=sched_members; *runnable=members;
    for(Task *p=tasks;members;members>>=1,++p) {
        if(!(members&1)) { u32 skip=firstbit(members); p+=skip; members>>=skip; }
        int running=p->state==T_RUNNING;
        if(running) *runnable&=~task_bit(p);
        if(p->rt.period) {
            if(!running && p->rt.hart==c->id) {
                rt_refresh(&p->rt,now);
                if(p->rt.left && c->pool_left) {
                    if(!earliest || p->rt.end<earliest->rt.end) earliest=p;
                } else *deadline=smaller(*deadline,larger(p->rt.left?0:p->rt.end,c->pool_left?0:c->pool_end));
            }
            continue;
        }
        u64 v=p->vr;
        if(running) {
            Cpu *h=&cpus[p->last_hart]; v+=weighted_ticks(now-h->started,h->run_weight);
        }
        minimum=smaller(minimum,v);
        if(!(p->affinity&mask)) continue;
        weight+=p->weight;
        if(!running && (!best || v<best_vr || (v==best_vr && locality(p,c)>locality(best,c)))) {
            best=p; best_vr=v;
        }
    }
    if(minimum!=TIME_FOREVER) vr_floor=larger(vr_floor,minimum);
    if(earliest) {
        *slice=smaller(smaller(earliest->rt.left,earliest->rt.end-now),smaller(c->pool_left,c->pool_end-now));
        return earliest;
    }
    if(best) {
        u32 cores=0; for(u64 m=online&best->affinity;m;m&=m-1) ++cores;
        u64 share=ms_ticks(12)*best->weight*cores/weight;
        *slice=smaller(ms_ticks(12),larger(ms_ticks(1),share));
    }
    return best;
}
static void nudge_harts(Cpu *c,u64 now,u64 runnable) {
    u64 others=online&~(nudged|BIT(c->id)),available=idle&others,send=0;
    if(!ipi_ok || !others) return;
    for(;runnable;runnable&=runnable-1) {
        Task *t=&tasks[firstbit(runnable)]; u64 mask=t->affinity;
        if(t->rt.period) {
            Cpu *dest=&cpus[t->rt.hart]; mask=BIT(t->rt.hart);
            if(!(others&mask) || (send&mask) || (!dest->running && !(idle&mask))) continue;
            rt_refresh(&t->rt,now);
            u64 when=larger(t->rt.left?0:t->rt.end,dest->pool_left?0:dest->pool_end);
            /* A newly ready, throttled task may need an earlier timer on
             * its own hart, even when it cannot preempt anything yet. */
            if(when>now) { if(dest->armed<=when) continue; }
            else if(dest->running && dest->running->rt.period && dest->running->rt.end<=t->rt.end) continue;
            send|=mask; available&=~mask;
        } else {
            u64 allowed=available&mask,one=allowed&-allowed;
            available&=~one; send|=one;
        }
    }
    if(send && ipi(send)) nudged|=send;
}
static void cpu_loop(void) NORETURN;
static void cpu_loop(void) {
    Cpu *c=local(); u64 bit=BIT(c->id);
    for(;;) {
        lock(); u64 now=ticks(),slice=0,runnable=0;
        maintenance(c,now);
        u64 deadline=!claim_addr && c->id==boot_hart?poll_due:TIME_FOREVER;
        now=ticks(); Task *p=choose(c,now,&slice,&deadline,&runnable);
        if(alarm_n) deadline=smaller(deadline,alarm_heap[1]->wake);
        if(c->id==boot_hart && (vault.phase || scrub.phase))
            deadline=smaller(deadline,now+ms_ticks((vault.outstanding || scrub.flight) && disk.irq_on?25:1));
        int reload=0; SwitchPlan address={0};
        if(p) {
            if(idle&bit) c->idle_ticks+=now-c->idle_since;
            if(p->runs++ && p->last_hart!=c->id) ++c->migrations;
            idle&=~bit; runnable&=~task_bit(p); c->running=p; c->run_weight=p->weight;
            p->state=T_RUNNING; p->last_hart=(u32)c->id;
            address=translation_plan(c,p);
            p->f.status=SSTATUS_USER|(p->fp_tag?FS_CLEAN:0); ++dispatches; ++c->turns;
            if(p->fp_tag && p->fp_tag!=c->fp_tag) {
                c->fp_tag=p->fp_tag; ++c->fp_loads; reload=1;
            }
            if(c->last_pid!=p->pid) { record(EV_SWITCH,p->pid,(u32)c->last_pid); c->last_pid=p->pid; }
        } else {
            if(!(idle&bit)) c->idle_since=now;
            idle|=bit; c->last_pid=0;
        }
        nudge_harts(c,now,runnable);
        if(p) {
            c->started=ticks(); deadline=smaller(deadline,c->started+slice);
            if(p->rt.period) deadline=smaller(deadline,smaller(p->rt.end,c->pool_end));
            if(p->prof_period) deadline=smaller(deadline,c->started+p->prof_left);
        }
        if(c->armed!=deadline) { c->armed=deadline; timer_at(deadline); }
        unlock();
        if(p) {
            translation_enter(address); if(reload) rv_fp_load(&p->fp);
            rv_enter_user(&p->f,c->landing);
        }
        /* With SIE clear, an enabled pending source still releases WFI.
         * Opening SIE AFTER WFI closes the classic interrupt-before-sleep
         * race. The privileged ISA reevaluates interrupts at the CSR write. */
        __asm__ volatile("wfi\ncsrsi sstatus,2\ncsrci sstatus,2":::"memory");
    }
}
static void user_fault(Task *p,u64 cause,u64 address) {
    record(EV_FAULT,p->pid,address);
    kputs("\ncairn: pid "); khex((u32)p->pid); kputs(" "); kputs(p->name);
    kputs(" fault "); khex(cause); kputs(" pc "); khex(p->f.pc); kputs(" address "); khex(address); kputs("\n");
    finish(p,cause==2?132:cause==3?133:139);
}
void rv_trap_c(Frame *f) {
    u64 code=f->cause&~BIT(63); int interrupt=(f->cause&BIT(63))!=0;
    if(f->status&SSTATUS_SPP) {
        if(!interrupt) panic("supervisor exception");
        lock(); irq_locked(code); unlock(); return;
    }
    u64 stopped=ticks(); Cpu *c=local(); translation_kernel(c);
    lock(); if(!c->asids) ++c->tlb_full;
    Task *p=c->running;
    if(!p || p->state!=T_RUNNING || p->last_hart!=c->id) panic("trap without run ownership");
    u64 fs=f->status&FS_MASK;
    if(fs) {
        if(!fp_ok || !p->fp_tag || c->fp_tag!=p->fp_tag) panic("floating-point ownership mismatch");
        /* A tag names contents, not a task: an unchanged child can reuse
         * its parent's on-hart copy. A dirty save mints a never-reused tag,
         * invalidating old replicas without any interprocessor messages. */
        if(fs==FS_MASK) {
            rv_fp_store(&p->fp); c->fp_tag=p->fp_tag=fresh_fp_tag(); ++c->fp_saves;
        }
        __asm__ volatile("csrc sstatus,%0"::"r"(FS_MASK):"memory");
    }
    profile_charge(p,stopped-c->started,f->pc,interrupt && code==5);
    account(c,p,stopped); c->running=NIL; p->state=T_READY; p->f=*f;
    if(interrupt) irq_locked(code);
    else if(!p->killed) {
        if(code==8) {
            p->f.pc+=4; i64 v=system_call(p);
            if(v!=KEEP_FRAME) p->f.x[10]=(u64)v;
        } else if(code==12 || code==13 || code==15) {
            u64 va=f->bad,perm=code==12?V_X:code==13?V_R:V_W,pa=0;
            u64 *slot=user_span(va,1)?pt_slot(p->root,va,0,0):NIL;
            /* An already-permitted leaf fault is not a demand miss. Never
             * keep retrying an instruction on an unrepairable mapping. */
            if((slot && (*slot&V_V) && (*slot&perm)) || resolve(p,va,perm,&pa)<0)
                user_fault(p,code,va);
        } else if(code!=2 || !activate_fp(p)) user_fault(p,code,f->bad);
    }
    if(p->killed && p->state!=T_ZOMBIE) finish(p,p->killed);
    unlock(); cpu_loop();
}

void secondary_main(u64 hart,u64 opaque) NORETURN;
void secondary_main(u64 hart,u64 opaque) {
    (void)opaque;
    while(!__atomic_load_n(&boot_gate,__ATOMIC_ACQUIRE)) __asm__ volatile("nop");
    bind_cpu(hart); local_vectors(); switch_root(kroot); probe_asids(local()); local_irqs();
    lock(); online|=BIT(hart); record(EV_ONLINE,0,hart); unlock();
    cpu_loop();
}
void boot_main(u64 hart,u64 dtb) NORETURN;
void boot_main(u64 hart,u64 dtb) {
    /* Firmware chooses the boot hart; do not assume it is CPU zero. Its
     * live stack is in a separate NOLOAD region outside the BSS clear. */
    memset(__bss_begin,0,(u64)__bss_end-(u64)__bss_begin);
    bind_cpu(hart); boot_hart=hart; local_vectors(); boot_tick=ticks();
    if(!dt_read(dtb)) panic("invalid FDT or unsupported virt platform");
    hw.harts|=BIT(hart); uart=(volatile u8 *)hw.uart_pa;
    kputs("\ncairn: RV64 supervisor  boot hart "); khex(hart); kputs("\n");
    if(!sbi_has(SBI_TIME)) panic("OpenSBI TIME required");
    phys_boot(); vm_boot(); probe_asids(local()); fs_boot(); vault_mount(); plic_boot();
    online=BIT(hart); ipi_ok=sbi_has(SBI_IPI);
    record(EV_BOOT,0,phys.pages); record(EV_ONLINE,0,hart);
    u64 launched=BIT(hart);
    if(ipi_ok && sbi_has(SBI_HSM)) {
        for(u32 h=0;h<HART_COUNT;++h) if(h!=hart && (hw.harts&BIT(h))) {
            SbiRet s=sbi(SBI_HSM,0,h,(u64)_secondary,0);
            if(!s.error) launched|=BIT(h);
        }
    }
    hw.harts=launched; fp_ok=(hw.dharts&launched)==launched; init_task();
    kputs("cairn: Sv39  free frames "); khex(phys.free); kputs("  hart mask "); khex(launched);
    kputs(fp_ok?"  lazy F/D":"  integer"); kputs(claim_addr?"  console irq\n":"  console timer\n");
    local_irqs();
    __atomic_store_n(&boot_gate,1,__ATOMIC_RELEASE);
    cpu_loop();
}

#endif /* CAIRN_USER */
#endif /* CAIRN_NATIVE */
#endif /* linker script / C */
#endif /* CAIRN_SOURCE_INCLUDED */
