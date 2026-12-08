/* This one ELF runs unchanged on the reference and candidate kernels. */
#define CAIRN_NATIVE
#define CAIRN_NATIVE_ENTRY
#include "../cairn.c"

static u8 pattern[PAGE] __attribute__((aligned(PAGE)));
static u8 buffer[PAGE] __attribute__((aligned(PAGE)));

static void metric(const char *name,u64 value) {
    char out[80],digits[24]; usize n=0,k=0;
    while(*name) out[n++]=*name++;
    out[n++]='=';
    do { digits[k++]=(char)('0'+value%10); value/=10; } while(value);
    while(k) out[n++]=digits[--k];
    out[n++]='\n'; cairn_write(1,out,n);
}
#define REQUIRE(x) do { if(!(x)) { metric("failed_line",__LINE__); return 1; } } while(0)
static u64 now(void) { return cairn_call4(S_CLOCK,0,0,0,0); }
static volatile u32 private_id;
static int crowded(void) {
    MapRequest m={0,PAGE,0,M_READ|M_WRITE|M_SHARED,-1};
    i64 va=cairn_map(&m); REQUIRE(va>0); u32 *gate=(u32 *)va; i32 ids[40],status;
    for(u32 i=0;i<COUNT(ids);++i) {
        i64 child=cairn_fork(0); REQUIRE(child>=0);
        if(!child) {
            private_id=i+1;
            while(!__atomic_load_n(gate,__ATOMIC_ACQUIRE)) {
                i64 r=cairn_futex(gate,FX_WAIT,0,FOREVER_US); if(r<0 && r!=-E_AGAIN) cairn_exit(1);
            }
            for(u32 j=0;j<64;++j) {
                cairn_call4(S_YIELD,0,0,0,0); if(private_id!=i+1) cairn_exit(1);
            }
            cairn_exit(0);
        }
        ids[i]=(i32)child;
    }
    u64 t=now(); __atomic_store_n(gate,1,__ATOMIC_RELEASE);
    REQUIRE(cairn_futex(gate,FX_WAKE,COUNT(ids),0)>=0);
    for(u32 i=0;i<COUNT(ids);++i) REQUIRE(cairn_wait(ids[i],&status,0)==ids[i] && !status);
    metric("crowded_us",now()-t); REQUIRE(!cairn_unmap((void *)va,PAGE)); return 0;
}
static void filename(char *s,u32 i) {
    memcpy(s,"/tmp/build-output-000",22);
    s[18]+=(char)(i/100); s[19]+=(char)(i/10%10); s[20]+=(char)(i%10);
}
static int cpu_work(void) {
    char path[24];
    for(u32 i=0;i<144;++i) {
        filename(path,i); int fd=cairn_open(path,O_CREATE|O_WRITE); REQUIRE(fd>=0); cairn_close(fd);
    }
    u64 t=now();
    for(u32 i=0;i<8192;++i) {
        filename(path,(i*53)%144); int fd=cairn_open(path,O_READ); REQUIRE(fd>=0); cairn_close(fd);
    }
    metric("lookup_us",now()-t);
    t=now();
    for(u32 i=0;i<12000;++i) REQUIRE(cairn_call4(S_GETPID,0,0,0,0)>0);
    metric("dispatch_us",now()-t);
    int fd=cairn_open("/tmp/records",O_CREATE|O_READ|O_WRITE); REQUIRE(fd>=0);
    REQUIRE(cairn_pwrite(fd,pattern,PAGE,0)==PAGE && cairn_pwrite(fd,pattern,PAGE,PAGE)==PAGE);
    t=now();
    for(u32 i=0;i<2048;++i) {
        u32 offset=1+i%7; REQUIRE(cairn_pread(fd,buffer,PAGE,offset)==PAGE);
        REQUIRE(buffer[0]==pattern[offset] && buffer[PAGE-1]==pattern[offset-1]);
    }
    metric("unaligned_read_us",now()-t); cairn_close(fd);

    i32 fds[2],status; u64 bytes=0,reads=0; t=now();
    REQUIRE(!cairn_call4(S_PIPE,(u64)fds,0,0,0));
    i64 child=cairn_fork(0); REQUIRE(child>=0);
    if(!child) {
        cairn_close(fds[0]);
        for(u32 i=0;i<256;++i) for(u32 d=0;d<PAGE;) {
            i64 n=cairn_write(fds[1],pattern+d,PAGE-d); if(n<=0) cairn_exit(1); d+=(u32)n;
        }
        cairn_exit(0);
    }
    cairn_close(fds[1]);
    for(;;) {
        i64 n=cairn_read(fds[0],buffer,sizeof(buffer)); REQUIRE(n>=0); if(!n) break;
        for(i64 i=0;i<n;++i) REQUIRE(buffer[i]==pattern[(bytes+i)%PAGE]);
        bytes+=n; ++reads;
    }
    REQUIRE(cairn_wait(child,&status,0)==child && !status && bytes==256*PAGE);
    cairn_close(fds[0]); metric("pipe_us",now()-t); metric("pipe_reads",reads);

    const u64 len=16*1024*1024;
    MapRequest map={0,len,0,M_READ|M_WRITE,-1}; i64 va=cairn_map(&map); REQUIRE(va>0);
    volatile u8 *p=(volatile u8 *)va; MemInfo a,b;
    REQUIRE(!cairn_call4(S_MEM,(u64)&a,0,0,0)); t=now();
    for(u64 i=0;i<len;i+=PAGE) REQUIRE(p[i]==0);
    u64 elapsed=now()-t; REQUIRE(!cairn_call4(S_MEM,(u64)&b,0,0,0));
    metric("zero_read_us",elapsed); metric("zero_frames",a.free-b.free);
    /* Also measure the write side; an optimization must not just hide cost. */
    t=now();
    for(u64 i=0;i<len;i+=PAGE) p[i]=1;
    metric("read_then_write_us",elapsed+now()-t);
    REQUIRE(!cairn_unmap((void *)va,len));
    return crowded();
}
static int populate(void) {
    int fd=cairn_open("/vault/data",O_READ|O_WRITE|O_CREATE|O_EXCL); REQUIRE(fd>=0);
    for(u32 i=0;i<512;++i) {
        pattern[0]=(u8)i; pattern[1]=(u8)(i>>8);
        REQUIRE(cairn_pwrite(fd,pattern,PAGE,i*PAGE)==PAGE);
    }
    for(u32 i=1;i<8;++i) {
        char name[]="/vault/clone0"; name[sizeof(name)-2]+=(char)i;
        REQUIRE(!cairn_clone(fd,name,0));
    }
    cairn_close(fd); REQUIRE(!cairn_sync()); return 0;
}
int cairn_main(int argc,char **argv) {
    for(usize i=0;i<PAGE;++i) pattern[i]=(u8)(i*17+(i>>5));
    return argc==2 && argv[1][0]=='d'?populate():cpu_work();
}
