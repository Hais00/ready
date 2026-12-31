// SPDX-License-Identifier: GPL-3.0-only
#ifndef RHG_SYSTEM_QUERY_H
#define RHG_SYSTEM_QUERY_H
// A native port queries its display model through this exact shell pipeline.
// Keep that OS helper outside the game's injected environment and descriptor
// graph. The answer still comes from system_profiler; no device data is faked.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <spawn.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <errno.h>
typedef struct {FILE *stream;pid_t child;} RHGSystemQuerySlot;
static RHGSystemQuerySlot rhgSystemQueries[4];
static pthread_mutex_t rhgSystemQueryLock=PTHREAD_MUTEX_INITIALIZER;
static FILE *RHGSystemQueryOpen(const char *command,const char *mode,int *handled){
    static const char query[]="/usr/sbin/system_profiler SPDisplaysDataType| grep \"Chipset Model:\"";
    *handled=command&&mode&&!strcmp(command,query)&&!strcmp(mode,"r");
    if(!*handled)return NULL;
    pthread_mutex_lock(&rhgSystemQueryLock);unsigned slot;
    for(slot=0;slot<4&&rhgSystemQueries[slot].stream;slot++){}
    if(slot==4){pthread_mutex_unlock(&rhgSystemQueryLock);errno=EMFILE;return NULL;}
    int descriptors[2];if(pipe(descriptors)){pthread_mutex_unlock(&rhgSystemQueryLock);return NULL;}
    posix_spawn_file_actions_t actions;posix_spawnattr_t attributes;
    int error=posix_spawn_file_actions_init(&actions),hasActions=!error,hasAttributes=0;pid_t child=-1;
    if(!error){error=posix_spawnattr_init(&attributes);hasAttributes=!error;}
    if(!error&&(fcntl(descriptors[0],F_SETFD,FD_CLOEXEC)||fcntl(descriptors[1],F_SETFD,FD_CLOEXEC)))error=errno;
    if(!error)error=posix_spawn_file_actions_addopen(&actions,0,"/dev/null",O_RDONLY,0);
    if(!error)error=posix_spawn_file_actions_adddup2(&actions,descriptors[1],1);
    if(!error)error=posix_spawn_file_actions_addinherit_np(&actions,2);
    if(!error)error=posix_spawn_file_actions_addchdir_np(&actions,"/");
    sigset_t empty,defaults;sigemptyset(&empty);sigemptyset(&defaults);
    sigaddset(&defaults,SIGPIPE);sigaddset(&defaults,SIGCHLD);sigaddset(&defaults,SIGTERM);
    if(!error)error=posix_spawnattr_setflags(&attributes,POSIX_SPAWN_CLOEXEC_DEFAULT|POSIX_SPAWN_SETSIGMASK|POSIX_SPAWN_SETSIGDEF);
    if(!error)error=posix_spawnattr_setsigmask(&attributes,&empty);
    if(!error)error=posix_spawnattr_setsigdefault(&attributes,&defaults);
    char *const arguments[]={"/bin/sh","-c",(char *)query,NULL};
    char *const environment[]={"PATH=/usr/bin:/bin:/usr/sbin:/sbin","LANG=C","LC_ALL=C",NULL};
    if(!error)error=posix_spawn(&child,"/bin/sh",&actions,&attributes,arguments,environment);
    if(hasActions)posix_spawn_file_actions_destroy(&actions);
    if(hasAttributes)posix_spawnattr_destroy(&attributes);
    close(descriptors[1]);
    FILE *stream=!error?fdopen(descriptors[0],"r"):NULL;
    if(!stream){if(!error)error=errno;close(descriptors[0]);
      if(child>0){kill(child,SIGTERM);while(waitpid(child,NULL,0)<0&&errno==EINTR){}}
      pthread_mutex_unlock(&rhgSystemQueryLock);errno=error;return NULL;}
    rhgSystemQueries[slot]=(RHGSystemQuerySlot){stream,child};
    pthread_mutex_unlock(&rhgSystemQueryLock);return stream;
}
static int RHGSystemQueryClose(FILE *stream,int *handled){
    pid_t child=-1;pthread_mutex_lock(&rhgSystemQueryLock);
    for(unsigned i=0;i<4;i++)if(rhgSystemQueries[i].stream==stream){child=rhgSystemQueries[i].child;rhgSystemQueries[i]=(RHGSystemQuerySlot){0};break;}
    pthread_mutex_unlock(&rhgSystemQueryLock);*handled=child>0;if(!*handled)return -1;
    int closed=fclose(stream),saved=errno,status;pid_t result;
    do{result=waitpid(child,&status,0);}while(result<0&&errno==EINTR);
    if(result<0)return -1;if(closed){errno=saved;return -1;}return status;
}
#endif
