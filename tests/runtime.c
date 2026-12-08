/* Exercise the fast paths through actual native loads, stores and ecalls. */
#define CAIRN_NATIVE
#define CAIRN_NATIVE_ENTRY
#include "../cairn.c"

#define STR_(x) #x
#define STR(x) STR_(x)
#define CHECK(x) do { if(!(x)) { static const char fail[]="runtime.c:" STR(__LINE__) ": " #x "\n"; \
    cairn_write(2,fail,sizeof(fail)-1); return 1; } } while(0)
static u8 bytes[PAGE] __attribute__((aligned(PAGE)));
static u8 output[PAGE] __attribute__((aligned(PAGE)));

static int guarded_copies(void) {
    MapRequest m={0,3*PAGE,0,M_READ|M_WRITE,-1};
    i64 va=cairn_map(&m); CHECK(va>0);
    u8 *p=(u8 *)va+PAGE;
    CHECK(!cairn_unmap(p-PAGE,PAGE) && !cairn_unmap(p+PAGE,PAGE));
    for(usize i=0;i<PAGE;++i) p[i]=bytes[i]=(u8)(13*i+(i>>5));
    for(usize n=60;n<=137;++n) for(usize offset=1;offset<=8;++offset) {
        u8 *d=output+offset; d[-1]=d[n]=0xaa;
        /* Last source byte touches the upper guard; all 64 alignments occur. */
        memcpy(d,p+PAGE-n,n);
        CHECK(d[-1]==0xaa && d[n]==0xaa && !memcmp(d,bytes+PAGE-n,n));
    }
    for(usize delta=1;delta<=16;++delta) {
        for(usize i=0;i<256;++i) output[i]=bytes[i];
        memmove(output,output+delta,211); CHECK(!memcmp(output,bytes+delta,211));
        memmove(output+delta,output,211); CHECK(!memcmp(output+delta,bytes+delta,211));
    }
    CHECK(!cairn_unmap(p,PAGE)); return 0;
}

static int zero_aliases(void) {
    MapRequest m={0,32*PAGE,0,M_READ|M_WRITE,-1};
    i64 va=cairn_map(&m); CHECK(va>0); volatile u8 *p=(volatile u8 *)va;
    p[6*PAGE]=41;
    CHECK(!cairn_unmap((void *)(va+10*PAGE),PAGE));
    int fd=cairn_memfd(PAGE,0); CHECK(fd>=0 && cairn_write(fd,"S",1)==1);
    MapRequest shared={va+10*PAGE,PAGE,0,M_READ|M_WRITE|M_SHARED,fd};
    CHECK(cairn_map(&shared)==(i64)shared.address);
    CHECK(!p[0] && !p[9*PAGE] && p[6*PAGE]==41 && p[10*PAGE]=='S');
    CHECK(!cairn_protect((void *)va,4*PAGE,M_READ));
    i64 child=cairn_fork(0); CHECK(child>=0);
    if(!child) {
        if(cairn_protect((void *)va,4*PAGE,M_READ|M_WRITE)) cairn_exit(1);
        p[PAGE]='X'; p[10*PAGE]='T';
        cairn_exit(p[0] || p[2*PAGE] || p[PAGE]!='X');
    }
    i32 status; CHECK(cairn_wait(child,&status,0)==child && !status);
    CHECK(!p[PAGE] && p[10*PAGE]=='T');
    CHECK(!cairn_protect((void *)va,4*PAGE,M_READ|M_WRITE));
    CHECK(cairn_pread(fd,(void *)(va+PAGE),1,0)==1 && p[PAGE]=='T' && !p[0] && !p[2*PAGE]);
    CHECK(!cairn_unmap((void *)va,m.length)); cairn_close(fd); return 0;
}

static int atomic_pipe(void) {
    i32 pair[2]; CHECK(!cairn_call4(S_PIPE,(u64)pair,0,0,0));
    CHECK(!cairn_call4(S_FDCTL,pair[1],1,0,0));
    i64 n,used=0;
    while((n=cairn_write(pair[1],bytes,sizeof(bytes)))>0) used+=n;
    CHECK(n==-E_AGAIN && used>=512);
    CHECK(cairn_read(pair[0],output,1)==1);
    CHECK(cairn_write(pair[1],bytes,512)==-E_AGAIN);
    for(i64 left=used-1;left;) {
        n=cairn_read(pair[0],output,(usize)left<sizeof(output)?(usize)left:sizeof(output));
        CHECK(n>0 && n<=left); left-=n;
    }
    CHECK(cairn_write(pair[1],bytes,512)==512);
    cairn_close(pair[1]); CHECK(cairn_read(pair[0],output,sizeof(output))==512 && !memcmp(output,bytes,512));
    CHECK(!cairn_read(pair[0],output,1)); cairn_close(pair[0]); return 0;
}
static int reservation_wakeup(void) {
    CairnAbi abi; CHECK(cairn_abi(&abi)==sizeof(abi) && abi.online);
    u32 hart=0; while(abi.online>>(hart+1)) ++hart;
    i64 pid=cairn_call4(S_GETPID,0,0,0,0);
    CHECK(!cairn_call4(S_PIN,pid,1UL<<hart,0,0) && !cairn_reserve(hart,2000,10000));
    ContractInfo a,b; CHECK(cairn_call4(S_CONTRACTS,(u64)&a,1,0,0)==1 && a.pid==(u64)pid);
    CHECK(!cairn_call4(S_YIELD,0,0,0,0));
    CHECK(cairn_call4(S_CONTRACTS,(u64)&b,1,0,0)==1 && b.hart==hart && b.deadline_us>a.deadline_us);
    static TaskInfo tasks[TASK_COUNT]; i64 n=cairn_call4(S_TASKS,(u64)tasks,TASK_COUNT,0,0); int found=0;
    for(i64 i=0;i<n;++i) if(tasks[i].pid==pid) found=tasks[i].last_hart==hart;
    CHECK(found && !cairn_reserve(hart,0,0)); return 0;
}
int cairn_main(int argc,char **argv) {
    (void)argc; (void)argv;
    return guarded_copies() || zero_aliases() || atomic_pipe() || reservation_wakeup();
}
