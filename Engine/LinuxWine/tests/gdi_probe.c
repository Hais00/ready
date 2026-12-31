// SPDX-License-Identifier: GPL-3.0-only
#include <windows.h>
static LRESULT CALLBACK draw(HWND window, UINT message, WPARAM w, LPARAM l)
{
    if (message==WM_PAINT) {
        PAINTSTRUCT paint;
        HDC dc=BeginPaint(window,&paint);
        RECT bounds;
        GetClientRect(window,&bounds);
        HBRUSH brush=CreateSolidBrush(RGB(51,102,153));
        FillRect(dc,&bounds,brush);
        DeleteObject(brush);
        EndPaint(window,&paint);
        return 0;
    }
    if (message==WM_TIMER) { DestroyWindow(window); return 0; }
    if (message==WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(window,message,w,l);
}
int WINAPI WinMain(HINSTANCE instance,HINSTANCE previous,LPSTR cmd,int show)
{
    WNDCLASSW cls={.lpfnWndProc=draw,.hInstance=instance,.lpszClassName=L"ReadyLinuxViewProbe"};
    if(!RegisterClassW(&cls))return 31;
    HWND window=CreateWindowW(cls.lpszClassName,L"Ready Linux GDI probe",WS_OVERLAPPEDWINDOW,
                              32,32,420,310,NULL,NULL,instance,NULL);
    if(!window)return 32;
    ShowWindow(window,SW_SHOW);
    UpdateWindow(window);
    SetTimer(window,1,4000,NULL);
    MSG m;
    while(GetMessageW(&m,NULL,0,0)>0){TranslateMessage(&m);DispatchMessageW(&m);}
    return 0;
}
