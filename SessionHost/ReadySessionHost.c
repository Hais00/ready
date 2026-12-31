// SPDX-License-Identifier: GPL-3.0-only
// A minimal native lock keeper. It never parses a shell command string or kills globally.
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <removefile.h>
#include <sys/wait.h>
#include <sys/proc.h>
#include <libproc.h>
#include <limits.h>
#include <time.h>
#include <stdint.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include "InstallationLease.h"
#include "SteamSessionLease.h"

static volatile sig_atomic_t child_group=0;
static volatile sig_atomic_t pending_signal=0;
static volatile sig_atomic_t first_signal_sender=0;
static int spawn_error=0;
static int steam_bootstrap=0;
static int steam_in_process=0;
static int resident_wine_service=0;
static int window_session=0;
static const char *wine_job=NULL,*wine_job_sha=NULL;
static const char *wine_job_state=NULL;
static char wine_job_done[PATH_MAX],wine_job_unverified[PATH_MAX];
static int game_stop_read=-1,game_stop_write=-1;
static const char *steam_windows_executable=NULL;
static const char *presentation_shim=NULL;
static int wine_presentation=0;
static int native_gpu=-1;
static int title_report=-1;

// Foundation passes only stdio. Keep stdin for the lock/Steam handshake,
// immediately restore stdout to the session log, and keep the socket private
// until the installation, pinned images and any Steam leases have been checked.
static int reserve_native_gpu(void) {
    native_gpu=fcntl(STDOUT_FILENO,F_DUPFD_CLOEXEC,4);
    if(native_gpu<0||dup2(STDERR_FILENO,STDOUT_FILENO)<0)return -1;
    struct sockaddr_un local={0},peer={0};socklen_t a=sizeof local,b=sizeof peer;
    int type=0;socklen_t size=sizeof type;uid_t uid;gid_t gid;
    if(getsockopt(native_gpu,SOL_SOCKET,SO_TYPE,&type,&size)||type!=SOCK_STREAM||
       getsockname(native_gpu,(struct sockaddr *)&local,&a)||local.sun_family!=AF_UNIX||local.sun_path[0]||
       getpeername(native_gpu,(struct sockaddr *)&peer,&b)||peer.sun_family!=AF_UNIX||peer.sun_path[0]||
       getpeereid(native_gpu,&uid,&gid)||uid!=geteuid())return -1;
    return 0;
}
// The title joins the GPU owner by itself (READY_SHARED_DOOR in its environment)
// and starts like any other. Ready compares its number with the one the owner let
// in, so it is said once, on a pipe that no child of this process ever sees.
static int reserve_title_report(void) {
    struct stat pipe;
    title_report=fcntl(STDOUT_FILENO,F_DUPFD_CLOEXEC,4);
    if(title_report<0||dup2(STDERR_FILENO,STDOUT_FILENO)<0||fstat(title_report,&pipe)||!S_ISFIFO(pipe.st_mode)||
       fcntl(title_report,F_SETNOSIGPIPE,1))return -1;
    return 0;
}
static void report_title(pid_t pid) {
    if(title_report<0)return;
    if(pid>0)dprintf(title_report,"READY_TITLE pid=%d\n",(int)pid);
    close(title_report);title_report=-1;
}
// Ready's in-process engine (ReadyEngine.app): its own Wine loads the pinned
// bridge (the presentation shim) in the game's process. No injection, no loader.
static const char *engine_presentation_pe=NULL;
extern char **environ;

// Standalone LKD can leave its host-side sockets behind after Wine exits.
// Keep them outside all guest mounts, in one short, private directory for
// the supervised process group. LKD falls back to /tmp for paths > 70 bytes.
static char linux_tmp[]="/private/tmp/ready-lkd.XXXXXXXX";
static int linux_tmp_fd=-1;

static void release_linux_tmp(void) {
    if(linux_tmp_fd<0)return;
    struct stat held,named;
    if(fstat(linux_tmp_fd,&held)==0 && lstat(linux_tmp,&named)==0 &&
       S_ISDIR(named.st_mode) && named.st_uid==geteuid() &&
       named.st_ino==held.st_ino && named.st_dev==held.st_dev){
        if(removefile(linux_tmp,NULL,REMOVEFILE_RECURSIVE)!=0 && errno!=ENOENT)
            perror("ReadySessionHost: Linux scratch cleanup");
    }
    close(linux_tmp_fd);
    linux_tmp_fd=-1;
}

static int prepare_linux_tmp(void) {
    _Static_assert(sizeof linux_tmp<=71,"LKD temporary path too long");
    if(!mkdtemp(linux_tmp))return -1;
    linux_tmp_fd=open(linux_tmp,O_DIRECTORY|O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(linux_tmp_fd<0){rmdir(linux_tmp);return -1;}
    struct stat held;
    if(fstat(linux_tmp_fd,&held) || held.st_uid!=geteuid() || (held.st_mode&0777)!=0700 ||
       setenv("TMPDIR",linux_tmp,1) || atexit(release_linux_tmp)){
        release_linux_tmp();
        return -1;
    }
    return 0;
}

static void forward_signal(int signal_number) {
    int saved=errno;
    pending_signal=signal_number;
    sig_atomic_t group=child_group;
    if(wine_job){if(game_stop_write>=0){char byte=1;(void)write(game_stop_write,&byte,1);}}
    else if(group>0)kill(-(pid_t)group,signal_number);
    errno=saved;
}
static void receive_signal(int number,siginfo_t *info,void *context){
    (void)context;if(!pending_signal&&info)first_signal_sender=info->si_pid;
    forward_signal(number);
}
static int usage(const char *message) {
    if(message)fprintf(stderr,"ReadySessionHost: %s\n",message);
    fprintf(stderr,"usage: ReadySessionHost [--wine-server /path/wineserver --prefix /path/prefix] [--installation /absolute/root] [--steam-bootstrap] [--presentation-shim /path/library --presentation-shim-sha256 digest [--presentation-engine-pe /path/game.exe]] [--linux-guest-host-sha256 digest [--protected-image /path/game.exe --protected-image-sha256 digest]] -- /path/program [args...]\n");
    return 64;
}
static int normal_status(int status) {
    if(WIFEXITED(status))return WEXITSTATUS(status);
    if(WIFSIGNALED(status))return 128+WTERMSIG(status);
    return 70;
}
static int wait_for(pid_t pid) {
    int status=0;pid_t result;
    do{result=waitpid(pid,&status,0);}while(result<0 && errno==EINTR);
    if(result<0){perror("ReadySessionHost: waitpid");return 71;}
    return normal_status(status);
}
// proc_listpids includes zombies. Request BSD info with arg=1 as required by
// Darwin to inspect them too; arg=0 returns ESRCH for a waitable zombie.
static int group_snapshot(pid_t group,pid_t **pids,size_t *count) {
    errno=0;
    int bytes=proc_listpids(PROC_PGRP_ONLY,(uint32_t)group,NULL,0);
    if(bytes<=0)return -1;
    int capacity=bytes>128?bytes:128;
    for(;;){
        pid_t *list=malloc((size_t)capacity);if(!list){errno=ENOMEM;return -1;}
        errno=0;
        int used=proc_listpids(PROC_PGRP_ONLY,(uint32_t)group,list,capacity);
        if(used<0 || (used==0 && errno) || used%(int)sizeof(pid_t)){
            free(list);if(!errno)errno=EIO;return -1;
        }
        // An exact fit may be truncated. Never infer completion from it.
        if(used>=capacity){free(list);if(capacity>INT_MAX/2){errno=ENOMEM;return -1;}capacity*=2;continue;}
        *pids=list;*count=(size_t)used/sizeof(pid_t);return 0;
    }
}
static int group_has_only_zombies(pid_t group) {
    pid_t *first=NULL,*second=NULL;size_t count=0,again=0;int result=0;
    struct proc_bsdinfo *identities=NULL;
    if(group_snapshot(group,&first,&count)<0)return -1;
    if(count==0){errno=EAGAIN;result=-1;goto finish;}
    identities=calloc(count,sizeof(*identities));
    if(!identities){errno=ENOMEM;result=-1;goto finish;}
    int anchored=0;
    for(size_t i=0;i<count;i++){
        struct proc_bsdinfo *info=&identities[i];
        errno=0;
        if(proc_pidinfo(first[i],PROC_PIDTBSDINFO,1,info,sizeof(*info))!=(int)sizeof(*info)){
            result=errno==ESRCH?0:-1;goto finish;
        }
        if(info->pbi_pid!=(uint32_t)first[i] || info->pbi_pgid!=(uint32_t)group || info->pbi_status!=SZOMB)goto finish;
        if(first[i]==group && info->pbi_ppid==(uint32_t)getpid())anchored=1;
    }
    if(!anchored){errno=EAGAIN;result=-1;goto finish;}
    if(group_snapshot(group,&second,&again)<0){result=-1;goto finish;}
    // A member may fork between list and BSD-info queries, then become a zombie.
    // Every member in this second snapshot must be the SAME zombie observed
    // before it: a zombie cannot fork or become live again. Start times prevent
    // a reaped descendant's PID reuse from satisfying this comparison.
    anchored=0;
    for(size_t i=0;i<again;i++){
        size_t j=0;while(j<count && first[j]!=second[i])j++;
        if(j==count)goto finish;
        struct proc_bsdinfo info;errno=0;
        if(proc_pidinfo(second[i],PROC_PIDTBSDINFO,1,&info,sizeof(info))!=(int)sizeof(info)){
            result=errno==ESRCH?0:-1;goto finish;
        }
        if(info.pbi_pid!=(uint32_t)second[i] || info.pbi_pgid!=(uint32_t)group || info.pbi_status!=SZOMB ||
           info.pbi_start_tvsec!=identities[j].pbi_start_tvsec || info.pbi_start_tvusec!=identities[j].pbi_start_tvusec)goto finish;
        if(second[i]==group && info.pbi_ppid==(uint32_t)getpid())anchored=1;
    }
    if(!anchored){errno=EAGAIN;result=-1;goto finish;}
    result=1;
finish:
    free(identities);free(first);free(second);return result;
}
static void group_retry_pause(void) {
    struct timespec remaining={0,50000000};
    while(nanosleep(&remaining,&remaining)<0 && errno==EINTR){}
}
static int wait_for_game(pid_t child,int native,const sigset_t *blocked) {
    siginfo_t exited;memset(&exited,0,sizeof(exited));int waited;
    do{waited=waitid(P_PID,(id_t)child,&exited,WEXITED|WNOWAIT);}while(waited<0 && errno==EINTR);
    if(waited<0 || exited.si_pid!=child){
        // An unavailable anchor cannot safely be used for group signals. Keep
        // the leases indefinitely rather than assert that a game has finished.
        perror("ReadySessionHost: waitable game identity unavailable; retaining leases");
        sigset_t mask;sigprocmask(SIG_BLOCK,blocked,&mask);child_group=0;sigprocmask(SIG_SETMASK,&mask,NULL);
        for(;;)group_retry_pause();
    }
    // WNOWAIT pins the leader PID/PGID until all native group members are dead.
    // Voluntary setpgid/setsid escape and LaunchServices-owned processes are not
    // containment guarantees; this keeper supervises the original group only.
    if(native){
        int warned=0;
        for(;;){
            int state=group_has_only_zombies(child);if(state==1)break;
            if(state<0 && !warned){perror("ReadySessionHost: native group uncertain; retaining leases");warned=1;}
            group_retry_pause();
        }
    }
    // Clear the signal target BEFORE reaping the reserved leader. A signal must
    // never reach a later, unrelated group which reused this numeric identity.
    sigset_t mask;sigprocmask(SIG_BLOCK,blocked,&mask);child_group=0;
    int result=wait_for(child);
    sigprocmask(SIG_SETMASK,&mask,NULL);
    return result;
}
// Steam-only cancellation never abandons a live native group or its leases.
// Both direct-child lifetime and WNOWAIT pin the identity before any signal.
static double monotonic_seconds(void) {
    struct timespec now;if(clock_gettime(CLOCK_MONOTONIC,&now))return -1;
    return (double)now.tv_sec+(double)now.tv_nsec/1000000000.0;
}
static void job_unverified(void){
    if(!wine_job_unverified[0])return;
    int fd=open(wine_job_unverified,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd>=0){(void)write(fd,"1",1);close(fd);}
}
static int job_completed(void){
    struct stat info;char byte=0;int fd=open(wine_job_done,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if(fd<0)return 0;
    int valid=!fstat(fd,&info)&&S_ISREG(info.st_mode)&&info.st_uid==geteuid()&&info.st_nlink==1&&info.st_size==1&&read(fd,&byte,1)==1&&byte=='1';close(fd);return valid;
}
static int wait_for_steam_game(pid_t child,int health,const sigset_t *blocked) {
    int leader_exited=0,stopping=0,killed=0,dependency_failed=0,warned=0;double deadline=0;
    for(;;){
        if(!leader_exited){
            siginfo_t status;memset(&status,0,sizeof status);
            int rc=waitid(P_PID,(id_t)child,&status,WEXITED|WNOWAIT|WNOHANG);
            if(rc<0&&errno!=EINTR){
                perror("ReadySessionHost: Steam game identity uncertain; retaining leases");
                sigset_t mask;sigprocmask(SIG_BLOCK,blocked,&mask);child_group=0;sigprocmask(SIG_SETMASK,&mask,NULL);
                for(;;)group_retry_pause();
            }
            if(rc==0&&status.si_pid==child)leader_exited=1;
        }
        if(leader_exited){
            int state=group_has_only_zombies(child);if(state==1)break;
            if(state<0&&!warned){perror("ReadySessionHost: Steam native group uncertain; retaining leases");warned=1;}
        }
        if(steam_bootstrap&&!dependency_failed&&(steam_in_process||!stopping)&&ready_steam_health_alive(health)!=1){
            dependency_failed=1;
            // Keep the GPU owner alive on backend failure. The guardian waits
            // for this keeper to see the whole game group exit before -k.
            if(!steam_in_process&&!stopping){
                stopping=1;deadline=monotonic_seconds()+2;
                if(wine_job){char byte=1;(void)write(game_stop_write,&byte,1);}else kill(-child,SIGTERM);
            }
        }
        if(pending_signal&&!stopping){stopping=1;deadline=monotonic_seconds()+2;}
        if(stopping&&!killed&&!steam_in_process){
            double now=monotonic_seconds();
            if(now<0||now>=deadline){if(wine_job)job_unverified();else kill(-child,SIGKILL);killed=1;}
        }
        group_retry_pause();
    }
    sigset_t mask;sigprocmask(SIG_BLOCK,blocked,&mask);child_group=0;
    int result=wait_for(child);sigprocmask(SIG_SETMASK,&mask,NULL);
    return dependency_failed?75:result;
}
static int steam_adapter_file(const char *path) {
    if(!path||path[0]!='/')return 0;char resolved[PATH_MAX];struct stat st;
    return realpath(path,resolved)&&!strcmp(path,resolved)&&lstat(path,&st)==0&&S_ISREG(st.st_mode)&&st.st_uid==geteuid()&&!(st.st_mode&0022);
}
static int steam_adapters_valid(const char *list) {
    if(!list||!*list)return 0;char *copy=strdup(list);if(!copy)return 0;
    unsigned count=0;int valid=1;char *part=copy;
    for(;;){char *colon=strchr(part,':');if(colon)*colon=0;
        if(!steam_adapter_file(part)){valid=0;break;}count++;
        if(!colon)break;part=colon+1;
    }
    free(copy);return valid&&count==3;
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static int host_file_valid(const char *path,const char *expected,int allow_system_owner) {
    char canonical[PATH_MAX];struct stat before,after,named;
    if(!path||path[0]!='/'||!ready_steam_digest_valid(expected)||!realpath(path,canonical)||strcmp(path,canonical))return 0;
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);if(fd<0)return 0;int valid=0;
    if(fstat(fd,&before)||!S_ISREG(before.st_mode)||
       (before.st_uid!=geteuid()&&(!allow_system_owner||before.st_uid!=0))||(before.st_mode&0022))goto finish;
    CC_SHA256_CTX context;CC_SHA256_Init(&context);unsigned char bytes[65536],digest[CC_SHA256_DIGEST_LENGTH];
    for(;;){ssize_t count=read(fd,bytes,sizeof bytes);if(count<0&&errno==EINTR)continue;if(count<0)goto finish;if(!count)break;CC_SHA256_Update(&context,bytes,(CC_LONG)count);}
    CC_SHA256_Final(digest,&context);char actual[65];for(unsigned i=0;i<sizeof digest;i++)snprintf(actual+i*2,3,"%02x",digest[i]);
    if(strcmp(actual,expected)||fstat(fd,&after)||lstat(path,&named))goto finish;
    valid=before.st_dev==after.st_dev&&before.st_ino==after.st_ino&&before.st_size==after.st_size&&before.st_mode==after.st_mode&&before.st_uid==after.st_uid&&
        before.st_mtimespec.tv_sec==after.st_mtimespec.tv_sec&&before.st_mtimespec.tv_nsec==after.st_mtimespec.tv_nsec&&
        before.st_ctimespec.tv_sec==after.st_ctimespec.tv_sec&&before.st_ctimespec.tv_nsec==after.st_ctimespec.tv_nsec&&named.st_dev==after.st_dev&&named.st_ino==after.st_ino&&S_ISREG(named.st_mode);
finish:
    close(fd);return valid;
}
static int presentation_file_valid(const char *path,const char *expected) {
    return host_file_valid(path,expected,0);
}
#pragma clang diagnostic pop
static pid_t spawn_program(char *const argv[],int game,const sigset_t *original_mask) {
    posix_spawnattr_t attr;posix_spawn_file_actions_t actions;pid_t pid=-1;
    int error=posix_spawnattr_init(&attr);if(error){spawn_error=error;return -1;}
    error=posix_spawn_file_actions_init(&actions);if(error){posix_spawnattr_destroy(&attr);spawn_error=error;return -1;}
    sigset_t defaults;sigemptyset(&defaults);sigaddset(&defaults,SIGTERM);sigaddset(&defaults,SIGINT);sigaddset(&defaults,SIGHUP);
    short flags=POSIX_SPAWN_SETPGROUP|POSIX_SPAWN_SETSIGMASK|POSIX_SPAWN_SETSIGDEF|POSIX_SPAWN_CLOEXEC_DEFAULT;
    if((error=posix_spawnattr_setflags(&attr,flags)) || (error=posix_spawnattr_setpgroup(&attr,0)) ||
       (error=posix_spawnattr_setsigmask(&attr,original_mask)) || (error=posix_spawnattr_setsigdefault(&attr,&defaults)))goto finish;
    error=game&&wine_job ? posix_spawn_file_actions_adddup2(&actions,game_stop_read,STDIN_FILENO)
      :posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0);
    if(error)goto finish;
    // CLOEXEC_DEFAULT drops EVERY unrelated descriptor. Only logging descriptors survive.
    for(int fd=STDOUT_FILENO;fd<=STDERR_FILENO;fd++){
        error=fcntl(fd,F_GETFD)>=0 ? posix_spawn_file_actions_addinherit_np(&actions,fd):posix_spawn_file_actions_addopen(&actions,fd,"/dev/null",O_WRONLY,0);
        if(error)goto finish;
    }
    size_t count=0;while(environ[count])count++;
    char **environment=calloc(count+3,sizeof(char *));if(!environment){error=ENOMEM;goto finish;}
    size_t used=0;
    for(size_t i=0;i<count;i++){
        if(!strncmp(environ[i],"DYLD_INSERT_LIBRARIES=",22))continue;
        // The hosted window is game-only, including exact-prefix wait/kill.
        if(!game&&(!strncmp(environ[i],"READY_WINE_HOSTED",17)||!strncmp(environ[i],"READY_HOSTED_GAME_",18)))continue;
        environment[used++]=environ[i];
    }
    char *injection=NULL;const char *overlay=getenv("READY_OVERLAY_LIBRARY");struct stat st;
    if(game&&presentation_shim&&!wine_presentation&&!engine_presentation_pe){
        const char *adapters=steam_bootstrap&&!steam_windows_executable?getenv("READY_STEAM_ADAPTER_LIBRARIES"):NULL;
        if(steam_bootstrap&&!steam_windows_executable&&!steam_adapters_valid(adapters)){free(environment);error=EINVAL;goto finish;}
        if(native_gpu>=0){
            // HELLO has already been consumed. No bytes are legal until the first request.
            struct pollfd channel={native_gpu,POLLIN,0};
            int rc;do{rc=poll(&channel,1,0);}while(rc<0&&errno==EINTR);
            if(rc!=0){free(environment);error=EPIPE;goto finish;}
            error=posix_spawn_file_actions_adddup2(&actions,native_gpu,3);
            if(error){free(environment);goto finish;}
            environment[used++]="READY_NATIVE_GPU_FD=3";
        }
        // The no-copy experiment must not create a separate guest overlay/HUD.
        if(asprintf(&injection,"DYLD_INSERT_LIBRARIES=%s%s%s",adapters?adapters:"",adapters?":":"",presentation_shim)<0){free(environment);error=ENOMEM;goto finish;}
        environment[used++]=injection;
    } else if(game&&(wine_presentation||engine_presentation_pe)){
        // winemac loads the pinned bridge only after matching the primary PE.
        // Never inject the native-game NSWindow shim into Wine helper processes.
    } else if(game&&steam_bootstrap&&!steam_windows_executable){
        const char *adapters=getenv("READY_STEAM_ADAPTER_LIBRARIES");
        if(!steam_adapters_valid(adapters)||(overlay&&*overlay&&!steam_adapter_file(overlay))){free(environment);error=EINVAL;goto finish;}
        if(asprintf(&injection,"DYLD_INSERT_LIBRARIES=%s%s%s",adapters,overlay&&*overlay?":":"",overlay&&*overlay?overlay:"")<0){free(environment);error=ENOMEM;goto finish;}
        environment[used++]=injection;
    } else if(game && overlay && *overlay && stat(overlay,&st)==0 && S_ISREG(st.st_mode)){
        if(asprintf(&injection,"DYLD_INSERT_LIBRARIES=%s",overlay)<0){free(environment);error=ENOMEM;goto finish;}
        environment[used++]=injection;
    }
    environment[used]=NULL;
    // posix_spawn is literal argv execution, not execvp's ENOEXEC shell fallback.
    error=posix_spawn(&pid,argv[0],&actions,&attr,argv,environment);
    free(injection);free(environment);
finish:
    posix_spawn_file_actions_destroy(&actions);posix_spawnattr_destroy(&attr);
    if(error){spawn_error=error;errno=error;perror(game ? "ReadySessionHost: spawn game":"ReadySessionHost: spawn wineserver");return -1;}
    return pid;
}
int main(int argc,char **argv) {
    const char *server=NULL,*prefix=NULL,*installation=NULL,*installation_root=NULL;int command=0;
    const char *steam_executable_sha=NULL,*steam_sdk=NULL,*steam_sdk_sha=NULL;
    const char *presentation_sha=NULL;
    const char *wine_launcher_sha=NULL,*wine_loader=NULL,*wine_loader_sha=NULL;
    const char *wine_driver=NULL,*wine_driver_sha=NULL,*wine_driver_pe=NULL,*wine_driver_pe_sha=NULL;
    const char *wine_game=NULL,*wine_game_sha=NULL;
    const char *linux_host_sha=NULL,*protected_image=NULL,*protected_sha=NULL;
    if(unsetenv("READY_NATIVE_GPU_FD"))return 71;
    int gpu=argc>1&&!strcmp(argv[1],"--native-gpu");
    if(gpu&&reserve_native_gpu())return usage("Native GPU requires a private connected socket pair");
    int title=!gpu&&argc>1&&!strcmp(argv[1],"--native-title");
    if(title&&reserve_title_report())return usage("Native title requires a pipe for its number");
    for(int i=1+(gpu||title);i<argc;i++){
        if(!strcmp(argv[i],"--")){command=i+1;break;}
        if(!strcmp(argv[i],"--wine-server") && i+1<argc)server=argv[++i];
        else if(!strcmp(argv[i],"--prefix") && i+1<argc)prefix=argv[++i];
        else if(!strcmp(argv[i],"--installation") && i+1<argc)installation=argv[++i];
        else if(!strcmp(argv[i],"--installation-lock-root") && i+1<argc)installation_root=argv[++i];
        else if(!strcmp(argv[i],"--steam-bootstrap")&&!steam_bootstrap)steam_bootstrap=1;
        else if(!strcmp(argv[i],"--steam-in-process")&&!steam_in_process)steam_in_process=1;
        else if(!strcmp(argv[i],"--resident-wine-service")&&!resident_wine_service)resident_wine_service=1;
        else if(!strcmp(argv[i],"--wine-window-session")&&!window_session)window_session=1;
        else if(!strcmp(argv[i],"--wine-job")&&i+1<argc&&!wine_job)wine_job=argv[++i];
        else if(!strcmp(argv[i],"--wine-job-sha256")&&i+1<argc&&!wine_job_sha)wine_job_sha=argv[++i];
        else if(!strcmp(argv[i],"--wine-job-state")&&i+1<argc&&!wine_job_state)wine_job_state=argv[++i];
        else if(!strcmp(argv[i],"--steam-windows-executable")&&i+1<argc&&!steam_windows_executable)steam_windows_executable=argv[++i];
        else if(!strcmp(argv[i],"--steam-executable-sha256")&&i+1<argc&&!steam_executable_sha)steam_executable_sha=argv[++i];
        else if(!strcmp(argv[i],"--steam-sdk")&&i+1<argc&&!steam_sdk)steam_sdk=argv[++i];
        else if(!strcmp(argv[i],"--steam-sdk-sha256")&&i+1<argc&&!steam_sdk_sha)steam_sdk_sha=argv[++i];
        else if(!strcmp(argv[i],"--presentation-wine-launcher-sha256")&&i+1<argc&&!wine_launcher_sha)wine_launcher_sha=argv[++i];
        else if(!strcmp(argv[i],"--presentation-wine-loader")&&i+1<argc&&!wine_loader)wine_loader=argv[++i];
        else if(!strcmp(argv[i],"--presentation-wine-loader-sha256")&&i+1<argc&&!wine_loader_sha)wine_loader_sha=argv[++i];
        else if(!strcmp(argv[i],"--presentation-wine-driver")&&i+1<argc&&!wine_driver)wine_driver=argv[++i];
        else if(!strcmp(argv[i],"--presentation-wine-driver-sha256")&&i+1<argc&&!wine_driver_sha)wine_driver_sha=argv[++i];
        else if(!strcmp(argv[i],"--presentation-wine-driver-pe")&&i+1<argc&&!wine_driver_pe)wine_driver_pe=argv[++i];
        else if(!strcmp(argv[i],"--presentation-wine-driver-pe-sha256")&&i+1<argc&&!wine_driver_pe_sha)wine_driver_pe_sha=argv[++i];
        else if(!strcmp(argv[i],"--presentation-windows-executable")&&i+1<argc&&!wine_game)wine_game=argv[++i];
        else if(!strcmp(argv[i],"--presentation-windows-executable-sha256")&&i+1<argc&&!wine_game_sha)wine_game_sha=argv[++i];
        else if(!strcmp(argv[i],"--presentation-shim")&&i+1<argc&&!presentation_shim)presentation_shim=argv[++i];
        else if(!strcmp(argv[i],"--presentation-shim-sha256")&&i+1<argc&&!presentation_sha)presentation_sha=argv[++i];
        else if(!strcmp(argv[i],"--presentation-engine-pe")&&i+1<argc&&!engine_presentation_pe)engine_presentation_pe=argv[++i];
        else if(!strcmp(argv[i],"--linux-guest-host-sha256")&&i+1<argc&&!linux_host_sha)linux_host_sha=argv[++i];
        else if(!strcmp(argv[i],"--protected-image")&&i+1<argc&&!protected_image)protected_image=argv[++i];
        else if(!strcmp(argv[i],"--protected-image-sha256")&&i+1<argc&&!protected_sha)protected_sha=argv[++i];
        else return usage("unknown or incomplete option");
    }
    if(command==0 || command>=argc || argv[command][0]!='/')return usage("program must be an absolute executable path after --");
    if(server && (server[0]!='/' || !prefix || prefix[0]!='/'))return usage("wine-server requires an absolute server path and explicit absolute prefix");
    if(prefix && prefix[0]!='/')return usage("prefix must be absolute");
    if(installation_root && !installation)return usage("installation-lock-root requires installation");
    if((presentation_shim!=NULL)!=(presentation_sha!=NULL)||
       (presentation_shim&&(!installation||presentation_shim[0]!='/'||!ready_steam_digest_valid(presentation_sha))))
        return usage("presentation requires installation and both pinned bridge/shim fields");
    if((gpu||title)&&(!presentation_shim||server||prefix||steam_windows_executable||linux_host_sha||
             getenv("READY_NATIVE_WINDOW_SESSION")||getenv("READY_HOSTED_GAME_TRANSPORT")||
             !getenv("READY_HOSTED_GAME_SERVICE")||!*getenv("READY_HOSTED_GAME_SERVICE")||
             !getenv("READY_HOSTED_GAME_NONCE")||!*getenv("READY_HOSTED_GAME_NONCE")))
        return usage("Native GPU requires a hosted native surface");
    int wine_fields=(wine_launcher_sha!=NULL)+(wine_loader!=NULL)+(wine_loader_sha!=NULL)+(wine_driver!=NULL)+(wine_driver_sha!=NULL)+(wine_driver_pe!=NULL)+(wine_driver_pe_sha!=NULL)+(wine_game!=NULL)+(wine_game_sha!=NULL);
    if(wine_fields&&(!server||!prefix||!installation||!presentation_shim||wine_fields!=9||
       !ready_steam_digest_valid(wine_launcher_sha)||!ready_steam_digest_valid(wine_loader_sha)||!ready_steam_digest_valid(wine_driver_sha)||!ready_steam_digest_valid(wine_driver_pe_sha)||!ready_steam_digest_valid(wine_game_sha)))return usage("Wine presentation requires all pinned runtime/driver/game fields");
    wine_presentation=wine_fields==9;
    if(engine_presentation_pe&&(wine_fields||!server||!prefix||!presentation_shim||engine_presentation_pe[0]!='/'))
        return usage("engine presentation requires the pinned bridge, a supervised prefix and an absolute Windows executable");
    if(server&&presentation_shim&&!wine_presentation&&!engine_presentation_pe)return usage("Native game shim cannot be injected into Wine");
    int image_arguments=(steam_executable_sha!=NULL)+(steam_sdk!=NULL)+(steam_sdk_sha!=NULL);
    if(image_arguments&&(!steam_bootstrap||image_arguments!=3||!installation||!ready_steam_digest_valid(steam_executable_sha)||!ready_steam_digest_valid(steam_sdk_sha)||steam_sdk[0]!='/'))return usage("Steam image bindings require bootstrap, installation and all three canonical bindings");
    if(steam_windows_executable&&(!steam_bootstrap||!server||!prefix||image_arguments!=3||steam_windows_executable[0]!='/'))return usage("Steam Windows images require a supervised prefix and all image bindings");
    if(resident_wine_service&&(!steam_bootstrap||!steam_windows_executable||!server||!prefix))return usage("resident Wine requires an authenticated Windows session and pinned images");
    if(linux_host_sha&&(!ready_steam_digest_valid(linux_host_sha)||server||prefix||steam_bootstrap||presentation_shim))
        return usage("Linux guests require a pinned native host and their own process supervision");
    if((protected_image||protected_sha)&&(!linux_host_sha||!installation||!protected_image||!protected_sha||
        !ready_steam_digest_valid(protected_sha)))return usage("protected image requires a pin and a Linux installation lease");
    int grouped=resident_wine_service||window_session;
    if(window_session&&(!server||!prefix||!wine_presentation))return usage("Wine window sessions require the pinned presentation and prefix");
    if((wine_job!=NULL)!=(wine_job_sha!=NULL)||grouped!=(wine_job!=NULL))return usage("grouped Wine requires the pinned game job supervisor");
    if(grouped!=(wine_job_state!=NULL))return usage("grouped Wine requires private job state");
    if(steam_in_process&&(!steam_bootstrap||!steam_windows_executable||grouped||wine_presentation||
        command+1>=argc||strcmp(argv[command+1],steam_windows_executable)))
        return usage("In-process Steam requires the direct bound Windows game");
    int steam_health=-1,steam_control=-1,game_lifetime=-1;
    if(steam_bootstrap){
        if(server&&!steam_windows_executable)return usage("Steam Wine bootstrap requires a pinned Windows game image");
        if(ready_steam_receive_leases(&steam_health,&steam_control,steam_in_process?&game_lifetime:NULL)){fprintf(stderr,"ReadySessionHost: invalid Steam lease bootstrap\n");return 65;}
    }
    struct stat lease;
    if(fstat(STDIN_FILENO,&lease)!=0 || !S_ISREG(lease.st_mode) || lease.st_uid!=geteuid())return usage("stdin must be a regular lock file owned by this user");
    if(flock(STDIN_FILENO,LOCK_EX|LOCK_NB)!=0){perror("ReadySessionHost: prefix lease");return 73;}
    // The parent must close its handed-off descriptor WITHOUT explicit LOCK_UN.
    // This process owns fd0 until game plus exact-prefix wineserver have finished.
    if(prefix && setenv("WINEPREFIX",prefix,1)!=0){perror("ReadySessionHost: prefix environment");return 71;}
    struct sigaction action;memset(&action,0,sizeof(action));action.sa_sigaction=receive_signal;action.sa_flags=SA_RESTART|SA_SIGINFO;sigemptyset(&action.sa_mask);
    if(sigaction(SIGTERM,&action,NULL)!=0 || sigaction(SIGINT,&action,NULL)!=0){perror("ReadySessionHost: signal handlers");return 71;}
    // An inherited SIG_IGN/SA_NOCLDWAIT would discard the leader's zombie and
    // destroy the identity reservation required by WNOWAIT.
    struct sigaction child_action;memset(&child_action,0,sizeof(child_action));child_action.sa_handler=SIG_DFL;sigemptyset(&child_action.sa_mask);
    if(sigaction(SIGCHLD,&child_action,NULL)!=0){perror("ReadySessionHost: child status disposition");return 71;}
    struct sigaction ignore;memset(&ignore,0,sizeof(ignore));ignore.sa_handler=SIG_IGN;sigemptyset(&ignore.sa_mask);sigaction(SIGHUP,&ignore,NULL);
    sigset_t blocked,oldmask;sigemptyset(&blocked);sigaddset(&blocked,SIGTERM);sigaddset(&blocked,SIGINT);sigprocmask(SIG_BLOCK,&blocked,&oldmask);
    int *installation_fds=NULL;size_t installation_fd_count=0;
    if(installation){
        int lease_result=ready_installation_read_lease(installation,installation_root,&installation_fds,&installation_fd_count);
        if(lease_result){fprintf(stderr,"ReadySessionHost: installation lease %s\n",lease_result==73?"busy (download/update active)":"invalid or unsafe");return lease_result;}
    }
    if(linux_host_sha){
        char root[PATH_MAX];
        if(!host_file_valid(argv[command],linux_host_sha,1)){
            fprintf(stderr,"ReadySessionHost: Linux guest host changed before admission\n");return 76;
        }
        if(protected_image&&(!realpath(installation,root)||!ready_steam_pinned_file(protected_image,protected_sha,root,0))){
            fprintf(stderr,"ReadySessionHost: protected image changed before admission\n");return 76;
        }
        if(prepare_linux_tmp()){
            fprintf(stderr,"ReadySessionHost: private Linux scratch unavailable\n");
            return 71;
        }
        char pid[32];
        snprintf(pid,sizeof pid,"%d",getpid());
        if(setenv("FEXDARWIN_SUPERVISOR_PID",pid,1)||unsetenv("READY_OVERLAY_LIBRARY"))return 71;
    }
    // Only trusted CLI fields can select this library. Rehash AFTER admitting
    // the installation read lease and BEFORE Steam ACK or any child spawn.
    if(presentation_shim&&!presentation_file_valid(presentation_shim,presentation_sha)){
        fprintf(stderr,"ReadySessionHost: presentation shim binding invalid or changed\n");return 76;
    }
    if(engine_presentation_pe){
        char canonical[PATH_MAX];struct stat image;
        // Wine's Mac driver compares the files (drive links, symbolic links), not the spelling.
        if(!realpath(engine_presentation_pe,canonical)||stat(canonical,&image)||!S_ISREG(image.st_mode)){
            fprintf(stderr,"ReadySessionHost: engine presentation executable invalid\n");return 76;
        }
        char *dos=NULL;if(asprintf(&dos,"Z:%s",engine_presentation_pe)<0)return 71;
        for(char *c=dos;*c;c++)if(*c=='/')*c='\\';
        int error=setenv("READY_WINE_HOSTED","1",1)||setenv("READY_WINE_HOSTED_PE",dos,1)||setenv("READY_WINE_HOSTED_BRIDGE",presentation_shim,1);
        free(dos);if(error)return 71;
    }
    if(wine_presentation){
        char root[PATH_MAX];
        if(!realpath(installation,root)||!presentation_file_valid(argv[command],wine_launcher_sha)||
           !presentation_file_valid(wine_loader,wine_loader_sha)||!presentation_file_valid(wine_driver,wine_driver_sha)||
           !presentation_file_valid(wine_driver_pe,wine_driver_pe_sha)||!ready_steam_pinned_file(wine_game,wine_game_sha,root,0)){
            fprintf(stderr,"ReadySessionHost: Wine presentation binding invalid or changed\n");return 76;
        }
        char *dos=NULL;if(asprintf(&dos,"Z:%s",wine_game)<0)return 71;
        for(char *c=dos;*c;c++)if(*c=='/')*c='\\';
        int error=setenv("READY_WINE_HOSTED","1",1)||setenv("READY_WINE_HOSTED_PE",dos,1)||setenv("READY_WINE_HOSTED_BRIDGE",presentation_shim,1);
        free(dos);if(error)return 71;
    }
    if(steam_bootstrap){
        // Re-hash only AFTER the actual installation read lease is admitted.
        // This closes a cooperating downloader's selection/admission window.
        if(image_arguments&&!(steam_windows_executable
            ? ready_steam_validate_windows_images(installation,steam_windows_executable,steam_executable_sha,steam_sdk,steam_sdk_sha)
            : ready_steam_validate_game_images(installation,argv[command],steam_executable_sha,steam_sdk,steam_sdk_sha))){
            fprintf(stderr,"ReadySessionHost: Steam game image binding changed before admission\n");return 76;
        }
        if((!steam_windows_executable&&!steam_adapters_valid(getenv("READY_STEAM_ADAPTER_LIBRARIES")))||ready_steam_health_alive(steam_health)!=1||ready_steam_acknowledge(steam_control)){
            fprintf(stderr,"ReadySessionHost: Steam dependency unavailable before launch\n");return 75;
        }
        close(steam_control);steam_control=-1;
        // An EOF racing this check is handled by the anchored post-spawn loop.
        if(ready_steam_health_alive(steam_health)!=1)return 75;
    }
    char **game_argv=&argv[command],**job_argv=NULL,*job_target=NULL;
    if(grouped){
        const char*entry=steam_windows_executable?steam_windows_executable:wine_game;
        int target_index=command+1;
        if(!entry||!presentation_file_valid(wine_job,wine_job_sha)||target_index>=argc||strcmp(argv[target_index],entry))return usage("game job binding does not match the verified Windows executable");
        struct stat state;char canonical[PATH_MAX];
        if(!realpath(wine_job_state,canonical)||strcmp(canonical,wine_job_state)||lstat(wine_job_state,&state)||!S_ISDIR(state.st_mode)||state.st_uid!=geteuid()||(state.st_mode&077))return usage("private job state directory required");
        if(snprintf(wine_job_done,sizeof wine_job_done,"%s/done",wine_job_state)>=(int)sizeof wine_job_done ||
           snprintf(wine_job_unverified,sizeof wine_job_unverified,"%s/unverified",wine_job_state)>=(int)sizeof wine_job_unverified)return 71;
        if(lstat(wine_job_done,&state)==0||errno!=ENOENT)return usage("job completion state already exists");
        int control[2];if(pipe(control))return 71;game_stop_read=control[0];game_stop_write=control[1];
        if(fcntl(game_stop_read,F_SETFD,FD_CLOEXEC)||fcntl(game_stop_write,F_SETFD,FD_CLOEXEC)||
           fcntl(game_stop_write,F_SETFL,O_NONBLOCK)||fcntl(game_stop_write,F_SETNOSIGPIPE,1))return 71;
        if(asprintf(&job_target,"Z:%s",entry)<0)return 71;
        for(char *p=job_target;*p;p++)if(*p=='/')*p='\\';
        char *done=NULL;if(asprintf(&done,"Z:%s",wine_job_done)<0)return 71;for(char *p=done;*p;p++)if(*p=='/')*p='\\';
        int env_error=setenv("READY_WINE_JOB_TARGET",job_target,1)||setenv("READY_WINE_JOB_DONE_FILE",done,1)||setenv("READY_WINE_JOB_CONTROL_PIPE","1",1);free(done);if(env_error)return 71;
        job_argv=calloc((size_t)(argc-command+2),sizeof(char *));if(!job_argv)return 71;
        int prefix_count=target_index-command;
        memcpy(job_argv,argv+command,(size_t)prefix_count*sizeof(char *));
        job_argv[prefix_count]=(char *)wine_job;job_argv[prefix_count+1]=job_target;
        for(int i=target_index+1;i<argc;i++)job_argv[i-command+1]=argv[i];
        game_argv=job_argv;
    }
    pid_t child=spawn_program(game_argv,1,&oldmask);
    if(native_gpu>=0){close(native_gpu);native_gpu=-1;}
    report_title(child);
    if(game_stop_read>=0){close(game_stop_read);game_stop_read=-1;}
    free(job_argv);free(job_target);
    if(child<0){sigprocmask(SIG_SETMASK,&oldmask,NULL);return spawn_error==ENOENT?127:spawn_error==EACCES?126:71;}
    child_group=(sig_atomic_t)child;
    sigprocmask(SIG_SETMASK,&oldmask,NULL);
    if(pending_signal)forward_signal((int)pending_signal);
    int result=steam_bootstrap||grouped?wait_for_steam_game(child,steam_health,&blocked):wait_for_game(child,server==NULL||wine_presentation,&blocked);
    if(game_stop_write>=0){close(game_stop_write);game_stop_write=-1;}
    if(steam_bootstrap)dprintf(STDOUT_FILENO,"{\"type\":\"ready-session-termination\",\"signal\":%d,\"senderPID\":%d,\"childResult\":%d,\"healthAliveAtExit\":%d,\"residentWine\":%s,\"jobCompleted\":%s}\n",(int)pending_signal,(int)first_signal_sender,result,ready_steam_health_alive(steam_health),resident_wine_service?"true":"false",resident_wine_service&&job_completed()?"true":"false");
    int recycle_resident=resident_wine_service&&!job_completed();
    if(grouped&&!resident_wine_service&&!job_completed()){
        job_unverified();char*stop[]={(char*)server,"-k",NULL};pid_t stopping=spawn_program(stop,0,&oldmask);if(stopping>0)wait_for(stopping);
        char*drain[]={(char*)server,"-w",NULL};pid_t waiting=spawn_program(drain,0,&oldmask);if(waiting>0)wait_for(waiting);if(result==0)result=77;
    }
    if(recycle_resident){
        job_unverified();fprintf(stderr,"ReadySessionHost: Windows job completion unverified; retaining leases until resident service cleanup\n");
        while(ready_steam_health_alive(steam_health)==1)group_retry_pause();
        if(result==0)result=77;
    }
    if(server&&!steam_in_process&&(!resident_wine_service||recycle_resident)){
        // The genuine Steam provider shares this prefix. Waiting for wineserver
        // before stopping it would deadlock cleanup after the game has exited.
        // Retain fd0 and the installation lease through exact-prefix kill/wait.
        if(!resident_wine_service&&(steam_windows_executable||wine_presentation)){
            char *kill_args[]={(char *)server,"-k",NULL};
            pid_t killer=spawn_program(kill_args,0,&oldmask);
            if(killer<0)return 71;
            (void)wait_for(killer); // already stopped is harmless; -w is authoritative
        }
        char *server_args[]={(char *)server,"-w",NULL};
        sigprocmask(SIG_BLOCK,&blocked,&oldmask);
        pid_t waiter=spawn_program(server_args,0,&oldmask);
        sigprocmask(SIG_SETMASK,&oldmask,NULL);
        if(waiter<0)return 71;
        int server_result=wait_for(waiter);
        if(result==0 && server_result!=0)result=server_result;
    }
    // No LOCK_UN: closing the last inherited reference releases the flock.
    for(size_t i=0;i<installation_fd_count;i++)close(installation_fds[i]);
    free(installation_fds);
    if(steam_health>=0)close(steam_health);
    if(game_lifetime>=0)close(game_lifetime);
    close(STDIN_FILENO);
    return result;
}
