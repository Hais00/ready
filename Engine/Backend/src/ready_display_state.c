/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* The real state of each video output, read from the monitor (see ready_display_state.h).
 *
 * NVIDIA: outputs and their DDC port from RM (NV04_DISPLAY_COMMON), SCDC through the stock
 * "NVIDIA i2c adapter" with register transactions (SMBus byte data: one RM transaction, so the
 * firmware's own SCDC polling cannot move the register pointer in between, which plain
 * write-then-read messages suffer from), DPCD through RM's AUX control.
 * Other drivers (amdgpu, stock DRM): connectors from sysfs; HDMI through the connector's DDC bus
 * with the same register transactions; DisplayPort through the connector's AUX node
 * (/dev/drm_dp_auxN, kernel option DRM_DISPLAY_DP_AUX_CHARDEV). */
#include "ready_display_state.h"
#include "ready_gpu_led.h"
#include "ready_gpu_tuning.h"
#include "ready_host_format.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* --- Linux i2c-dev, register transactions ------------------------------------------------ */
#define I2C_SLAVE_FORCE 0x0706
#define I2C_RDWR 0x0707
#define I2C_SMBUS 0x0720
#define I2C_M_RD 0x0001
#define I2C_SMBUS_READ 1
#define I2C_SMBUS_WRITE 0
#define I2C_SMBUS_BYTE_DATA 2
union i2c_smbus_data { uint8_t byte; uint16_t word; uint8_t block[34]; };
struct i2c_smbus_ioctl_data { uint8_t read_write, command; uint32_t size; union i2c_smbus_data *data; };
struct i2c_msg { uint16_t addr, flags, len; uint8_t *buf; };
struct i2c_rdwr_ioctl_data { struct i2c_msg *msgs; uint32_t nmsgs; };

static long reg_read(long fd, uint8_t address, uint8_t reg, uint8_t *value)
{
    long r = ready_linux_ioctl(fd, I2C_SLAVE_FORCE, (void *)(uintptr_t)address);
    if (r < 0) return r;
    union i2c_smbus_data data = {0};
    struct i2c_smbus_ioctl_data call = {I2C_SMBUS_READ, reg, I2C_SMBUS_BYTE_DATA, &data};
    r = ready_linux_ioctl(fd, I2C_SMBUS, &call);
    if (r >= 0) *value = data.byte;
    return r;
}

static long raw_transfer(long fd, uint16_t address, uint16_t flags, uint8_t *data, uint16_t length)
{
    struct i2c_msg msg = {address, flags, length, data};
    struct i2c_rdwr_ioctl_data call = {&msg, 1};
    return ready_linux_ioctl(fd, I2C_RDWR, &call);
}

/* Does the monitor's EDID declare SCDC (HDMI Forum block, CTA extension)? 1 yes, 0 no, -1 unreadable.
 * The EDID memory answers plain offset-then-read transfers (it is not the receiver). */
static int edid_declares_scdc(long fd)
{
    uint8_t offset = 0, base[128] = {0}, ext[128] = {0};
    if (raw_transfer(fd, 0x50, 0, &offset, 1) < 0 || raw_transfer(fd, 0x50, I2C_M_RD, base, sizeof(base)) < 0) return -1;
    static const uint8_t header[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    if (memcmp(base, header, sizeof(header))) return -1;
    if (!base[126]) return 0;
    offset = 128;
    if (raw_transfer(fd, 0x50, 0, &offset, 1) < 0 || raw_transfer(fd, 0x50, I2C_M_RD, ext, sizeof(ext)) < 0) return -1;
    if (ext[0] != 0x02 || ext[2] < 4 || ext[2] > 127) return 0;
    for (unsigned at = 4; at < ext[2];) {
        const unsigned tag = ext[at] >> 5, length = ext[at] & 0x1f;
        if (tag == 3 && length >= 6 && at + 6 < 128 && ext[at + 1] == 0xd8 && ext[at + 2] == 0x5d && ext[at + 3] == 0xc4)
            return (ext[at + 6] & 0x80) != 0; /* SCDC_Present */
        at += 1 + length;
    }
    return 0;
}

/* --- HDMI: SCDC ------------------------------------------------------------------------- */
static void hdmi_state(long fd, ready_display_state *s)
{
    uint8_t version = 0, config = 0, scrambler = 0, frl = 0, st0 = 0, st1 = 0, update = 0;
    const long a = reg_read(fd, 0x54, 0x01, &version);
    if (a < 0) {
        /* No SCDC answer. A monitor whose EDID declares SCDC has its receiver off (standby that
         * powers it down, or another input selected): certain. An HDMI 1.4 / DVI monitor has no
         * return channel at all: unknown. */
        const int declared = edid_declares_scdc(fd);
        s->awake = declared == 1 ? 0 : -1;
        ready_host_snprintf(s->detail, sizeof(s->detail), "scdc=no_answer(%ld) edid_declares_scdc=%d", a, declared);
        return;
    }
    s->awake = 1;
    (void)reg_read(fd, 0x54, 0x10, &update);
    (void)reg_read(fd, 0x54, 0x20, &config);
    (void)reg_read(fd, 0x54, 0x21, &scrambler);
    (void)reg_read(fd, 0x54, 0x31, &frl);
    const long b = reg_read(fd, 0x54, 0x40, &st0);
    (void)reg_read(fd, 0x54, 0x41, &st1);
    const unsigned rate = frl & 0x0f;
    s->frl = rate != 0;
    if (b >= 0) {
        if (rate) {
            /* FRL: lanes 0-2 (rates 1, 2) or 0-3; FLT_ready alone means "waiting for training". */
            const uint8_t need = rate >= 3 ? 0x1e : 0x0e;
            s->locked = (st0 & need) == need;
            s->signal = (st0 & 0x1e) != 0;
        } else {
            s->signal = st0 & 1;                 /* Clock_Detected */
            s->locked = (st0 & 0x0f) == 0x0f;    /* clock and channels 0-2 */
        }
    }
    ready_host_snprintf(s->detail, sizeof(s->detail),
                        "scdc sink_version=%u tmds_config=0x%02x(scrambling=%u ratio_1_40=%u) scrambler_status=%u frl_rate=%u ffe=%u"
                        " status=0x%02x,0x%02x update=0x%02x",
                        version, config, config & 1, (config >> 1) & 1, scrambler & 1, rate, frl >> 4, st0, st1, update);
}

/* --- DDC/CI (optional) ------------------------------------------------------------------ */
/* DDC/CI (VESA): the monitor's own controller answers, not its receiver. The host waits
 * 40 ms after a request before reading and 50 ms after a reply before the next request; some
 * controllers that get requests closer than that stop answering on every channel, the picture
 * included, until their power is removed. Never asked over DisplayPort (see the callers). */
static int ddcci_get(long fd, uint8_t code)
{
    static _Atomic uint64_t last_reply_us;
    struct timespec now_ts;
    clock_gettime(CLOCK_MONOTONIC, &now_ts);
    const uint64_t now = (uint64_t)now_ts.tv_sec * 1000000u + (uint64_t)now_ts.tv_nsec / 1000u, last = atomic_load(&last_reply_us);
    if (last && now - last < 50000) usleep((useconds_t)(50000 - (now - last)));
    uint8_t request[5] = {0x51, 0x82, 0x01, code, 0};
    request[4] = (uint8_t)(0x6e ^ request[0] ^ request[1] ^ request[2] ^ request[3]);
    if (raw_transfer(fd, 0x37, 0, request, sizeof(request)) < 0) return -1;
    usleep(50000);
    uint8_t reply[11] = {0};
    const int got = raw_transfer(fd, 0x37, I2C_M_RD, reply, sizeof(reply));
    clock_gettime(CLOCK_MONOTONIC, &now_ts);
    atomic_store(&last_reply_us, (uint64_t)now_ts.tv_sec * 1000000u + (uint64_t)now_ts.tv_nsec / 1000u);
    if (got < 0) return -1;
    if (reply[2] != 0x02 || reply[3] != 0x00 || reply[4] != code) return -1;
    return reply[8] << 8 | reply[9];
}

/* --- NVIDIA RM --------------------------------------------------------------------------- */
struct nvos21 { uint32_t root, parent, handle, cls; uint64_t params; uint32_t size, status; };
struct nvos54 { uint32_t client, object, cmd, flags; uint64_t params; uint32_t size, status; };
#define NV_ESC_RM_CONTROL 0xc020462aUL
#define NV_ESC_RM_ALLOC 0xc020462bUL
#define NV_DISPLAY 0xcaf10002u
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static bool closed = true; /* no Linux calls before the GPU is up or once its release began */
static long nv_fd = -1;
static uint32_t nv_client;

static uint32_t nv_control(uint32_t cmd, void *params, uint32_t size)
{
    struct nvos54 call = {nv_client, NV_DISPLAY, cmd, 0, (uint64_t)(uintptr_t)params, size, 0};
    const long r = ready_linux_ioctl(nv_fd, NV_ESC_RM_CONTROL, &call);
    return r < 0 ? 0xffff0000u | (uint32_t)(-r) : call.status;
}

static bool nv_open(void)
{
    if (nv_fd >= 0) return true;
    const long fd = ready_linux_open("/dev/nvidiactl");
    if (fd < 0) return false;
    struct nvos21 root = {0, 0, 0, 0x41 /* NV01_ROOT_CLIENT */, 0, 0, 0};
    long r = ready_linux_ioctl(fd, NV_ESC_RM_ALLOC, &root);
    struct { uint32_t device_id, client_share, target_client, target_device, flags, pad; uint64_t va_size, va_start, va_limit;
             uint32_t va_mode, pad2; } device_params = {0};
    struct nvos21 device = {root.handle, root.handle, 0xcaf10001, 0x80 /* NV01_DEVICE_0 */,
                            (uint64_t)(uintptr_t)&device_params, sizeof(device_params), 0};
    if (r == 0 && root.status == 0) r = ready_linux_ioctl(fd, NV_ESC_RM_ALLOC, &device);
    struct nvos21 display = {root.handle, 0xcaf10001, NV_DISPLAY, 0x73 /* NV04_DISPLAY_COMMON */, 0, 0, 0};
    if (r == 0 && device.status == 0) r = ready_linux_ioctl(fd, NV_ESC_RM_ALLOC, &display);
    if (r != 0 || root.status || device.status || display.status) { ready_linux_close(fd); return false; }
    nv_fd = fd;
    nv_client = root.handle;
    return true;
}

struct ready_dp_aux {
    uint32_t sub, display;
    uint8_t addr_only, pad[3];
    uint32_t cmd, addr;
    uint8_t data[16];
    uint32_t size, reply, retry_ms;
};

/* DPCD read over AUX (1..16 bytes); the number read, or -1. */
static int nv_dpcd(uint32_t display, uint32_t address, uint8_t *data, unsigned length, uint32_t *reply)
{
    struct ready_dp_aux p = {.display = display, .cmd = 0x8 /* AUX */ | 0x1 /* read */, .addr = address, .size = length - 1};
    const uint32_t status = nv_control(0x731341 /* DP_AUXCH_CTRL */, &p, sizeof(p));
    if (reply) *reply = status ? 0xffff : p.reply;
    if (status || (p.reply & 0xf) != 0 || !p.size || p.size > length) return -1;
    memcpy(data, p.data, p.size);
    return (int)p.size;
}

void ready_nv_dp_source_caps(uint32_t display, uint32_t (*control)(uint32_t, void *, uint32_t));

static int dp_byte(uint32_t display, uint32_t address)
{
    uint8_t value;
    return nv_dpcd(display, address, &value, 1, NULL) == 1 ? value : -1;
}

static int dp_bit(uint32_t display, uint32_t address)
{
    int value = dp_byte(display, address);
    return value < 0 ? -1 : value & 1;
}

/* Send only an MCCS Get VCP Feature request for input select (0x60).
 * I2C-over-AUX targets the selected sink, not the GPU's HDMI DDC bus. */
static int dp_input(uint32_t display)
{
    struct ready_dp_aux query = {.display = display, .cmd = 0, .addr = 0x37,
        .data = {0x51, 0x82, 0x01, 0x60, 0x6e ^ 0x51 ^ 0x82 ^ 0x01 ^ 0x60}, .size = 4};
    if (nv_control(0x731341, &query, sizeof(query)) || (query.reply & 15) || query.size != 5) return -1;
    usleep(50000);
    struct ready_dp_aux readback = {.display = display, .cmd = 1, .addr = 0x37, .size = 10};
    if (nv_control(0x731341, &readback, sizeof(readback)) || (readback.reply & 15) || readback.size != 11) return -1;
    const uint8_t *r = readback.data;
    uint8_t checksum = 0x50;
    for (unsigned i = 0; i < 11; ++i) checksum ^= r[i];
    if (checksum || r[0] != 0x6e || r[1] != 0x88 || r[2] != 2 || r[3] || r[4] != 0x60) return -1;
    return (r[8] << 8) | r[9];
}

/* Read source and sink capabilities once, before committing a mode. */
__attribute__((visibility("default"))) void ready_display_library_dp_caps_v1(uint32_t display)
{
    if (!display || (display & (display - 1))) return;
    pthread_mutex_lock(&lock);
    if (!closed && nv_fd >= 0) {
        ready_nv_dp_source_caps(display, nv_control);
        const int support = dp_bit(display, 0x060);
        const int rev = support == 1 ? dp_byte(display, 0x061) : -1;
        const int fec = dp_bit(display, 0x090);
        /* A DP 1.4 sink can advertise 1.2/HBR2 in its compatibility
         * block. Prefer its extended caps when advertised and readable. */
        const int interval = dp_byte(display, 0x00e);
        const int base_revision = dp_byte(display, 0x000);
        uint8_t extended[3];
        const bool use_extended = interval >= 0 && (interval & 0x80) &&
            nv_dpcd(display, 0x2200, extended, sizeof(extended), NULL) == 3 &&
            extended[0] >= base_revision;
        const int rate = use_extended ? extended[1] : dp_byte(display, 0x001);
        const int lanes = use_extended ? extended[2] : dp_byte(display, 0x002);
        fprintf(stderr, "READY_DISPLAY_LIBRARY DP sink dsc=%d rev=%d.%d fec=%d caps=%s rate_code=%d lanes=%d\n",
                support, rev < 0 ? -1 : rev & 15, rev < 0 ? -1 : rev >> 4, fec,
                use_extended ? "extended" : "base", rate, lanes < 0 ? -1 : lanes & 31);
        if (getenv("READY_DISPLAY_READ_INPUT"))
            fprintf(stderr, "READY_DISPLAY_LIBRARY DP input_vcp=%d\n", dp_input(display));
    }
    pthread_mutex_unlock(&lock);
}

/* Decoder enable and FEC readiness are independent of advertised support.
 * Log enable first so a later stalled transfer cannot hide the measurement. */
__attribute__((visibility("default"))) void ready_display_library_dp_compression_v1(uint32_t display)
{
    if (!display || (display & (display - 1))) return;
    pthread_mutex_lock(&lock);
    if (!closed && nv_fd >= 0) {
        fprintf(stderr, "READY_DISPLAY_LIBRARY DP DSC enabled=%d\n", dp_bit(display, 0x160));
        const int ready = dp_bit(display, 0x120);
        const int supported = dp_bit(display, 0x060);
        fprintf(stderr, "READY_DISPLAY_LIBRARY DP DSC supported=%d fec_ready=%d\n", supported, ready);
    }
    pthread_mutex_unlock(&lock);
}

/* Only for the selected NVIDIA DP receiver, before establishing a mode.
 * DP 1.1+ SET_POWER via NV0073_CTRL_CMD_DP_AUXCH_CTRL (620.85.02).
 * D3 can still answer AUX. Preserve the unrelated bits, request D0 once
 * and confirm the reply. Monitoring and enumeration remain read-only. */
__attribute__((visibility("default"))) int ready_display_library_wake_dp_v1(uint32_t display)
{
    uint8_t rev = 0, power = 0;
    int result = -1;
    if (!display || (display & (display - 1))) return -1;
    pthread_mutex_lock(&lock);
    if (closed || nv_fd < 0 || nv_dpcd(display, 0x000, &rev, 1, NULL) != 1 || rev < 0x11 ||
        nv_dpcd(display, 0x600, &power, 1, NULL) != 1) goto done;
    if ((power & 7) == 1) { result = 0; goto done; }
    if ((power & 7) != 2 && (power & 7) != 5) goto done;
    result = -2; /* The receiver was asleep. Require an acknowledged D0. */
    struct ready_dp_aux request = {.display = display, .cmd = 0x8, .addr = 0x600,
                                   .data = {(uint8_t)((power & ~7u) | 1)}, .size = 0};
    if (nv_control(0x731341, &request, sizeof(request)) || (request.reply & 15) || request.size != 1)
        goto done;
    usleep(2000);
    if (nv_dpcd(display, 0x600, &power, 1, NULL) == 1 && (power & 7) == 1) result = 1;
done:
    pthread_mutex_unlock(&lock);
    return result;
}

/* DPCD values -> state. SET_POWER 1 = D0 (on), 2 = D3 (the sink keeps only AUX alive). */
static void dp_decode(ready_display_state *s, uint8_t rev, uint8_t power, const uint8_t set[2], const uint8_t status[4], int got)
{
    s->awake = 1;
    const unsigned lanes = set[1] & 0x1f;
    /* A sink in D3 can still answer AUX and retain the previous lane status. */
    if ((power & 7) == 2 || (power & 7) == 5) {                      /* D3 or D3 AUX on */
        s->signal = 0;
        s->locked = 0;
    } else if (got == 4 && lanes) {
        const unsigned all = status[0] | (unsigned)status[1] << 8;
        const unsigned mask = lanes >= 4 ? 0x7777 : lanes == 2 ? 0x0077 : 0x0007;
        s->signal = (all & (mask & 0x1111)) != 0;                       /* clock recovery on some lane */
        s->locked = ready_dp_stream_locked(lanes, status);
    } else if (got == 4) {
        s->signal = 0;
        s->locked = 0;
    }
    ready_host_snprintf(s->detail, sizeof(s->detail),
                        "dpcd rev=0x%02x power=%u link_bw=0x%02x lanes=%u lane_status=0x%02x,0x%02x align=0x%02x sink_status=0x%02x",
                        rev, power & 7, set[0], lanes, status[0], status[1], status[2], status[3]);
}

static void dp_state(uint32_t display, ready_display_state *s)
{
    uint8_t rev = 0, power = 0, set[2] = {0}, status[4] = {0};
    uint32_t reply = 0;
    if (nv_dpcd(display, 0x000, &rev, 1, &reply) != 1) {
        s->awake = 0;
        ready_host_snprintf(s->detail, sizeof(s->detail), "dpcd=no_answer(reply=0x%x)", reply);
        return;
    }
    (void)nv_dpcd(display, 0x600, &power, 1, NULL);          /* SET_POWER */
    (void)nv_dpcd(display, 0x100, set, 2, NULL);             /* LINK_BW_SET, LANE_COUNT_SET */
    const int got = nv_dpcd(display, 0x202, status, 4, NULL); /* LANE0_1, LANE2_3, ALIGN, SINK_STATUS */
    dp_decode(s, rev, power, set, status, got);
}

/* Stock DRM: the connector's AUX node (CONFIG_DRM_DISPLAY_DP_AUX_CHARDEV), DPCD address = file offset. */
static long drm_dp_aux_open(const char *connector)
{
    char path[160], text[32];
    for (unsigned n = 0; n < 16; ++n) {
        ready_host_snprintf(path, sizeof(path), "/sys/class/drm/%s/drm_dp_aux%u/dev", connector, n);
        if (ready_linux_sysfs_read(path, text, sizeof(text)) <= 0) continue;
        ready_host_snprintf(path, sizeof(path), "/dev/drm_dp_aux%u", n);
        return ready_linux_open_readonly(path);
    }
    return -1;
}

static int drm_dp_bit(long fd, unsigned offset)
{
    uint8_t value;
    return ready_linux_pread(fd, &value, 1, offset) == 1 ? value & 1 : -1;
}

/* AMD DC registers one AUX character device under the DRM connector.
 * Use its name, never an NVIDIA RM display mask or a guessed AUX index.
 * Only the diagnostic path calls this, after a commit or stable rebind. */
__attribute__((visibility("default"))) void ready_display_library_drm_dp_compression_v1(const char *name)
{
    if (!name || strncmp(name, "DP-", 3) || !name[3] || strlen(name) >= 48 ||
        strspn(name + 3, "0123456789") != strlen(name + 3)) return;
    char connector[64];
    ready_host_snprintf(connector, sizeof(connector), "card0-%s", name);
    int supported = -1, enabled = -1, fec = -1, ready = -1;
    pthread_mutex_lock(&lock);
    const long fd = closed ? -1 : drm_dp_aux_open(connector);
    if (fd >= 0) {
        supported = drm_dp_bit(fd, 0x060); /* DSC_SUPPORT */
        enabled = drm_dp_bit(fd, 0x160);   /* DSC_ENABLE */
        fec = drm_dp_bit(fd, 0x090);       /* FEC_CAPABILITY */
        ready = drm_dp_bit(fd, 0x120);     /* FEC_CONFIGURATION */
        ready_linux_close(fd);
    }
    pthread_mutex_unlock(&lock);
    fprintf(stderr, "READY_DISPLAY_LIBRARY DP DSC connector=%s supported=%d enabled=%d fec=%d fec_ready=%d\n",
            name, supported, enabled, fec, ready);
}

static void drm_dp_state(const char *connector, ready_display_state *s)
{
    const long fd = drm_dp_aux_open(connector);
    if (fd < 0) {
        ready_host_snprintf(s->detail, sizeof(s->detail), "DisplayPort AUX unavailable for %s (%ld)", connector, fd);
        return;
    }
    uint8_t rev = 0, power = 0, set[2] = {0}, status[4] = {0};
    const long a = ready_linux_pread(fd, &rev, 1, 0x000);
    if (a != 1) {
        s->awake = 0;
        ready_host_snprintf(s->detail, sizeof(s->detail), "dpcd=no_answer(%ld)", a);
    } else {
        (void)ready_linux_pread(fd, &power, 1, 0x600);
        (void)ready_linux_pread(fd, set, 2, 0x100);
        const long got = ready_linux_pread(fd, status, 4, 0x202);
        dp_decode(s, rev, power, set, status, (int)got);
    }
    ready_linux_close(fd);
}

/* During DP link training NV0073 SYSTEM_GET_CONNECT_STATE with default
 * flags performs detection on *every* supported connector. Once the output
 * has an identity, use only its AUX channel. Do not query EDID or DDC/CI. */
__attribute__((visibility("default"))) void ready_display_library_dp_link_v1(ready_display_state *s)
{
    if (!s || s->kind != READY_DISPLAY_KIND_DISPLAYPORT || !s->id || (s->id & (s->id - 1))) return;
    pthread_mutex_lock(&lock);
    s->awake = s->signal = s->locked = -1;
    if (!closed && nv_fd >= 0) dp_state(s->id, s);
    s->connected = s->awake == 1;
    pthread_mutex_unlock(&lock);
}

/* The i2c-dev bus of the stock adapter for RM's DDC port (adapters are named by port index). */
static long nv_ddc_bus(uint32_t ddc_port)
{
    char path[96], name[96], want[40];
    ready_host_snprintf(want, sizeof(want), "NVIDIA i2c adapter %u ", ddc_port ? ddc_port - 1 : 0);
    for (unsigned bus = 0; bus < 32; ++bus) {
        ready_host_snprintf(path, sizeof(path), "/sys/bus/i2c/devices/i2c-%u/name", bus);
        if (ready_linux_sysfs_read(path, name, sizeof(name)) <= 0) continue;
        if (!strncmp(name, want, strlen(want))) return ready_linux_i2c_open(bus);
    }
    return -1;
}

static unsigned nvidia_states(ready_display_state *out, unsigned capacity, int ddcci)
{
    if (!nv_open()) return 0;
    struct { uint32_t sub, mask, mask_ddc; } supported = {0};
    if (nv_control(0x730107 /* SYSTEM_GET_SUPPORTED */, &supported, sizeof(supported))) return 0;
    struct { uint32_t sub, flags, mask, retry; } connect = {0, 0, supported.mask, 0};
    if (nv_control(0x730108 /* SYSTEM_GET_CONNECT_STATE */, &connect, sizeof(connect))) return 0;
    unsigned count = 0;
    for (unsigned bit = 0; bit < 32 && count < capacity; ++bit) {
        const uint32_t id = 1u << bit;
        if (!(connect.mask & id)) continue;
        ready_display_state *s = &out[count++];
        *s = (ready_display_state){.id = id, .connected = 1, .awake = -1, .signal = -1, .locked = -1, .frl = -1,
                                   .power_mode = -1, .input = -1};
        struct { uint32_t sub, display, index, type, protocol, dither_type, dither_algo, location, root_port, dcb_index;
                 uint64_t vbios_address; uint8_t lit_by_vbios, dynamic, pad[6]; } or_info = {.display = id};
        (void)nv_control(0x73028b /* SPECIFIC_OR_GET_INFO */, &or_info, sizeof(or_info));
        struct { uint32_t sub, display, comm_port, ddc_port; } i2c = {.display = id};
        (void)nv_control(0x730211 /* SPECIFIC_GET_I2C_PORTID */, &i2c, sizeof(i2c));
        const bool dp = or_info.protocol == 8 || or_info.protocol == 9;
        s->kind = dp ? READY_DISPLAY_KIND_DISPLAYPORT : READY_DISPLAY_KIND_HDMI;
        ready_host_snprintf(s->name, sizeof(s->name), "%s ddc=%u id=0x%x", dp ? "dp" : "hdmi", i2c.ddc_port, id);
        long bus = -1;
        if (dp) dp_state(id, s);
        else if ((bus = nv_ddc_bus(i2c.ddc_port)) >= 0) hdmi_state(bus, s);
        else ready_host_snprintf(s->detail, sizeof(s->detail), "no i2c bus for ddc port %u", i2c.ddc_port);
        /* DisplayPort: DPCD says whether the receiver is awake; DDC/CI would go to the monitor's
         * controller over AUX on every call (2026-12-18: a 4K DP monitor went black until its
         * power was removed after repeated sessions). */
        if (ddcci && !dp) {
            if (bus < 0) bus = nv_ddc_bus(i2c.ddc_port);
            if (bus >= 0) {
                s->power_mode = ddcci_get(bus, 0xd6);
                s->input = ddcci_get(bus, 0x60);
            }
        }
        if (bus >= 0) ready_linux_close(bus);
    }
    return count;
}

/* --- stock DRM drivers (amdgpu, ...) ------------------------------------------------------ */
static unsigned drm_states(ready_display_state *out, unsigned capacity, int ddcci)
{
    static const char *const kinds[] = {"HDMI-A", "DP", "DVI-D", "DVI-I", "eDP"};
    unsigned count = 0;
    char path[128], text[64];
    for (unsigned k = 0; k < sizeof(kinds) / sizeof(kinds[0]); ++k)
        for (unsigned n = 1; n <= 8 && count < capacity; ++n) {
            ready_host_snprintf(path, sizeof(path), "/sys/class/drm/card0-%s-%u/status", kinds[k], n);
            if (ready_linux_sysfs_read(path, text, sizeof(text)) <= 0 || strncmp(text, "connected", 9)) continue;
            ready_display_state *s = &out[count++];
            const bool dp = !strcmp(kinds[k], "DP") || !strcmp(kinds[k], "eDP");
            *s = (ready_display_state){.id = k << 8 | n, .kind = dp ? READY_DISPLAY_KIND_DISPLAYPORT : READY_DISPLAY_KIND_HDMI,
                                       .connected = 1, .awake = -1, .signal = -1, .locked = -1, .frl = -1,
                                       .power_mode = -1, .input = -1};
            ready_host_snprintf(s->name, sizeof(s->name), "%s-%u", kinds[k], n);
            /* The connector's DDC bus: the i2c adapter that answers with an EDID and, for HDMI, SCDC. */
            for (unsigned bus = 0; bus < 32 && !dp; ++bus) {
                ready_host_snprintf(path, sizeof(path), "/sys/class/drm/card0-%s-%u/ddc/i2c-dev/i2c-%u/name", kinds[k], n, bus);
                if (ready_linux_sysfs_read(path, text, sizeof(text)) <= 0) continue;
                const long fd = ready_linux_i2c_open(bus);
                if (fd < 0) break;
                hdmi_state(fd, s);
                if (ddcci) { s->power_mode = ddcci_get(fd, 0xd6); s->input = ddcci_get(fd, 0x60); }
                ready_linux_close(fd);
                break;
            }
            if (dp) {
                char connector[40];
                ready_host_snprintf(connector, sizeof(connector), "card0-%s-%u", kinds[k], n);
                drm_dp_state(connector, s); /* DPCD only: no DDC/CI over DisplayPort (see ddcci_get) */
            }
        }
    return count;
}

/* With nvidia-drm the monitor is driven through DRM connectors (HDMI-A-1, DP-2...)
 * while SCDC, DPCD and DDC/CI still come from the driver's own display controls.
 * nvidia-drm creates a connector for every physical output, so the numbers are
 * not those of the connected outputs. Both lists follow the hardware order: the
 * n-th connected NVIDIA output of a kind is the n-th connected DRM connector of
 * that kind. */
static void name_nvidia_drm_connectors(ready_display_state *states, unsigned count)
{
    for (int dp = 0; dp <= 1; ++dp) {
        char names[8][24];
        unsigned found = 0;
        for (unsigned n = 1; n <= 8 && found < 8; ++n) {
            char path[96], text[32];
            ready_host_snprintf(names[found], sizeof(names[found]), "%s-%u", dp ? "DP" : "HDMI-A", n);
            ready_host_snprintf(path, sizeof(path), "/sys/class/drm/card0-%s/status", names[found]);
            if (ready_linux_sysfs_read(path, text, sizeof(text)) > 0 && !strncmp(text, "connected", 9)) ++found;
        }
        unsigned next = 0;
        for (unsigned i = 0; i < count && next < found; ++i) {
            ready_display_state *s = &states[i];
            if ((s->kind == READY_DISPLAY_KIND_DISPLAYPORT) != (dp != 0)) continue;
            ready_host_snprintf(s->name, sizeof(s->name), "%s", names[next++]);
        }
    }
}

unsigned ready_linux_gpu_display_states_v1(ready_display_state *out, unsigned capacity, int ddcci)
{
    if (!out || !capacity) return 0;
    pthread_mutex_lock(&lock);
    unsigned count = 0;
    if (!closed) {
        count = nvidia_states(out, capacity, ddcci);
        if (!count && nv_fd < 0) count = drm_states(out, capacity, ddcci);
        else if (count) name_nvidia_drm_connectors(out, count);
    }
    pthread_mutex_unlock(&lock);
    return count;
}

void ready_display_state_log(const char *what, int ddcci)
{
    ready_display_state states[8];
    const unsigned count = ready_linux_gpu_display_states_v1(states, 8, ddcci);
    if (!count) fprintf(stderr, "READY_DISPLAY_STATE %s outputs=0\n", what ? what : "");
    for (unsigned i = 0; i < count; ++i) {
        const ready_display_state *s = &states[i];
        /* MCCS input codes: 0x0f/0x10 DisplayPort 1/2, 0x11/0x12 HDMI 1/2. */
        const bool input_dp = s->input == 0x0f || s->input == 0x10, input_hdmi = s->input == 0x11 || s->input == 0x12;
        const bool other_input = (s->kind == READY_DISPLAY_KIND_HDMI && input_dp) || (s->kind == READY_DISPLAY_KIND_DISPLAYPORT && input_hdmi);
        const char *summary = other_input ? "other_input_selected" : s->power_mode > 1 ? "panel_asleep" :
                              s->locked == 1 ? "link_locked" : s->awake == 0 ? "asleep_or_other_input" :
                              s->awake == 1 && s->signal == 0 ? "awake_no_signal" : s->awake == 1 ? "awake_not_locked" : "unknown";
        fprintf(stderr, "READY_DISPLAY_STATE %s output=%u/%u %s state=%s awake=%d signal=%d locked=%d frl=%d power_mode=%d input=%d | %s\n",
                what ? what : "", i, count, s->name, summary, s->awake, s->signal, s->locked, s->frl, s->power_mode, s->input, s->detail);
    }
}

/* --- READY_DISPLAY_STATE=<ms> ------------------------------------------------------------- */
static struct { pthread_t thread; bool running; atomic_bool stop; unsigned interval_ms; } watch;

static void *watch_main(void *unused)
{
    (void)unused;
    for (unsigned n = 0; !atomic_load(&watch.stop); ++n) {
        ready_display_state_log("watch", n % 10 == 0);
        for (unsigned waited = 0; waited < watch.interval_ms && !atomic_load(&watch.stop); waited += 50) usleep(50000);
    }
    return NULL;
}

void ready_display_state_start(void)
{
    pthread_mutex_lock(&lock);
    closed = false;
    pthread_mutex_unlock(&lock);
    const char *setting = getenv("READY_DISPLAY_STATE");
    if (watch.running || !setting || atoi(setting) <= 0) return;
    watch.interval_ms = (unsigned)atoi(setting);
    atomic_store(&watch.stop, false);
    watch.running = pthread_create(&watch.thread, NULL, watch_main, NULL) == 0;
}

void ready_display_state_stop(void)
{
    if (watch.running) {
        atomic_store(&watch.stop, true);
        pthread_join(watch.thread, NULL);
        watch.running = false;
    }
    pthread_mutex_lock(&lock);
    closed = true; /* callers in other threads (the present layer's link guard) get "no outputs" from now on */
    if (nv_fd >= 0) { ready_linux_close(nv_fd); nv_fd = -1; } /* the RM client goes with the descriptor */
    pthread_mutex_unlock(&lock);
}
