/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * What the owner does when an HDMI monitor does not show the mode it was given:
 * a synthetic receiver, without a kernel. One call of tick() is 250 ms. */
#include "../SharedLKL/ScanoutOwner.c"
#include <assert.h>

static ready_display_state receiver;
static int opened, closed, asked, scrambled, status, mode_lock; /* mode_lock: the receiver locks on a fresh mode */
static const char *connected = "HDMI-A-1";
static const uint32_t offered[4][3] = {{3840, 2160, 60000}, {2560, 1440, 59951}, {2560, 1440, 119576}, {2560, 1440, 143995}};
static bool late; /* some monitors list their highest rate after the first picture */

int ready_kms_connectors_v1(ready_display_state *out, unsigned capacity, int refresh)
{
    (void)capacity; (void)refresh;
    *out = (ready_display_state){.connected = 1};
    strlcpy(out->name, connected, sizeof(out->name));
    return 1;
}
int ready_display_library_kms_modes_v1(const char *name, uint32_t (*modes)[3], unsigned capacity)
{
    (void)name; (void)capacity;
    memcpy(modes, offered, sizeof(offered));
    return late ? 4 : 3;
}
static void close_context(void *context) { (void)context; }
int ready_display_library_kms_open_mode_v1(const char *name, uint32_t w, uint32_t h, uint32_t hz, ReadyKmsOutput *output)
{
    (void)w; (void)h; (void)hz;
    assert(!strcmp(name, connected));
    ++opened;
    output->close = close_context;
    if (mode_lock && receiver.awake == 1) receiver.locked = 1;
    return 0;
}
int ready_display_library_kms_size_v1(const char *name, uint32_t (*size)[2]) { (void)name; (void)size; return -1; }
int ready_kms_off_v1(const ReadyKmsOutput *output) { (void)output; ++closed; return 0; }
int ready_kms_status_v1(const ReadyKmsOutput *output, int refresh) { (void)output; (void)refresh; return status; }
int ready_kms_scrambled_v1(const ReadyKmsOutput *output) { (void)output; return scrambled; }
unsigned ready_linux_gpu_display_states_v1(ready_display_state *out, unsigned capacity, int ddcci)
{
    assert(capacity && !ddcci);
    ++asked;
    *out = receiver;
    return 1;
}
void rk_scanout_describe(RKScanout *s, const ReadyScanoutOutputs *offer) { (void)s; assert(offer->mode_count == (late ? 4 : 3)); }
void rk_scanout_output(RKScanout *s, const ReadyKmsOutput *output, uint32_t hz) { (void)s; (void)output; (void)hz; }
int ready_kms_generation_v1(unsigned *g) { *g = 0; return 0; }
int ready_kms_immediate_v1(const ReadyKmsOutput *o, uint32_t f, int s) { (void)o; (void)f; (void)s; abort(); }
void ready_display_library_link(int on) { (void)on; }
RKScanout *rk_scanout_create(RKScanoutImport import, RKScanoutForget forget, void *context) { (void)import; (void)forget; (void)context; abort(); }
void rk_scanout_destroy(RKScanout *s) { (void)s; }
void rk_scanout_configurable(RKScanout *s, int (*ask)(void *, const char *, const uint32_t[3]), void *c) { (void)s; (void)ask; (void)c; }
void rk_scanout_tearing(RKScanout *s, int (*immediate)(const ReadyKmsOutput *, uint32_t, int)) { (void)s; (void)immediate; }
bool rk_scanout_lost(RKScanout *s) { (void)s; return false; }
long lkl_syscall(long number, long *arg) { (void)number; (void)arg; abort(); }

static RKMonitor m;
static void tick(int count) { while (count--) if (m.output.version) follow_receiver(&m); }
static void start(int awake, int locked)
{
    m = (RKMonitor){0};
    receiver = (ready_display_state){.kind = READY_DISPLAY_KIND_HDMI, .connected = 1, .awake = awake, .locked = locked};
    strlcpy(receiver.name, connected, sizeof(receiver.name));
    status = 2;
    scrambled = 1;
    mode_lock = 0;
    assert(open_output(&m));
    opened = closed = asked = 0;
}

int main(void)
{
    /* The usual start: dark for a moment, then steady. Nobody asks it again. */
    start(1, 0);
    tick(4);
    receiver.locked = 1;
    tick(8);
    const int settled = asked;
    tick(400);
    assert(asked == settled && asked <= 6 && !opened && !closed);

    /* A hotplug that lost the scrambling: one fresh mode brings the picture back. */
    receiver.locked = 0;
    mode_lock = 1;
    ask_receiver(&m);
    tick(12);
    assert(!opened);
    tick(12);
    assert(opened == 1 && closed == 1 && !m.receiver.ask && !m.receiver.resets);

    /* Asleep or on another input: no modes. When it wakes, a fresh one. */
    start(0, -1);
    tick(400);
    assert(!opened && asked <= 51 && m.receiver.ask);
    receiver.awake = 1;
    receiver.locked = 0;
    mode_lock = 1;
    tick(40);
    assert(opened == 1 && !m.receiver.ask);

    /* A receiver that never reports a lock gets two modes, not a flashing screen. */
    start(1, 0);
    tick(4000);
    assert(opened == 2 && closed == 2 && !m.receiver.ask);

    /* Before the first picture nothing is wrong. Without an answer, or with a mode
     * that needs no scrambling, nothing is known. */
    start(1, 0);
    status = 1;
    tick(400);
    assert(!opened && !asked);
    start(-1, -1);
    tick(400);
    assert(!opened && asked == 1);
    start(1, 0);
    scrambled = 0;
    ask_receiver(&m);
    tick(400);
    assert(!opened && !asked);

    /* "Automatic" leaves an output that is no longer there. A name is an order. */
    m = (RKMonitor){.name = "DP-2"};
    assert(!open_output(&m) && change_output(&m) == 0 && !strcmp(m.open_name, "HDMI-A-1"));
    m = (RKMonitor){.name = "DP-2", .wish = {.name = "DP-2"}};
    assert(change_output(&m) == -LKL_EINVAL && !m.output.version);

    /* The rate asked for is not there yet: the size stays. A size that is not there: the native one. */
    m = (RKMonitor){.mode = {2560, 1440, 144000}, .rounded = true};
    assert(open_output(&m) && m.open_mode[0] == 2560 && m.open_mode[2] == 119576);
    late = true;
    assert(open_output(&m) && m.open_mode[2] == 143995);
    m = (RKMonitor){.mode = {1920, 1080, 60000}};
    assert(open_output(&m) && m.open_mode[0] == 3840);
    puts("Passed HDMI lock, lost scrambling, sleep, silent receivers, limits, the automatic output and late modes");
    return 0;
}
