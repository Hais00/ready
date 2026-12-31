/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Own borderless Win32 D3D11 swapchain fixture, no game/assets.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <wchar.h>
int _fltused=0;
static unsigned keys,moves,scrolls,focusGains,focusLosses,focusMinimizes,focusGainModeResets;
static BOOL focusCycle,focusArmed,focusMinimizing;
static void resize_to_monitor(HWND hwnd){MONITORINFO info={.cbSize=sizeof info};if(GetMonitorInfoW(MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),&info))SetWindowPos(hwnd,NULL,info.rcMonitor.left,info.rcMonitor.top,info.rcMonitor.right-info.rcMonitor.left,info.rcMonitor.bottom-info.rcMonitor.top,SWP_NOACTIVATE|SWP_NOZORDER);}
static HCURSOR ownedCursor;
static LRESULT CALLBACK procedure(HWND hwnd,UINT message,WPARAM w,LPARAM l)
{
    if(message==WM_SETCURSOR&&ownedCursor){SetCursor(ownedCursor);return TRUE;}
    if(message==WM_ACTIVATEAPP){if(w){focusGains++;if(focusCycle&&focusMinimizes){if(ChangeDisplaySettingsW(NULL,0)==DISP_CHANGE_SUCCESSFUL)focusGainModeResets++;resize_to_monitor(hwnd);}}else{focusLosses++;if(focusCycle&&focusArmed&&!focusMinimizing&&!IsIconic(hwnd)){focusMinimizing=TRUE;focusMinimizes++;ChangeDisplaySettingsW(NULL,0);resize_to_monitor(hwnd);ShowWindow(hwnd,SW_MINIMIZE);focusMinimizing=FALSE;}}}
    if(message==WM_KEYDOWN)keys++;
    if(message==WM_MOUSEMOVE)moves++;
    if(message==WM_MOUSEWHEEL)scrolls++;
    if(message==WM_CLOSE){PostQuitMessage(0);return 0;}
    return DefWindowProcW(hwnd,message,w,l);
}
#define CHECK(x) do{HRESULT hr=(x);if(FAILED(hr)){printf("fixture failure %s=%08lx\n",#x,(unsigned long)hr);fflush(stdout);return 3;}}while(0)
static int run(void)
{
    printf("fixture: D3D11 start\n");fflush(stdout);
    BOOL large=wcsstr(GetCommandLineW(),L"--large-window")!=NULL;UINT renderWidth=large?2560:192,renderHeight=large?1600:144;
    HINSTANCE module=GetModuleHandleW(NULL);WNDCLASSW wc={0};wc.hInstance=module;wc.lpfnWndProc=procedure;wc.lpszClassName=L"ReadyOwnedDXMTFixture";
    if(!RegisterClassW(&wc))return 1;
    HWND hwnd=CreateWindowW(wc.lpszClassName,L"Ready owned D3D11 fixture",WS_POPUP,100,100,renderWidth,renderHeight,NULL,NULL,module,NULL);if(!hwnd)return 2;
    ShowWindow(hwnd,SW_SHOW);UpdateWindow(hwnd);
    printf("fixture: D3D11 window\n");fflush(stdout);
    HMODULE library=LoadLibraryW(L"d3d11.dll");if(!library)return 2;
    typedef HRESULT(WINAPI *Create)(IDXGIAdapter*,D3D_DRIVER_TYPE,HMODULE,UINT,const D3D_FEATURE_LEVEL*,UINT,UINT,const DXGI_SWAP_CHAIN_DESC*,IDXGISwapChain**,ID3D11Device**,D3D_FEATURE_LEVEL*,ID3D11DeviceContext**);
    Create create=(Create)GetProcAddress(library,"D3D11CreateDeviceAndSwapChain");if(!create)return 2;
    BOOL fullscreen=wcsstr(GetCommandLineW(),L"--fullscreen-swapchain")!=NULL;
    DXGI_SWAP_CHAIN_DESC desc={0};desc.BufferDesc.Width=renderWidth;desc.BufferDesc.Height=renderHeight;desc.BufferDesc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;desc.SampleDesc.Count=1;desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;desc.BufferCount=2;desc.OutputWindow=hwnd;desc.Windowed=!fullscreen;desc.SwapEffect=DXGI_SWAP_EFFECT_DISCARD;desc.Flags=fullscreen?DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH:0;
    IDXGISwapChain *swap=NULL;ID3D11Device *device=NULL;ID3D11DeviceContext *context=NULL;D3D_FEATURE_LEVEL level;
    CHECK(create(NULL,D3D_DRIVER_TYPE_HARDWARE,NULL,0,NULL,0,D3D11_SDK_VERSION,&desc,&swap,&device,&level,&context));
    if(fullscreen){CHECK(IDXGISwapChain_ResizeTarget(swap,&desc.BufferDesc));DEVMODEW mode={.dmSize=sizeof mode};EnumDisplaySettingsW(NULL,ENUM_CURRENT_SETTINGS,&mode);
        printf("{\"ownedFullscreenTarget\":true,\"width\":%lu,\"height\":%lu}\n",mode.dmPelsWidth,mode.dmPelsHeight);fflush(stdout);}
    ID3D11Texture2D *buffer=NULL;CHECK(IDXGISwapChain_GetBuffer(swap,0,&IID_ID3D11Texture2D,(void**)&buffer));ID3D11RenderTargetView *target=NULL;CHECK(ID3D11Device_CreateRenderTargetView(device,(ID3D11Resource*)buffer,NULL,&target));ID3D11Texture2D_Release(buffer);
    BOOL bootstrap=wcsstr(GetCommandLineW(),L"--bootstrap-pointer")!=NULL;
    if(bootstrap){RECT clip;GetClientRect(hwnd,&clip);MapWindowPoints(hwnd,NULL,(POINT*)&clip,2);
        BOOL clipped=ClipCursor(&clip);BOOL warped=SetCursorPos((clip.left+clip.right)/2,(clip.top+clip.bottom)/2);ShowCursor(FALSE);
        printf("{\"ownedPointerBootstrap\":true,\"clipAccepted\":%s,\"warpAccepted\":%s}\n",clipped?"true":"false",warped?"true":"false");fflush(stdout);
    }
    if(wcsstr(GetCommandLineW(),L"--cursor-image")){
        BYTE rgba[32*32*4],mask[32*4];memset(mask,0,sizeof mask);for(unsigned i=0;i<32*32;i++){rgba[i*4]=64;rgba[i*4+1]=220;rgba[i*4+2]=32;rgba[i*4+3]=255;}
        HBITMAP color=CreateBitmap(32,32,1,32,rgba),mono=CreateBitmap(32,32,1,1,mask);ICONINFO info={.fIcon=FALSE,.xHotspot=4,.yHotspot=5,.hbmMask=mono,.hbmColor=color};ownedCursor=(HCURSOR)CreateIconIndirect(&info);DeleteObject(color);DeleteObject(mono);
        if(!ownedCursor)return 8;SetCursor(ownedCursor);if(bootstrap)ShowCursor(TRUE);
    }
    BOOL shrink=wcsstr(GetCommandLineW(),L"--shrink-window")!=NULL;
    UINT requestedClientWidth=renderWidth,requestedClientHeight=renderHeight;
    if(shrink){requestedClientWidth=GetSystemMetrics(SM_CXSCREEN);requestedClientHeight=GetSystemMetrics(SM_CYSCREEN);SetWindowPos(hwnd,NULL,0,0,requestedClientWidth,requestedClientHeight,SWP_NOZORDER|SWP_NOACTIVATE);}
    focusCycle=wcsstr(GetCommandLineW(),L"--focus-lifecycle")!=NULL;
    WCHAR stageFile[32768];BOOL stageAvailable=GetEnvironmentVariableW(L"RWH_OWNED_FOCUS_STAGE_FILE",stageFile,32768)>0;unsigned overlayFrames=0,overlayUnfocused=0;
    DWORD scenarioStart=0;DWORD start=GetTickCount();MSG message;int stop=0;unsigned frames=0,ok=0,occluded=0,resumedFrames=0;
    while(!stop && GetTickCount()-(scenarioStart?scenarioStart:start)<(focusCycle?(scenarioStart?25000:60000):5000)){
        while(PeekMessageW(&message,NULL,0,0,PM_REMOVE)){if(message.message==WM_QUIT)stop=1;TranslateMessage(&message);DispatchMessageW(&message);}if(stop)break;
        if(stageAvailable){FILE*f=_wfopen(stageFile,L"r");if(f){if(!scenarioStart)scenarioStart=GetTickCount();int stage=fgetc(f);fclose(f);if(stage=='1'){if(GetForegroundWindow()==hwnd&&!IsIconic(hwnd))overlayFrames++;else overlayUnfocused++;}}}
        if(focusCycle&&(GetForegroundWindow()!=hwnd||IsIconic(hwnd))){Sleep(8);continue;}
        float color[4]={(frames%120)/120.0f,0.65f,0.25f,1};ID3D11DeviceContext_ClearRenderTargetView(context,target,color);HRESULT present=IDXGISwapChain_Present(swap,1,0);CHECK(present);if(present==S_OK){ok++;if(focusMinimizes)resumedFrames++;}if(present==DXGI_STATUS_OCCLUDED)occluded++;frames++;if(frames>=3)focusArmed=TRUE;Sleep(8);
    }
    if(focusCycle){DEVMODEW finalMode={.dmSize=sizeof finalMode};EnumDisplaySettingsW(NULL,ENUM_CURRENT_SETTINGS,&finalMode);printf("{\"ownedFocusLifecycle\":true,\"overlayForegroundSamples\":%u,\"overlayUnfocusedSamples\":%u,\"modeResetsOnGain\":%u,\"modeWidth\":%lu,\"modeHeight\":%lu,\"gains\":%u,\"losses\":%u,\"minimizedOnLoss\":%u,\"resumedFrames\":%u,\"iconicAtEnd\":%s}\n",overlayFrames,overlayUnfocused,focusGainModeResets,finalMode.dmPelsWidth,finalMode.dmPelsHeight,focusGains,focusLosses,focusMinimizes,resumedFrames,IsIconic(hwnd)?"true":"false");fflush(stdout);}
    RECT finalClient;GetClientRect(hwnd,&finalClient);
    printf("{\"ownedWineDXMTFrames\":%u,\"fullscreenRequested\":%s,\"keys\":%u,\"moves\":%u,\"scrolls\":%u,\"featureLevel\":%u,\"presentOK\":%u,\"presentOccluded\":%u,\"requestedWidth\":%u,\"requestedHeight\":%u,\"requestedClientWidth\":%u,\"requestedClientHeight\":%u,\"clientWidth\":%ld,\"clientHeight\":%ld}\n",frames,fullscreen?"true":"false",keys,moves,scrolls,(unsigned)level,ok,occluded,renderWidth,renderHeight,requestedClientWidth,requestedClientHeight,finalClient.right-finalClient.left,finalClient.bottom-finalClient.top);fflush(stdout);
    if(bootstrap){ClipCursor(NULL);ShowCursor(TRUE);}
    if(fullscreen)IDXGISwapChain_SetFullscreenState(swap,FALSE,NULL);
    ID3D11RenderTargetView_Release(target);ID3D11DeviceContext_Release(context);IDXGISwapChain_Release(swap);ID3D11Device_Release(device);DestroyWindow(hwnd);return frames>=2?0:4;
}
void mainCRTStartup(void){ExitProcess(run());}
