/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Included on Wine's Windows GUI thread, never Cocoa's dispatcher thread.
 * An ephemeral query handle is closed before returning, preserving the job's
 * kill-on-last-handle lifetime. No Wine server/global desktop is adopted. */
static WCHAR ready_window_job_name[1024];
void ready_wine_hosted_set_job_name(const unsigned short*name)
{
 unsigned i=0;if(name)for(;i<1023&&name[i];i++)ready_window_job_name[i]=name[i];ready_window_job_name[i]=0;
}
static BOOL ready_window_job_member(void)
{
    static BOOL verified;
    if (verified) return TRUE;
    WCHAR*name=ready_window_job_name;unsigned i=0;
    if(name[0]!='\\')return FALSE;
    for(;name[i]&&i<1023;i++)if(name[i]>127)return FALSE;
    if(name[i]||!i)return FALSE;
    UNICODE_STRING text;OBJECT_ATTRIBUTES attrs;HANDLE job=NULL;
    text.Length=i*sizeof(WCHAR);text.MaximumLength=(i+1)*sizeof(WCHAR);text.Buffer=name;
    InitializeObjectAttributes(&attrs,&text,OBJ_CASE_INSENSITIVE,NULL,NULL);
    if(NtOpenJobObject(&job,0x0004,&attrs))return FALSE;
    NTSTATUS status=NtIsProcessInJob((HANDLE)(LONG_PTR)-1,job);NtClose(job);
    verified=status==(NTSTATUS)0x00000124;
    return verified;
}
