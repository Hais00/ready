/* SPDX-License-Identifier: GPL-3.0-only */
/* Game-only Windows job. A private inherited input pipe requests termination;
 * no filesystem polling, DLL injection, or resident-service handle is needed.
 * The completion marker is published only after every Windows child is gone. */
#include <stdint.h>
#include <stddef.h>
typedef void *HANDLE;typedef uint16_t WCHAR;typedef uint32_t DWORD;typedef int32_t BOOL;
#define API __declspec(dllimport)
#define NORETURN __declspec(noreturn)
typedef struct{int64_t process_time,job_time;DWORD flags;size_t min_working,max_working;DWORD processes;uintptr_t affinity;DWORD priority,scheduling;} BasicLimits;
typedef struct{uint64_t counters[6];} IOCounters;
typedef struct{BasicLimits basic;IOCounters io;size_t process_memory,job_memory,peak_process,peak_job;} ExtendedLimits;
typedef struct{int64_t times[4];DWORD faults,total,active,terminated;} Accounting;
typedef struct{DWORD size;WCHAR *reserved,*desktop,*title;DWORD x,y,cx,cy,cols,rows,fill,flags;uint16_t show,extra;void *data;HANDLE in,out,err;} Startup;
typedef struct{HANDLE process,thread;DWORD pid,tid;} ProcessInfo;
typedef struct{HANDLE job,input;} Control;
typedef struct {
    DWORD size, usage, tid, owner;
    int32_t base_priority, delta_priority;
    DWORD flags;
} ThreadEntry;
typedef int32_t (*ThreadDescription)(HANDLE, WCHAR **);
_Static_assert(sizeof(ExtendedLimits)==144,"Windows x64 job ABI");
_Static_assert(sizeof(Startup)==104,"Windows x64 startup ABI");
_Static_assert(sizeof(ThreadEntry)==28,"Windows thread snapshot ABI");
API WCHAR *GetCommandLineW(void);API DWORD GetEnvironmentVariableW(const WCHAR*,WCHAR*,DWORD);
API HANDLE GetProcessHeap(void);API void *HeapAlloc(HANDLE,DWORD,size_t);
API HANDLE CreateJobObjectW(void*,const WCHAR*);API BOOL SetInformationJobObject(HANDLE,int,void*,DWORD);
API BOOL QueryInformationJobObject(HANDLE,int,void*,DWORD,DWORD*);API BOOL AssignProcessToJobObject(HANDLE,HANDLE);
API BOOL TerminateJobObject(HANDLE,DWORD);API BOOL CreateProcessW(const WCHAR*,WCHAR*,void*,void*,BOOL,DWORD,void*,const WCHAR*,Startup*,ProcessInfo*);
API DWORD ResumeThread(HANDLE);API DWORD WaitForSingleObject(HANDLE,DWORD);API BOOL GetExitCodeProcess(HANDLE,DWORD*);
API BOOL TerminateProcess(HANDLE,DWORD);API BOOL CloseHandle(HANDLE);API void Sleep(DWORD);
API HANDLE GetStdHandle(DWORD);API BOOL SetStdHandle(DWORD,HANDLE);API DWORD GetFileType(HANDLE);
API BOOL SetHandleInformation(HANDLE,DWORD,DWORD);API BOOL ReadFile(HANDLE,void*,DWORD,DWORD*,void*);
API DWORD GetLastError(void);
API BOOL SetEnvironmentVariableW(const WCHAR*,const WCHAR*);API HANDLE GetModuleHandleW(const WCHAR*);API void*GetProcAddress(HANDLE,const char*);
API HANDLE CreateThread(void*,size_t,DWORD(*)(void*),void*,DWORD,DWORD*);
API HANDLE CreateFileW(const WCHAR*,DWORD,DWORD,void*,DWORD,DWORD,HANDLE);
API BOOL WriteFile(HANDLE,const void*,DWORD,DWORD*,void*);API BOOL FlushFileBuffers(HANDLE);
API HANDLE CreateToolhelp32Snapshot(DWORD,DWORD);
API BOOL Thread32First(HANDLE,ThreadEntry *);API BOOL Thread32Next(HANDLE,ThreadEntry *);
API HANDLE OpenThread(DWORD,BOOL,DWORD);API DWORD GetProcessIdOfThread(HANDLE);
API BOOL SetThreadPriority(HANDLE,int);API int GetThreadPriority(HANDLE);
API HANDLE LocalFree(HANDLE);API uint64_t GetTickCount64(void);
API NORETURN void ExitProcess(DWORD);
void *memset(void*p,int c,size_t n){unsigned char*b=p;while(n--)*b++=(unsigned char)c;return p;}
void *memcpy(void*p,const void*s,size_t n){unsigned char*a=p;const unsigned char*b=s;while(n--)*a++=*b++;return p;}
static int complete(void){
 static WCHAR path[32768];DWORD n=GetEnvironmentVariableW(L"READY_WINE_JOB_DONE_FILE",path,32768);
 if(!n)return 1;if(n>=32768)return 0;
 HANDLE file=CreateFileW(path,0x40000000,1,NULL,1,0x80,NULL);if(file==(HANDLE)(intptr_t)-1)return 0;
 DWORD written=0;int ok=WriteFile(file,"1",1,&written,NULL)&&written==1&&FlushFileBuffers(file);CloseHandle(file);return ok;
}
static char *number(char *p,DWORD value){char reverse[10];unsigned count=0;do{reverse[count++]=(char)('0'+value%10);value/=10;}while(value);while(count)*p++=reverse[--count];return p;}
static BOOL same_description(const WCHAR *a, const WCHAR *b)
{
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static void report_priority(DWORD tid, DWORD priority, DWORD error)
{
    char out[160];
    const char prefix[] = "{\"type\":\"ready-windows-thread-priority\",\"tid\":";
    const char request[] = ",\"priority\":";
    const char failure[] = ",\"error\":";
    memcpy(out, prefix, sizeof(prefix)-1);
    char *p = number(out+sizeof(prefix)-1, tid);
    memcpy(p, request, sizeof(request)-1);
    p = number(p+sizeof(request)-1, priority);
    memcpy(p, failure, sizeof(failure)-1);
    p = number(p+sizeof(failure)-1, error);
    *p++ = '}';
    *p++ = '\n';
    DWORD written;
    (void)WriteFile(GetStdHandle((DWORD)-11), out, (DWORD)(p-out), &written, NULL);
}

/* The existing job owns process throughout this wait. Limit any change to a
 * uniquely named thread in its original child, even if the prefix is shared. */
static void prioritize_child(ProcessInfo process, const WCHAR *name, int priority)
{
    enum { SNAP_THREADS=4, QUERY_LIMITED=0x0800, SET_INFORMATION=0x20,
           WAIT_TIMEOUT=258, NOT_FOUND=1168, INVALID_DATA=13, AMBIGUOUS=234 };
    ThreadDescription description = (ThreadDescription)GetProcAddress(
        GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
    if (!description) { report_priority(0, priority, 127); return; }
    const uint64_t deadline = GetTickCount64() + 60000;
    do {
        HANDLE snapshot = CreateToolhelp32Snapshot(SNAP_THREADS, 0);
        if (snapshot == (HANDLE)(intptr_t)-1) continue;
        HANDLE selected = NULL;
        DWORD tid = 0;
        ThreadEntry entry = {.size=sizeof entry};
        for (BOOL next=Thread32First(snapshot,&entry); next; next=Thread32Next(snapshot,&entry)) {
            if (entry.owner != process.pid) continue;
            HANDLE thread = OpenThread(QUERY_LIMITED|SET_INFORMATION, 0, entry.tid);
            if (!thread) continue;
            WCHAR *current = NULL;
            BOOL matches = GetProcessIdOfThread(thread)==process.pid &&
                description(thread,&current)>=0 && current && same_description(current,name);
            if (current) LocalFree(current);
            if (!matches) { CloseHandle(thread); continue; }
            if (selected) {
                CloseHandle(thread);
                CloseHandle(selected);
                CloseHandle(snapshot);
                report_priority(0, priority, AMBIGUOUS);
                return;
            }
            selected = thread;
            tid = entry.tid;
        }
        CloseHandle(snapshot);
        if (selected) {
            DWORD error = 0;
            if (!SetThreadPriority(selected, priority)) error = GetLastError();
            else if (GetThreadPriority(selected) != priority) error = INVALID_DATA;
            CloseHandle(selected);
            report_priority(tid, priority, error);
            return;
        }
    } while (GetTickCount64()<deadline && WaitForSingleObject(process.process,250)==WAIT_TIMEOUT);
    report_priority(0, priority, NOT_FOUND);
}

static DWORD cancel_job(void*pointer){Control*c=pointer;unsigned char byte;DWORD read=0;
 BOOL ok=ReadFile(c->input,&byte,1,&read,NULL);DWORD error=ok?0:GetLastError();
 char out[180],*p=out;const char*a="{\"type\":\"ready-windows-job-stop\",\"readBytes\":";while(*a)*p++=*a++;p=number(p,read);
 a=",\"readError\":";while(*a)*p++=*a++;p=number(p,error);*p++='}';*p++='\n';DWORD written=0;(void)WriteFile(GetStdHandle((DWORD)-11),out,(DWORD)(p-out),&written,NULL);
 TerminateJobObject(c->job,143);return 0;
}
static NORETURN void finish(HANDLE job,DWORD code){
 if(job){
  for(;;){Accounting info={0};if(!QueryInformationJobObject(job,1,&info,sizeof info,NULL))ExitProcess(71);
   if(!info.active)break;Sleep(20);}
 }
 if(!complete())ExitProcess(71);
 /* ExitProcess closes the job after stopping our control thread; no handle can
  * be recycled beneath a concurrently unblocking ReadFile callback. */
 ExitProcess(code);
}
static WCHAR *child_command(void){
 const WCHAR*p=GetCommandLineW();BOOL quoted=0;size_t slashes=0;
 while(*p){
  if(*p=='"'&&!(slashes&1))quoted=!quoted;
  if(!quoted&&(*p==' '||*p=='\t'))break;
  slashes=*p=='\\'?slashes+1:0;p++;
 }
 while(*p==' '||*p=='\t')p++;
 size_t n=0;while(p[n])n++;if(!n||n>=32767)return NULL;
 WCHAR*out=HeapAlloc(GetProcessHeap(),0,(n+1)*sizeof(WCHAR));if(!out)return NULL;
 memcpy(out,p,(n+1)*sizeof(WCHAR));return out;
}
static HANDLE session_job(void){
 static WCHAR mode[4],nonce[65],name[128],ntname[1024];
 DWORD n=GetEnvironmentVariableW(L"READY_WINE_HOSTED_WINDOWS",mode,4);
 if(!n)return CreateJobObjectW(NULL,NULL);
 if(n!=1||mode[0]!='1'||GetEnvironmentVariableW(L"READY_HOSTED_GAME_NONCE",nonce,65)!=64)return NULL;
 const WCHAR*prefix=L"Local\\Ready.Hosted.";unsigned at=0;while(*prefix)name[at++]=*prefix++;
 for(unsigned i=0;i<64;i++){WCHAR c=nonce[i];if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return NULL;name[at++]=c;}name[at]=0;
 HANDLE job=CreateJobObjectW(NULL,name);if(!job)return NULL;
 if(GetLastError()==183){CloseHandle(job);return NULL;}
 typedef struct{uint16_t length,maximum;WCHAR*buffer;} Unicode;
 typedef int32_t(*QueryObject)(HANDLE,int,void*,DWORD,DWORD*);
 QueryObject query=(QueryObject)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"NtQueryObject");
 static uint64_t storage[512];DWORD size=0;
 if(!query||query(job,1,storage,sizeof storage,&size)!=0){CloseHandle(job);return NULL;}
 Unicode*u=(void*)storage;unsigned chars=u->length/2;
 if(!u->buffer||u->length%2||!chars||chars>=1024){CloseHandle(job);return NULL;}
 for(unsigned i=0;i<chars;i++){if(!u->buffer[i]||u->buffer[i]>127){CloseHandle(job);return NULL;}ntname[i]=u->buffer[i];}ntname[chars]=0;
 if(!SetEnvironmentVariableW(L"READY_WINE_JOB_NT_NAME",ntname)){CloseHandle(job);return NULL;}
 return job;
}
NORETURN void mainCRTStartup(void){
 static WCHAR target[32768],enabled[4];DWORD n=GetEnvironmentVariableW(L"READY_WINE_JOB_TARGET",target,32768);
 WCHAR*command=child_command();if(!n||n>=32768||!command)finish(NULL,64);
 DWORD control_enabled=GetEnvironmentVariableW(L"READY_WINE_JOB_CONTROL_PIPE",enabled,4);
 Control control={0};if(control_enabled){
  if(control_enabled!=1||enabled[0]!='1')finish(NULL,64);
  control.input=GetStdHandle((DWORD)-10);if(!control.input||GetFileType(control.input)!=3)finish(NULL,71);
  if(!SetHandleInformation(control.input,1,0))finish(NULL,71);
 }
 HANDLE job=session_job();if(!job)finish(NULL,71);
 ExtendedLimits limits={0};limits.basic.flags=0x2000;
 if(!SetInformationJobObject(job,9,&limits,sizeof limits))finish(job,71);
 Startup startup={0};startup.size=sizeof startup;startup.flags=0x100;
 startup.in=NULL;startup.out=GetStdHandle((DWORD)-11);startup.err=GetStdHandle((DWORD)-12);
 if(startup.out)SetHandleInformation(startup.out,1,1);if(startup.err)SetHandleInformation(startup.err,1,1);
 static WCHAR priority_name[128], priority_level[4];
 DWORD priority_length=GetEnvironmentVariableW(L"OPENPCI_WINE_JOB_PRIORITY_THREAD",priority_name,128);
 DWORD level_length=GetEnvironmentVariableW(L"OPENPCI_WINE_JOB_PRIORITY_LEVEL",priority_level,4);
 int priority=0;
 if(level_length==1 && priority_level[0]=='2')priority=2;
 if(level_length==2 && priority_level[0]=='1' && priority_level[1]=='5')priority=15;
 if(priority_length || level_length){
  SetEnvironmentVariableW(L"OPENPCI_WINE_JOB_PRIORITY_THREAD",NULL);
  SetEnvironmentVariableW(L"OPENPCI_WINE_JOB_PRIORITY_LEVEL",NULL);
 }
 SetStdHandle((DWORD)-10,NULL);ProcessInfo process={0};
 if(!CreateProcessW(target,command,NULL,NULL,1,0x404,NULL,NULL,&startup,&process))finish(job,71);
 if(!AssignProcessToJobObject(job,process.process)){
  TerminateProcess(process.process,71);WaitForSingleObject(process.process,0xffffffff);CloseHandle(process.thread);CloseHandle(process.process);finish(job,71);
 }
 if(ResumeThread(process.thread)==0xffffffff){TerminateJobObject(job,71);finish(job,71);}CloseHandle(process.thread);
 if(control_enabled){control.job=job;HANDLE thread=CreateThread(NULL,0,cancel_job,&control,0,NULL);if(!thread){TerminateJobObject(job,71);finish(job,71);}CloseHandle(thread);}
 if(priority && priority_length && priority_length<128)prioritize_child(process,priority_name,priority);
 if(WaitForSingleObject(process.process,0xffffffff)!=0){TerminateJobObject(job,71);finish(job,71);}
 DWORD code=71;GetExitCodeProcess(process.process,&code);CloseHandle(process.process);finish(job,code);
}
