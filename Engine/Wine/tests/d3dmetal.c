/* SPDX-License-Identifier: GPL-3.0-only
 * What D3DMetal asks of Wine, without any of Apple's files: the "macdrv_functions" table, a layer that
 * takes frames as D3DMetal draws them, and threads suspended or crashing while they are inside macOS code
 * that ARM64EC code called directly. Run by test_d3dmetal.py, inside Ready's engine.
 *
 * One source, two halves: the ARM64EC program and its Unix library. */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct table_test { uint64_t hwnd; uint32_t frames, failures; char report[1024]; };
struct host_test { uint64_t spin, fault, abort; };   /* addresses of macOS functions */
struct spin { double seconds; uint64_t rounds; uint32_t bad, stop; };

#ifdef __OBJC__

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>

typedef int32_t RECT4[4];
struct win_data {
    void *hwnd, *cocoa_window, *cocoa_view, *client_cocoa_view;
    RECT4 window, whole, client;
    int pixel_format; uint32_t color_key; void *drag_event; uint32_t flags; void *reserved[2];
};
_Static_assert(sizeof(struct win_data) == 120, "CrossOver's window data");

struct table {
    void (*init_display_devices)(int);
    struct win_data *(*get_win_data)(void *);
    void (*release_win_data)(struct win_data *);
    void *(*get_cocoa_window)(void *, int);
    void *(*create_metal_device)(void);
    void (*release_metal_device)(void *);
    void *(*create_metal_view)(void *, void *);
    void *(*get_metal_layer)(void *);
    void (*release_metal_view)(void *);
    void (*on_main_thread)(void *);
    int32_t (*query)(void *, const char *, uint32_t *, uint32_t *, void *, uint32_t *);
    int32_t (*set)(void *, const char *, uint32_t, uint32_t, const void *, uint32_t);
    int32_t (*open)(void *, const char *, uint32_t, uint32_t, void **);
    int32_t (*create)(void *, const char *, uint32_t, char *, uint32_t, uint32_t, void *, void **, uint32_t *);
    int32_t (*close)(void *);
    int (*enum_monitors)(void *, int32_t *, int (*)(void *, void *, int32_t *, intptr_t), intptr_t);
    int (*monitor_info)(void *, void *);
    int (*adjust)(int32_t *, uint32_t, int, uint32_t);
    int64_t (*get_long)(void *, int);
    int (*window_rect)(void *, int32_t *);
    int (*move)(void *, int, int, int, int, int);
    int (*set_pos)(void *, void *, int, int, int, int, uint32_t);
    int (*metrics)(int);
    int64_t (*set_long)(void *, int, int64_t);
};

#define CHECK(test, ...) do { if (!(test)) { params->failures++; size_t used = strlen(params->report); \
    snprintf(params->report + used, sizeof(params->report) - used, __VA_ARGS__); \
    strlcat(params->report, "\n", sizeof(params->report)); } } while (0)

static void registry(const struct table *t, struct table_test *params)
{
    void *const user = (void *)(intptr_t)(int32_t)0x80000001;
    void *key = NULL, *again = NULL;
    char text[64] = ""; uint32_t type = 0, size = sizeof(text), number = 7, made = 0;
    CHECK(!t->create(user, "Software\\Ready\\D3DMetal Test\\Deep", 0, NULL, 0, 0xf003f, NULL, &key, &made) && key, "create key");
    CHECK(!t->set(key, "name", 0, 1, "perch\xc3\xa9", 8), "set string");
    CHECK(!t->set(key, "number", 0, 4, &number, 4), "set number");
    CHECK(!t->open(user, "Software\\Ready\\D3DMetal Test\\Deep", 0, 0x20019, &again) && again, "open key");
    CHECK(!t->query(again, "name", NULL, &type, text, &size) && type == 1 && size == 8 && !strcmp(text, "perch\xc3\xa9"), "string is \"%s\", type %u, %u bytes", text, type, size);
    size = 2; number = 0;
    CHECK(t->query(again, "number", NULL, NULL, &number, &size) == 234 && size == 4, "a short buffer is not refused");
    CHECK(!t->query(again, "number", NULL, NULL, &number, &size) && number == 7, "number is %u", number);
    CHECK(t->query(again, "missing", NULL, NULL, NULL, NULL) == 2, "a missing value is not reported");
    CHECK(t->open(user, "Software\\Ready\\Nowhere", 0, 0x20019, &again) == 2 && !again, "a missing key is not reported");
    CHECK(!t->close(key) && !t->close(user), "close");
}

/* As D3DMetal: the layer's method as it is when the layer arrives, for every frame. */
static void picture(const struct table *t, struct table_test *params, void *view)
{
    CAMetalLayer *layer = (__bridge CAMetalLayer *)t->get_metal_layer(view);
    CHECK([layer isKindOfClass:CAMetalLayer.class], "no Metal layer");
    if (!layer) return;
    id (*next)(id, SEL) = (id (*)(id, SEL))[layer methodForSelector:@selector(nextDrawable)];
    if (!layer.device) layer.device = MTLCreateSystemDefaultDevice();
    layer.drawableSize = CGSizeMake(640, 360);
    id<MTLCommandQueue> queue = [layer.device newCommandQueue];
    uint32_t shown = 0;
    for (uint32_t i = 0; i < params->frames; i++) @autoreleasepool {
        id<CAMetalDrawable> drawable = next(layer, @selector(nextDrawable));
        if (!drawable) continue;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.5, (i % 60) / 60.0, 1);
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
        [commands presentDrawable:drawable];
        [commands commit];
        shown++;
    }
    CHECK(shown == params->frames, "%u of %u frames", shown, params->frames);
}

struct monitors { int count, stop; int32_t first[4]; };
static int add_monitor(void *monitor, void *dc, int32_t *rect, intptr_t param)
{
    struct monitors *found = (struct monitors *)param;
    if (monitor && !found->count++) memcpy(found->first, rect, sizeof(found->first));
    return !found->stop;
}

static int32_t check_table(void *args)
{
    struct table_test *params = args;
    void *hwnd = (void *)(uintptr_t)params->hwnd;
    @autoreleasepool {
        const struct table *t = dlsym(RTLD_DEFAULT, "macdrv_functions");
        CHECK(t, "macdrv_functions is not exported");
        if (!t) return 0;
        for (unsigned i = 0; i < sizeof(*t) / sizeof(void *); i++) CHECK(((void *const *)t)[i], "entry %u is empty", i);
        if (params->failures) return 0;
        t->init_display_devices(1);

        struct win_data *data = t->get_win_data(hwnd);
        CHECK(data && data->hwnd == hwnd && data->cocoa_window && data->client_cocoa_view, "window data");
        if (!data) return 0;
        void *view = data->client_cocoa_view, *window = data->cocoa_window;
        CHECK(data->client[2] - data->client[0] == 640 && data->client[3] - data->client[1] == 360, "client area %dx%d",
              data->client[2] - data->client[0], data->client[3] - data->client[1]);
        t->release_win_data(data);
        CHECK(t->get_cocoa_window(hwnd, 0) == window, "another Cocoa window");
        CHECK(!t->get_win_data((void *)0x12345678), "data of a window that does not exist");

        __block BOOL main = NO;
        t->on_main_thread((__bridge void *)^{ main = NSThread.isMainThread; });
        CHECK(main, "the block did not run on the main thread");

        int32_t rect[4] = {0};
        CHECK(t->window_rect(hwnd, rect) && rect[2] > rect[0], "window rectangle");
        CHECK(t->metrics(0) > 0 && t->metrics(1) > 0, "screen size");
        /* The callback is macOS code, as D3DMetal's would be. */
        struct monitors found = {0};
        CHECK(t->enum_monitors(NULL, NULL, add_monitor, (intptr_t)&found) && found.count, "no monitor");
        CHECK(found.first[0] == 0 && found.first[1] == 0 && found.first[2] == t->metrics(0) && found.first[3] == t->metrics(1),
              "the first monitor is %d,%d %dx%d", found.first[0], found.first[1], found.first[2], found.first[3]);
        int32_t corner[4] = {10, 10, 60, 40};
        found = (struct monitors){0};
        CHECK(t->enum_monitors(NULL, corner, add_monitor, (intptr_t)&found) && found.count == 1 && !memcmp(found.first, corner, sizeof(corner)),
              "%d monitors at the corner", found.count);
        found = (struct monitors){ .stop = 1 };
        CHECK(!t->enum_monitors(NULL, NULL, add_monitor, (intptr_t)&found) && found.count == 1, "the callback did not stop it");
        CHECK(t->get_long(hwnd, -21) == 0 && t->set_long(hwnd, -21, 5) == 0 && t->get_long(hwnd, -21) == 5, "window data word");
        registry(t, params);

        void *device = t->create_metal_device();
        void *metal = t->create_metal_view(view, device);
        CHECK(device && metal, "no Metal view");
        if (metal) {
            /* D3DMetal takes it for a view and reads its frame. */
            __block NSRect frame = NSZeroRect, content = NSZeroRect;
            __block BOOL real = NO;
            t->on_main_thread((__bridge void *)^{
                NSView *shown = (__bridge NSView *)metal;
                if (!(real = [shown isKindOfClass:NSView.class])) return;
                frame = shown.frame;
                content = ((__bridge NSView *)view).bounds;
            });
            CHECK(real && NSEqualRects(frame, content) && frame.size.width > 0, "the Metal view is %s, %s in %s", real ? "a view" : "no view",
                  NSStringFromRect(frame).UTF8String, NSStringFromRect(content).UTF8String);
            picture(t, params, metal);
            /* A game replaces its swapchain on the same window, before or after it releases the old one. */
            const uint32_t frames = params->frames;
            params->frames = 10;
            void *next = t->create_metal_view(view, device);
            CHECK(next && next != metal, "no second Metal view");
            t->release_metal_view(metal);
            if (next) {
                picture(t, params, next);
                t->release_metal_view(next);
            }
            if ((next = t->create_metal_view(view, device))) {
                picture(t, params, next);
                t->release_metal_view(next);
            } else CHECK(0, "no third Metal view");
            params->frames = frames;
        }
        t->release_metal_device(device);
    }
    return 0;
}

/* Registers that a trip through an x64 context would not keep, across calls that sleep in the kernel. */
static void spin(struct spin *run)
{
    const double end = CACurrentMediaTime() + run->seconds;
    dispatch_queue_t queue = dispatch_queue_create("local.ready.test", DISPATCH_QUEUE_SERIAL);
    while (CACurrentMediaTime() < end) {
        uint64_t a = 0x1122334455667788, b = 0x99aabbccddeeff00; double v = 1234.5;
        __asm__ volatile("mov x23, %0\n mov x28, %1\n fmov d20, %d2\n mov x13, %0\n"
                         "mov x9, #20000\n 1: subs x9, x9, #1\n b.ne 1b\n"
                         "eor %0, %0, x23\n eor %1, %1, x28\n fsub %d2, %d2, d20\n eor x13, x13, x23\n orr %0, %0, x13\n"
                         : "+r"(a), "+r"(b), "+w"(v) : : "x9", "x13", "x23", "x28", "v20", "cc");
        if (a || b || v != 0) run->bad++;
        __block int done = 0;
        dispatch_sync(queue, ^{ usleep(200); done = 1; });
        if (!done) run->bad++;
        run->rounds++;
    }
}

static void fault(void) { (void)*(volatile int *)8; }
static void give_up(void) { [NSException raise:NSGenericException format:@"nobody catches this"]; }

static int32_t host_code(void *args)
{
    struct host_test *host = args;
    host->spin = (uint64_t)(uintptr_t)spin;
    host->fault = (uint64_t)(uintptr_t)fault;
    host->abort = (uint64_t)(uintptr_t)give_up;
    return 0;
}

__attribute__((visibility("default"))) int32_t (*const __wine_unix_call_funcs[])(void *) = { check_table, host_code };

#else

#include <windows.h>
#include <winternl.h>

typedef NTSTATUS (WINAPI *dispatcher)(UINT64, unsigned int, void *);
dispatcher *unix_call_address __attribute__((used));
void *spin_address __attribute__((used));

/* Straight branches: the emulator's call check would take a macOS address for x64 code. */
static NTSTATUS __attribute__((naked)) unix_call(UINT64 handle, unsigned int code, void *args)
{
    __asm__("adrp x16, unix_call_address\n ldr x16, [x16, #:lo12:unix_call_address]\n ldr x16, [x16]\n br x16");
}
static void __attribute__((naked)) call_host(struct spin *run)
{
    __asm__("adrp x16, spin_address\n ldr x16, [x16, #:lo12:spin_address]\n br x16");
}

static DWORD WINAPI host_thread(void *run) { call_host(run); return 42; }

static UINT64 handle;
static struct table_test table = { .frames = 240 };
static DWORD WINAPI table_thread(void *arg) { unix_call(handle, 0, &table); PostThreadMessageW((DWORD)(UINT_PTR)arg, WM_QUIT, 0, 0); return 0; }

static unsigned suspend_test(void)
{
    struct host_test host = {0};
    struct spin run = { .seconds = 6 };
    unsigned suspended = 0, outside = 0, set = 0, failures = 0;
    DWORD code = 0;
    unix_call(handle, 1, &host);
    spin_address = (void *)host.spin;
    HANDLE thread = CreateThread(NULL, 0, host_thread, &run, 0, NULL);
    while (WaitForSingleObject(thread, 1) == WAIT_TIMEOUT) {
        CONTEXT context = { .ContextFlags = CONTEXT_FULL };
        HMODULE module;
        if (SuspendThread(thread) == (DWORD)-1) break;
        const BOOL read = GetThreadContext(thread, &context);
        if (read && ++suspended % 2 && SetThreadContext(thread, &context)) set++;
        ResumeThread(thread);
        /* Only now: on its way out the thread holds the loader's lock. */
        if (read && !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                        (const WCHAR *)context.Rip, &module)) outside++;
    }
    GetExitCodeThread(thread, &code);
    if (code != 42 || run.bad || !run.rounds || outside < 100) failures = 1;
    printf("suspend: %u suspensions, %u in macOS code, %u contexts set, %llu rounds, %u damaged, thread %lu\n",
           suspended, outside, set, run.rounds, run.bad, code);
    return failures;
}

int main(int argc, char **argv)
{
    UINT64 loaded[2] = {0};
    WCHAR path[MAX_PATH] = L"\\??\\unix";
    UNICODE_STRING name;
    MSG msg;
    if (argc < 2 || !MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, path + 8, MAX_PATH - 8)) return 2;
    for (WCHAR *c = path; *c; c++) if (*c == '/') *c = '\\';
    if (argc > 2) table.frames = atoi(argv[2]);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    unix_call_address = (dispatcher *)GetProcAddress(ntdll, "__wine_unix_call_dispatcher_arm64ec");
    NTSTATUS (WINAPI *query)(HANDLE, const void *, int, void *, SIZE_T, SIZE_T *) = (void *)GetProcAddress(ntdll, "NtQueryVirtualMemory");
    void (WINAPI *init)(UNICODE_STRING *, const WCHAR *) = (void *)GetProcAddress(ntdll, "RtlInitUnicodeString");
    if (!unix_call_address) { puts("no ARM64EC dispatcher"); return 2; }
    init(&name, path);
    NTSTATUS status = query(GetCurrentProcess(), &name, 1002 /* MemoryWineLoadUnixLibByName */, loaded, sizeof(loaded), NULL);
    if (status) { printf("Unix library: %#lx\n", status); return 2; }
    handle = loaded[1];

    /* An error in macOS code ends the program, as one in its own code would. */
    if (argc > 2 && (!strcmp(argv[2], "fault") || !strcmp(argv[2], "abort"))) {
        struct host_test host = {0};
        unix_call(handle, 1, &host);
        spin_address = (void *)(argv[2][0] == 'f' ? host.fault : host.abort);
        SetErrorMode(SEM_NOGPFAULTERRORBOX);
        call_host(NULL);
        return 0;
    }

    WNDCLASSW class = { .lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"d3dmetal test" };
    RegisterClassW(&class);
    RECT rect = {0, 0, 640, 360};
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    HWND window = CreateWindowW(class.lpszClassName, L"D3DMetal", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40,
                                rect.right - rect.left, rect.bottom - rect.top, NULL, NULL, class.hInstance, NULL);
    table.hwnd = (UINT_PTR)window;
    HANDLE thread = CreateThread(NULL, 0, table_thread, (void *)(UINT_PTR)GetCurrentThreadId(), 0, NULL);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) DispatchMessageW(&msg);
    WaitForSingleObject(thread, INFINITE);
    printf("table: %u failures\n%s", table.failures, table.report);
    unsigned failures = table.failures + suspend_test();
    printf("RESULT %s\n", failures ? "FAILED" : "PASSED");
    fflush(stdout);
    return failures ? 1 : 0;
}

#endif
