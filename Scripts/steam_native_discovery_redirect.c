/* SPDX-License-Identifier: GPL-3.0-only */
/* Worker-local discovery routing ONLY; no SDK/game patches, return spoofing,
 * authentication or global Steam service lookup. Other lookups are unchanged. */
#include <servers/bootstrap.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/nlist.h>
static _Atomic unsigned long long loaded,fixed,redirected,forwarded,missing,invalid,succeeded,failed;static _Atomic int last_status;
__attribute__((constructor)) static void loaded_image(void){atomic_store(&loaded,1);}
static int valid_name(const char *s){const char *p="app.ready.steam.ipctool.";size_t n=strlen(p);if(!s||strncmp(s,p,n)||strlen(s)!=n+32)return 0;for(s+=n;*s;s++)if(!(*s>='0'&&*s<='9')&&!(*s>='a'&&*s<='f'))return 0;return 1;}
/* dyld leaves references to the replacee inside this interposer bound to the
 * original, as with the project's tested POSIX namespace adapters. */
static kern_return_t redirected_lookup(mach_port_t bootstrap,const char *name,mach_port_t *service){if(name&&!strcmp(name,"com.valvesoftware.steam.ipctool")){atomic_fetch_add(&fixed,1);const char *private_name=getenv("READY_STEAM_DISCOVERY_SERVICE");if(!private_name||!*private_name)atomic_fetch_add(&missing,1);if(!valid_name(private_name)){atomic_fetch_add(&invalid,1);atomic_store(&last_status,BOOTSTRAP_UNKNOWN_SERVICE);if(service)*service=MACH_PORT_NULL;return BOOTSTRAP_UNKNOWN_SERVICE;}atomic_fetch_add(&redirected,1);kern_return_t status=bootstrap_look_up(bootstrap,private_name,service);atomic_store(&last_status,status);if(status==KERN_SUCCESS)atomic_fetch_add(&succeeded,1);else atomic_fetch_add(&failed,1);return status;}atomic_fetch_add(&forwarded,1);return bootstrap_look_up(bootstrap,name,service);}
#ifndef READY_DISCOVERY_DISABLE_STATIC_INTERPOSE_TEST_ONLY
__attribute__((used)) static const struct {const void *replacement,*replacee;} interpose __attribute__((section("__DATA,__interpose")))={(const void*)redirected_lookup,(const void*)bootstrap_look_up};
#endif

size_t ready_steam_discovery_redirect_stats_json(char *out,size_t capacity){if(!out||!capacity)return 0;int n=snprintf(out,capacity,"{\"redirectLoaded\":%s,\"fixedLookups\":%llu,\"privateRedirects\":%llu,\"otherLookupsForwarded\":%llu,\"missingConfiguration\":%llu,\"invalidConfiguration\":%llu,\"privateLookupSucceeded\":%llu,\"privateLookupFailed\":%llu,\"lastLookupStatus\":%d}",atomic_load(&loaded)?"true":"false",(unsigned long long)atomic_load(&fixed),(unsigned long long)atomic_load(&redirected),(unsigned long long)atomic_load(&forwarded),(unsigned long long)atomic_load(&missing),(unsigned long long)atomic_load(&invalid),(unsigned long long)atomic_load(&succeeded),(unsigned long long)atomic_load(&failed),atomic_load(&last_status));return n>0&&(size_t)n<capacity?(size_t)n:0;}

#if defined(__x86_64__)
/* Legacy Intel SDKs loaded with dlopen can retain a non-interposed lazy lookup
 * slot under Rosetta. Bind only that OS import in the exact selected SDK.
 * No instructions, Steam API returns, account checks or disk bytes are changed.
 * Modern read-only/chained fixups are left to dyld's ordinary interposition.
 */
static void sdk_added(const struct mach_header *header,intptr_t slide){
    const char *expected=getenv("READY_STEAM_NATIVE_SDK");Dl_info image;
    if(!expected||expected[0]!='/'||!dladdr(header,&image)||!image.dli_fname||strcmp(expected,image.dli_fname)||header->magic!=MH_MAGIC_64)return;
    const struct mach_header_64 *mh=(const struct mach_header_64*)header;
    if(mh->ncmds>4096||mh->sizeofcmds>16*1024*1024)return;
    const unsigned char *begin=(const unsigned char*)(mh+1),*end=begin+mh->sizeofcmds,*at=begin;
    const struct symtab_command *symbols=NULL;const struct dysymtab_command *dynamic=NULL;const struct segment_command_64 *linkedit=NULL;
    for(uint32_t i=0;i<mh->ncmds;i++){
        if((size_t)(end-at)<sizeof(struct load_command))return;
        const struct load_command *cmd=(const struct load_command*)at;
        if(cmd->cmdsize<sizeof(*cmd)||cmd->cmdsize>(size_t)(end-at))return;
        if(cmd->cmd==LC_SYMTAB&&cmd->cmdsize>=sizeof(struct symtab_command))symbols=(const void*)cmd;
        if(cmd->cmd==LC_DYSYMTAB&&cmd->cmdsize>=sizeof(struct dysymtab_command))dynamic=(const void*)cmd;
        if(cmd->cmd==LC_SEGMENT_64&&cmd->cmdsize>=sizeof(struct segment_command_64)){
            const struct segment_command_64 *seg=(const void*)cmd;if(!strncmp(seg->segname,SEG_LINKEDIT,16))linkedit=seg;
        }
        at+=cmd->cmdsize;
    }
    if(!symbols||!dynamic||!linkedit)return;
    uint64_t limit=linkedit->fileoff+linkedit->filesize;
    if(limit<linkedit->fileoff||symbols->symoff<linkedit->fileoff||symbols->stroff<linkedit->fileoff||dynamic->indirectsymoff<linkedit->fileoff||
       (uint64_t)symbols->symoff+(uint64_t)symbols->nsyms*sizeof(struct nlist_64)>limit||
       (uint64_t)symbols->stroff+symbols->strsize>limit||(uint64_t)dynamic->indirectsymoff+(uint64_t)dynamic->nindirectsyms*4>limit)return;
    uintptr_t base=(uintptr_t)slide+linkedit->vmaddr-linkedit->fileoff;
    const struct nlist_64 *names=(const void*)(base+symbols->symoff);const char *strings=(const void*)(base+symbols->stroff);
    const uint32_t *indices=(const void*)(base+dynamic->indirectsymoff);at=begin;
    for(uint32_t i=0;i<mh->ncmds;i++){
        const struct load_command *cmd=(const void*)at;
        if(cmd->cmd==LC_SEGMENT_64&&cmd->cmdsize>=sizeof(struct segment_command_64)){
            const struct segment_command_64 *seg=(const void*)cmd;
            if(!strncmp(seg->segname,SEG_DATA,16)&&(seg->initprot&VM_PROT_WRITE)&&seg->nsects<=(cmd->cmdsize-sizeof(*seg))/sizeof(struct section_64)){
                const struct section_64 *sections=(const void*)(seg+1);
                for(uint32_t j=0;j<seg->nsects;j++){
                    const struct section_64 *section=sections+j;uint32_t type=section->flags&SECTION_TYPE;
                    if(type!=S_LAZY_SYMBOL_POINTERS&&type!=S_NON_LAZY_SYMBOL_POINTERS)continue;
                    if(section->addr<seg->vmaddr||section->size>seg->vmsize||section->addr-seg->vmaddr>seg->vmsize-section->size||section->size%sizeof(void*))continue;
                    size_t count=section->size/sizeof(void*);if(section->reserved1>dynamic->nindirectsyms||count>dynamic->nindirectsyms-section->reserved1)continue;
                    void **slots=(void**)((uintptr_t)slide+section->addr);
                    for(size_t k=0;k<count;k++){
                        uint32_t index=indices[section->reserved1+k];if(index>=symbols->nsyms)continue;
                        uint32_t offset=names[index].n_un.n_strx;static const char name[]="_bootstrap_look_up";
                        if(offset<symbols->strsize&&sizeof(name)<=symbols->strsize-offset&&!memcmp(strings+offset,name,sizeof(name)))
                            __atomic_store_n(slots+k,(void*)&redirected_lookup,__ATOMIC_RELEASE);
                    }
                }
            }
        }
        at+=cmd->cmdsize;
    }
}
__attribute__((constructor)) static void follow_selected_sdk(void){_dyld_register_func_for_add_image(sdk_added);}
#endif
