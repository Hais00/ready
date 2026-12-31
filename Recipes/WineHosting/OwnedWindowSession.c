/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Generic GDI launcher, owned modal/settings controls, then a separate renderer.
 * Timers drive this fixture's own Win32 messages; no desktop input is posted.
 */
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
static HWND parent_window,settings,retired_settings,check,choices;
static BOOL fullMode,focusLifecycle,cursorImage;
static unsigned stage,paints;static BOOL handled,started,hidden,initialLayoutDone;static WCHAR*child;
static LRESULT CALLBACK procedure(HWND hwnd,UINT message,WPARAM w,LPARAM l){
 if(message==WM_ACTIVATE&&hwnd==settings&&LOWORD(w)!=WA_INACTIVE&&!initialLayoutDone){
  initialLayoutDone=TRUE;SetWindowPos(hwnd,NULL,620,230,0,0,SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_NOREDRAW);
  RECT own,owner;GetClientRect(hwnd,&own);MapWindowPoints(hwnd,NULL,(POINT*)&own,2);GetClientRect(parent_window,&owner);MapWindowPoints(parent_window,NULL,(POINT*)&owner,2);
  printf("{\"ownedInitialLayout\":true,\"window\":%llu,\"owner\":%llu,\"ownerClient\":[%ld,%ld,%ld,%ld],\"client\":[%ld,%ld,%ld,%ld]}\n",(unsigned long long)(ULONG_PTR)hwnd,(unsigned long long)(ULONG_PTR)parent_window,owner.left,owner.top,owner.right-owner.left,owner.bottom-owner.top,own.left,own.top,own.right-own.left,own.bottom-own.top);fflush(stdout);
 }
 if(message==WM_PAINT){PAINTSTRUCT p;HDC dc=BeginPaint(hwnd,&p);RECT rect;GetClientRect(hwnd,&rect);HBRUSH brush=CreateSolidBrush(RGB(24,36,56));FillRect(dc,&rect,brush);DeleteObject(brush);SetTextColor(dc,RGB(240,240,240));SetBkMode(dc,TRANSPARENT);RECT label={24,24,580,70};DrawTextW(dc,hwnd==parent_window?L"Owned launcher — original GDI controls":L"Owned settings dialog",-1,&label,DT_LEFT|DT_TOP);EndPaint(hwnd,&p);if(hwnd==parent_window)paints++;return 0;}
 if(message==WM_COMMAND&&LOWORD(w)==10&&!settings){
  settings=CreateWindowExW(0,L"ReadyOwnedWindowSession",L"Owned settings",WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU,210,210,440,260,parent_window,NULL,GetModuleHandleW(NULL),NULL);
  EnableWindow(parent_window,FALSE);
  check=CreateWindowW(L"BUTTON",L"Owned checkbox",WS_CHILD|WS_VISIBLE|BS_AUTOCHECKBOX|WS_TABSTOP,24,90,220,28,settings,(HMENU)11,GetModuleHandleW(NULL),NULL);
  choices=CreateWindowW(L"COMBOBOX",L"",WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST|WS_TABSTOP,24,135,220,150,settings,(HMENU)12,GetModuleHandleW(NULL),NULL);
  SendMessageW(choices,CB_ADDSTRING,0,(LPARAM)L"Option one");SendMessageW(choices,CB_ADDSTRING,0,(LPARAM)L"Option two");SendMessageW(choices,CB_SETCURSEL,0,0);ShowWindow(settings,SW_SHOWNOACTIVATE);UpdateWindow(settings);return 0;
 }
 if(message==WM_TIMER&&hwnd==parent_window){
  if(stage==0)SendMessageW(hwnd,WM_COMMAND,10,0);
  else if(stage==1&&settings){RECT before,after;GetClientRect(settings,&before);MapWindowPoints(settings,NULL,(POINT*)&before,2);
   SetWindowPos(settings,NULL,760,260,0,0,SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_NOREDRAW);
   GetClientRect(settings,&after);MapWindowPoints(settings,NULL,(POINT*)&after,2);
   printf("{\"ownedDialogMove\":true,\"window\":%llu,\"before\":[%ld,%ld,%ld,%ld],\"after\":[%ld,%ld,%ld,%ld],\"noRedrawRequested\":true}\n",(unsigned long long)(ULONG_PTR)settings,before.left,before.top,before.right-before.left,before.bottom-before.top,after.left,after.top,after.right-after.left,after.bottom-after.top);fflush(stdout);
  }
  else if(stage==2&&settings){SendMessageW(check,BM_SETCHECK,BST_CHECKED,0);SendMessageW(choices,CB_SETCURSEL,1,0);handled=SendMessageW(check,BM_GETCHECK,0,0)==BST_CHECKED&&SendMessageW(choices,CB_GETCURSEL,0,0)==1;retired_settings=settings;ShowWindow(settings,SW_HIDE);hidden=!IsWindowVisible(settings);settings=NULL;EnableWindow(parent_window,TRUE);SetFocus(parent_window);}
  else if(stage==3){WCHAR command[32768];wsprintfW(command,L"\"%s\" --bootstrap-pointer --large-window %s %s %s",child,fullMode?L"--fullscreen-swapchain":L"--shrink-window",focusLifecycle?L"--focus-lifecycle":L"",cursorImage?L"--cursor-image":L"");STARTUPINFOW info={.cb=sizeof info,.dwFlags=STARTF_USESTDHANDLES,.hStdOutput=GetStdHandle(STD_OUTPUT_HANDLE),.hStdError=GetStdHandle(STD_ERROR_HANDLE)};PROCESS_INFORMATION process={0};
   if(CreateProcessW(child,command,NULL,NULL,TRUE,0,NULL,NULL,&info,&process)){started=TRUE;CloseHandle(process.hThread);CloseHandle(process.hProcess);}}
  else if(stage==4){KillTimer(hwnd,1);printf("{\"ownedWineWindowSession\":3,\"launcherPainted\":%s,\"modalHandled\":%s,\"rendererChildStarted\":%s,\"hiddenDialogRetired\":%s,\"hiddenDialogWindow\":%llu}\n",paints?"true":"false",handled?"true":"false",started?"true":"false",hidden?"true":"false",(unsigned long long)(ULONG_PTR)retired_settings);fflush(stdout);if(retired_settings)DestroyWindow(retired_settings);DestroyWindow(hwnd);PostQuitMessage(started&&handled&&paints?0:4);}
  stage++;return 0;
 }
 if(message==WM_CLOSE){DestroyWindow(hwnd);if(hwnd==parent_window)PostQuitMessage(0);return 0;}
 return DefWindowProcW(hwnd,message,w,l);
}
void mainCRTStartup(void){int argc=0;WCHAR**args=CommandLineToArgvW(GetCommandLineW(),&argc);if(argc<2||argc>3)ExitProcess(64);child=args[1];
 BOOL emulate=FALSE,retina=FALSE;
 if(argc==3){
  if(!lstrcmpW(args[2],L"--cursor-image"))cursorImage=TRUE;
  else if(!lstrcmpW(args[2],L"--fullscreen-swapchain"))fullMode=TRUE;
  else if(!lstrcmpW(args[2],L"--fullscreen-focus-lifecycle")){fullMode=TRUE;focusLifecycle=TRUE;}
  else if(!lstrcmpW(args[2],L"--emulated-fullscreen")){fullMode=TRUE;emulate=TRUE;}
  else if(!lstrcmpW(args[2],L"--retina-emulated-fullscreen")){fullMode=TRUE;emulate=TRUE;retina=TRUE;}
  else ExitProcess(64);
 }
 if(emulate){HKEY key;const WCHAR enabled[]=L"Y";
  if(RegCreateKeyExW(HKEY_CURRENT_USER,L"Software\\Wine\\X11 Driver",0,NULL,0,KEY_SET_VALUE,NULL,&key,NULL)!=ERROR_SUCCESS)ExitProcess(65);
  LSTATUS status=RegSetValueExW(key,L"EmulateModeset",0,REG_SZ,(const BYTE*)enabled,sizeof enabled);RegCloseKey(key);if(status!=ERROR_SUCCESS)ExitProcess(65);
  if(retina){
   if(RegCreateKeyExW(HKEY_CURRENT_USER,L"Software\\Wine\\Mac Driver",0,NULL,0,KEY_SET_VALUE,NULL,&key,NULL)!=ERROR_SUCCESS)ExitProcess(65);
   status=RegSetValueExW(key,L"RetinaMode",0,REG_SZ,(const BYTE*)enabled,sizeof enabled);RegCloseKey(key);if(status!=ERROR_SUCCESS)ExitProcess(65);
  }
 }
 WNDCLASSW c={.lpfnWndProc=procedure,.hInstance=GetModuleHandleW(NULL),.lpszClassName=L"ReadyOwnedWindowSession"};if(!RegisterClassW(&c))ExitProcess(2);
 parent_window=CreateWindowW(c.lpszClassName,L"Owned launcher",WS_OVERLAPPEDWINDOW,150,150,700,450,NULL,NULL,c.hInstance,NULL);if(!parent_window)ExitProcess(3);
 CreateWindowW(L"BUTTON",L"Options",WS_CHILD|WS_VISIBLE|WS_TABSTOP,24,110,140,36,parent_window,(HMENU)10,c.hInstance,NULL);
 CreateWindowW(L"EDIT",L"Owned editable setting",WS_CHILD|WS_VISIBLE|WS_BORDER|WS_TABSTOP,24,170,300,32,parent_window,NULL,c.hInstance,NULL);
 ShowWindow(parent_window,SW_SHOW);UpdateWindow(parent_window);SetTimer(parent_window,1,1000,NULL);
 MSG message;while(GetMessageW(&message,NULL,0,0)>0){TranslateMessage(&message);DispatchMessageW(&message);}ExitProcess((DWORD)message.wParam);
}
