/* SPDX-License-Identifier: GPL-3.0-only */
/* Persistent OWN host. Reuses the measured bootstrap, never a Steam UI entry.
 * The launcher must supply private per-profile filesystem/IPC sandboxing and
 * read-only pinned images. This worker does not grant game authorization. */
#define READY_STEAM_HOST_SESSION 1
#define main ready_steam_native_bootstrap
#include <sys/file.h>
#include "steam_native_host_probe.c"
#undef main
#include <CommonCrypto/CommonDigest.h>
static int ready_session_number(const char *s) {
    if(!s||!*s)return -1;char *end;errno=0;long n=strtol(s,&end,10);
    return errno||*end||n<1||n>INT_MAX?-1:(int)n;
}
static int ready_session_image(const char *path) {
    int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);struct stat st;
    if(fd<0)return 0;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)){close(fd);return 0;}
#ifdef READY_STEAM_HOST_SESSION_FIXTURE
    close(fd);return 1;
#else
#if !defined(__arm64__)
    close(fd);return 0; /* These ABI offsets are proved only for ARM64 b9. */
#endif
    CC_SHA256_CTX ctx;CC_SHA256_Init(&ctx);unsigned char bytes[65536],digest[32];ssize_t n;
    while((n=read(fd,bytes,sizeof bytes))>0)CC_SHA256_Update(&ctx,bytes,(CC_LONG)n);
    close(fd);if(n<0)return 0;CC_SHA256_Final(digest,&ctx);char hex[65];
    for(unsigned i=0;i<32;i++)snprintf(hex+i*2,3,"%02x",digest[i]);
    return !strcmp(hex,"b9d62be2ac64b77dc77e1d19eefcf3880df99495c7db85b30623095310b6a6bd");
#endif
}
static int ready_session_endpoint(const char *value) {
    if(!value||strncmp(value,"127.0.0.1:",10)||!value[10])return 0;
    unsigned port=0;for(const unsigned char *p=(const unsigned char *)value+10;*p;p++){if(*p<'0'||*p>'9')return 0;port=port*10+*p-'0';if(port>65535)return 0;}return port>0;
}
static int ready_session_environment(const char *private_name) {
    const char *ns=getenv("READY_STEAM_IPC_NAMESPACE"),*master=getenv("steam_master_ipc_name_override"),*service=getenv("SteamClientService");
    if(!ns||strlen(ns)!=32||!ready_session_endpoint(master)||!ready_session_endpoint(service)||!strcmp(master,service))return 0;
    for(unsigned i=0;i<32;i++)if(!((ns[i]>='0'&&ns[i]<='9')||(ns[i]>='a'&&ns[i]<='f')))return 0;
    snprintf(ready_session_private_name,sizeof ready_session_private_name,"app.ready.steam.ipctool.%s",ns);
    if(strcmp(private_name,ready_session_private_name))return 0;
    strcpy(ready_session_namespace,ns);snprintf(ready_session_master_endpoint,sizeof ready_session_master_endpoint,"%s",master);snprintf(ready_session_service_endpoint,sizeof ready_session_service_endpoint,"%s",service);
#ifndef READY_STEAM_HOST_SESSION_FIXTURE
    const char *keys[]={"READY_STEAM_STATE_FS_LIBRARY","READY_STEAM_IPC_LIBRARY","READY_STEAM_ORIGINAL_STATE_ROOT","READY_STEAM_PRIVATE_STATE_ROOT","READY_STEAM_LOOKUP_LIBRARY",NULL};
    for(unsigned i=0;keys[i];i++){const char *p=getenv(keys[i]);if(!p||p[0]!='/')return 0;}
#endif
    return 1;
}
int main(int argc,char **argv) {
    _Bool without_friends_ui=argc>1&&!strcmp(argv[argc-1],"-nofriendsui");
    if(without_friends_ui)argc--; // Keep the real OS argv intact for SteamStdLib.
    const char *library=NULL,*mode=NULL,*discovery=NULL,*service=NULL,*sdk=NULL,*private_ip=NULL;int life=-1,event=-1,health=-1;
    if((argc!=16&&argc!=18&&argc!=20)||strcmp(argv[1],"--host-session"))return 64;
    for(int i=2;i+1<argc;i+=2) {
        const char *key=argv[i],*value=argv[i+1];
        if(!strcmp(key,"--library")&&!library)library=value;
        else if(!strcmp(key,"--mode")&&!mode)mode=value;
        else if(!strcmp(key,"--lifeline-fd")&&life<0)life=ready_session_number(value);
        else if(!strcmp(key,"--events-fd")&&event<0)event=ready_session_number(value);
        else if(!strcmp(key,"--game-health-fd")&&health<0)health=ready_session_number(value);
        else if(!strcmp(key,"--discovery-library")&&!discovery)discovery=value;
        else if(!strcmp(key,"--discovery-service")&&!service)service=value;
        else if(!strcmp(key,"--sdk")&&!sdk)sdk=value;
        else if(!strcmp(key,"-private_ip_override")&&!private_ip)private_ip=value;
        else return 64;
    }
    if(!library||!mode||!discovery||!service||!sdk||life<3||event<1||life==event||(strcmp(mode,"cached")&&strcmp(mode,"credentials")&&strcmp(mode,"automatic")))return 64;
    if(!ready_session_environment(service))return 64;
    /* Valve's private-IP selector distinguishes this desktop logon from Wine's
     * desktop logon. Pass it on the real argv read by SteamStdLib; do not alter
     * network interfaces, socket binding, credentials or account identity. */
    char instance_ip[32];unsigned a=0,b=0;
    for(unsigned i=0;i<2;i++){a=a*16+(unsigned)(ready_session_namespace[i]<='9'?ready_session_namespace[i]-'0':ready_session_namespace[i]-'a'+10);b=b*16+(unsigned)(ready_session_namespace[i+2]<='9'?ready_session_namespace[i+2]-'0':ready_session_namespace[i+2]-'a'+10);}
    snprintf(instance_ip,sizeof instance_ip,"10.254.%u.%u",1+a%254,1+b%254);
    if(private_ip&&strcmp(private_ip,instance_ip))return 64;
    /* No arbitrary library can opt itself into the measured production ABI. */
    if(!ready_session_image(library))return 67;
    if(!getenv("READY_STEAM_NATIVE_REEXEC")) {
        char directory[PATH_MAX],injected[PATH_MAX*3+3];
        if(strlen(library)>=sizeof directory)return 64;strcpy(directory,library);
        char *slash=strrchr(directory,'/');if(!slash)return 64;*slash=0;
        setenv("DYLD_LIBRARY_PATH",directory,1);
        const char *fs=getenv("READY_STEAM_STATE_FS_LIBRARY"),*ipc=getenv("READY_STEAM_IPC_LIBRARY"),*lookup=getenv("READY_STEAM_LOOKUP_LIBRARY");
        if(fs&&*fs) {
            if(snprintf(injected,sizeof injected,"%s%s%s%s%s",fs,ipc&&*ipc?":":"",ipc?ipc:"",lookup&&*lookup?":":"",lookup?lookup:"")>=(int)sizeof injected)return 64;
            setenv("DYLD_INSERT_LIBRARIES",injected,1);
        }
        setenv("READY_STEAM_NATIVE_REEXEC","1",1);
        char *arguments[25]={0};int count=argc;
        for(int i=0;i<argc;i++)arguments[i]=argv[i];
        if(getenv("READY_STEAM_RESIDENT_PROTOCOL")&&!strcmp(getenv("READY_STEAM_RESIDENT_PROTOCOL"),"1")&&!private_ip){
            arguments[count++]="-private_ip_override";arguments[count++]=instance_ip;
        }
        // With no Steam friends UI, the genuine core must handle persona
        // changes itself. Otherwise this pinned client forwards them to a UI
        // event consumer which Ready deliberately does not start.
        arguments[count++]="-nofriendsui";
        execv(argv[0],arguments);
        return 74;
    }
    if(!without_friends_ui)return 64;
    const char *lease=getenv("READY_STEAM_SERVICE_LEASE_FD");
    if(lease){
        struct stat info;int descriptor=ready_session_number(lease);
        if(descriptor<5||descriptor>1024||descriptor==life||descriptor==event||descriptor==health||
           fstat(descriptor,&info)||!S_ISREG(info.st_mode)||info.st_uid!=getuid()||
           flock(descriptor,LOCK_EX|LOCK_NB)||fcntl(descriptor,F_SETFD,FD_CLOEXEC))return 65;
    }
    if(argc-(private_ip?2:0)==18&&health<3)return 64;
    if(health>=0){
        struct stat info;int flags=fcntl(health,F_GETFL);
        if(health==life||health==event||flags<0||fstat(health,&info)||!S_ISFIFO(info.st_mode)||info.st_uid!=geteuid()||(flags&O_ACCMODE)!=O_WRONLY||fcntl(health,F_SETFD,FD_CLOEXEC))return 65;
        atomic_store(&ready_session_health,health);
    }
    event=fcntl(event,F_DUPFD_CLOEXEC,5);if(event<0)return 65;
    int null=open("/dev/null",O_WRONLY);if(null<0)return 73;
    if(dup2(null,STDOUT_FILENO)<0||dup2(null,STDERR_FILENO)<0)return 73;if(null>2)close(null);
    if(ready_session_begin(life,event))return 65;
    if(setenv("READY_STEAM_DISCOVERY_LIBRARY",discovery,1)||setenv("READY_STEAM_DISCOVERY_SERVICE",service,1)||setenv("READY_STEAM_DISCOVERY_SDK",sdk,1)||setenv("READY_STEAM_PREFER_CACHED_LOGIN",!strcmp(mode,"automatic")?"1":"0",1))return 73;
    ready_session_discovery_record.abi_version=1;
    ready_session_discovery_record.owned_host_pid=getpid();ready_session_discovery_record.generation=1;
    atomic_init(&ready_session_discovery_record.authenticated,0);
    ready_session_early_adapter=dlopen(discovery,RTLD_NOW|RTLD_LOCAL);
    typedef int (*early_start_fn)(const char*,const char*,const char*,const ReadySteamAuthenticatedHostRecord*,ReadySteamDiscovery**);
    early_start_fn early_start=ready_session_early_adapter?(early_start_fn)dlsym(ready_session_early_adapter,"ready_steam_discovery_start_resources"):NULL;
    if(!early_start||early_start(service,library,sdk,&ready_session_discovery_record,&ready_session_early_discovery)){
        ready_session_stop(67);ready_session_emit("stopped",67);return 67;
    }
    ready_session_resource_counters=(int(*)(ReadySteamDiscovery*,ReadySteamResourceCounters*))dlsym(ready_session_early_adapter,"ready_steam_discovery_resource_counters");
    char *bootstrap[]={argv[0],(char *)library,"CLIENTENGINE_INTERFACE_VERSION005","--create-user",!strcmp(mode,"cached")?"--cached-login":"--authenticate",NULL};
    return ready_steam_native_bootstrap(5,bootstrap);
}
