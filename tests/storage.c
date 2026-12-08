/* A separately linked SDK client: these assertions cross the actual U/S
 * boundary, rather than sharing the kernel's inode or page-table helpers. */
#define CAIRN_NATIVE
#define CAIRN_NATIVE_ENTRY
#include "../cairn.c"

#define STR_(x) #x
#define STR(x) STR_(x)
#define CHECK(expr) do { if(!(expr)) { \
    static const char msg[]="storage.c:" STR(__LINE__) ": " #expr "\n"; \
    cairn_write(2,msg,sizeof(msg)-1); return 1; } } while(0)

static u8 page[PAGE] __attribute__((aligned(PAGE)));
static u8 output[PAGE] __attribute__((aligned(PAGE)));
static int extent(int fd,u64 start,u64 end,u64 kind) {
    FileExtent x;
    return cairn_extent(fd,start,&x)==1 && x.start==start && x.end==end && x.kind==kind;
}
static int sparse_files(void) {
    for(u32 i=0;i<PAGE;++i) page[i]=(u8)(1+i%251);
    int fd=cairn_open("/tmp/source",O_CREATE|O_READ|O_WRITE|O_APPEND);
    CHECK(fd>=0 && cairn_seek(fd,17)==17);
    CHECK(cairn_pwrite(fd,page,PAGE,0)==PAGE);
    CHECK(cairn_pwrite(fd,page,PAGE,2*PAGE)==PAGE);
    CHECK(cairn_pwrite(fd,page,PAGE,4*PAGE)==PAGE);
    CHECK(cairn_read(fd,output,1)==1 && output[0]==page[17]);
    MapRequest map={0,5*PAGE,0,M_READ,fd};
    i64 va=cairn_map(&map); CHECK(va>0);
    CHECK(cairn_clone(fd,"/tmp/checkpoint",0)==0);
    int old=cairn_open("/tmp/checkpoint",O_READ); CHECK(old>=0);
    CHECK(cairn_punch(fd,17,4*PAGE+8-17)==0);
    CHECK(extent(fd,17,PAGE,EXT_DATA) && extent(fd,PAGE,4*PAGE,EXT_HOLE));
    CHECK(extent(fd,4*PAGE,5*PAGE,EXT_DATA));
    CHECK(cairn_pread(fd,output,PAGE,0)==PAGE);
    CHECK(!memcmp(output,page,17));
    for(u32 i=17;i<PAGE;++i) CHECK(output[i]==0);
    CHECK(cairn_pread(fd,output,PAGE,4*PAGE)==PAGE && !memcmp(output+8,page+8,PAGE-8));
    for(u32 i=0;i<8;++i) CHECK(output[i]==0);
    CHECK(cairn_resize(fd,4*PAGE+11)==0 && cairn_resize(fd,5*PAGE)==0);
    CHECK(cairn_pread(fd,output,PAGE,4*PAGE)==PAGE && !memcmp(output+8,page+8,3));
    for(u32 i=11;i<PAGE;++i) CHECK(output[i]==0);
    CHECK(cairn_clone(fd,"/tmp/checkpoint",0)==-E_EXIST);
    CHECK(cairn_clone(fd,"/tmp/checkpoint",CLONE_REPLACE)==0);
    int current=cairn_open("/tmp/checkpoint",O_READ); CHECK(current>=0);
    CHECK(extent(current,PAGE,4*PAGE,EXT_HOLE));
    CHECK(cairn_unlink("/tmp/source")==0 && cairn_resize(fd,0)==0);
    for(u32 i=0;i<5;i+=2) {
        CHECK(cairn_pread(old,output,PAGE,i*PAGE)==PAGE && !memcmp(output,page,PAGE));
        CHECK(!memcmp((const u8 *)va+i*PAGE,page,PAGE));
    }
    CHECK(cairn_unmap((void *)va,5*PAGE)==0);
    cairn_close(old); cairn_close(current); cairn_close(fd); return 0;
}

static int notifications(void) {
    int fd=cairn_open("/tmp/watch-neighbor",O_CREATE|O_WRITE); CHECK(fd>=0);
    int w=cairn_watch("/tmp/watch",FS_RENAME|FS_WRITE,O_NONBLOCK); CHECK(w>=0);
    FsEvent e;
    CHECK(cairn_write(fd,"a",1)==1 && cairn_read(w,&e,sizeof(e))==-E_AGAIN);
    i64 child=cairn_fork(0); CHECK(child>=0);
    if(!child) cairn_exit(cairn_rename("/tmp/watch-neighbor","/tmp/watch/moved")!=0);
    PollItem item={w,P_IN,0};
    CHECK(cairn_poll(&item,1,3000000)==1 && item.revents==P_IN);
    CHECK(cairn_read(w,&e,sizeof(e))==(i64)sizeof(e) && e.kind==FS_RENAME);
    CHECK(!memcmp(e.path,"/tmp/watch-neighbor",sizeof("/tmp/watch-neighbor")));
    CHECK(!memcmp(e.other,"/tmp/watch/moved",sizeof("/tmp/watch/moved")));
    i32 status=-1; CHECK(cairn_wait(child,&status,0)==child && status==0);
    u64 seq=e.seq;
    for(u32 i=0;i<80;++i) CHECK(cairn_write(fd,"b",1)==1);
    CHECK(cairn_read(w,&e,sizeof(e))==(i64)sizeof(e) && e.kind==FS_OVERFLOW);
    CHECK(e.offset==seq+1 && e.length && e.seq==seq+e.length);
    seq=e.seq;
    while(cairn_poll(&item,1,0)==1) {
        CHECK(cairn_read(w,&e,sizeof(e))==(i64)sizeof(e) && e.kind==FS_WRITE && e.seq==++seq);
    }
    CHECK(e.offset==80 && e.length==1 && cairn_read(w,&e,sizeof(e))==-E_AGAIN);
    cairn_close(w); cairn_close(fd); return 0;
}

static int atomic_moves(void) {
    static const char *const path[]={"/tmp/a","/tmp/b","/tmp/c"};
    int fd[3]; u8 value;
    for(int i=0;i<3;++i) {
        fd[i]=cairn_open(path[i],O_READ|O_WRITE|O_CREATE);
        value='A'+i; CHECK(fd[i]>=0 && cairn_write(fd[i],&value,1)==1);
    }
    int w=cairn_watch("/tmp",FS_RENAME,O_NONBLOCK); CHECK(w>=0);
    MovePair conflict[]={{path[0],"/tmp/new"},{path[1],path[2]}};
    CHECK(cairn_moveset(conflict,2,0)==-E_EXIST);
    FsEvent e;
    CHECK(cairn_open("/tmp/new",O_READ)==-E_NOENT && cairn_read(w,&e,sizeof(e))==-E_AGAIN);
    MovePair rotate[]={{path[0],path[1]},{path[1],path[2]},{path[2],path[0]}};
    CHECK(cairn_moveset(rotate,3,0)==0);
    for(int i=0;i<3;++i) {
        int named=cairn_open(path[i],O_READ); CHECK(named>=0);
        CHECK(cairn_read(named,&value,1)==1 && value=='A'+(i+2)%3);
        CHECK(cairn_pread(fd[i],&value,1,0)==1 && value=='A'+i);
        cairn_close(named); cairn_close(fd[i]);
    }
    cairn_close(w); return 0;
}

/* The 8 MiB CI volume cannot fit two fully allocated 2 MiB files in a
 * bank once the manifest is included. Failed replacement is all-or-none. */
static int quota(void) {
    int fd=cairn_open("/tmp/dense",O_READ|O_WRITE|O_CREATE);
    CHECK(fd>=0);
    for(u64 off=0;off<OBJECT_BYTES;off+=PAGE) CHECK(cairn_pwrite(fd,page,PAGE,off)==PAGE);
    CHECK(cairn_clone(fd,"/vault/full",0)==0);
    int old=cairn_open("/vault/keep",O_WRITE|O_CREATE); CHECK(old>=0);
    CHECK(cairn_write(old,"K",1)==1); cairn_close(old);
    VolumeInfo a,b; CHECK(cairn_volume(&a)==0);
    CHECK(cairn_clone(fd,"/vault/keep",CLONE_REPLACE)==-E_NOSPC);
    CHECK(cairn_volume(&b)==0 && a.changes==b.changes && a.pages==b.pages && a.files==b.files);
    old=cairn_open("/vault/keep",O_READ); u8 v;
    CHECK(old>=0 && cairn_read(old,&v,1)==1 && v=='K');
    cairn_close(old); cairn_close(fd);
    CHECK(!cairn_unlink("/vault/keep") && !cairn_unlink("/vault/full") && !cairn_unlink("/tmp/dense"));
    return 0;
}

static int commit_notice(void) {
    VolumeInfo before,after;
    CHECK(!cairn_volume(&before) && before.changes>before.durable);
    int w=cairn_watch("/vault",FS_COMMIT,O_NONBLOCK); CHECK(w>=0);
    CHECK(cairn_sync()==0 && !cairn_volume(&after));
    FsEvent e; CHECK(cairn_read(w,&e,sizeof(e))==(i64)sizeof(e));
    CHECK(e.kind==FS_COMMIT && e.offset==after.generation && e.offset==before.generation+1);
    CHECK(e.length==after.durable && e.length==before.changes);
    cairn_close(w); return 0;
}

int cairn_main(int argc,char **argv) {
    if(argc==2) {
        usize n=0; while(argv[1][n]) ++n;
        if(n==6 && !memcmp(argv[1],"commit",6)) return commit_notice();
        if(n==5 && !memcmp(argv[1],"quota",5)) return quota();
        return 2;
    }
    CairnAbi abi;
    CHECK(cairn_abi(&abi)==sizeof(abi) && abi.major==2 && abi.minor>=1);
    CHECK((abi.features&(ABI_FILE_RANGES|ABI_WATCH))==(ABI_FILE_RANGES|ABI_WATCH));
    if(sparse_files() || notifications() || atomic_moves()) return 1;
    static const char ok[]="storage and notification contracts passed\n";
    cairn_write(1,ok,sizeof(ok)-1); return 0;
}
