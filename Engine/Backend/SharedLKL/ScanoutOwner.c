/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The owner's real monitor. One thread opens the output, notices its loss and
 * opens it again. Frames never pass here. */
#include "ScanoutOwner.h"
#include "ready_linux_drm.h"
#include "ready_display_state.h"
#include <lkl.h>
#include <lkl_host.h>
#include <lkl/linux/fcntl.h>
#include <limits.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int ready_display_library_kms_open_mode_v1(const char *, uint32_t, uint32_t, uint32_t, ReadyKmsOutput *);
int ready_display_library_kms_modes_v1(const char *, uint32_t (*)[3], unsigned);
int ready_display_library_kms_size_v1(const char *, uint32_t (*)[2]);
int ready_kms_off_v1(const ReadyKmsOutput *);
int ready_kms_hdr_v1(const ReadyKmsOutput *);
int ready_kms_color_v1(const ReadyKmsOutput *, ReadyDisplayColor *, bool *, uint32_t *);
int ready_kms_import_color_v1(const ReadyKmsOutput *, const ReadyKmsImage *, uint32_t, uint32_t *);
int ready_kms_connectors_v1(ready_display_state *, unsigned, int);
int ready_kms_generation_v1(unsigned *);
int ready_kms_status_v1(const ReadyKmsOutput *, int);
int ready_kms_scrambled_v1(const ReadyKmsOutput *);
int ready_kms_immediate_v1(const ReadyKmsOutput *, uint32_t, int);
void ready_display_library_link(int);

/* NVIDIA's UAPI: nv_drm_common_ioctl.h, and the private parameters NVKMS checks
 * by size (nvkms-kapi-private.h, release 620). */
struct nv_gem_import {
    uint64_t bytes, params, params_size;
    uint32_t handle, pad;
};
struct nv_gem_params {
    int32_t memory;
    uint32_t block_linear;
    struct { uint32_t x, y, z; } log2_gobs;
    uint32_t pitch_in_blocks;
    uint8_t generic, pad[3];
};
_Static_assert(sizeof(struct nv_gem_import) == 32 && sizeof(struct nv_gem_params) == 28, "NVIDIA DRM UAPI");
#define NV_GEM_IMPORT READY_DRM_IOWR(0x41, struct nv_gem_import)
#define PRIME_HANDLE_TO_FD READY_DRM_IOWR(0x2d, struct drm_prime_handle)

static void forget_files(void *context, const RKScanoutFiles *kept)
{
    for (unsigned i = 0; i < RK_SCANOUT_FORMS; ++i) if (kept->file[i] >= 0) (void)lkl_sys_close((unsigned)kept->file[i]);
}

/* The files are control files of the client's own Linux task. The owner's carries one
 * memory object, which the client's session checked and RM exported to it. The
 * same way as for a swapchain of the owner leads to the framebuffer: GEM object,
 * dma-buf, ADDFB2 with the image's modifier. NVKMS holds its own reference. */
/* An AMD client gives only the dma-buf that its own driver made. The KMS file of the
 * owner imports a copy of it: amdgpu finds its own buffer, pins it for scanout and
 * keeps its reference for as long as the framebuffer lives. */
static int import_buffer(const ReadyKmsOutput *output, const RKScanoutImage *image, const RKScanoutFiles *files,
                         uint32_t *framebuffer, RKScanoutFiles *kept)
{
    RKScanoutFiles mine = {(int)lkl_sys_getpid(), {-1, -1}};
    int step = 1, rc = (int)lkl_sys_pidfd_open(files->task, 0);
    const int task = rc;
    if (rc >= 0) rc = mine.file[RK_SCANOUT_OFFER] = (int)lkl_sys_pidfd_getfd(task, files->file[RK_SCANOUT_OFFER], 0);
    if (task >= 0) (void)lkl_sys_close((unsigned)task);
    if (rc >= 0) {
        step = 2;
        const ReadyKmsImage scanout = {.width = image->width, .height = image->height, .format = image->fourcc,
            .plane_count = 1, .fd = {mine.file[RK_SCANOUT_OFFER]}, .pitch = {image->pitch}, .offset = {image->offset},
            .modifier = image->modifier};
        rc = image->spare ? ready_kms_import_color_v1(output, &scanout, image->spare, framebuffer) :
            output->import_image(output->context, &scanout, framebuffer);
    }
    if (!rc && kept) *kept = mine;
    else forget_files(NULL, &mine);
    fprintf(stderr, "RK_SCANOUT_IMPORT dma-buf modifier=%#llx pitch=%u step=%d status=%d kept=%d\n",
            image->modifier, image->pitch, step, rc, !rc && kept);
    return rc;
}

static int import_image(void *context, const ReadyKmsOutput *output, const RKScanoutImage *image, const RKScanoutFiles *files,
                        uint32_t *framebuffer, RKScanoutFiles *kept)
{
    if (files->file[RK_SCANOUT_MEMORY] < 0 && files->file[RK_SCANOUT_OFFER] >= 0)
        return import_buffer(output, image, files, framebuffer, kept);
    RKScanoutFiles mine = {(int)lkl_sys_getpid(), {-1, -1}};
    const uint64_t rows = image->modifier ? 8ull << (image->modifier & 15) : 1;
    struct nv_gem_params params = {.block_linear = image->modifier != 0, .generic = image->modifier != 0,
                                   .log2_gobs.y = image->modifier & 15, .pitch_in_blocks = image->pitch / 64};
    struct nv_gem_import gem = {.bytes = (image->offset + (image->height + rows - 1) / rows * rows * image->pitch + 65535) &
                                         ~UINT64_C(65535),
                                .params = (uintptr_t)&params, .params_size = sizeof(params)};
    int step = 1, rc = (int)lkl_sys_pidfd_open(files->task, 0);
    const int task = rc;
    if (rc >= 0) rc = mine.file[RK_SCANOUT_MEMORY] = params.memory = (int)lkl_sys_pidfd_getfd(task, files->file[RK_SCANOUT_MEMORY], 0);
    if (rc >= 0 && kept && files->file[RK_SCANOUT_OFFER] >= 0)
        mine.file[RK_SCANOUT_OFFER] = (int)lkl_sys_pidfd_getfd(task, files->file[RK_SCANOUT_OFFER], 0);
    if (task >= 0) (void)lkl_sys_close((unsigned)task);
    if (rc < 0) goto done;
    step = 2;
    const int card = rc = (int)lkl_sys_open("/dev/dri/renderD128", LKL_O_RDWR | LKL_O_CLOEXEC, 0);
    if (rc >= 0) {
        step = 3;
        rc = (int)lkl_sys_ioctl((unsigned)card, NV_GEM_IMPORT, (uintptr_t)&gem);
        struct drm_prime_handle prime = {.handle = gem.handle, .flags = LKL_O_CLOEXEC | LKL_O_RDWR, .fd = -1};
        if (!rc) {
            step = 4;
            rc = (int)lkl_sys_ioctl((unsigned)card, PRIME_HANDLE_TO_FD, (uintptr_t)&prime);
        }
        if (!rc) {
            step = 5;
            const ReadyKmsImage scanout = {.width = image->width, .height = image->height, .format = image->fourcc,
                .plane_count = 1, .fd = {prime.fd}, .pitch = {image->pitch}, .offset = {image->offset},
                .modifier = image->modifier};
            rc = image->spare ? ready_kms_import_color_v1(output, &scanout, image->spare, framebuffer) :
                output->import_image(output->context, &scanout, framebuffer);
            (void)lkl_sys_close((unsigned)prime.fd);
        }
        (void)lkl_sys_close((unsigned)card); /* and the GEM name with it */
    }
    if (!rc && kept) *kept = mine;
    else forget_files(NULL, &mine);
done:
    fprintf(stderr, "RK_SCANOUT_IMPORT bytes=%llu modifier=%#llx pitch=%u step=%d status=%d kept=%d offer=%d\n", gem.bytes,
            image->modifier, image->pitch, step, rc, !rc && kept, mine.file[RK_SCANOUT_OFFER]);
    return rc;
}

struct RKMonitor {
    RKScanout *scanout;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    bool stop, tried;
    ReadyKmsOutput output;
    char open_name[32]; /* of that output */
    uint32_t open_mode[3];
    char name[32];
    uint32_t mode[3]; /* what the settings ask for, zero for rk_scanout_native_mode() */
    bool rounded;     /* the rate is in whole hertz */
    struct {          /* the HDMI receiver, until it shows the mode */
        bool ask;
        int pause, dark, resets, last;
    } receiver;
    struct {          /* what the library asks for. One asks at a time */
        bool active, done;
        char name[32];
        uint32_t mode[3];
        int status;
    } wish;
};

static bool wanted(const RKMonitor *m, const uint32_t mode[3])
{
    return m->mode[0] == mode[0] && m->mode[1] == mode[1] &&
        (m->rounded ? (mode[2] + 500) / 1000 == m->mode[2] / 1000 : m->mode[2] == mode[2]);
}

static void ask_receiver(RKMonitor *m)
{
    m->receiver.ask = ready_kms_scrambled_v1(&m->output);
    m->receiver.pause = m->receiver.dark = 0;
    m->receiver.last = INT_MIN;
}

static bool open_output(RKMonitor *m)
{
    ready_display_state states[16];
    const int found = ready_kms_connectors_v1(states, 16, 1);
    const char *name = NULL;
    for (int i = 0; i < found && !name; ++i)
        if (states[i].name[0] && (!m->name[0] || !strcmp(m->name, states[i].name))) name = states[i].name;
    if (!name) return false;
    uint32_t modes[128][3];
    const int count = ready_display_library_kms_modes_v1(name, modes, 128);
    if (count <= 0) return false;
    /* A monitor may list its highest rates only after its first picture. Until then the
     * size asked for matters more than the rate: programs that start now keep that size. */
    int chosen = -1;
    for (int i = 0; m->mode[0] && i < count; ++i) {
        if (wanted(m, modes[i])) { chosen = i; break; }
        if (modes[i][0] == m->mode[0] && modes[i][1] == m->mode[1] && (chosen < 0 || modes[i][2] > modes[chosen][2])) chosen = i;
    }
    if (chosen < 0) chosen = rk_scanout_native_mode(modes, count);
    m->output = (ReadyKmsOutput){.version = READY_KMS_OUTPUT_VERSION, .size = sizeof(m->output)};
    const int rc = ready_display_library_kms_open_mode_v1(name, modes[chosen][0], modes[chosen][1], modes[chosen][2], &m->output);
    fprintf(stderr, "RK_SCANOUT_MONITOR connector=%s mode=%ux%u@%u wanted=%d status=%d\n", name, modes[chosen][0],
            modes[chosen][1], modes[chosen][2], m->mode[0] ? wanted(m, modes[chosen]) : -1, rc);
    if (rc) { m->output = (ReadyKmsOutput){0}; return false; }
    ReadyScanoutOutputs offer = {.mode_count = (uint32_t)count};
    memcpy(offer.mode, modes[chosen], sizeof(offer.mode));
    memcpy(offer.modes, modes, sizeof(modes[0]) * (size_t)count);
    strlcpy(offer.connector, name, sizeof(offer.connector));
    (void)ready_display_library_kms_size_v1(name, &offer.millimeters);
    for (int i = 0; i < found && offer.connector_count < 8; ++i)
        if (states[i].name[0]) strlcpy(offer.connectors[offer.connector_count++], states[i].name, sizeof(offer.connectors[0]));
    strlcpy(m->open_name, name, sizeof(m->open_name));
    memcpy(m->open_mode, modes[chosen], sizeof(m->open_mode));
    rk_scanout_describe(m->scanout, &offer);
    rk_scanout_output(m->scanout, &m->output, modes[chosen][2]);
    ask_receiver(m);
    return true;
}

static void close_output(RKMonitor *m)
{
    if (!m->output.version) return;
    rk_scanout_output(m->scanout, NULL, 0);
    (void)ready_kms_off_v1(&m->output);
    m->output.close(m->output.context);
    m->output = (ReadyKmsOutput){0};
}

/* Everything is checked before the present picture goes. If the new mode fails all
 * the same, the former one comes back. */
static int change_output(RKMonitor *m)
{
    ready_display_state states[16];
    const int found = ready_kms_connectors_v1(states, 16, 0);
    const char *name = m->wish.name[0] ? m->wish.name : m->output.version ? m->open_name : m->name;
    bool known = false;
    for (int i = 0; i < found; ++i) known |= name[0] && !strcmp(states[i].name, name);
    for (int i = 0; i < found && !known && !m->wish.name[0]; ++i) /* any output will do */
        if (states[i].name[0]) { name = states[i].name; known = true; }
    if (!known) return -LKL_EINVAL;
    uint32_t modes[128][3];
    const int count = ready_display_library_kms_modes_v1(name, modes, 128);
    const bool native = !m->wish.mode[0] && !m->wish.mode[1] && !m->wish.mode[2];
    const uint32_t *wanted_mode = NULL;
    if (native && count > 0) wanted_mode = modes[rk_scanout_native_mode(modes, count)];
    for (int i = 0; i < count; ++i) if (!memcmp(modes[i], m->wish.mode, sizeof(modes[i]))) wanted_mode = modes[i];
    if (!wanted_mode) return -LKL_EINVAL;
    const bool same = m->output.version && !strcmp(name, m->open_name) && !memcmp(m->open_mode, wanted_mode, sizeof(m->open_mode));
    char former_name[32];
    uint32_t former_mode[3];
    const bool former_rounded = m->rounded;
    memcpy(former_name, m->name, sizeof(former_name));
    memcpy(former_mode, m->mode, sizeof(former_mode));
    if (!same) close_output(m);
    strlcpy(m->name, name, sizeof(m->name));
    memcpy(m->mode, m->wish.mode, sizeof(m->mode));
    m->rounded = false;
    if (same || (open_output(m) && !memcmp(m->open_mode, wanted_mode, sizeof(m->open_mode)))) return 0;
    close_output(m);
    memcpy(m->name, former_name, sizeof(m->name));
    memcpy(m->mode, former_mode, sizeof(m->mode));
    m->rounded = former_rounded;
    (void)open_output(m);
    return -LKL_EIO;
}

/* On the thread of the library's session. */
static int ask_output(void *context, const char *connector, const uint32_t mode[3])
{
    RKMonitor *m = context;
    if (connector && strlen(connector) >= sizeof(m->wish.name)) return -LKL_EINVAL;
    pthread_mutex_lock(&m->lock);
    while (m->wish.active && !m->stop) pthread_cond_wait(&m->changed, &m->lock);
    memset(&m->wish, 0, sizeof(m->wish));
    if (connector) strlcpy(m->wish.name, connector, sizeof(m->wish.name));
    memcpy(m->wish.mode, mode, sizeof(m->wish.mode));
    m->wish.active = true;
    pthread_cond_broadcast(&m->changed);
    while (!m->wish.done && !m->stop) pthread_cond_wait(&m->changed, &m->lock);
    const int rc = m->wish.done ? m->wish.status : -LKL_ENODEV;
    m->wish.active = false;
    pthread_cond_broadcast(&m->changed);
    pthread_mutex_unlock(&m->lock);
    return rc;
}

/* HDMI has no link status. The commit succeeds on a monitor that sleeps or shows
 * another input, and a receiver that restarts stays black. Only the receiver tells.
 * It is asked after a mode and after a hotplug, until it has shown the picture for
 * half a second: games run without this traffic. Two fresh modes, then it is left
 * alone: some receivers report no lock on a picture they show. */
static void follow_receiver(RKMonitor *m)
{
    enum { ASLEEP, DARK, SHOWN, SILENT };
    if (!m->receiver.ask || m->receiver.pause-- > 0) return;
    m->receiver.pause = 1;
    if (ready_kms_status_v1(&m->output, 0) != 2) { m->receiver.dark = 0; return; } /* no picture yet */
    ready_display_state states[8];
    const unsigned found = ready_linux_gpu_display_states_v1(states, 8, 0);
    int now = SILENT;
    for (unsigned i = 0; i < found; ++i) {
        if (strcmp(states[i].name, m->open_name)) continue;
        if (!states[i].awake) now = ASLEEP;
        else if (states[i].awake == 1 && states[i].locked >= 0) now = states[i].locked ? SHOWN : DARK;
    }
    static const char *const names[] = {"asleep", "dark", "shown", "silent"};
    if (now != m->receiver.last)
        fprintf(stderr, "RK_SCANOUT_RECEIVER connector=%s %s resets=%d\n", m->open_name, names[now], m->receiver.resets);
    const bool steady = now == m->receiver.last;
    m->receiver.last = now;
    if (now == SHOWN) {
        m->receiver.ask = !steady;
        m->receiver.resets = 0;
        return;
    }
    if (now == SILENT) { m->receiver.ask = false; return; }
    if (now == ASLEEP) { m->receiver.dark = 0; m->receiver.pause = 7; return; }
    if (++m->receiver.dark < 8) return;
    if (m->receiver.resets == 2) { m->receiver.ask = false; return; }
    ++m->receiver.resets;
    close_output(m);
    (void)open_output(m);
}

/* The kernel counts its hotplug events. Reading the counter enters no driver. */
static void *keep_monitor(void *context)
{
    RKMonitor *m = context;
    unsigned seen = 0, now = 0;
    int settle = 0, bad = 0;
    bool first = true;
    pthread_mutex_lock(&m->lock);
    while (!m->stop) {
        const bool asked = m->wish.active && !m->wish.done;
        pthread_mutex_unlock(&m->lock);
        if (asked) {
            const int rc = change_output(m);
            fprintf(stderr, "RK_SCANOUT_CONFIGURE connector=%s mode=%ux%u@%u status=%d\n", m->wish.name, m->wish.mode[0],
                    m->wish.mode[1], m->wish.mode[2], rc);
            pthread_mutex_lock(&m->lock);
            m->wish.status = rc;
            m->wish.done = true;
            pthread_cond_broadcast(&m->changed);
            pthread_mutex_unlock(&m->lock);
            bad = m->receiver.resets = 0;
        }
        (void)ready_kms_generation_v1(&now);
        if (now != seen && !first) settle = 3; /* a monitor that wakes sends several */
        seen = now;
        if (rk_scanout_lost(m->scanout) && m->output.version) { close_output(m); settle = 4; }
        if (first || (settle && !--settle)) {
            if (!m->output.version) { m->receiver.resets = 0; (void)open_output(m); }
            else {
                const int status = ready_kms_status_v1(&m->output, 1);
                fprintf(stderr, "RK_SCANOUT_HOTPLUG generation=%u status=%d\n", now, status);
                if (status <= 0) {
                    close_output(m);
                    if (status == -ESTALE) settle = 3; /* another sink on this connector */
                } else { bad = 1; ask_receiver(m); }
            }
        } else if (bad && m->output.version) {
            /* Connected, but the link did not come back by itself: set the mode again. */
            bad = ready_kms_status_v1(&m->output, 0) == 1 ? bad + 1 : 0;
            if (bad > 12) { close_output(m); (void)open_output(m); bad = 0; }
        }
        if (m->output.version) follow_receiver(m);
        first = false;
        pthread_mutex_lock(&m->lock);
        m->tried = true;
        pthread_cond_broadcast(&m->changed);
        struct timespec next;
        clock_gettime(CLOCK_REALTIME, &next);
        next.tv_nsec += 250000000;
        if (next.tv_nsec >= 1000000000) { next.tv_nsec -= 1000000000; ++next.tv_sec; }
        if (!m->stop && !(m->wish.active && !m->wish.done)) (void)pthread_cond_timedwait(&m->changed, &m->lock, &next);
    }
    pthread_mutex_unlock(&m->lock);
    close_output(m);
    return NULL;
}

static uint32_t number(const char **text)
{
    uint32_t value = 0;
    while (**text >= '0' && **text <= '9' && value < 100000000) value = value * 10 + (uint32_t)(*(*text)++ - '0');
    return value;
}

__attribute__((visibility("default"))) RKMonitor *ready_scanout_open_v1(void)
{
    RKMonitor *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    pthread_mutex_init(&m->lock, NULL);
    pthread_cond_init(&m->changed, NULL);
    const char *name = getenv("READY_DISPLAY_CONNECTOR"), *mode = getenv("READY_DISPLAY_MODE");
    if (name) strlcpy(m->name, name, sizeof(m->name));
    for (unsigned i = 0; mode && i < 3; ++i) {
        m->mode[i] = number(&mode);
        if (i < 2 && *mode) ++mode;
    }
    if (mode && m->mode[2] < 1000) {
        /* Hertz, with up to three decimals when one exact rate is meant. */
        m->rounded = *mode != '.';
        uint32_t digit = 100;
        m->mode[2] *= 1000;
        while (!m->rounded && *++mode >= '0' && *mode <= '9') { m->mode[2] += (uint32_t)(*mode - '0') * digit; digit /= 10; }
    }
    if (!m->mode[1] || !m->mode[2]) memset(m->mode, 0, sizeof(m->mode));
    ready_display_library_link(1);
    m->scanout = rk_scanout_create(import_image, forget_files, NULL);
    if (m->scanout) rk_scanout_configurable(m->scanout, ask_output, m);
    if (m->scanout) rk_scanout_color_probe(m->scanout, ready_kms_color_v1);
    if (m->scanout) rk_scanout_hdr_probe(m->scanout, ready_kms_hdr_v1);
    if (m->scanout) rk_scanout_tearing(m->scanout, ready_kms_immediate_v1);
    if (!m->scanout || pthread_create(&m->thread, NULL, keep_monitor, m)) {
        if (m->scanout) rk_scanout_destroy(m->scanout);
        free(m);
        return NULL;
    }
    pthread_mutex_lock(&m->lock);
    while (!m->tried) pthread_cond_wait(&m->changed, &m->lock);
    pthread_mutex_unlock(&m->lock);
    return m;
}

__attribute__((visibility("default"))) RKScanout *ready_scanout_service_v1(RKMonitor *m)
{
    return m ? m->scanout : NULL;
}

__attribute__((visibility("default"))) void ready_scanout_close_v1(RKMonitor *m)
{
    if (!m) return;
    pthread_mutex_lock(&m->lock);
    m->stop = true;
    pthread_cond_broadcast(&m->changed);
    pthread_mutex_unlock(&m->lock);
    pthread_join(m->thread, NULL);
    rk_scanout_destroy(m->scanout);
    ready_display_library_link(0);
    free(m);
}
