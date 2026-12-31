/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef READY_STEAM_NATIVE_HOST_SESSION_H
#define READY_STEAM_NATIVE_HOST_SESSION_H
/* Worker-local lifetime support. The parent owns the sole lifeline writer.
 * EOF revokes discovery immediately; the callback thread releases only its
 * own user/pipe. A stuck vendor call gets a two-second process-exit fallback.
 * No account identifiers, callback payloads or credentials enter these events. */
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <arpa/inet.h>
static int ready_session_lifeline=-1,ready_session_event=-1;
static _Atomic int ready_session_health=-1;
static _Atomic int ready_session_reason,ready_session_active;
static int ready_session_server_result;
static _Atomic(ReadySteamAuthenticatedHostRecord *) ready_session_record;
static volatile sig_atomic_t ready_session_signal;
static double ready_session_started;
static uint32_t ready_session_game_id;
static int ready_session_persona=-1,ready_session_persona_observed=-1;
static _Bool ready_session_persona_attempted;
static ReadySteamAuthenticatedHostRecord ready_session_discovery_record;
static ReadySteamDiscovery *ready_session_early_discovery;
static void *ready_session_early_adapter;
static int ready_session_running_game_count=-1;
static int (*ready_session_resource_counters)(ReadySteamDiscovery*,ReadySteamResourceCounters*);
static _Atomic uint32_t ready_session_request,ready_session_request_app;
static _Atomic int ready_session_persona_pending;
static _Bool ready_session_persona_control;
static _Bool ready_session_resident;
static _Bool ready_session_user_released,ready_session_pipe_released;
static char ready_session_namespace[33],ready_session_private_name[96],ready_session_master_endpoint[32],ready_session_service_endpoint[32];
static double ready_session_now(void) {
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t))_exit(70);
    return (double)t.tv_sec+(double)t.tv_nsec/1000000000.0;
}
static void ready_session_stop(int reason);
static int ready_session_login(_Bool cached) {
    // One fixed-vocabulary decision, emitted before any token setter/LogOn.
    // This says which path is attempted, never that authentication succeeded.
    static _Bool emitted;
    if(emitted){ready_session_stop(66);return -1;}
    emitted=1;
    char text[160];int n=snprintf(text,sizeof text,"{\"schema\":1,\"type\":\"login\",\"loginMethod\":\"%s\",\"fixtureOnly\":%s}\n",cached?"cached":"credentials",
#ifdef READY_STEAM_HOST_SESSION_FIXTURE
        "true"
#else
        "false"
#endif
    );
    ssize_t written;do{written=write(ready_session_event,text,(size_t)n);}while(written<0&&errno==EINTR);
    if(written!=n){ready_session_stop(46);return -1;}
    return 0;
}
static void ready_session_emit(const char *phase,int reason) {
    /* phase is always a literal chosen below, never library/server text. */
    _Bool ready=!strcmp(phase,"ready"),heartbeat=!strcmp(phase,"heartbeat"),revoked=!strcmp(phase,"revoked");
    const char *type=revoked||heartbeat?"state":phase;
    _Bool authorized=ready||heartbeat,owned=authorized&&(!ready_session_resident||ready);char hints[384]={0};
    if(ready)snprintf(hints,sizeof hints,",\"privateName\":\"%s\",\"namespace\":\"%s\",\"masterEndpoint\":\"%s\",\"serviceEndpoint\":\"%s\",\"residentGameRequests\":%s,\"residentPersonaRequests\":%s",ready_session_private_name,ready_session_namespace,ready_session_master_endpoint,ready_session_service_endpoint,ready_session_resident?"true":"false",ready_session_resident&&ready_session_persona_control?"true":"false");
    char persona[160]={0};
    if((ready||heartbeat)&&ready_session_persona>0) {
        int count=snprintf(persona,sizeof persona,",\"personaStateRequested\":%d,\"personaDispatchAttempted\":%s",ready_session_persona,ready_session_persona_attempted?"true":"false");
        if(ready_session_persona_observed>=0)snprintf(persona+count,sizeof persona-(size_t)count,",\"personaStateObserved\":%d",ready_session_persona_observed);
    }
    char tracking[48]={0};
    if((ready||heartbeat)&&ready_session_running_game_count>=0)snprintf(tracking,sizeof tracking,",\"nativeRunningGameCount\":%d",ready_session_running_game_count);
    char resources[320]={0};ReadySteamResourceCounters counts;
    if((ready||heartbeat)&&ready_session_resource_counters&&ready_session_resource_counters(ready_session_early_discovery,&counts))
        snprintf(resources,sizeof resources,",\"ipcResourceReceived\":%llu,\"ipcResourceAccepted\":%llu,\"ipcResourceRejected\":%llu,\"ipcResources\":%llu,\"ipcResourceReferences\":%llu,\"ipcResourceKernelFailures\":%llu",
          (unsigned long long)counts.received,(unsigned long long)counts.accepted,(unsigned long long)counts.rejected,
          (unsigned long long)counts.resources,(unsigned long long)counts.references,(unsigned long long)counts.kernel_failures);
    char out[1664];int n=snprintf(out,sizeof out,
        "{\"schema\":1,\"type\":\"%s\",\"reason\":%d,\"connectionResult\":%d,\"authenticated\":%s,\"identityMatches\":%s,\"ownedSubscription\":%s,\"gameID\":%u,\"revoked\":%s,\"network\":\"unknown\",\"userReleased\":%s,\"pipeReleased\":%s,\"fixtureOnly\":%s%s%s%s%s}\n",type,reason,ready_session_server_result,authorized?"true":"false",authorized?"true":"false",owned?"true":"false",ready_session_game_id,revoked?"true":"false",ready_session_user_released?"true":"false",ready_session_pipe_released?"true":"false",
#ifdef READY_STEAM_HOST_SESSION_FIXTURE
        "true"
#else
        "false"
#endif
    ,hints,persona,tracking,resources);
    if(n>0&&(size_t)n<sizeof out) {
        ssize_t written;do{written=write(ready_session_event,out,(size_t)n);}while(written<0&&errno==EINTR);
        /* An undrained/broken diagnostic pipe cannot strand this session. */
        if(written!=n)ready_session_stop(46);
    }
}
static void ready_session_stop(int reason) {
    int expected=0;atomic_compare_exchange_strong(&ready_session_reason,&expected,reason);
    ReadySteamAuthenticatedHostRecord *r=atomic_load(&ready_session_record);
    if(r)atomic_store(&r->authenticated,0);
    /* Publish revocation BEFORE another process can observe health EOF. */
    int health=atomic_exchange(&ready_session_health,-1);if(health>=0)close(health);
}
static void ready_session_signalled(int signal_number) {(void)signal_number;ready_session_signal=1;}
static void *ready_session_watch(void *unused) {
    (void)unused;double stopping=0;unsigned char command[12];size_t used=0;
    for(;;) {
        if(ready_session_signal)ready_session_stop(44);
        struct pollfd p={ready_session_lifeline,POLLIN,0};int result=poll(&p,1,50);
        if(result<0&&errno!=EINTR)ready_session_stop(41);
        if(result>0) {
            if(p.revents&POLLNVAL)ready_session_stop(41);
            if(p.revents&(POLLIN|POLLHUP|POLLERR)) {
                ssize_t n=read(ready_session_lifeline,command+used,sizeof command-used);
                if(n==0)ready_session_stop(42);
                else if(n>0) {
                    used+=(size_t)n;
                    if(!ready_session_resident)ready_session_stop(41);
                    else if(used==sizeof command) {
                        uint32_t app,request;memcpy(&app,command+4,4);memcpy(&request,command+8,4);app=ntohl(app);request=ntohl(request);
                        if(!memcmp(command,"RDYP",4)) {
                            if(app<1||app>7||request)ready_session_stop(41);
                            else atomic_store(&ready_session_persona_pending,(int)app);
                        } else if(memcmp(command,"RDYA",4)||!app||app==UINT32_MAX||!request||atomic_load(&ready_session_request))ready_session_stop(41);
                        else {atomic_store(&ready_session_request_app,app);atomic_store_explicit(&ready_session_request,request,memory_order_release);}
                        used=0;memset(command,0,sizeof command);
                    }
                } else if(errno!=EINTR&&errno!=EAGAIN)ready_session_stop(41);
            }
        }
        if(!atomic_load(&ready_session_active)&&ready_session_now()-ready_session_started>=45)ready_session_stop(70);
        int reason=atomic_load(&ready_session_reason);
        if(reason) {
            if(!stopping)stopping=ready_session_now();
            if(ready_session_now()-stopping>=2)_exit(reason);
        }
    }
    return NULL;
}
typedef struct {
    void *user,*apps;
    _Bool (*logged_on)(void *);
    uint64_t (*identity)(void *);
    _Bool (*subscribed)(void *,uint32_t);
    uint64_t expected_identity;
    uint32_t app_id;
    void *engine;
    void (*run_frame)(void *);
    void *friends;
    void (*set_persona)(void *,int);
    int (*get_persona)(void *);
    void *internal_user;
    uint32_t (*num_games_running)(void *);
} ReadySteamSessionContext;
static ReadySteamSessionContext ready_session_context;
static void ready_session_observe_running_games(ReadySteamSessionContext *c) {
    ready_session_running_game_count=-1;
    if(c->internal_user&&c->num_games_running){uint32_t count=c->num_games_running(c->internal_user);if(count<=256)ready_session_running_game_count=(int)count;}
}
static void ready_session_apply_persona(ReadySteamSessionContext *c,int desired) {
    if(desired<1||desired>7||(ready_session_persona_attempted&&ready_session_persona==desired))return;
    ready_session_persona=desired;ready_session_persona_attempted=0;ready_session_persona_observed=-1;
    if(!c->friends||!c->set_persona||!c->get_persona||!c->logged_on(c->user)||c->identity(c->user)!=c->expected_identity)return;
    c->set_persona(c->friends,desired);ready_session_persona_attempted=1;
    int observed=c->get_persona(c->friends);if(observed>=0&&observed<=7)ready_session_persona_observed=observed;
}
static int ready_session_begin(int lifeline,int event) {
    const char *persona=getenv("READY_STEAM_NATIVE_PERSONA_STATE");
    if(persona){if(persona[0]<'1'||persona[0]>'7'||persona[1])return -1;ready_session_persona=persona[0]-'0';}
    struct stat a,b;int af=fcntl(lifeline,F_GETFL),bf=fcntl(event,F_GETFL);
    if(lifeline<3||event<3||lifeline==event||af<0||bf<0||fstat(lifeline,&a)||fstat(event,&b))return -1;
    if(!S_ISFIFO(a.st_mode)||a.st_uid!=getuid()||(af&O_ACCMODE)!=O_RDONLY)return -1;
    if(b.st_uid!=getuid()||(!S_ISFIFO(b.st_mode)&&!(S_ISREG(b.st_mode)&&(b.st_mode&0777)==0600&&b.st_nlink==1))||(bf&O_ACCMODE)==O_RDONLY)return -1;
    if(fcntl(lifeline,F_SETFL,af|O_NONBLOCK)||fcntl(event,F_SETFL,bf|O_NONBLOCK))return -1;
    ready_session_lifeline=lifeline;ready_session_event=event;
    atomic_init(&ready_session_reason,0);atomic_init(&ready_session_active,0);atomic_init(&ready_session_record,NULL);
    ready_session_started=ready_session_now();
    ready_session_resident=getenv("READY_STEAM_RESIDENT_PROTOCOL")&&!strcmp(getenv("READY_STEAM_RESIDENT_PROTOCOL"),"1");
    atomic_init(&ready_session_request,0);atomic_init(&ready_session_request_app,0);
    atomic_init(&ready_session_persona_pending,0);
    struct sigaction action={0};action.sa_handler=ready_session_signalled;sigemptyset(&action.sa_mask);
    sigaction(SIGTERM,&action,NULL);sigaction(SIGINT,&action,NULL);signal(SIGPIPE,SIG_IGN);
    pthread_t watcher;if(pthread_create(&watcher,NULL,ready_session_watch,NULL))return -1;pthread_detach(watcher);
    ready_session_emit("starting",0);return 0;
}
static void ready_session_lifetime(void *library,int pipe,ReadySteamAuthenticatedHostRecord *record,_Bool discovery_started) {
    typedef _Bool (*get_fn)(int,callback_message *);typedef void (*release_fn)(int);
    get_fn get=(get_fn)dlsym(library,"Steam_BGetCallback");release_fn release=(release_fn)dlsym(library,"Steam_FreeLastCallback");
    ReadySteamSessionContext *c=&ready_session_context;
    if(!discovery_started||!get||!release||!c->user||!c->apps||!c->logged_on||!c->identity||!c->subscribed||!c->engine||!c->run_frame) {ready_session_stop(67);return;}
    c->run_frame(c->engine);
    atomic_store(&ready_session_record,record);
    /* Recheck after publication, including parent EOF during startup. */
    if(atomic_load(&ready_session_reason)||!c->logged_on(c->user)||c->identity(c->user)!=c->expected_identity||!c->subscribed(c->apps,c->app_id)){ready_session_stop(43);return;}
    ready_session_observe_running_games(c);
    ready_session_game_id=c->app_id;atomic_store(&ready_session_active,1);ready_session_emit("ready",0);
    double heartbeat=0,notification=ready_session_now()+1;
    while(!atomic_load(&ready_session_reason)) {
        // BGetCallback drains notifications; it does not replace the client's
        // frame pump that services interface requests and disconnected peers.
        c->run_frame(c->engine);
        int desired=atomic_exchange(&ready_session_persona_pending,0);
        if(desired)ready_session_apply_persona(c,desired);
        uint32_t request=atomic_load_explicit(&ready_session_request,memory_order_acquire);
        if(request) {
            uint32_t app=atomic_load(&ready_session_request_app);
            _Bool authenticated=c->logged_on(c->user)&&c->identity(c->user)==c->expected_identity;
            _Bool owned=authenticated&&c->subscribed(c->apps,app);
            char response[256];int count=snprintf(response,sizeof response,"{\"schema\":1,\"type\":\"game_authorized\",\"request\":%u,\"gameID\":%u,\"authenticated\":%s,\"identityMatches\":%s,\"ownedSubscription\":%s}\n",request,app,authenticated?"true":"false",authenticated?"true":"false",owned?"true":"false");
            atomic_store_explicit(&ready_session_request,0,memory_order_release);
            if(count<=0||write(ready_session_event,response,(size_t)count)!=count)ready_session_stop(46);
        }
        for(unsigned batch=0;batch<128;batch++) {
            callback_message message={0};if(!get(pipe,&message))break;
            _Bool malformed=message.size<0||message.size>1024*1024||(message.size>0&&!message.payload);
            _Bool disconnected=message.id==103;
            if(!malformed&&disconnected&&message.size>=4){int32_t result;memcpy(&result,message.payload,4);if(result>=0&&result<=1000)ready_session_server_result=result;}
            release(pipe);
            if(malformed||disconnected){ready_session_stop(malformed?45:43);break;}
        }
        double now=ready_session_now();
        if(now>=heartbeat) {
            heartbeat=now+.25;
            if(!c->logged_on(c->user)||c->identity(c->user)!=c->expected_identity||(!ready_session_resident&&!c->subscribed(c->apps,c->app_id)))ready_session_stop(43);
        }
        if(now>=notification&&!atomic_load(&ready_session_reason)){ready_session_observe_running_games(c);ready_session_emit("heartbeat",0);notification=now+1;}
        struct timespec delay={0,25000000};nanosleep(&delay,NULL);
    }
    atomic_store(&record->authenticated,0);ready_session_emit("revoked",atomic_load(&ready_session_reason));
}
#endif
