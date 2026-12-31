/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Window GUI thread only. Never keep win_data_mutex across display APIs. */
static void ready_hosted_save_display(HWND hwnd)
{
    struct macdrv_win_data *data;
    MONITORINFOEXW info = {.cbSize=sizeof(info)};
    DEVMODEW mode = {.dmSize=sizeof(mode)};
    UNICODE_STRING device;
    RECT rect={0};
    BOOL fullscreen;
    if (!ready_wine_hosted_window_session() || hwnd!=NtUserGetForegroundWindow()) return;
    if (!(data=get_win_data(hwnd))) return;
    fullscreen=data->fullscreen;
    data->ready_focus_mode_valid=false;
    release_win_data(data);
    if (!NtUserGetMonitorInfo(NtUserMonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),(MONITORINFO*)&info)) return;
    if (!NtUserGetWindowRect(hwnd,&rect,NtUserGetWinMonitorDpi(hwnd,MDT_DEFAULT))) return;
    /* Hosted windows do not enter Cocoa fullscreen. Recognize an undecorated
     * Win32 window covering its virtual monitor as well as the driver flag. */
    if (!fullscreen) {
        UINT style=NtUserGetWindowLongW(hwnd,GWL_STYLE);
        fullscreen=!(style&(WS_CHILD|WS_CAPTION|WS_THICKFRAME)) &&
            EqualRect(&rect,&info.rcMonitor);
    }
    if (!fullscreen) return;
    RtlInitUnicodeString(&device,info.szDevice);
    if (!NtUserEnumDisplaySettings(&device,ENUM_CURRENT_SETTINGS,&mode,0)) return;
    if (!(data=get_win_data(hwnd))) return;
    data->ready_focus_mode=mode;
    data->ready_focus_rect=rect;
    memcpy(data->ready_focus_device,info.szDevice,sizeof(data->ready_focus_device));
    data->ready_focus_mode_valid=true;
    release_win_data(data);
    if (getenv("RWH_GEOMETRY_DIAGNOSTICS") && !strcmp(getenv("RWH_GEOMETRY_DIAGNOSTICS"),"1"))
        fprintf(stderr,"{\"type\":\"wine-focus-mode\",\"stage\":\"saved\",\"window\":%llu,\"width\":%u,\"height\":%u,\"rect\":[%d,%d,%d,%d]}\n",(unsigned long long)(ULONG_PTR)hwnd,mode.dmPelsWidth,mode.dmPelsHeight,rect.left,rect.top,rect.right,rect.bottom);
}
static void ready_hosted_restore_display(HWND hwnd)
{
    struct macdrv_win_data *data;
    MONITORINFOEXW info={.cbSize=sizeof(info)};
    DEVMODEW mode,current={.dmSize=sizeof(current)};
    WCHAR name[CCHDEVICENAME];
    UNICODE_STRING device;
    RECT rect,current_rect;
    BOOL valid;
    LONG result=DISP_CHANGE_SUCCESSFUL;
    /* Activation callbacks may themselves reset the display/normal placement.
     * Reconcile after those callbacks, when this HWND is actually foreground. */
    if (NtUserGetForegroundWindow()!=hwnd) return;
    if (!(data=get_win_data(hwnd))) return;
    valid=data->ready_focus_mode_valid;mode=data->ready_focus_mode;
    rect=data->ready_focus_rect;
    memcpy(name,data->ready_focus_device,sizeof(name));
    data->ready_focus_mode_valid=false;
    release_win_data(data);
    if (!valid || !NtUserGetMonitorInfo(NtUserMonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),(MONITORINFO*)&info) || memcmp(name,info.szDevice,sizeof(name))) return;
    RtlInitUnicodeString(&device,name);
    if (!NtUserEnumDisplaySettings(&device,ENUM_CURRENT_SETTINGS,&current,0)) return;
    if (current.dmPelsWidth!=mode.dmPelsWidth || current.dmPelsHeight!=mode.dmPelsHeight || current.dmDisplayFrequency!=mode.dmDisplayFrequency || current.dmBitsPerPel!=mode.dmBitsPerPel)
        result=NtUserChangeDisplaySettings(&device,&mode,hwnd,CDS_FULLSCREEN,NULL);
    if (result==DISP_CHANGE_SUCCESSFUL && NtUserGetForegroundWindow()==hwnd &&
        NtUserGetWindowRect(hwnd,&current_rect,NtUserGetWinMonitorDpi(hwnd,MDT_DEFAULT)) && !EqualRect(&rect,&current_rect))
        NtUserSetWindowPos(hwnd,0,rect.left,rect.top,rect.right-rect.left,rect.bottom-rect.top,SWP_NOACTIVATE|SWP_NOZORDER|SWP_NOOWNERZORDER);
    if (getenv("RWH_GEOMETRY_DIAGNOSTICS") && !strcmp(getenv("RWH_GEOMETRY_DIAGNOSTICS"),"1")) {
        RECT observed={0};DEVMODEW actual={.dmSize=sizeof(actual)};
        NtUserGetWindowRect(hwnd,&observed,NtUserGetWinMonitorDpi(hwnd,MDT_DEFAULT));
        NtUserEnumDisplaySettings(&device,ENUM_CURRENT_SETTINGS,&actual,0);
        fprintf(stderr,"{\"type\":\"wine-focus-mode\",\"stage\":\"restored\",\"window\":%llu,\"width\":%u,\"height\":%u,\"status\":%d,\"actualMode\":[%u,%u],\"requestedRect\":[%d,%d,%d,%d],\"actualRect\":[%d,%d,%d,%d]}\n",(unsigned long long)(ULONG_PTR)hwnd,mode.dmPelsWidth,mode.dmPelsHeight,result,actual.dmPelsWidth,actual.dmPelsHeight,rect.left,rect.top,rect.right,rect.bottom,observed.left,observed.top,observed.right,observed.bottom);
    }
}
