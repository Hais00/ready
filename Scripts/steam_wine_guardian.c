/* SPDX-License-Identifier: GPL-3.0-only */
/* Exact-prefix lifetime and cleanup guardian. FD5 duplicates the caller's
 * existing prefix-lock open file description; never acquires/unlocks it. */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <time.h>
#include <errno.h>
#define main ready_steam_wine_boundary_controls
#include "steam_windows_online_controls.c"
#undef main
static volatile sig_atomic_t cancelled;
static void cancel(int signal){(void)signal;cancelled=1;}
static double monotonic(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
#define READY_GUARDIAN_PROGRESS ".ready-windows-guardian-progress.json"
typedef enum {
 READY_PREFIX_OK,READY_PREFIX_REALPATH,READY_PREFIX_NONCANONICAL,READY_PREFIX_STAT,
 READY_PREFIX_NOT_DIRECTORY,READY_PREFIX_OWNER,READY_PREFIX_PERMISSIONS,READY_PREFIX_IDENTITY,
 READY_PREFIX_MARKER_PATH,READY_PREFIX_MARKER_OPEN,READY_PREFIX_MARKER_STAT,
 READY_PREFIX_MARKER_NOT_REGULAR,READY_PREFIX_MARKER_OWNER,READY_PREFIX_MARKER_PERMISSIONS,
 READY_PREFIX_MARKER_READ,READY_PREFIX_MARKER_NONCE
} ReadyPrefixFailure;
static const char *prefix_failure_name(ReadyPrefixFailure failure){
 static const char *names[]={"none","prefix_realpath_failed","prefix_noncanonical","prefix_stat_failed",
  "prefix_not_directory","prefix_owner_mismatch","prefix_permissions","prefix_identity_changed",
  "marker_path_too_long","marker_open_failed","marker_stat_failed","marker_not_regular",
  "marker_owner_mismatch","marker_permissions","marker_read_failed","marker_nonce_mismatch"};
 return failure>=READY_PREFIX_OK&&failure<=READY_PREFIX_MARKER_NONCE?names[failure]:"prefix_stat_failed";
}
static int prefix_failed(ReadyPrefixFailure value,int error,ReadyPrefixFailure *failure,int *failure_errno){
 if(failure)*failure=value;if(failure_errno)*failure_errno=error>=0&&error<=4096?error:EIO;return 0;
}
static int safe_prefix_detail(const char *path,const char *nonce,dev_t *device,ino_t *inode,ReadyPrefixFailure *failure,int *failure_errno){
 char canonical[PATH_MAX],marker[PATH_MAX],contents[129];struct stat info;
 if(failure)*failure=READY_PREFIX_OK;if(failure_errno)*failure_errno=0;
 if(!realpath(path,canonical))return prefix_failed(READY_PREFIX_REALPATH,errno,failure,failure_errno);
 if(strcmp(path,canonical))return prefix_failed(READY_PREFIX_NONCANONICAL,0,failure,failure_errno);
 if(lstat(path,&info))return prefix_failed(READY_PREFIX_STAT,errno,failure,failure_errno);
 if(!S_ISDIR(info.st_mode))return prefix_failed(READY_PREFIX_NOT_DIRECTORY,0,failure,failure_errno);
 if(info.st_uid!=getuid())return prefix_failed(READY_PREFIX_OWNER,0,failure,failure_errno);
 if(info.st_mode&077)return prefix_failed(READY_PREFIX_PERMISSIONS,0,failure,failure_errno);
 if(*device&&(*device!=info.st_dev||*inode!=info.st_ino))return prefix_failed(READY_PREFIX_IDENTITY,0,failure,failure_errno);
 *device=info.st_dev;*inode=info.st_ino;
 if(snprintf(marker,sizeof marker,"%s/.ready-windows-auth-prefix",path)>=(int)sizeof marker)return prefix_failed(READY_PREFIX_MARKER_PATH,0,failure,failure_errno);
 int fd=open(marker,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);if(fd<0)return prefix_failed(READY_PREFIX_MARKER_OPEN,errno,failure,failure_errno);struct stat st;
 if(fstat(fd,&st)){int error=errno;close(fd);return prefix_failed(READY_PREFIX_MARKER_STAT,error,failure,failure_errno);}
 if(!S_ISREG(st.st_mode)){close(fd);return prefix_failed(READY_PREFIX_MARKER_NOT_REGULAR,0,failure,failure_errno);}
 if(st.st_uid!=getuid()){close(fd);return prefix_failed(READY_PREFIX_MARKER_OWNER,0,failure,failure_errno);}
 if(st.st_mode&077){close(fd);return prefix_failed(READY_PREFIX_MARKER_PERMISSIONS,0,failure,failure_errno);}
 ssize_t n=read(fd,contents,sizeof contents-1);int error=errno;close(fd);
 if(n<0)return prefix_failed(READY_PREFIX_MARKER_READ,error,failure,failure_errno);contents[n]=0;
 return !strcmp(contents,nonce)?1:prefix_failed(READY_PREFIX_MARKER_NONCE,0,failure,failure_errno);
}
static int safe_prefix(const char *path,const char *nonce,dev_t *device,ino_t *inode){
 return safe_prefix_detail(path,nonce,device,inode,NULL,NULL);
}
typedef enum {READY_PROGRESS_RUNNING,READY_PROGRESS_CLEANUP,READY_PROGRESS_QUARANTINED,READY_PROGRESS_FINISHED} ReadyProgressState;
typedef struct {
 int directory,file;dev_t device;ino_t inode;double last_write;
 ReadyProgressState state;ReadyPrefixFailure failure;int failure_errno,child_reaped,health_closed,server_kill,server_wait;
 unsigned long long retries;char previous[768];
} ReadyGuardianProgress;
static ReadyGuardianProgress progress={.directory=-1,.file=-1,.server_kill=125,.server_wait=125};
static int progress_valid(void){
 struct stat directory,file,named;
 return progress.directory>=6&&progress.file>=6&&!fstat(progress.directory,&directory)&&S_ISDIR(directory.st_mode)&&
  directory.st_uid==getuid()&&!(directory.st_mode&077)&&directory.st_dev==progress.device&&directory.st_ino==progress.inode&&
  !fstat(progress.file,&file)&&S_ISREG(file.st_mode)&&file.st_uid==getuid()&&(file.st_mode&07777)==0600&&file.st_nlink==1&&file.st_size>=0&&file.st_size<=4096&&
  !fstatat(progress.directory,READY_GUARDIAN_PROGRESS,&named,AT_SYMLINK_NOFOLLOW)&&S_ISREG(named.st_mode)&&
  named.st_dev==file.st_dev&&named.st_ino==file.st_ino&&named.st_nlink==1;
}
/* Intermediates are changed-only and at most once/second. The first receipt and
 * one terminal success are immediate: diagnostics never delay cleanup/lease. */
static int progress_flush(int terminal){
 static const char *states[]={"running","cleanup","quarantined","finished"};char json[768];
 if(progress.file<0)return 0;
 int size=snprintf(json,sizeof json,"{\"schema\":1,\"state\":\"%s\",\"safePrefixFailureCategory\":\"%s\",\"safePrefixErrno\":%d,\"childReaped\":%s,\"healthClosed\":%s,\"retryCount\":%llu,\"serverKill\":%d,\"serverWait\":%d}\n",
  states[progress.state],prefix_failure_name(progress.failure),progress.failure_errno,progress.child_reaped?"true":"false",progress.health_closed?"true":"false",progress.retries,progress.server_kill,progress.server_wait);
 if(size<=0||(size_t)size>=sizeof json)return 0;
 if(!strcmp(json,progress.previous))return 1;
 double now=monotonic();if(!terminal&&progress.last_write>0&&now-progress.last_write<1)return 1;
 progress.last_write=now; // Failed/unsafe updates also back off; never retry I/O in a tight loop.
 if(!progress_valid())return 0;
 ssize_t count;do{count=pwrite(progress.file,json,(size_t)size,0);}while(count<0&&errno==EINTR);
 if(count!=size||ftruncate(progress.file,size))return 0;
 memcpy(progress.previous,json,(size_t)size+1);return 1;
}
static int progress_descriptor(int fd){
 if(fd<0)return -1;
 if(fd>=6)return fd;
 int value=fcntl(fd,F_DUPFD_CLOEXEC,6);int error=errno;close(fd);errno=error;return value;
}
static void progress_close(void){
 if(progress.file>=0)close(progress.file);if(progress.directory>=0)close(progress.directory);
 progress.file=progress.directory=-1;
}
static int progress_open(const char *prefix,dev_t device,ino_t inode){
 progress.device=device;progress.inode=inode;
 progress.directory=progress_descriptor(open(prefix,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
 if(progress.directory<0)return 0;
 struct stat directory;
 if(fstat(progress.directory,&directory)||!S_ISDIR(directory.st_mode)||directory.st_uid!=getuid()||(directory.st_mode&077)||directory.st_dev!=device||directory.st_ino!=inode){progress_close();return 0;}
 int fd=openat(progress.directory,READY_GUARDIAN_PROGRESS,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600),created=fd>=0;
 if(fd<0&&errno==EEXIST)fd=openat(progress.directory,READY_GUARDIAN_PROGRESS,O_WRONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
 progress.file=progress_descriptor(fd);
 if(progress.file<0){progress_close();return 0;}
 if(created&&fchmod(progress.file,0600)){progress_close();return 0;}
 if(!progress_valid()||!progress_flush(1)){progress_close();return 0;}
 return 1;
}
static int wait_bounded(pid_t pid,double seconds,int *status){
 double end=monotonic()+seconds;
 while(monotonic()<end){pid_t result=waitpid(pid,status,WNOHANG);if(result==pid)return 1;if(result<0&&errno==ECHILD)return 1;progress_flush(0);usleep(10000);}return 0;
}
static int server_command(const char *server,const char *option){
 pid_t child=fork();if(child<0)return -1;
 if(!child){
  progress_close();
  /* The short-lived control command must not leak our lock or lifeline into
   * wineserver, even if a future server implementation forks a daemon. */
  for(int fd=0;fd<=5;fd++)close(fd);
  int input=open("/dev/null",O_RDONLY),output=open("/dev/null",O_WRONLY);
  if(input<0||output<0||dup2(input,0)<0||dup2(output,1)<0||dup2(output,2)<0)_exit(126);
  if(input>2)close(input);if(output>2)close(output);
  execl(server,server,option,(char*)NULL);_exit(127);
 }
 int status=0;
 if(!wait_bounded(child,6,&status)){kill(child,SIGKILL);while(waitpid(child,&status,0)<0&&errno==EINTR){};return 124;}
 return WIFEXITED(status)?WEXITSTATUS(status):128;
}
int main(int argc,char **argv){
 if(argc>1&&!strcmp(argv[1],"--sandbox-controls"))return ready_steam_wine_boundary_controls(argc-1,argv+1);
 if(argc==2&&!strcmp(argv[1],"--game-lifetime-protocol")){puts("2");return 0;}
 const int linux_service = argc >= 6 && !strcmp(argv[2],argv[3]) &&
   !strcmp(argv[4],"--ready-linux-store") && getenv("READY_LINUX_STORE_FAMILY");
 if(argc<7 && !(linux_service && argc==6 && !strcmp(argv[5],"--wine-lifeline-check")))return 64;
 const char *prefix=argv[1],*server=argv[2],*wine=argv[3],*nonce=getenv("READY_WINDOWS_PREFIX_NONCE"),*lifeline=getenv("READY_WINDOWS_GUARDIAN_FD"),*dependencies=getenv("READY_WINDOWS_DEPENDENCY_PATH");
 const char *game_fd=getenv("READY_WINDOWS_GAME_LIFETIME_FD");
 int game_lifetime=game_fd?6:-1;
 dev_t dev=0;ino_t ino=0;
 if(!nonce||!lifeline||(!game_fd&&!dependencies)||!safe_prefix(prefix,nonce,&dev,&ino))return 65;
 char *tail;long descriptor=strtol(lifeline,&tail,10);
 if(*tail||descriptor!=3)return 65;
 int control=(int)descriptor;struct stat fdinfo,health,lease;
 if(fstat(control,&fdinfo)||!S_ISFIFO(fdinfo.st_mode)||(fcntl(control,F_GETFL)&O_ACCMODE)!=O_RDONLY)return 65;
 if(fstat(4,&health)||!S_ISFIFO(health.st_mode)||(fcntl(4,F_GETFL)&O_ACCMODE)!=O_WRONLY)return 65;
 if(fstat(5,&lease)||!S_ISREG(lease.st_mode)||lease.st_uid!=getuid())return 65;
 if(game_fd){
  struct stat fifo;int flags=fcntl(game_lifetime,F_GETFL);
  if(strcmp(game_fd,"6")||flags<0||(flags&O_ACCMODE)!=O_RDONLY||fstat(game_lifetime,&fifo)||
      !S_ISFIFO(fifo.st_mode)||fifo.st_uid!=getuid())return 65;
 }
 if(!progress_open(prefix,dev,ino))return 65;
 setenv("WINEPREFIX",prefix,1);
 if(dependencies){setenv("DYLD_LIBRARY_PATH",dependencies,1);setenv("DYLD_FALLBACK_LIBRARY_PATH",dependencies,1);}
 signal(SIGTERM,cancel);signal(SIGINT,cancel);signal(SIGHUP,cancel);
 pid_t child=fork();
 if(!child){progress_close();setpgid(0,0);if(dup2(control,STDERR_FILENO)<0)_exit(126);close(control);close(4);close(5);if(game_lifetime>=0)close(game_lifetime);execv(wine,&argv[3]);_exit(127);}
 if(child>0)setpgid(child,child);close(STDIN_FILENO);close(STDOUT_FILENO);close(STDERR_FILENO);
 int status=child<0?(70<<8):0,ended=child<0,lifetime_eof=0;
 while(!ended&&!cancelled){
  pid_t result=waitpid(child,&status,WNOHANG);
  if(result==child||(result<0&&errno==ECHILD)){ended=1;break;}
  struct pollfd watch={control,POLLIN|POLLHUP,0};
  if(poll(&watch,1,100)>0&&(watch.revents&(POLLIN|POLLHUP|POLLERR|POLLNVAL))){char byte;ssize_t n=read(control,&byte,1);if(n<=0){lifetime_eof=1;break;}}
  progress_flush(0);
 }
 /* The Linux worker observes the same lifetime pipe. Let it return from
  * Wine and reap its own server before falling back to guardian cleanup. */
 if(linux_service && !ended && lifetime_eof) ended=wait_bounded(child,12,&status);
 if(!ended){kill(-child,SIGTERM);ended=wait_bounded(child,2,&status);if(!ended){kill(-child,SIGKILL);ended=wait_bounded(child,1,&status);}}
 /* Worker failure must reach the game keeper promptly, independent of cleanup
  * duration. Only this guardian ever owns the health writer. */
 close(4);
 progress.child_reaped=ended;progress.health_closed=fcntl(4,F_GETFD)<0&&errno==EBADF;progress.state=READY_PROGRESS_CLEANUP;progress_flush(game_lifetime>=0);
 // The keeper owns the only writer during a game. Cleanup can proceed
 // after EOF even if the launcher died, but never while the GPU owner is live.
 if(game_lifetime>=0){
  char ignored;
  for(;;){
   ssize_t n=read(game_lifetime,&ignored,1);
   if(n==0)break;
   if(n<0&&errno!=EINTR){progress.state=READY_PROGRESS_QUARANTINED;progress_flush(0);sleep(1);}
  }
  close(game_lifetime);
 }
 int killed=125,waited=125;
 for(;;){
  if(!ended){kill(-child,SIGKILL);ended=wait_bounded(child,1,&status);}
  progress.child_reaped=ended;if(progress.retries<ULLONG_MAX)progress.retries++;
  if(safe_prefix_detail(prefix,nonce,&dev,&ino,&progress.failure,&progress.failure_errno)){
   progress_flush(0);
   killed=server_command(server,"-k");waited=server_command(server,"-w");
   progress.server_kill=killed>=-1&&killed<=255?killed:128;progress.server_wait=waited>=-1&&waited<=255?waited:128;
   if(ended&&!waited&&(killed==0||killed==1))break;
  }
  progress.state=READY_PROGRESS_QUARANTINED;progress_flush(0);
  /* No timeout can turn unverified cleanup into success. Hold FD5 on failure,
   * retry only the identical device/inode/nonce, never another/global prefix. */
  usleep(100000);
 }
 const char *event=getenv("READY_WINDOWS_GUARDIAN_EVENT");
 if(event){
  char expected[PATH_MAX];
  if(snprintf(expected,sizeof expected,"%s/.ready-windows-guardian.json",prefix)<(int)sizeof expected&&!strcmp(expected,event)){
   int fd=open(event,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0600);
   if(fd>=0){dprintf(fd,"{\"guardian\":true,\"childExit\":%d,\"childSignalled\":%s,\"parentLifetimeEOF\":%s,\"cancelled\":%s,\"serverKill\":%d,\"serverWait\":%d,\"exactPrefixValidated\":true}\n",WIFEXITED(status)?WEXITSTATUS(status):128,WIFSIGNALED(status)?"true":"false",lifetime_eof?"true":"false",cancelled?"true":"false",killed,waited);close(fd);}
  }
 }
 if(safe_prefix(prefix,nonce,&dev,&ino)){char marker[PATH_MAX];if(snprintf(marker,sizeof marker,"%s/.ready-windows-auth-prefix",prefix)<(int)sizeof marker)unlink(marker);}
 progress.child_reaped=ended;progress.state=READY_PROGRESS_FINISHED;progress_flush(1);progress_close();
 close(control);close(5);
 if(lifetime_eof||cancelled)return 130;
 return WIFEXITED(status)?WEXITSTATUS(status):128;
}
