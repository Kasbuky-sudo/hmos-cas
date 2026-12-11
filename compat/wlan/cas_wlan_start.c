/* cas WLAN runtime from v175, with trusted inputs defined by the local build profile. */
/* Host-prepared CAS WLAN startup. No module reload, MAC/calibration writes or
 * security/domain changes. The init gate launches this process in the existing
 * chroot after firmware staging and logger readiness. Only the forked worker
 * may enter the potentially uninterruptible kernel writes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cas_wlan_profile.h"
#define WL_REPORT_MS 100000LL
#define WL_REPORT_STEPS 102U
#define WL_LOG_LIMIT 32U
#define WL_FILE_LIMIT (64U * 1024U * 1024U)

struct wl_options { const char *candidate, *boot_id, *base_sha, *kernel_sha; };
/* Every external operation used by the production core is injected. Host tests
 * never substitute a different preflight or activation implementation. */
struct wl_ops {
    int (*open_file)(const char *, int, mode_t);
    int (*lstat_file)(const char *, struct stat *);
    int (*stat_file)(const char *, struct stat *);
    int (*fstat_file)(int, struct stat *);
    ssize_t (*read_file)(int, void *, size_t);
    ssize_t (*write_file)(int, const void *, size_t);
    int (*close_file)(int);
    uid_t (*effective_uid)(void);
    pid_t (*fork_once)(void);
    pid_t (*wait_nonblock)(pid_t, int *, int);
    int (*signal_worker)(pid_t, int);
    long long (*now_ms)(void);
    void (*pause_ms)(unsigned);
    void (*emit)(const char *, size_t);
};
struct wl_log { const struct wl_options *opt; const struct wl_ops *io; long long start; unsigned lines; };
struct wl_preflight { dev_t device; };

/* FIPS 180-4 SHA-256, used only for byte-integrity checks, not identity derivation. */
struct wl_sha { uint32_t h[8]; uint64_t bytes; unsigned used; unsigned char block[64]; };
static uint32_t wl_rotr(uint32_t v, unsigned n) { return (v >> n) | (v << (32 - n)); }
static void wl_sha_block(struct wl_sha *s, const unsigned char *b)
{
    static const uint32_t k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
    uint32_t w[64], a=s->h[0],c=s->h[2],b0=s->h[1],d=s->h[3],e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    unsigned i;
    for (i=0;i<16;i++) w[i]=((uint32_t)b[i*4]<<24)|((uint32_t)b[i*4+1]<<16)|((uint32_t)b[i*4+2]<<8)|b[i*4+3];
    for (i=16;i<64;i++) {
        uint32_t x=w[i-15],y=w[i-2];
        w[i]=w[i-16]+(wl_rotr(x,7)^wl_rotr(x,18)^(x>>3))+w[i-7]+(wl_rotr(y,17)^wl_rotr(y,19)^(y>>10));
    }
    for(i=0;i<64;i++) {
        uint32_t t1=h+(wl_rotr(e,6)^wl_rotr(e,11)^wl_rotr(e,25))+((e&f)^(~e&g))+k[i]+w[i];
        uint32_t t2=(wl_rotr(a,2)^wl_rotr(a,13)^wl_rotr(a,22))+((a&b0)^(a&c)^(b0&c));
        h=g;g=f;f=e;e=d+t1;d=c;c=b0;b0=a;a=t1+t2;
    }
    s->h[0]+=a;s->h[1]+=b0;s->h[2]+=c;s->h[3]+=d;s->h[4]+=e;s->h[5]+=f;s->h[6]+=g;s->h[7]+=h;
}
static void wl_sha_init(struct wl_sha *s)
{
    static const uint32_t h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    memset(s,0,sizeof(*s)); memcpy(s->h,h,sizeof(h));
}
static void wl_sha_update(struct wl_sha *s,const void *data,size_t n)
{
    const unsigned char *p=data; s->bytes+=n;
    while(n) { size_t take=64-s->used; if(take>n) take=n; memcpy(s->block+s->used,p,take); s->used+=(unsigned)take;p+=take;n-=take;
        if(s->used==64) { wl_sha_block(s,s->block);s->used=0; } }
}
static void wl_sha_finish(struct wl_sha *s,char out[65])
{
    uint64_t bits=s->bytes*8; unsigned i; unsigned char end[8],zero=0,one=0x80;
    for(i=0;i<8;i++) end[7-i]=(unsigned char)(bits>>(i*8));
    wl_sha_update(s,&one,1); while(s->used!=56) wl_sha_update(s,&zero,1); wl_sha_update(s,end,8);
    for(i=0;i<8;i++) snprintf(out+i*8,9,"%08x",s->h[i]); out[64]=0;
}
static void wl_digest(const void *data,size_t n,char out[65])
{ struct wl_sha s; wl_sha_init(&s);wl_sha_update(&s,data,n);wl_sha_finish(&s,out); }

static int wl_identity(const struct wl_options *o);
static void wl_event(struct wl_log *log,const char *event,const char *format,...)
{
    char detail[224],line[512]; va_list ap; int n; long long now=log->io->now_ms(),elapsed=-1;
    if(!wl_identity(log->opt)||log->lines++>=WL_LOG_LIMIT) return;
    if(now>=log->start && log->start>=0) elapsed=now-log->start;
    va_start(ap,format);vsnprintf(detail,sizeof(detail),format,ap);va_end(ap);
    n=snprintf(line,sizeof(line),"<6>[CAS-WLAN-START] event=%s elapsed_ms=%lld %s\n",
        event,elapsed,detail);
    if(n>0) log->io->emit(line,(size_t)n<sizeof(line)?(size_t)n:sizeof(line)-1);
}
static int wl_uuid(const char *s)
{
    unsigned i; if(!s||strlen(s)!=36) return 0;
    for(i=0;i<36;i++) { if(i==8||i==13||i==18||i==23) { if(s[i]!='-') return 0; }
        else if(!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f'))) return 0; }
    return 1;
}
static int wl_identity(const struct wl_options *o)
{
    size_t i,n; if(!o||!o->candidate||!wl_uuid(o->boot_id)||!o->base_sha||!o->kernel_sha) return 0;
    n=strlen(o->candidate); if(n<2||n>10||o->candidate[0]!='V') return 0;
    for(i=1;i<n;i++) if(o->candidate[i]<'0'||o->candidate[i]>'9') return 0;
    return !strcmp(o->base_sha,WL_BASE_SHA)&&!strcmp(o->kernel_sha,WL_KERNEL_SHA);
}
static int wl_small(const struct wl_ops *io,const char *path,char *out,size_t cap)
{
    int fd=io->open_file(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW,0); struct stat st; size_t used=0; ssize_t n; char extra;
    if(fd<0) return -1;
    if(io->fstat_file(fd,&st)||!S_ISREG(st.st_mode)) { io->close_file(fd);return -1; }
    while(used+1<cap) { n=io->read_file(fd,out+used,cap-1-used);if(n<0||(size_t)n>cap-1-used) goto fail;
        if(!n) { out[used]=0;io->close_file(fd);return (int)used; } used+=(size_t)n; }
    n=io->read_file(fd,&extra,1); if(n==0) { out[used]=0;io->close_file(fd);return (int)used; }
fail: io->close_file(fd);return -1;
}
static void wl_trim(char *s) { size_t n=strlen(s);while(n&&(s[n-1]=='\n'||s[n-1]=='\r')) s[--n]=0; }
static int wl_hash_file(const struct wl_ops *io,const char *path,const char *expected,size_t exact)
{
    unsigned char buf[4096]; char digest[65];struct wl_sha h;struct stat st;size_t total=0;ssize_t n;
    int fd=io->open_file(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW,0);
    if(fd<0) return -1;
    if(io->fstat_file(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<0||(uint64_t)st.st_size>WL_FILE_LIMIT||
       (exact&&(uint64_t)st.st_size!=exact)) goto fail;
    wl_sha_init(&h);
    for(;;) { n=io->read_file(fd,buf,sizeof(buf));if(n<0||(size_t)n>sizeof(buf)) goto fail;if(!n) break;
        if(total>WL_FILE_LIMIT-(size_t)n) goto fail;total+=(size_t)n;wl_sha_update(&h,buf,(size_t)n); }
    io->close_file(fd);wl_sha_finish(&h,digest);
    return (!strcmp(digest,expected)&&(!exact||total==exact))?0:-1;
fail: io->close_file(fd);return -1;
}
static int wl_preflight(const struct wl_options *o,const struct wl_ops *io,struct wl_preflight *p,const char **reason)
{
    char text[8192],digest[65],path[256],want[65],name[128],extra; char *line,*next;
    struct stat st;unsigned maj,min,count=0;int n;
#define WL_REQUIRE(test,why) do { if(!(test)) { *reason=(why);return 20; } } while(0)
    WL_REQUIRE(wl_identity(o),"identity_pin");WL_REQUIRE(io->effective_uid()==0,"existing_root_uid_required");
    WL_REQUIRE(wl_small(io,"/proc/sys/kernel/random/boot_id",text,64)>=0,"boot_id_read");wl_trim(text);
    WL_REQUIRE(!strcmp(text,o->boot_id),"boot_id_mismatch");
    WL_REQUIRE(wl_small(io,"/sys/module/firmware_class/parameters/path",text,128)>=0,"firmware_root_read");wl_trim(text);
    WL_REQUIRE(!strcmp(text,WL_FWROOT),"firmware_root_mismatch");
    WL_REQUIRE(!io->lstat_file(WL_NODE,&st)&&S_ISCHR(st.st_mode),"node_not_character");p->device=st.st_rdev;
    WL_REQUIRE(wl_small(io,WL_NODE_DEV,text,64)>=0,"node_sysfs_read");wl_trim(text);
    WL_REQUIRE(sscanf(text,"%u:%u%c",&maj,&min,&extra)==2&&major(makedev(maj,min))==maj&&minor(makedev(maj,min))==min&&
        makedev(maj,min)==p->device,"node_sysfs_mismatch");
    /* Frozen CNSS uses DEVICE_ATTR_WO(fs_ready): there is no readable value.
     * Check the real attribute and its write mode, never invent a readback. */
    WL_REQUIRE(!io->lstat_file(WL_FSREADY,&st)&&S_ISREG(st.st_mode)&&(st.st_mode&S_IWUSR),"fs_ready_missing_or_nonwritable");
    WL_REQUIRE(!wl_hash_file(io,WL_FWROOT "/" WL_CONFIG_PRIMARY,WL_CONFIG_SHA,WL_CONFIG_SIZE),"config_digest");
    WL_REQUIRE(!wl_hash_file(io,WL_FWROOT "/" WL_CONFIG_ALIAS,WL_CONFIG_SHA,WL_CONFIG_SIZE),"config_alias_digest");
    n=wl_small(io,WL_MANIFEST,text,sizeof(text));WL_REQUIRE(n>0,"firmware_manifest_read");wl_digest(text,(size_t)n,digest);
    WL_REQUIRE(!strcmp(digest,WL_MANIFEST_SHA),"firmware_manifest_digest");
    for(line=text;line&&*line;line=next) {
        next=strchr(line,'\n');if(next) *next++=0;
        WL_REQUIRE(sscanf(line,"%64[0-9a-f] %127[a-zA-Z0-9._-]%c",want,name,&extra)==2&&strlen(want)==64&&
            strcmp(name,".")&&strcmp(name,"..")&&!strstr(name,"wlan_mac"),"firmware_manifest_entry");
        n=snprintf(path,sizeof(path),WL_FWROOT "/" WL_FIRMWARE_SUBDIR "/%s",name);
        WL_REQUIRE(n>0&&(size_t)n<sizeof(path)&&!wl_hash_file(io,path,want,0),"firmware_missing_or_digest");count++;
    }
    WL_REQUIRE(count==WL_FIRMWARE_COUNT,"firmware_count");*reason="ok";return 0;
#undef WL_REQUIRE
}
static int wl_worker(const struct wl_options *o,const struct wl_ops *io,struct wl_log *log)
{
    struct wl_preflight p;struct stat st,local,global;const char *reason;int rc,fs=-1,node=-1,once=-1,saved;ssize_t result;unsigned handoff;
    /* A background chroot can run before PID1 switch_root. CNSS calibration
     * uses asynchronous work, so gate writes on the actual PID1-root firmware
     * directory being the same staged inode, rather than only our chroot view.
     * This bounded metadata polling is not an activation retry. */
    if(!wl_identity(o)) { wl_event(log,"PREFLIGHT_FAILED","reason=identity_pin critical_writes=0 ready=NOT_PROVEN");return 20; }
    if(io->lstat_file(WL_FWROOT,&local)||!S_ISDIR(local.st_mode)) {
        wl_event(log,"PREFLIGHT_FAILED","reason=firmware_directory critical_writes=0 ready=NOT_PROVEN");return 20;
    }
    for(handoff=0;handoff<20;handoff++) {
        if(!io->stat_file("/proc/1/root" WL_FWROOT,&global)&&S_ISDIR(global.st_mode)&&
           local.st_dev==global.st_dev&&local.st_ino==global.st_ino) break;
        io->pause_ms(500);
    }
    if(handoff==20) { wl_event(log,"PREFLIGHT_FAILED","reason=pid1_root_handoff_not_observed critical_writes=0 ready=NOT_PROVEN");return 20; }
    wl_event(log,"HANDOFF_ROOT_OBSERVED","firmware_directory_same_inode=1 attempts=0");
    /* Three addressable bytes are required by this frozen driver's copy_from_user
     * even though stock HAL supplies count=2. Never retry this write, including EINTR. */
    static const unsigned char on[3]={'O','N','\0'};
    rc=wl_preflight(o,io,&p,&reason);
    if(rc) { wl_event(log,"PREFLIGHT_FAILED","reason=%s critical_writes=0 ready=NOT_PROVEN",reason);return rc; }
    wl_event(log,"PREFLIGHT_OK","node_major=%u node_minor=%u firmware_files=%u config_bytes=%u kernel_pin=package_only live_kernel_hash=NOT_MEASURED",
        major(p.device),minor(p.device),WL_FIRMWARE_COUNT,WL_CONFIG_SIZE);
    fs=io->open_file(WL_FSREADY,O_WRONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0);
    if(fs<0||io->fstat_file(fs,&st)||!S_ISREG(st.st_mode)) { rc=20;reason="fs_ready_open";goto reject; }
    node=io->open_file(WL_NODE,O_WRONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0);
    if(node<0||io->fstat_file(node,&st)||!S_ISCHR(st.st_mode)||st.st_rdev!=p.device) { rc=20;reason="node_open_or_changed";goto reject; }
    once=io->open_file(WL_ONCE,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if(once<0) { rc=20;reason="attempt_already_claimed_or_unavailable";goto reject; }
    io->close_file(once);once=-1;
    wl_event(log,"FS_READY_ENTER","count=1 attempts=1 attribute=write_only");result=io->write_file(fs,"1",1);saved=errno;
    wl_event(log,"FS_READY_RETURN","result=%lld errno=%d ready=NOT_PROVEN",(long long)result,result<0?saved:0);
    if(result!=1) { rc=22;goto done; }
    io->close_file(fs);fs=-1;
    wl_event(log,"ON_ENTER","count=2 buffer_bytes=3 attempts=1 uninterruptible_possible=1");
    result=io->write_file(node,on,2);saved=errno;
    wl_event(log,"ON_RETURN","result=%lld errno=%d ready=NOT_PROVEN no_retry=1",(long long)result,result<0?saved:0);
    rc=result==2?0:23;
    /* close/release may also block in this driver. Only the isolated worker owns
     * the control fd; the reporter never waits for release to finish. */
    goto done;
reject: wl_event(log,"PREFLIGHT_FAILED","reason=%s critical_writes=0 ready=NOT_PROVEN",reason);
done: if(fs>=0) io->close_file(fs);if(node>=0) io->close_file(node);return rc;
}
static char wl_worker_state(const struct wl_ops *io,pid_t pid)
{
    char path[64],text[256],*right;
    snprintf(path,sizeof(path),"/proc/%ld/stat",(long)pid);
    if(wl_small(io,path,text,sizeof(text))<0) return '?';
    right=strrchr(text,')');return right&&right[1]==' '&&right[2]?right[2]:'?';
}
static int wl_reporter(const struct wl_ops *io,struct wl_log *log,pid_t child)
{
    unsigned step;int status=0,term_result,kill_result;pid_t result;long long start=io->now_ms(),now;struct stat st;char state='?';
    wl_event(log,"REPORTER_STARTED","worker_pid=%ld deadline_ms=100000 mac_source=NOT_OBSERVED no_address_read=1",(long)child);
    for(step=0;step<WL_REPORT_STEPS;step++) {
        result=io->wait_nonblock(child,&status,WNOHANG);
        if(result==child) {
            wl_event(log,"WORKER_EXIT","status=%d interface_present=%d ready=NOT_PROVEN",status,!io->stat_file(WL_INTERFACE_PATH,&st));
            return WIFEXITED(status)?WEXITSTATUS(status):24;
        }
        if(result<0&&errno!=EINTR) { wl_event(log,"WAIT_UNVERIFIED","errno=%d ready=NOT_PROVEN",errno);break; }
        now=io->now_ms();
        if(start<0||now<start||now-start>=WL_REPORT_MS) break;
        if(step==0||step==1||step==5||step==20||step==60||step==90) {
            state=wl_worker_state(io,child);
            wl_event(log,"WORKER_PENDING","state=%c interface_present=%d ready=NOT_PROVEN",state,!io->stat_file(WL_INTERFACE_PATH,&st));
        }
        io->pause_ms(1000);
    }
    state=wl_worker_state(io,child);
    term_result=io->signal_worker(child,SIGTERM);kill_result=io->signal_worker(child,SIGKILL);
    result=io->wait_nonblock(child,&status,WNOHANG);
    wl_event(log,"REPORTER_DEADLINE","state=%c term_result=%d kill_result=%d reaped=%d termination=NOT_GUARANTEED uninterruptible_possible=1 ready=NOT_PROVEN",
        state,term_result,kill_result,result==child);
    return 75;
}
static int wl_launch(const struct wl_options *o,const struct wl_ops *io,int *child_branch)
{
    struct wl_log log;pid_t child;
    *child_branch=0;if(!wl_identity(o)) return 20;
    log=(struct wl_log){o,io,io->now_ms(),0};
    child=io->fork_once();
    if(child<0) { wl_event(&log,"FORK_FAILED","errno=%d critical_writes=0",errno);return 25; }
    if(child==0) { *child_branch=1;return wl_worker(o,io,&log); }
    return wl_reporter(io,&log,child);
}

#ifndef CAS_WLAN_NO_MAIN
static int wl_open(const char *p,int f,mode_t m) { return open(p,f,m); }
static long long wl_now(void) { struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)) return -1;return (long long)t.tv_sec*1000+t.tv_nsec/1000000; }
static void wl_pause(unsigned ms) { struct timespec t={(time_t)(ms/1000),(long)(ms%1000)*1000000};(void)nanosleep(&t,NULL); }
static int wl_kmsg=-1;
static void wl_emit(const char *s,size_t n) { (void)write(STDOUT_FILENO,s,n);if(wl_kmsg>=0) (void)write(wl_kmsg,s,n); }
int main(int argc,char **argv)
{
    struct wl_options o={NULL,NULL,NULL,NULL};int i,child,rc;
    const struct wl_ops io={wl_open,lstat,stat,fstat,read,write,close,geteuid,fork,waitpid,kill,wl_now,wl_pause,wl_emit};
    for(i=1;i<argc;i+=2) {
        if(i+1>=argc) return 20;
        if(!strcmp(argv[i],"--candidate")&&!o.candidate) o.candidate=argv[i+1];
        else if(!strcmp(argv[i],"--boot-id")&&!o.boot_id) o.boot_id=argv[i+1];
        else if(!strcmp(argv[i],"--base-sha")&&!o.base_sha) o.base_sha=argv[i+1];
        else if(!strcmp(argv[i],"--kernel-sha")&&!o.kernel_sha) o.kernel_sha=argv[i+1];
        else return 20;
    }
    if(!wl_identity(&o)) return 20;
    wl_kmsg=open("/dev/kmsg",O_WRONLY|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
    rc=wl_launch(&o,&io,&child);if(child) _exit(rc);if(wl_kmsg>=0) close(wl_kmsg);return rc;
}
#endif
