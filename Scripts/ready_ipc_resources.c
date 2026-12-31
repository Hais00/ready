// SPDX-License-Identifier: GPL-3.0-only
#include "ready_ipc_resources.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* Mirrors the observed name/PID reference accounting and dead-lock recovery,
 * with stricter admission/ownership and durable callback retries. Registration
 * precedes the client's sem_open: this protocol cannot prove successful opens
 * or eliminate all create/release/process-exit races by itself. */
typedef struct {
  uint32_t pid, count;
  uint64_t version;
  int next;
} Ref;
typedef struct {
  int used, head, pending_post;
  ReadyIPCResourceKind kind;
  uint32_t claimant;
  uint64_t claimant_version;
  char name[READY_IPC_RESOURCE_MAX_NAME_BYTES+1];
} Resource;
struct ReadyIPCResources {
  ReadyIPCResourcesCallbacks callbacks;
  Resource resources[READY_IPC_RESOURCE_MAX_NAMES];
  Ref refs[READY_IPC_RESOURCE_MAX_IDENTITIES];
  int free_ref;
};
static int same(uint32_t a,uint64_t av,uint32_t b,uint64_t bv){return a==b&&av==bv;}
static int valid_name(const char *s){
  if(!s||s[0]!='/')return 0;
  for(size_t i=0;i<=READY_IPC_RESOURCE_MAX_NAME_BYTES;i++){
    unsigned char c=(unsigned char)s[i];
    if(!c)return i>1;
    if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='/'||c=='_'||c=='.'||c=='-'))return 0;
  }
  return 0;
}
static int dead(ReadyIPCResources *t,uint32_t pid,uint64_t version){return t->callbacks.alive(t->callbacks.context,pid,version)==0;}
static void remove_ref(ReadyIPCResources*t,int *link){
  int n=*link;*link=t->refs[n].next;t->refs[n].pid=0;t->refs[n].count=0;
  t->refs[n].next=t->free_ref;t->free_ref=n;
}
static int find_ref(const ReadyIPCResources*t,const Resource*r,uint32_t p,uint64_t v){
  for(int n=r->head;n>=0;n=t->refs[n].next)if(same(t->refs[n].pid,t->refs[n].version,p,v))return n;
  return -1;
}
static Resource *find_resource(ReadyIPCResources*t,ReadyIPCResourceKind kind,const char*name){
  for(size_t i=0;i<READY_IPC_RESOURCE_MAX_NAMES;i++)if(t->resources[i].used&&t->resources[i].kind==kind&&!strcmp(t->resources[i].name,name))return &t->resources[i];
  return NULL;
}
static int cleanup(ReadyIPCResources*t,Resource*r,uint32_t expired,uint64_t version,int check_dead){
  int *link=&r->head;
  while(*link>=0){Ref*f=&t->refs[*link];
    if((expired&&same(f->pid,f->version,expired,version))||(check_dead&&dead(t,f->pid,f->version)))remove_ref(t,link);
    else link=&f->next;
  }
  if(r->claimant&&((expired&&same(r->claimant,r->claimant_version,expired,version))||(check_dead&&dead(t,r->claimant,r->claimant_version))))r->pending_post=1;
  if(r->pending_post){
    int e=t->callbacks.post_semaphore(t->callbacks.context,r->name);
    if(e&&e!=ENOENT)return e;
    r->pending_post=0;r->claimant=0;r->claimant_version=0;
  }
  if(r->head<0){
    int e=t->callbacks.unlink_resource(t->callbacks.context,r->kind,r->name);
    if(e&&e!=ENOENT)return e;
    memset(r,0,sizeof *r);r->head=-1;
  }
  return 0;
}
ReadyIPCResources *ready_ipc_resources_create(const ReadyIPCResourcesCallbacks*c){
  if(!c||!c->alive||!c->unlink_resource||!c->post_semaphore){errno=EINVAL;return NULL;}
  ReadyIPCResources*t=calloc(1,sizeof *t);if(!t)return NULL;t->callbacks=*c;
  for(size_t i=0;i<READY_IPC_RESOURCE_MAX_NAMES;i++)t->resources[i].head=-1;
  for(size_t i=0;i<READY_IPC_RESOURCE_MAX_IDENTITIES;i++)t->refs[i].next=i+1<READY_IPC_RESOURCE_MAX_IDENTITIES?(int)i+1:-1;
  t->free_ref=0;return t;
}
void ready_ipc_resources_destroy(ReadyIPCResources*t){free(t);}
int ready_ipc_resources_sweep(ReadyIPCResources*t){
  if(!t)return EINVAL;int result=0;
  for(size_t i=0;i<READY_IPC_RESOURCE_MAX_NAMES;i++)if(t->resources[i].used){int e=cleanup(t,&t->resources[i],0,0,1);if(e&&!result)result=e;}
  return result;
}
int ready_ipc_resources_expire(ReadyIPCResources*t,uint32_t p,uint64_t v){
  if(!t||!p||!v)return EINVAL;int result=0;
  for(size_t i=0;i<READY_IPC_RESOURCE_MAX_NAMES;i++)if(t->resources[i].used){int e=cleanup(t,&t->resources[i],p,v,0);if(e&&!result)result=e;}
  return result;
}
int ready_ipc_resources_receive(ReadyIPCResources*t,uint32_t op,uint32_t p,uint64_t v,const char*name){
  if(!t)return EINVAL;if(op==5)return ready_ipc_resources_sweep(t);
  if(!(op==1||op==2||op==3||op==4||op==10||op==11)||!p||!v||!valid_name(name))return EINVAL;
  ReadyIPCResourceKind k=(op==2||op==4)?READY_IPC_RESOURCE_SHARED_MEMORY:READY_IPC_RESOURCE_SEMAPHORE;
  Resource*r=find_resource(t,k,name);
  if(op==1||op==2){
    /* Clean existing references as genuine ipcserver does. Keep retry metadata
     * on callback failure, but still account for the newly admitted opener:
     * this one-way protocol cannot prevent that process's subsequent sem_open. */
    if(r){(void)cleanup(t,r,0,0,1);if(!r->used)r=NULL;}
    if(r){int n=find_ref(t,r,p,v);if(n>=0){if(t->refs[n].count>=READY_IPC_RESOURCE_MAX_REFCOUNT)return EOVERFLOW;t->refs[n].count++;return 0;}}
    if(t->free_ref<0)return ENOSPC;
    if(!r){
      for(size_t i=0;i<READY_IPC_RESOURCE_MAX_NAMES;i++)if(!t->resources[i].used){r=&t->resources[i];break;}
      if(!r)return ENOSPC;
      memset(r,0,sizeof *r);r->used=1;r->head=-1;r->kind=k;memcpy(r->name,name,strlen(name)+1);
    }
    int n=t->free_ref;t->free_ref=t->refs[n].next;t->refs[n]=(Ref){.pid=p,.version=v,.count=1,.next=r->head};r->head=n;return 0;
  }
  if(!r)return ENOENT;
  int n=find_ref(t,r,p,v);if(n<0)return ENOENT;
  if(op==10){
    if(r->pending_post)return EBUSY;
    if(r->claimant&&!same(r->claimant,r->claimant_version,p,v))return EBUSY;
    r->claimant=p;r->claimant_version=v;return 0;
  }
  if(op==11){
    if(r->pending_post)return EBUSY;
    if(r->claimant&&!same(r->claimant,r->claimant_version,p,v))return EPERM;
    r->claimant=0;r->claimant_version=0;return 0;
  }
  if(--t->refs[n].count==0){int *link=&r->head;while(*link!=n)link=&t->refs[*link].next;remove_ref(t,link);}
  return cleanup(t,r,0,0,1);
}
void ready_ipc_resources_stats(const ReadyIPCResources*t,ReadyIPCResourcesStats*s){
  if(!s)return;memset(s,0,sizeof *s);if(!t)return;
  for(size_t i=0;i<READY_IPC_RESOURCE_MAX_NAMES;i++){const Resource*r=&t->resources[i];if(!r->used)continue;
    s->resources++;if(r->kind==READY_IPC_RESOURCE_SEMAPHORE)s->semaphore_resources++;else s->shared_memory_resources++;
    if(r->claimant)s->claimed_locks++;if(r->pending_post)s->pending_posts++;if(r->head<0)s->pending_unlinks++;
    for(int n=r->head;n>=0;n=t->refs[n].next){s->identities++;s->references+=t->refs[n].count;}
  }
}
