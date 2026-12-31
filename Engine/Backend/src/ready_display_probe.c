/* SPDX-License-Identifier: MIT
 * READY_HDMI_PROBE=<delay_s>[:<samples>]: what the monitor itself reports about the
 * signal it gets from the GPU, read over the display cable's DDC bus (the I2C
 * adapters the stock driver registers; Linux i2c-dev inside LKL). Diagnostics only,
 * read-only towards the monitor:
 *   - i2c adapters and which of them answer as a monitor's EDID (0x50);
 *   - HDMI SCDC (0x54): sink version, TMDS configuration and scrambler status, FRL
 *     configuration, status flags (clock detected, lanes locked, FLT ready) and the
 *     character error counters, once a second;
 *   - DDC/CI (0x37) "Get VCP feature" for the active input (0x60) and power mode
 *     (0xD6); a query, it changes nothing.
 * A monitor on DisplayPort answers EDID and DDC/CI but has no SCDC.
 * On NVIDIA it also asks the driver (RM, NV04_DISPLAY_COMMON controls, read-only) how each
 * output is wired according to the board's VBIOS: connector type, output resource and protocol,
 * whether the encoder is on the GPU or on the board (an external chip), DFP flags, the DDC port
 * and the connect state. */
#include "ready_display_probe.h"
#include "ready_gpu_led.h"
#include "ready_gpu_tuning.h"
#include "ready_host_format.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define I2C_RDWR 0x0707
#define I2C_M_RD 0x0001

struct i2c_msg { uint16_t addr, flags, len; uint8_t *buf; };
struct i2c_rdwr_ioctl_data { struct i2c_msg *msgs; uint32_t nmsgs; };

static struct {
    pthread_t thread;
    bool running;
    atomic_bool stop;
    unsigned delay_s, samples;
} probe;

static bool stopping(unsigned ms)
{
    for (unsigned waited = 0; waited < ms; waited += 50) {
        if (atomic_load(&probe.stop)) return true;
        usleep(50000);
    }
    return atomic_load(&probe.stop);
}

/* Write OFFSET (one byte) then read LENGTH bytes from ADDRESS. */
static long read_at(long fd, uint16_t address, uint8_t offset, uint8_t *data, uint16_t length)
{
    struct i2c_msg msgs[2] = {{address, 0, 1, &offset}, {address, I2C_M_RD, length, data}};
    struct i2c_rdwr_ioctl_data call = {msgs, 2};
    return ready_linux_ioctl(fd, I2C_RDWR, &call);
}

static long transfer(long fd, uint16_t address, uint16_t flags, uint8_t *data, uint16_t length)
{
    struct i2c_msg msg = {address, flags, length, data};
    struct i2c_rdwr_ioctl_data call = {&msg, 1};
    return ready_linux_ioctl(fd, I2C_RDWR, &call);
}

static void hex(char *out, size_t size, const uint8_t *data, size_t length)
{
    size_t used = 0;
    for (size_t i = 0; i < length && used + 4 < size; ++i)
        used += (size_t)ready_host_snprintf(out + used, size - used, "%s%02x", i ? " " : "", data[i]);
}

static void scdc_sample(long fd, unsigned bus, unsigned sample)
{
    uint8_t low[0x22] = {0}, frl[0x02] = {0}, status[0x03] = {0}, errors[0x0a] = {0}, update[0x02] = {0};
    const long a = read_at(fd, 0x54, 0x00, low, sizeof(low));
    const long b = read_at(fd, 0x54, 0x30, frl, sizeof(frl));
    const long c = read_at(fd, 0x54, 0x40, status, sizeof(status));
    const long d = read_at(fd, 0x54, 0x50, errors, sizeof(errors));
    const long e = read_at(fd, 0x54, 0x10, update, sizeof(update));
    if (sample == 0) {
        /* Validation of the access itself: raw bytes, the same register read alone, the sink's
         * identification (0xD0.. OUI + ASCII device id), and write-then-read as two transfers. */
        char text[160];
        uint8_t id[16] = {0}, one = 0, two[4] = {0}, offset = 0x40;
        hex(text, sizeof(text), low, 0x22 > 48 ? 48 : 0x22);
        fprintf(stderr, "READY_HDMI_SCDC raw 0x00..0x21 = %s (read %ld)\n", text, a);
        const long r1 = read_at(fd, 0x54, 0xd0, id, sizeof(id));
        hex(text, sizeof(text), id, sizeof(id));
        fprintf(stderr, "READY_HDMI_SCDC raw 0xd0..0xdf = %s (read %ld)\n", text, r1);
        const long r2 = read_at(fd, 0x54, 0x01, &one, 1);
        fprintf(stderr, "READY_HDMI_SCDC single 0x01 = %02x (read %ld)\n", one, r2);
        const long w = transfer(fd, 0x54, 0, &offset, 1);
        const long r3 = transfer(fd, 0x54, I2C_M_RD, two, sizeof(two));
        fprintf(stderr, "READY_HDMI_SCDC split write(0x40)=%ld read=%ld data=%02x %02x %02x %02x\n", w, r3, two[0], two[1], two[2], two[3]);
        uint8_t edid[8] = {0};
        const long r4 = read_at(fd, 0x50, 0x08, edid, sizeof(edid));
        hex(text, sizeof(text), edid, sizeof(edid));
        fprintf(stderr, "READY_HDMI_SCDC edid at offset 8 = %s (read %ld; offset honoured if this is not 00 ff ff ff ff ff ff 00)\n", text, r4);
    }
    if (a < 0 && c < 0) {
        fprintf(stderr, "READY_HDMI_SCDC bus=%u sample=%u unavailable (%ld %ld)\n", bus, sample, a, c);
        return;
    }
    const uint8_t s0 = status[0];
    fprintf(stderr, "READY_HDMI_SCDC bus=%u sample=%u sink_version=%u source_version=%u tmds_config=0x%02x"
            " (scrambling=%d clock_ratio_1_40=%d) scrambler_status=0x%02x frl_config=0x%02x,0x%02x (rate=%u lanes_ffe=%u)"
            " status=0x%02x,0x%02x,0x%02x (clock_detected=%d ch0_locked=%d ch1_locked=%d ch2_locked=%d lane3_locked=%d flt_ready=%d)"
            " update=0x%02x,0x%02x read=%ld,%ld,%ld,%ld,%ld\n",
            bus, sample, low[0x01], low[0x02], low[0x20], low[0x20] & 1, (low[0x20] >> 1) & 1, low[0x21], frl[0], frl[1],
            frl[0] & 0x0f, (frl[0] >> 4) & 0x0f, status[0], status[1], status[2], s0 & 1, (s0 >> 1) & 1, (s0 >> 2) & 1,
            (s0 >> 3) & 1, (s0 >> 4) & 1, (s0 >> 6) & 1, update[0], update[1], a, b, c, d, e);
    /* Character errors per lane: 15-bit counters, bit 15 = valid. */
    char text[96];
    hex(text, sizeof(text), errors, sizeof(errors));
    fprintf(stderr, "READY_HDMI_SCDC bus=%u sample=%u char_errors_raw=%s ch0=%u%s ch1=%u%s ch2=%u%s\n", bus, sample, text,
            (unsigned)(errors[0] | (errors[1] & 0x7f) << 8), errors[1] & 0x80 ? "" : "(invalid)",
            (unsigned)(errors[2] | (errors[3] & 0x7f) << 8), errors[3] & 0x80 ? "" : "(invalid)",
            (unsigned)(errors[4] | (errors[5] & 0x7f) << 8), errors[5] & 0x80 ? "" : "(invalid)");
}

/* DDC/CI Get VCP Feature (a query: nothing is set). */
static void ddcci_get(long fd, unsigned bus, uint8_t code, const char *what)
{
    uint8_t request[5] = {0x51, 0x82, 0x01, code, 0};
    request[4] = (uint8_t)(0x6e ^ request[0] ^ request[1] ^ request[2] ^ request[3]);
    const long w = transfer(fd, 0x37, 0, request, sizeof(request));
    usleep(50000);
    uint8_t reply[11] = {0};
    const long r = w < 0 ? w : transfer(fd, 0x37, I2C_M_RD, reply, sizeof(reply));
    char text[64];
    hex(text, sizeof(text), reply, sizeof(reply));
    const bool valid = r >= 0 && reply[2] == 0x02 && reply[3] == 0x00 && reply[4] == code;
    fprintf(stderr, "READY_HDMI_DDCCI bus=%u vcp=0x%02x (%s) write=%ld read=%ld reply=%s%s value=%u max=%u\n", bus, code, what, w, r,
            text, valid ? "" : " (no valid answer)", valid ? (unsigned)(reply[8] << 8 | reply[9]) : 0,
            valid ? (unsigned)(reply[6] << 8 | reply[7]) : 0);
}

/* --- NVIDIA RM: how the VBIOS wires each output ---------------------------------------- */
struct nvos21 { uint32_t root, parent, handle, cls; uint64_t params; uint32_t size, status; };
struct nvos54 { uint32_t client, object, cmd, flags; uint64_t params; uint32_t size, status; };
#define NV_ESC_RM_CONTROL 0xc020462aUL
#define NV_ESC_RM_ALLOC 0xc020462bUL

static uint32_t rm_control(long fd, uint32_t client, uint32_t object, uint32_t cmd, void *params, uint32_t size)
{
    struct nvos54 call = {client, object, cmd, 0, (uint64_t)(uintptr_t)params, size, 0};
    const long r = ready_linux_ioctl(fd, NV_ESC_RM_CONTROL, &call);
    return r < 0 ? 0xffff0000u | (uint32_t)(-r) : call.status;
}

static void nvidia_outputs(void)
{
    const long fd = ready_linux_open("/dev/nvidiactl");
    if (fd < 0) { fprintf(stderr, "READY_HDMI_RM open=%ld (not NVIDIA?)\n", fd); return; }
    struct nvos21 root = {0, 0, 0, 0x41 /* NV01_ROOT_CLIENT */, 0, 0, 0};
    long r = ready_linux_ioctl(fd, NV_ESC_RM_ALLOC, &root);
    const uint32_t client = root.handle;
    struct { uint32_t device_id, client_share, target_client, target_device, flags, pad; uint64_t va_size, va_start, va_limit;
             uint32_t va_mode, pad2; } device_params = {0};
    struct nvos21 device = {client, client, 0xcaf00001, 0x80 /* NV01_DEVICE_0 */, (uint64_t)(uintptr_t)&device_params,
                            sizeof(device_params), 0};
    if (r == 0 && root.status == 0) r = ready_linux_ioctl(fd, NV_ESC_RM_ALLOC, &device);
    struct nvos21 display = {client, 0xcaf00001, 0xcaf00002, 0x73 /* NV04_DISPLAY_COMMON */, 0, 0, 0};
    if (r == 0 && device.status == 0) r = ready_linux_ioctl(fd, NV_ESC_RM_ALLOC, &display);
    fprintf(stderr, "READY_HDMI_RM client=0x%x status=0x%x device=0x%x display=0x%x ioctl=%ld\n", client, root.status,
            device.status, display.status, r);
    if (r != 0 || root.status || device.status || display.status) { ready_linux_close(fd); return; }
    struct { uint32_t sub, mask, mask_ddc; } supported = {0};
    uint32_t st = rm_control(fd, client, 0xcaf00002, 0x730107 /* SYSTEM_GET_SUPPORTED */, &supported, sizeof(supported));
    struct { uint32_t sub, flags, mask, retry; } connect = {0, 0, supported.mask, 0};
    const uint32_t cst = rm_control(fd, client, 0xcaf00002, 0x730108 /* SYSTEM_GET_CONNECT_STATE */, &connect, sizeof(connect));
    fprintf(stderr, "READY_HDMI_RM supported=0x%x ddc=0x%x (0x%x) connected=0x%x (0x%x)\n", supported.mask, supported.mask_ddc, st,
            connect.mask, cst);
    for (unsigned bit = 0; bit < 32; ++bit) {
        const uint32_t id = 1u << bit;
        if (!(supported.mask & id)) continue;
        struct { uint32_t sub, display, index, type, protocol, dither_type, dither_algo, location, root_port, dcb_index;
                 uint64_t vbios_address; uint8_t lit_by_vbios, dynamic, pad[6]; } or_info = {.display = id};
        const uint32_t ost = rm_control(fd, client, 0xcaf00002, 0x73028b /* SPECIFIC_OR_GET_INFO */, &or_info, sizeof(or_info));
        struct { uint32_t sub, display, flags, uhbr; } dfp = {.display = id};
        const uint32_t dst = rm_control(fd, client, 0xcaf00002, 0x731140 /* DFP_GET_INFO */, &dfp, sizeof(dfp));
        struct { uint32_t sub, display, flags, ddc_partners, count; struct { uint32_t index, type, location; } data[4];
                 uint32_t platform; } conn = {.display = id};
        const uint32_t nst = rm_control(fd, client, 0xcaf00002, 0x730250 /* SPECIFIC_GET_CONNECTOR_DATA */, &conn, sizeof(conn));
        struct { uint32_t sub, display, comm_port, ddc_port; } i2c = {.display = id};
        const uint32_t ist = rm_control(fd, client, 0xcaf00002, 0x730211 /* SPECIFIC_GET_I2C_PORTID */, &i2c, sizeof(i2c));
        static const char *const or_types[] = {"none", "DAC", "SOR", "PIOR", "?", "DSI"};
        static const char *const signals[] = {"TMDS", "LVDS", "SDI", "DisplayPort", "DSI", "WRBK", "?", "?"};
        fprintf(stderr, "READY_HDMI_RM display=0x%08x connected=%d or=%s%u protocol=%u location=%s dcb=%u lit_by_vbios=%u (0x%x)"
                " dfp_signal=%s hdmi_capable=%u hdmi_allowed=%u link=%u dfp_flags=0x%08x (0x%x)"
                " connector_type=0x%x connector_location=%u connectors=%u platform=%u (0x%x) ddc_port=%u comm_port=%u (0x%x)\n",
                id, !!(connect.mask & id), or_info.type < 6 ? or_types[or_info.type] : "?", or_info.index, or_info.protocol,
                or_info.location == 0 ? "chip" : or_info.location == 1 ? "BOARD(external encoder)" : "?", or_info.dcb_index,
                or_info.lit_by_vbios, ost, signals[dfp.flags & 7], (dfp.flags >> 8) & 1, (dfp.flags >> 14) & 1, (dfp.flags >> 20) & 3,
                dfp.flags, dst, conn.count ? conn.data[0].type : 0xffffffffu, conn.count ? conn.data[0].location : 0, conn.count,
                conn.platform, nst, i2c.ddc_port, i2c.comm_port, ist);
    }
    ready_linux_close(fd); /* the client goes with the descriptor */
}

static void *probe_main(void *unused)
{
    (void)unused;
    if (stopping(probe.delay_s * 1000)) return NULL;
    fprintf(stderr, "READY_HDMI_PROBE begin\n");
    unsigned monitors[8], monitor_count = 0;
    char path[160], name[96];
    for (unsigned bus = 0; bus < 32 && !atomic_load(&probe.stop); ++bus) {
        ready_host_snprintf(path, sizeof(path), "/sys/bus/i2c/devices/i2c-%u/name", bus);
        if (ready_linux_sysfs_read(path, name, sizeof(name)) <= 0) continue;
        name[strcspn(name, "\n")] = 0;
        const long fd = ready_linux_i2c_open(bus);
        uint8_t edid[16] = {0};
        const long r = fd >= 0 ? read_at(fd, 0x50, 0x00, edid, sizeof(edid)) : fd;
        static const uint8_t header[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
        const bool monitor = r >= 0 && !memcmp(edid, header, sizeof(header));
        char text[64];
        hex(text, sizeof(text), edid + 8, 4);
        fprintf(stderr, "READY_HDMI_I2C bus=%u name=\"%s\" open=%ld edid=%ld%s%s\n", bus, name, fd, r,
                monitor ? " monitor manufacturer/product=" : "", monitor ? text : "");
        if (monitor && monitor_count < 8) monitors[monitor_count++] = bus;
        if (fd >= 0) ready_linux_close(fd);
    }
    if (!monitor_count) { fprintf(stderr, "READY_HDMI_I2C no bus answers with an EDID\n"); return NULL; }
    for (unsigned sample = 0; sample < probe.samples && !atomic_load(&probe.stop); ++sample) {
        for (unsigned i = 0; i < monitor_count; ++i) {
            const long fd = ready_linux_i2c_open(monitors[i]);
            if (fd < 0) continue;
            if (sample == 0 || sample + 1 == probe.samples) {
                ddcci_get(fd, monitors[i], 0x60, "input source");
                ddcci_get(fd, monitors[i], 0xd6, "power mode");
            }
            scdc_sample(fd, monitors[i], sample);
            {
                /* READY_HDMI_SCDC_WRITE=<hex>: write TMDS_Config (0x20: bit 0 scrambling, bit 1 clock
                 * ratio 1/40) ourselves, as an HDMI 2.0 source does, then read the sink again. Experiment:
                 * does the picture come when the sink is told what the GPU is sending? */
                const char *force = getenv("READY_HDMI_SCDC_WRITE");
                if (force && *force) {
                    /* A comma list cycles, one value per sample: "01,03,00". */
                    const char *item = force;
                    for (unsigned skip = 0, n = 0; ; ++n) {
                        unsigned count = 1;
                        for (const char *c = force; *c; ++c) count += *c == ',';
                        skip = sample % count;
                        for (unsigned k = 0; k < skip && item; ++k) { item = strchr(item, ','); if (item) ++item; }
                        (void)n;
                        break;
                    }
                    if (!item) item = force;
                    uint8_t version[2] = {0x02, 0x01}, config[2] = {0x20, (uint8_t)strtoul(item, NULL, 16)};
                    const long v = transfer(fd, 0x54, 0, version, sizeof(version));
                    const long w = transfer(fd, 0x54, 0, config, sizeof(config));
                    fprintf(stderr, "READY_HDMI_SCDC bus=%u sample=%u wrote tmds_config=0x%02x source_version=%ld config=%ld\n",
                            monitors[i], sample, config[1], v, w);
                    usleep(300000);
                    scdc_sample(fd, monitors[i], sample);
                }
            }
            ready_linux_close(fd);
        }
        if (stopping(1000)) break;
    }
    nvidia_outputs();
    fprintf(stderr, "READY_HDMI_PROBE done\n");
    return NULL;
}

void ready_display_probe_start(void)
{
    const char *setting = getenv("READY_HDMI_PROBE");
    if (probe.running || !setting || !*setting) return;
    probe.delay_s = (unsigned)atoi(setting);
    const char *colon = strchr(setting, ':');
    probe.samples = colon && atoi(colon + 1) > 0 ? (unsigned)atoi(colon + 1) : 20;
    atomic_store(&probe.stop, false);
    probe.running = pthread_create(&probe.thread, NULL, probe_main, NULL) == 0;
    fprintf(stderr, "READY_HDMI_PROBE delay_s=%u samples=%u started=%d\n", probe.delay_s, probe.samples, probe.running);
}

void ready_display_probe_stop(void)
{
    if (!probe.running) return;
    atomic_store(&probe.stop, true);
    pthread_join(probe.thread, NULL);
    probe.running = false;
}
