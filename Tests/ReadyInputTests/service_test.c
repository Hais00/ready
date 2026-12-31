// SPDX-License-Identifier: GPL-3.0-only
/* Controller service: decoders against hand-made reports, then the whole service
 * with synthetic and simulated controllers and a second process on the bus.
 *
 *   service_test                       every check
 *   service_test NAME...               golden service bus race swap restart output wizard fuzz simulator path link
 *                                      slots merge switch settle retry socket
 *   service_test latency [seconds]     publication -> another process awake
 *   service_test socket-latency [n]    publication -> read from the socket of the Linux Wine
 */
#include "ready_service_private.h"
#include "ready_input_simulator.h"
#include "ready_input_socket.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/os_sync_wait_on_address.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static int failures, checks;
#define CHECK(condition, ...) do { checks++; if (!(condition)) { failures++; \
    printf("FAIL %s:%d %s  ", __func__, __LINE__, #condition); printf("" __VA_ARGS__); printf("\n"); } } while (0)

static double us(uint64_t ticks) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    return (double)ticks * base.numer / base.denom / 1000.0;
}
static void pause_ms(int ms) { usleep((useconds_t)ms * 1000); }
#define UNTIL(condition, ms) ({ bool ok_ = false; for (int t_ = 0; t_ < (ms) && !(ok_ = (condition)); t_++) pause_ms(1); ok_ || (condition); })

static struct ready_input_bus *open_bus(const char *path) {
    int fd = !strncmp(path, "shm:", 4) ? shm_open(path + 4, O_RDWR) : open(path + 5, O_RDWR);
    if (fd < 0) return NULL;
    struct ready_input_bus *bus = mmap(NULL, sizeof(*bus), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return bus == MAP_FAILED ? NULL : bus;
}

static void le16(uint8_t *p, int v) { p[0] = (uint8_t)v; p[1] = (uint8_t)((unsigned)v >> 8); }
static void le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i); }
/* Bit by bit, independent from the one under test. */
static uint32_t crc(uint8_t seed, const uint8_t *data, size_t size) {
    uint32_t c = ~0u;
    for (size_t i = 0; i <= size; i++) {
        c ^= i ? data[i - 1] : seed;
        for (int b = 0; b < 8; b++) c = c & 1 ? c >> 1 ^ 0xedb88320u : c >> 1;
    }
    return ~c;
}

/* ---- Golden reports ---- */

/* Common part of the DualSense report, from hid-playstation's struct. */
static void dualsense_body(uint8_t *p) {
    const uint8_t head[] = { 0x00, 0xff, 0x80, 0x40, 0x33, 0xff, 0x05, 0x21, 0x91, 0x07 };
    memcpy(p, head, sizeof(head));                  /* sticks, L2 R2, counter, up-right + cross, L1 create R3, PS pad mute */
    const int motion[6] = { 100, -200, 300, 4096, -8192, 1 };
    for (int i = 0; i < 6; i++) le16(p + 15 + 2 * i, motion[i]);
    le32(p + 27, 3000);
    memcpy(p + 32, (const uint8_t[]){ 0x05, 0x80, 0x57, 0x3e, 0x80, 0, 0, 0 }, 8); /* x 0x780, y 0x3e5 */
    p[52] = 0x16;
}

static void golden_dualsense(void) {
    const uint32_t expected = READY_BUTTON_UP | READY_BUTTON_RIGHT | READY_BUTTON_SOUTH | READY_BUTTON_L1 | READY_BUTTON_BACK |
                              READY_BUTTON_R3 | READY_BUTTON_GUIDE | READY_BUTTON_TOUCHPAD | READY_BUTTON_MUTE;
    for (int bluetooth = 0; bluetooth < 2; bluetooth++) {
        ready_decoder d;
        ready_decoder_init(&d, 0x054c, 0x0ce6, bluetooth ? READY_TRANSPORT_BLUETOOTH : READY_TRANSPORT_USB, NULL, 0);
        uint8_t r[78] = { bluetooth ? 0x31 : 0x01, 0x11 };
        dualsense_body(r + 1 + bluetooth);
        if (bluetooth) memcpy(r + 74, (const uint8_t[]){ 0xb9, 0xac, 0xae, 0xb0 }, 4); /* zlib.crc32(a1 + report) */
        size_t size = bluetooth ? 78 : 64;
        CHECK(ready_decoder_input(&d, r, size) == READY_REPORT_INPUT);
        CHECK(d.raw.stick[0] == 0 && d.raw.stick[1] == 255 && d.raw.stick[2] == 128 && d.raw.stick[3] == 64);
        CHECK(d.raw.trigger[0] == 0x3333 && d.raw.trigger[1] == 0xffff);
        CHECK(d.raw.buttons == expected, "%x", d.raw.buttons);
        CHECK(d.raw.gyro[0] == 100 && d.raw.gyro[1] == -200 && d.raw.gyro[2] == 300);
        CHECK(d.raw.accel[0] == 4096 && d.raw.accel[1] == -8192 && d.raw.accel[2] == 1);
        CHECK(d.raw.sensor_time == 1000, "%u", d.raw.sensor_time);
        CHECK(d.raw.touch[0] == READY_TOUCH(1, 5, 0x77f, 0x3e5), "%x", d.raw.touch[0]); /* 0x780 is past the edge */
        CHECK(!(d.raw.touch[1] & READY_TOUCH_ACTIVE));
        CHECK(d.raw.battery == 65 && d.raw.charging == 1);
        if (bluetooth) {
            for (int bit = 0; bit < 78 * 8; bit += 7) {
                r[bit / 8] ^= (uint8_t)(1 << bit % 8);
                ready_raw before = d.raw;
                CHECK(ready_decoder_input(&d, r, size) != READY_REPORT_INPUT && !memcmp(&before, &d.raw, sizeof(before)), "bit %d", bit);
                r[bit / 8] ^= (uint8_t)(1 << bit % 8);
            }
            CHECK(ready_decoder_input(&d, r, 77) == READY_REPORT_CORRUPT);
            /* Short report before the calibration is read: DualShock 4 order, not the USB one. */
            const uint8_t s[10] = { 0x01, 0x10, 0x20, 0x30, 0x40, 0x48, 0x22, 0x01, 0x55, 0xaa };
            CHECK(ready_decoder_input(&d, s, 10) == READY_REPORT_INPUT);
            CHECK(d.raw.stick[0] == 16 && d.raw.stick[3] == 64 && d.raw.trigger[0] == 0x5555 && d.raw.trigger[1] == 0xaaaa);
            CHECK(d.raw.buttons == (READY_BUTTON_EAST | READY_BUTTON_R1 | READY_BUTTON_START | READY_BUTTON_GUIDE), "%x", d.raw.buttons);
        } else CHECK(ready_decoder_input(&d, r, 63) == READY_REPORT_CORRUPT);
        /* The clock wraps. */
        le32(r + 1 + bluetooth + 27, 5);
        if (bluetooth) le32(r + 74, crc(0xa1, r, 74));
        uint32_t before = d.raw.sensor_time;
        CHECK(ready_decoder_input(&d, r, size) == READY_REPORT_INPUT);
        CHECK(d.raw.sensor_time - before == (uint32_t)(5 - 3000) / 3, "%u", d.raw.sensor_time - before);
    }
    ready_decoder edge;
    ready_decoder_init(&edge, 0x054c, 0x0df2, READY_TRANSPORT_USB, NULL, 0);
    uint8_t r[64] = { 0x01 };
    r[8] = 8; r[10] = 0xa0;
    ready_decoder_input(&edge, r, 64);
    CHECK(edge.raw.buttons == (READY_BUTTON_PADDLE1 | READY_BUTTON_PADDLE3), "%x", edge.raw.buttons);
}

static void golden_dualshock4(void) {
    static const struct { uint16_t product; ready_controller_transport transport; } kinds[] = {
        { 0x05c4, READY_TRANSPORT_USB }, { 0x09cc, READY_TRANSPORT_USB }, { 0x05c4, READY_TRANSPORT_BLUETOOTH },
        { 0x09cc, READY_TRANSPORT_BLUETOOTH }, { 0x0ba0, READY_TRANSPORT_USB } };
    for (size_t k = 0; k < sizeof(kinds) / sizeof(*kinds); k++) {
        bool bluetooth = kinds[k].transport == READY_TRANSPORT_BLUETOOTH;
        ready_decoder d;
        ready_decoder_init(&d, 0x054c, kinds[k].product, kinds[k].transport, NULL, 0);
        uint8_t r[78] = { bluetooth ? 0x11 : 0x01, bluetooth ? 0xc0 : 0 };
        uint8_t *p = r + (bluetooth ? 3 : 1);
        const uint8_t head[] = { 0xff, 0x00, 0x7f, 0x81, 0x96, 0x62, 0xfe, 0x40, 0x80 };
        memcpy(p, head, sizeof(head));              /* down-left... see below, L2 0x40 R2 0x80 */
        le16(p + 9, 1875);                          /* 10 ms */
        le16(p + 12, -5); le16(p + 18, 8192);
        p[29] = 0x1b;                               /* cable, full */
        p[32] = 2;                                  /* two touch samples: the second is the newest */
        memcpy(p + 33, (const uint8_t[]){ 1, 0x80, 0, 0, 0, 0x80, 0, 0, 0, 2, 0x03, 0x10, 0xd0, 0x3a, 0x80, 0, 0, 0 }, 18);
        if (bluetooth) le32(r + 74, crc(0xa1, r, 74));
        CHECK(ready_decoder_input(&d, r, bluetooth ? 78 : 64) == READY_REPORT_INPUT);
        CHECK(d.raw.stick[0] == 255 && d.raw.stick[1] == 0 && d.raw.stick[2] == 127 && d.raw.stick[3] == 129);
        CHECK(d.raw.trigger[0] == 0x4040 && d.raw.trigger[1] == 0x8080, "%x %x", d.raw.trigger[0], d.raw.trigger[1]);
        CHECK(d.raw.buttons == (READY_BUTTON_LEFT | READY_BUTTON_WEST | READY_BUTTON_NORTH | READY_BUTTON_R1 | READY_BUTTON_START |
                                READY_BUTTON_L3 | READY_BUTTON_TOUCHPAD), "%x", d.raw.buttons);
        CHECK(d.raw.gyro[0] == -5 && d.raw.accel[0] == 8192 && d.raw.sensor_time == 10000, "%u", d.raw.sensor_time);
        CHECK(d.raw.touch[0] == READY_TOUCH(1, 3, 0x010, 0x3ad * 1079 / 941), "%x", d.raw.touch[0]);
        CHECK(d.raw.battery == 100 && d.raw.charging == 1);
        if (bluetooth) { r[20] ^= 1; CHECK(ready_decoder_input(&d, r, 78) == READY_REPORT_CORRUPT); }
        if (kinds[k].product == 0x0ba0) { p[30] = 4; CHECK(ready_decoder_input(&d, r, 64) == READY_REPORT_ABSENT); }
    }
}

static void golden_calibration(void) {
    uint8_t r[41] = { 0x05 };
    const int values[17] = { 2, -1, 0, 8842, -8838, 8839, -8841, 8840, -8840, 540, 540, 8192 + 40, -8192 + 40, 8000, -8300, 8100, -8100 };
    for (int i = 0; i < 17; i++) le16(r + 1 + 2 * i, values[i]);
    le32(r + 37, crc(0xa3, r, 37));
    ready_motion_calibration m;
    CHECK(ready_motion_parse(READY_FAMILY_DUALSENSE, true, r, 41, &m));
    CHECK(fabsf(m.gyro_scale[0] - 1080.0f * 16 / 17680) < 1e-5f && m.accel_bias[0] == 40 && m.accel_scale[0] == 1, "%f", (double)m.gyro_scale[0]);
    CHECK(m.accel_bias[1] == -150 && fabsf(m.accel_scale[1] - 16384.0f / 16300) < 1e-5f);
    /* DualShock 4 over Bluetooth: maxima first. */
    const int grouped[6] = { 8842, 8839, 8840, -8838, -8841, -8840 };
    uint8_t g[41];
    memcpy(g, r, sizeof(g));
    for (int i = 0; i < 6; i++) le16(g + 7 + 2 * i, grouped[i]);
    le32(g + 37, crc(0xa3, g, 37));
    ready_motion_calibration n;
    CHECK(ready_motion_parse(READY_FAMILY_DUALSHOCK4, true, g, 41, &n) && !memcmp(&m, &n, sizeof(m)));
    CHECK(ready_motion_parse(READY_FAMILY_DUALSHOCK4, false, r, 37, &n) && !memcmp(&m, &n, sizeof(m)));
    r[10] ^= 1;
    CHECK(!ready_motion_parse(READY_FAMILY_DUALSENSE, true, r, 41, &m) && m.gyro_scale[0] == 1);
    memset(r, 0, sizeof(r));
    CHECK(!ready_motion_parse(READY_FAMILY_DUALSENSE, false, r, 41, &m) && m.accel_scale[2] == 1);
}

static ready_raw one(uint16_t vendor, uint16_t product, ready_controller_transport transport, const uint8_t *descriptor, size_t ds,
                     const uint8_t *report, size_t size) {
    ready_decoder d;
    ready_decoder_init(&d, vendor, product, transport, descriptor, ds);
    CHECK(ready_decoder_input(&d, report, size) == READY_REPORT_INPUT, "%04x:%04x %zu", vendor, product, size);
    return d.raw;
}

static void golden_xbox(void) {
    /* From a real Series X|S pad (xpadneo docs, xbxs.md): at rest, then View and Share. */
    const uint8_t view[17] = { 1, 0xeb, 0x7e, 0x5f, 0x80, 0xeb, 0x7f, 0x85, 0x80, 0, 0, 0, 0, 0, 0, 0x04, 0 };
    const uint8_t share[17] = { 1, 0xeb, 0x7e, 0x5f, 0x80, 0xeb, 0x7f, 0x85, 0x80, 0, 0, 0, 0, 0, 0, 0, 1 };
    ready_raw raw = one(0x045e, 0x0b13, READY_TRANSPORT_BLUETOOTH, NULL, 0, view, 17);
    CHECK(raw.buttons == READY_BUTTON_BACK && fabsf(raw.stick[0] - (128 - 277.0f / 32768 * 127)) < 0.01f, "%x %f", raw.buttons, (double)raw.stick[0]);
    raw = one(0x045e, 0x0b13, READY_TRANSPORT_BLUETOOTH, NULL, 0, share, 17);
    CHECK(raw.buttons == READY_BUTTON_SHARE, "%x", raw.buttons);
    const uint8_t all[17] = { 1, 0xff, 0xff, 0, 0, 0, 0x80, 0xff, 0xff, 0xff, 3, 0, 2, 4, 0x49, 0x58, 0 };
    raw = one(0x045e, 0x0b13, READY_TRANSPORT_BLUETOOTH, NULL, 0, all, 17);
    CHECK(raw.stick[0] == 255 && raw.stick[1] == 1 && raw.stick[2] == 128 && raw.stick[3] == 255);
    CHECK(raw.trigger[0] == 65535 && raw.trigger[1] == 512 * 65535 / 1023);
    const uint32_t expected = READY_BUTTON_RIGHT | READY_BUTTON_DOWN | READY_BUTTON_SOUTH | READY_BUTTON_WEST | READY_BUTTON_L1 |
                              READY_BUTTON_START | READY_BUTTON_GUIDE | READY_BUTTON_R3;
    CHECK(raw.buttons == expected, "%x", raw.buttons);
    /* Elite Series 2, firmware 5: 20 bytes, paddles last, unless a profile of the pad maps them. */
    uint8_t elite[20] = { 1, 0, 0x80, 0, 0x80, 0, 0x80, 0, 0x80 };
    elite[19] = 0x09;
    raw = one(0x045e, 0x0b22, READY_TRANSPORT_BLUETOOTH, NULL, 0, elite, 20);
    CHECK(raw.buttons == (READY_BUTTON_PADDLE1 | READY_BUTTON_PADDLE4), "%x", raw.buttons);
    elite[17] = 1;
    CHECK(one(0x045e, 0x0b22, READY_TRANSPORT_BLUETOOTH, NULL, 0, elite, 20).buttons == 0);
    /* Firmware 3: ten buttons in a row and Guide in report 2. */
    ready_decoder d;
    ready_decoder_init(&d, 0x045e, 0x02e0, READY_TRANSPORT_BLUETOOTH, NULL, 0);
    const uint8_t guide[2] = { 2, 1 }, old[16] = { 1, 0, 0x80, 0, 0x80, 0, 0x80, 0, 0x80, 0, 0, 0, 0, 0, 0x8c, 0x01 }, battery[2] = { 4, 0x86 };
    ready_decoder_input(&d, guide, 2);
    ready_decoder_input(&d, old, 16);
    ready_decoder_input(&d, battery, 2);
    CHECK(d.raw.buttons == (READY_BUTTON_GUIDE | READY_BUTTON_WEST | READY_BUTTON_NORTH | READY_BUTTON_START | READY_BUTTON_L3), "%x", d.raw.buttons);
    CHECK(d.raw.battery == 70 && !d.raw.charging);
    /* Through macOS's XboxGamepad driver: GIP message and Xbox 360 packet. */
    const uint8_t gip[19] = { 0x20, 0, 9, 15, 0x14, 0x91, 0xff, 3, 0, 0, 0xff, 0x7f, 0x00, 0x80, 0, 0, 0xff, 0x7f, 1 };
    raw = one(0x045e, 0x0b12, READY_TRANSPORT_USB, NULL, 0, gip, 19);
    CHECK(raw.buttons == (READY_BUTTON_START | READY_BUTTON_SOUTH | READY_BUTTON_UP | READY_BUTTON_L1 | READY_BUTTON_R3 | READY_BUTTON_SHARE), "%x", raw.buttons);
    CHECK(raw.stick[0] == 255 && raw.stick[1] == 255 && raw.stick[2] == 128 && raw.stick[3] < 1.01f && raw.trigger[0] == 65535, "%f %f", (double)raw.stick[1], (double)raw.stick[3]);
    const uint8_t x360[20] = { 0, 0x14, 0x11, 0x14, 0x80, 0xff, 0x00, 0x80, 0xff, 0x7f };
    raw = one(0x045e, 0x028e, READY_TRANSPORT_USB, NULL, 0, x360, 20);
    CHECK(raw.buttons == (READY_BUTTON_UP | READY_BUTTON_START | READY_BUTTON_GUIDE | READY_BUTTON_SOUTH), "%x", raw.buttons);
    CHECK(raw.stick[0] == 1 && raw.stick[1] < 1.01f && raw.trigger[0] == 0x8080 && raw.trigger[1] == 65535);
}

static void golden_generic(void) {
    /* DirectInput pad: X Y Z Rz, hat, 12 buttons. */
    static const uint8_t dinput[] = { 0x05,0x01,0x09,0x04,0xa1,0x01,0x15,0x00,0x26,0xff,0x00,0x75,0x08,0x95,0x04,0x09,0x30,0x09,0x31,0x09,0x32,
        0x09,0x35,0x81,0x02,0x25,0x07,0x75,0x04,0x95,0x01,0x09,0x39,0x81,0x42,0x25,0x01,0x75,0x01,0x95,0x0c,0x05,0x09,0x19,0x01,0x29,0x0c,0x81,0x02,0xc0 };
    /* Hat in the low 4 bits, then button 1 in bit 4 ... button 12 in bit 15. */
    const uint8_t r1[6] = { 0x10, 0xf0, 0x80, 0x7f, 0x26, 0x08 }; /* hat 6, buttons 2 and 8 */
    ready_raw raw = one(0x0079, 0x0006, READY_TRANSPORT_USB, dinput, sizeof(dinput), r1, 6);
    CHECK(raw.stick[0] == 16 && raw.stick[1] == 240 && raw.stick[2] == 128 && raw.stick[3] == 127);
    CHECK(raw.buttons == (READY_BUTTON_LEFT | READY_BUTTON_SOUTH), "%x", raw.buttons);
    CHECK(raw.trigger[0] == 0 && raw.trigger[1] == 65535);      /* no analog trigger: button 8 is R2 */
    const uint8_t r2[6] = { 128, 128, 128, 128, 0x1f, 0xc0 };   /* hat released, buttons 1, 11 and 12 */
    raw = one(0x0079, 0x0006, READY_TRANSPORT_USB, dinput, sizeof(dinput), r2, 6);
    CHECK(raw.buttons == (READY_BUTTON_WEST | READY_BUTTON_L3 | READY_BUTTON_R3) && raw.trigger[1] == 0, "%x", raw.buttons);

    /* DualShock order in one item: X Y Z Rz sticks, Rx Ry triggers, 14 buttons. */
    static const uint8_t ps[] = { 0x05,0x01,0x09,0x05,0xa1,0x01,0x85,0x01,0x15,0x00,0x26,0xff,0x00,0x75,0x08,0x95,0x06,0x09,0x30,0x09,0x31,0x09,0x32,
        0x09,0x35,0x09,0x33,0x09,0x34,0x81,0x02,0x25,0x01,0x75,0x01,0x95,0x0e,0x05,0x09,0x19,0x01,0x29,0x0e,0x81,0x02,0x95,0x02,0x81,0x03,0xc0 };
    const uint8_t p1[9] = { 1, 1, 2, 3, 4, 0x80, 0xff, 0x41, 0x10 };
    raw = one(0x0f0d, 0x1234, READY_TRANSPORT_USB, ps, sizeof(ps), p1, 9);
    CHECK(raw.stick[2] == 3 && raw.stick[3] == 4 && raw.trigger[0] == 0x8080 && raw.trigger[1] == 65535);
    CHECK(raw.buttons == (READY_BUTTON_WEST | READY_BUTTON_GUIDE), "%x", raw.buttons); /* button 7 is the digital L2 */

    /* 12-bit signed sticks packed across bytes, X Y Rx Ry, Z Rz 10-bit triggers, consumer keys. */
    static const uint8_t fine[] = { 0x05,0x01,0x09,0x05,0xa1,0x01,0x16,0x00,0xf8,0x26,0xff,0x07,0x75,0x0c,0x95,0x04,0x09,0x30,0x09,0x31,0x09,0x33,0x09,0x34,
        0x81,0x02,0x15,0x00,0x26,0xff,0x03,0x75,0x0a,0x95,0x02,0x09,0x32,0x09,0x35,0x81,0x02,0x25,0x01,0x75,0x01,0x95,0x0a,0x05,0x09,0x19,0x01,0x29,0x0a,
        0x81,0x02,0x05,0x0c,0x95,0x02,0x0a,0x23,0x02,0x09,0xb2,0x81,0x02,0xc0 };
    uint8_t f[11] = {0};
    const int axes[4] = { 2047, -2048, 0, 1024 };
    uint64_t bits = 0;
    for (int i = 0; i < 4; i++) bits |= (uint64_t)(axes[i] & 0xfff) << (12 * i);
    memcpy(f, &bits, 6);
    uint32_t more = 1023u | 512u << 10;
    uint64_t tail = more | (uint64_t)(0x201 | 1 << 10 | 1 << 11) << 20;
    memcpy(f + 6, &tail, 4);
    ready_decoder d;
    ready_decoder_init(&d, 0x1234, 1, READY_TRANSPORT_USB, fine, sizeof(fine));
    CHECK(ready_decoder_input(&d, f, 10) == READY_REPORT_INPUT && ready_decoder_axis_bits(&d) == 12);
    CHECK(d.raw.stick[0] == 255 && d.raw.stick[1] == 1 && d.raw.stick[2] == 128 && fabsf(d.raw.stick[3] - (128 + 1024.0f / 2047 * 127)) < 0.01f);
    CHECK(d.raw.trigger[0] == 65535 && d.raw.trigger[1] == 512 * 65535 / 1023);
    CHECK(d.raw.buttons == (READY_BUTTON_SOUTH | READY_BUTTON_R3 | READY_BUTTON_GUIDE | READY_BUTTON_SHARE), "%x", d.raw.buttons);

    /* No descriptor: the XInput structure, with and without a first byte. */
    const uint8_t x[12] = { 0x00, 0x90, 0x40, 0xff, 0xff, 0x7f, 0xff, 0x7f, 0, 0, 0, 0 };
    raw = one(0x1234, 2, READY_TRANSPORT_USB, NULL, 0, x, 12);
    CHECK(raw.buttons == (READY_BUTTON_SOUTH | READY_BUTTON_NORTH) && raw.trigger[0] == 0x4040 && raw.stick[0] == 255 && raw.stick[1] < 1.01f, "%x", raw.buttons);
}

static void golden_output(void) {
    struct ready_input_feedback f = { .low_motor = 65535, .high_motor = 0x8080, .left_trigger_motor = 65535, .right_trigger_motor = 32768,
        .left_trigger = { 1, 2, 3 }, .right_trigger = { 0x21, 9 }, .red = 10, .green = 20, .blue = 30, .player_leds = 4 };
    uint8_t out[READY_OUTPUT_SIZE];
    ready_decoder d;
    ready_output_state state = { .setup = true, .vibration_v2 = true, .sequence = 3 };
    ready_decoder_init(&d, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    CHECK(ready_output_report(&d, &state, &f, out) == 48 && out[0] == 2 && out[3] == 0x80 && out[4] == 0xff);
    CHECK(out[1] == 0x0e && out[39] == 0x06 && out[42] == 2 && out[11] == 0x21 && out[22] == 1 && out[23] == 2 && out[44] == 4 && out[45] == 10 && out[47] == 30);
    ready_decoder_init(&d, 0x054c, 0x0ce6, READY_TRANSPORT_BLUETOOTH, NULL, 0);
    state.vibration_v2 = false;
    CHECK(ready_output_report(&d, &state, &f, out) == 78 && out[0] == 0x31 && out[1] == 0x30 && out[2] == 0x10 && out[3] == 0x0f && out[41] == 0);
    CHECK(crc(0xa2, out, 74) == ready_le32(out + 74));
    ready_decoder_init(&d, 0x054c, 0x05c4, READY_TRANSPORT_BLUETOOTH, NULL, 0);
    state.poll_interval = 1;
    CHECK(ready_output_report(&d, &state, &f, out) == 78 && out[0] == 0x11 && out[1] == 0xc1 && out[3] == 7 && out[6] == 0x80 && out[7] == 0xff && out[8] == 10);
    CHECK(crc(0xa2, out, 74) == ready_le32(out + 74));
    ready_decoder_init(&d, 0x054c, 0x09cc, READY_TRANSPORT_USB, NULL, 0);
    CHECK(ready_output_report(&d, &state, &f, out) == 32 && out[0] == 5 && out[4] == 0x80 && out[5] == 0xff && out[6] == 10);
    ready_decoder_init(&d, 0x045e, 0x0b13, READY_TRANSPORT_BLUETOOTH, NULL, 0);
    CHECK(ready_output_report(&d, &state, &f, out) == 9 && !memcmp(out, (const uint8_t[]){ 3, 15, 100, 50, 100, 50, 0xff, 0, 0xeb }, 9));
    CHECK(ready_crc32(0xa2, (const uint8_t[]){ 0 }, 0) == crc(0xa2, NULL, 0));
    uint8_t ramp[74];
    for (int i = 0; i < 74; i++) ramp[i] = (uint8_t)i;
    CHECK(ready_crc32(0xa2, ramp, 74) == 0x37778ad7u);   /* zlib */
}

/* ---- Which devices are ours ---- */

static const uint8_t wheel[] = { 0x05,0x01,0x09,0x04,0xa1,0x01,0x15,0x00,0x27,0xff,0xff,0x00,0x00,0x75,0x10,0x95,0x01,0x09,0x30,0x81,0x02,0x26,0xff,0x00,0x75,
    0x08,0x95,0x03,0x09,0x31,0x09,0x32,0x09,0x35,0x81,0x02,0x05,0x09,0x19,0x01,0x29,0x18,0x25,0x01,0x75,0x01,0x95,0x18,0x81,0x02,0xc0 };

/* TOP usage, axes with the maximum of each, hat or not, buttons, and what else to say. */
static size_t describe(uint8_t *d, uint8_t top, const uint8_t *axes, const int *maxima, int count, bool hat, int buttons, const uint8_t *more, size_t more_size) {
    uint8_t *p = d;
    const uint8_t head[] = { 0x05,0x01,0x09,top,0xa1,0x01,0x15,0x00 };
    memcpy(p, head, sizeof(head)); p += sizeof(head);
    for (int i = 0; i < count; i++) {
        const uint8_t axis[] = { 0x09,axes[i],0x27,(uint8_t)maxima[i],(uint8_t)(maxima[i] >> 8),0,0,0x75,(uint8_t)(maxima[i] > 255 ? 16 : 8),0x95,0x01,0x81,0x02 };
        memcpy(p, axis, sizeof(axis)); p += sizeof(axis);
    }
    if (hat) { const uint8_t h[] = { 0x09,0x39,0x25,0x07,0x75,0x04,0x95,0x01,0x81,0x42,0x81,0x03 }; memcpy(p, h, sizeof(h)); p += sizeof(h); }
    const uint8_t b[] = { 0x05,0x09,0x19,0x01,0x29,(uint8_t)buttons,0x25,0x01,0x75,0x01,0x95,(uint8_t)buttons,0x81,0x02 };
    memcpy(p, b, sizeof(b)); p += sizeof(b);
    if (more_size) { memcpy(p, more, more_size); p += more_size; }
    *p++ = 0xc0;
    return (size_t)(p - d);
}

static void golden_claims(void) {
    uint8_t d[256];
    const uint8_t sticks[4] = { 0x30, 0x31, 0x32, 0x35 }, other[4] = { 0x30, 0x31, 0x33, 0x34 }, six[6] = { 0x30, 0x31, 0x32, 0x33, 0x34, 0x35 };
    const int same[6] = { 255, 255, 255, 255, 255, 255 }, fine[4] = { 65535, 65535, 65535, 65535 }, mixed[4] = { 65535, 65535, 255, 255 };
#define CLAIMS(expected, vendor, product, top, axes, maxima, n, hat, buttons, more, more_size) do { \
        size_t size_ = describe(d, top, axes, maxima, n, hat, buttons, more, more_size); \
        CHECK(ready_claims_pad(vendor, product, (top) == 5, d, size_) == (expected)); } while (0)
    CLAIMS(true, 0x0079, 6, 4, sticks, same, 4, true, 12, NULL, 0);
    CLAIMS(true, 0x0079, 6, 4, other, fine, 4, true, 8, NULL, 0);
    CLAIMS(false, 0x0079, 6, 4, sticks, mixed, 4, true, 12, NULL, 0);    /* steering and pedals */
    CLAIMS(false, 0x0079, 6, 4, sticks, same, 4, false, 12, NULL, 0);    /* no d-pad */
    CLAIMS(false, 0x0079, 6, 4, sticks, same, 4, true, 7, NULL, 0);
    CLAIMS(false, 0x0079, 6, 4, sticks, same, 3, true, 12, NULL, 0);
    CLAIMS(false, 0x046d, 0xc626, 8, six, same, 6, false, 2, NULL, 0);   /* 3D mouse */
    const uint8_t slider[] = { 0x05,0x01,0x09,0x36,0x75,0x08,0x95,0x01,0x81,0x02 }, dial[] = { 0x05,0x01,0x09,0x38,0x75,0x08,0x95,0x01,0x81,0x02 };
    const uint8_t pedal[] = { 0x05,0x02,0x09,0xc4,0x75,0x08,0x95,0x01,0x81,0x02 }, force[] = { 0x05,0x0f,0x09,0x21,0x75,0x08,0x95,0x01,0x91,0x02 };
    const uint8_t far[] = { 0x0b,0xc8,0x00,0x02,0x00,0x75,0x08,0x95,0x01,0x81,0x02 }; /* steering as a 32-bit usage */
    CLAIMS(false, 0x044f, 1, 4, sticks, same, 4, true, 12, slider, sizeof(slider));
    CLAIMS(false, 0x044f, 1, 4, sticks, same, 4, true, 12, dial, sizeof(dial));
    CLAIMS(false, 0x044f, 1, 4, sticks, same, 4, true, 12, pedal, sizeof(pedal));
    CLAIMS(false, 0x044f, 1, 4, sticks, same, 4, true, 12, force, sizeof(force));
    CLAIMS(false, 0x044f, 1, 4, sticks, same, 4, true, 12, far, sizeof(far));
    CLAIMS(true, 0x1234, 1, 5, sticks, mixed, 4, false, 4, pedal, sizeof(pedal)); /* it says Game Pad */
    CHECK(!ready_claims_pad(0x046d, 0xc24f, false, wheel, sizeof(wheel)));
    CHECK(!ready_claims_pad(0x045e, 0x0034, false, wheel, sizeof(wheel)));        /* SideWinder wheel, not an Xbox pad */
    CHECK(ready_claims_pad(0x045e, 0x0b13, false, NULL, 0) && ready_claims_pad(0x054c, 0x0ce6, false, wheel, sizeof(wheel)));
    CHECK(ready_claims_pad(0x057e, 0x2009, false, wheel, sizeof(wheel)) && ready_claims_pad(0x0f0d, 0x00f6, false, NULL, 0));
    CHECK(!ready_claims_pad(0x1234, 1, false, NULL, 0) && ready_claims_pad(0x1234, 1, true, NULL, 0));
}

/* ---- Switch Pro ---- */

static void golden_switch(void) {
    ready_decoder d;
    ready_decoder_init(&d, 0x057e, 0x2009, READY_TRANSPORT_USB, wheel, sizeof(wheel)); /* its descriptor does not count */
    /* Nothing pressed, sticks at 2048: what the reviewer's pad sent. */
    for (int timer = 1; timer < 250; timer += 49) {
        uint8_t r[64] = { 0x30, (uint8_t)timer, 0x91, 0, 0x80, 0, 0x00, 0x08, 0x80, 0x00, 0x08, 0x80 };
        CHECK(ready_decoder_input(&d, r, 64) == READY_REPORT_INPUT);
        CHECK(d.raw.buttons == 0 && fabsf(d.raw.stick[1] - 128) < 5 && d.raw.battery == 100 && d.raw.charging, "%x %f", d.raw.buttons, (double)d.raw.stick[1]);
    }
    /* Memory: left over (0x5aa, 0x5a5), centre (0x800, 0x7f0), under (0x600, 0x500); right centre, under, over. */
    const uint8_t left[9] = { 0xaa,0x55,0x5a, 0x00,0x08,0x7f, 0x00,0x06,0x50 }, right[9] = { 0x00,0x08,0x7f, 0x00,0x06,0x50, 0xaa,0x55,0x5a };
    uint8_t erased[9];
    memset(erased, 0xff, 9);
    CHECK(ready_switch_stick_calibration(&d, 0, left) && d.range[0].centre == 0x800 && d.range[0].above == 0x5aa && d.range[0].below == 0x600);
    CHECK(d.range[1].centre == 0x7f0 && d.range[1].above == 0x5a5 && d.range[1].below == 0x500, "%x %x %x", d.range[1].centre, d.range[1].above, d.range[1].below);
    CHECK(ready_switch_stick_calibration(&d, 1, right) && !memcmp(d.range, d.range + 2, 2 * sizeof(*d.range)));
    /* B A Y X are south east west north. Left stick at its upper right end, right one half way down. */
    uint8_t r[49] = { 0x30, 1, 0x40, 0x04 | 0x40 | 0x80, 0x01 | 0x10 | 0x20, 0x02 | 0x08 | 0x40 };
    const int x = 0x800 + 0x5aa, y = 0x7f0 + 0x5a5, ry = 0x7f0 - 0x280;
    r[6] = (uint8_t)x; r[7] = (uint8_t)(x >> 8 | (y & 15) << 4); r[8] = (uint8_t)(y >> 4);
    r[9] = 0x00; r[10] = (uint8_t)(0x08 | (ry & 15) << 4); r[11] = (uint8_t)(ry >> 4);
    le16(r + 13, 4096); le16(r + 15, -2048); le16(r + 17, 1024);           /* accelerometer x y z, 4096 for 1 g */
    le16(r + 19, 1337); le16(r + 21, -1337); le16(r + 23, 2674);           /* 93.6 and 187.2 degrees/s */
    CHECK(ready_decoder_input(&d, r, 49) == READY_REPORT_INPUT);
    CHECK(d.raw.buttons == (READY_BUTTON_SOUTH | READY_BUTTON_R1 | READY_BUTTON_BACK | READY_BUTTON_GUIDE | READY_BUTTON_SHARE | READY_BUTTON_UP |
                            READY_BUTTON_LEFT | READY_BUTTON_L1) && d.raw.trigger[1] == 65535 && d.raw.trigger[0] == 0, "%x", d.raw.buttons);
    CHECK(d.raw.stick[0] == 255 && d.raw.stick[1] == 1 && d.raw.stick[2] == 128 && fabsf(d.raw.stick[3] - (128 + 127.0f / 2)) < 0.01f,
          "%f %f %f %f", (double)d.raw.stick[0], (double)d.raw.stick[1], (double)d.raw.stick[2], (double)d.raw.stick[3]);
    CHECK(d.raw.accel[0] == 4096 && d.raw.accel[1] == 2048 && d.raw.accel[2] == -8192, "%d %d %d", d.raw.accel[0], d.raw.accel[1], d.raw.accel[2]);
    CHECK(abs(d.raw.gyro[0] - 1498) < 3 && abs(d.raw.gyro[1] - 2995) < 3 && abs(d.raw.gyro[2] + 1498) < 3, "%d %d %d", d.raw.gyro[0], d.raw.gyro[1], d.raw.gyro[2]);
    CHECK(d.raw.battery == 50 && !d.raw.charging);
    r[3] = 0x01 | 0x02 | 0x08; r[4] = r[5] = 0;
    ready_decoder_input(&d, r, 49);
    CHECK(d.raw.buttons == (READY_BUTTON_WEST | READY_BUTTON_NORTH | READY_BUTTON_EAST), "%x", d.raw.buttons);
    CHECK(!ready_switch_stick_calibration(&d, 0, erased) && d.range[0].centre == 2000);
    memset(erased, 0, 9);
    CHECK(!ready_switch_stick_calibration(&d, 1, erased) && d.range[3].above == 1500);
    const uint8_t simple[12] = { 0x3f, 0x41, 0x12, 2, 0xff, 0xff, 0x00, 0x00, 0x00, 0x80, 0x00, 0x80 };
    ready_decoder_input(&d, simple, 12);
    CHECK(d.raw.buttons == (READY_BUTTON_SOUTH | READY_BUTTON_START | READY_BUTTON_GUIDE | READY_BUTTON_RIGHT) && d.raw.trigger[0] == 65535 &&
          d.raw.stick[0] == 255 && d.raw.stick[1] == 1 && d.raw.stick[2] == 128, "%x", d.raw.buttons);

    /* Rumble against the amplitude table of hid-nintendo, whose full scale is 1003. */
    static const struct { int amplitude; uint8_t high; uint16_t low; } table[] = { { 0, 0x00, 0x0040 }, { 20, 0x0a, 0x8042 }, { 47, 0x14, 0x0045 }, { 95, 0x1c, 0x0047 },
        { 146, 0x2a, 0x804a }, { 230, 0x40, 0x0050 }, { 512, 0x8a, 0x8062 }, { 900, 0xbe, 0x806f }, { 1003, 0xc8, 0x0072 } };
    ready_output_state state = { .player_lights = 1 };
    for (size_t i = 0; i < sizeof(table) / sizeof(*table); i++) {
        uint8_t out[READY_OUTPUT_SIZE];
        uint16_t motor = (uint16_t)(table[i].amplitude * 65535 / 1003);
        struct ready_input_feedback f = { .low_motor = motor, .high_motor = motor, .player_leds = 0x04 };
        size_t size = ready_output_report(&d, &state, &f, out);
        CHECK(size == 64 && out[0] == 0x10 && out[2] == 0 && out[3] == (table[i].high | 1) && out[4] == (0x40 | (table[i].low >> 8)) && out[5] == (table[i].low & 0xff),
              "%d: %02x %02x %02x", table[i].amplitude, out[3], out[4], out[5]);
        CHECK(!memcmp(out + 2, out + 6, 4));
    }
    uint8_t out[READY_OUTPUT_SIZE];
    struct ready_input_feedback f = { .player_leds = 0x15 };           /* player 3 */
    CHECK(ready_output_report(&d, &state, &f, out) == 64 && out[0] == 1 && out[10] == 0x30 && out[11] == 7 && !memcmp(out + 2, (const uint8_t[]){ 0, 1, 0x40, 0x40 }, 4));
    CHECK(ready_output_report(&d, &state, &f, out) == 64 && out[0] == 0x10);
}

static void test_golden(void) {
    golden_claims(); golden_switch();
    golden_dualsense(); golden_dualshock4(); golden_calibration(); golden_xbox(); golden_generic(); golden_output();
}

/* ---- Service ---- */

typedef struct { _Atomic int controllers, input, settings; _Atomic uint32_t buttons; _Atomic bool on_hid; pthread_t hid; } events;
static void on_event(void *context, ready_service_event event, uint64_t controller, const struct ready_input_state *state) {
    events *e = context;
    (void)controller;
    if (event == READY_EVENT_CONTROLLERS) atomic_fetch_add(&e->controllers, 1);
    if (event == READY_EVENT_SETTINGS) atomic_fetch_add(&e->settings, 1);
    if (event == READY_EVENT_INPUT) { atomic_fetch_or(&e->buttons, state->buttons); atomic_fetch_add(&e->input, 1); }
    char name[64];
    pthread_getname_np(pthread_self(), name, sizeof(name));
    if (strcmp(name, "ready.input.events")) atomic_store(&e->on_hid, true);
}

/* USB DualSense report with the given sticks and buttons. */
static void report(ready_input_service *service, uint64_t id, uint8_t lx, uint8_t l2, uint8_t b0, uint8_t b1, uint8_t b2) {
    uint8_t r[64] = { 1, lx, 128, 128, 128, l2, 0, 0, b0, b1, b2 };
    CHECK(ready_input_service_synthetic_report(service, id, r, 64, 0));
}
static uint32_t buttons_of(struct ready_input_bus *bus, int pad) {
    struct ready_input_state s;
    return ready_input_latest(&bus->pads[pad], &s) ? s.buttons : 0xffffffffu;
}

static void test_service(void) {
    events e = {0};
    ready_input_service *service = ready_input_service_start_isolated(NULL, on_event, &e);
    CHECK(service != NULL, "%s", strerror(errno));
    if (!service) return;
    struct ready_input_bus *bus = open_bus(ready_input_service_bus(service));
    CHECK(bus && ready_input_bus_valid(bus) && atomic_load(&bus->owner_pid) == (uint32_t)getpid());
    CHECK(strlen(ready_input_service_bus(service)) < 35);
    ready_controller_info info[16];
    int hardware = ready_input_service_controllers(service, info, 16);
    if (hardware) printf("note: %d physical controllers are connected, slot checks skipped\n", hardware);

    uint64_t a = ready_input_service_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    uint64_t b = ready_input_service_synthetic_add(service, 0x054c, 0x0df2, READY_TRANSPORT_USB, NULL, 0);
    CHECK(ready_input_service_controllers(service, info, 16) == 2 + hardware);
    if (hardware) goto done;
    CHECK(info[0].pad == 0 && info[1].pad == 1 && info[0].family == READY_FAMILY_DUALSENSE && info[0].access == READY_ACCESS_EXCLUSIVE);
    uint32_t generation = atomic_load(&bus->pads[0].generation);
    CHECK(generation && atomic_load(&bus->pads[0].connected) && atomic_load(&bus->pads[0].identity) == READY_IDENTITY_XBOX360);

    report(service, a, 255, 255, 0x28, 0, 0);
    CHECK(UNTIL(buttons_of(bus, 0) == READY_BUTTON_SOUTH, 500), "%x", buttons_of(bus, 0));
    struct ready_input_state s;
    ready_input_latest(&bus->pads[0], &s);
    CHECK(s.lx > 32000 && s.lt == 65535 && s.publish_time >= s.arrival_time, "%d", s.lx);
    float raw[4];
    CHECK(ready_input_service_latest(service, a, &s, raw) && raw[0] == 255 && s.buttons == READY_BUTTON_SOUTH);

    /* Profile: identity, remap, triggers, raw. */
    ready_controller_config config;
    CHECK(ready_input_service_configuration(service, a, &config) && config.remap[12] == 12 && config.rumble == 1);
    config.identity = READY_IDENTITY_DUALSENSE;
    config.remap[12] = 13; config.remap[13] = 255;
    config.trigger_deadzone[0] = 0.5f;
    config.raw = false;
    ready_input_service_configure(service, a, &config);
    CHECK(atomic_load(&bus->pads[0].generation) == generation + 2 && atomic_load(&bus->pads[0].identity) == READY_IDENTITY_DUALSENSE, "%u %u", generation, atomic_load(&bus->pads[0].generation));
    CHECK(buttons_of(bus, 0) == READY_BUTTON_EAST);      /* without a new report from the pad */
    report(service, a, 128, 64, 0x48, 0, 0);
    CHECK(UNTIL(buttons_of(bus, 0) == 0, 500));
    ready_input_latest(&bus->pads[0], &s);
    CHECK(s.lt == 0 && s.lx == 0);
    report(service, a, 129, 192, 0x08, 0, 0);
    CHECK(UNTIL((ready_input_latest(&bus->pads[0], &s), s.lt > 0), 500));
    CHECK(abs(s.lt - (int)((192 / 255.0 - 0.5) * 2 * 65535)) < 4 && s.lx == 0, "%d %d", s.lt, s.lx);
    config.raw = true;
    ready_input_service_configure(service, a, &config);
    ready_input_latest(&bus->pads[0], &s);
    CHECK(s.lx == lrintf(32767 / 127.0f) && s.lt == 192 * 257, "%d %d", s.lx, s.lt);
    ready_controller_config back;
    ready_input_service_configuration(service, a, &back);
    CHECK(back.raw && back.remap[12] == 13 && back.identity == READY_IDENTITY_DUALSENSE);

    /* Interface: games neutral, launcher gets the buttons, the closing button does not leak. */
    report(service, b, 255, 255, 0x28, 0, 0);
    CHECK(UNTIL(buttons_of(bus, 1) == READY_BUTTON_SOUTH, 500));
    ready_input_service_set_interface(service, true);
    ready_input_latest(&bus->pads[1], &s);
    CHECK(!s.buttons && !s.lx && !s.lt);
    atomic_store(&e.buttons, 0);
    report(service, b, 0, 0, 0x08, 0x20, 0);
    report(service, b, 0, 0, 0x08, 0, 0);               /* a press shorter than the callback is not lost */
    CHECK(UNTIL(atomic_load(&e.buttons) & READY_BUTTON_START, 500));
    CHECK(buttons_of(bus, 1) == 0);
    report(service, b, 0, 0, 0x28, 0, 0);
    ready_input_service_set_interface(service, false);
    CHECK(UNTIL(buttons_of(bus, 1) == 0, 100));
    pause_ms(20);
    CHECK(buttons_of(bus, 1) == 0);
    report(service, b, 0, 0, 0x08, 0, 0);
    report(service, b, 0, 0, 0x28, 0, 0);
    CHECK(UNTIL(buttons_of(bus, 1) == READY_BUTTON_SOUTH, 500));
    pause_ms(20);
    int before = atomic_load(&e.input);
    report(service, b, 255, 0, 0x48, 0, 0);
    pause_ms(50);
    CHECK(atomic_load(&e.input) == before);              /* the game's input does not reach the launcher */
    atomic_store(&e.buttons, 0);
    report(service, b, 255, 0, 0x48, 0, 1);
    CHECK(UNTIL(atomic_load(&e.buttons) & READY_BUTTON_GUIDE, 500));
    CHECK(UNTIL(buttons_of(bus, 1) == (READY_BUTTON_GUIDE | READY_BUTTON_EAST), 500), "%x", buttons_of(bus, 1));

    /* Slots. */
    CHECK(ready_input_service_assign(service, a, 1));
    ready_input_service_controllers(service, info, 16);
    CHECK(info[0].pad == 1 && info[1].pad == 0);
    CHECK(atomic_load(&bus->pads[0].identity) == READY_IDENTITY_XBOX360 && atomic_load(&bus->pads[1].identity) == READY_IDENTITY_DUALSENSE);
    CHECK(buttons_of(bus, 0) == (READY_BUTTON_GUIDE | READY_BUTTON_EAST) && buttons_of(bus, 1) == 0);
    CHECK(ready_input_service_assign(service, a, 3));
    CHECK(!atomic_load(&bus->pads[1].connected) && atomic_load(&bus->pads[3].connected));
    generation = atomic_load(&bus->pads[3].generation);
    report(service, a, 0, 0, 0x88, 0, 0);
    CHECK(UNTIL(buttons_of(bus, 3) == READY_BUTTON_NORTH, 500));
    ready_input_service_synthetic_remove(service, a);
    CHECK(!atomic_load(&bus->pads[3].connected) && atomic_load(&bus->pads[3].generation) == generation + 1 && buttons_of(bus, 3) == 0);
    uint64_t other = ready_input_service_synthetic_add(service, 0x045e, 0x0b13, READY_TRANSPORT_BLUETOOTH, NULL, 0);
    a = ready_input_service_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    ready_input_service_controllers(service, info, 16);
    for (int i = 0; i < 3; i++) {
        if (info[i].id == a) CHECK(info[i].pad == 2, "%d", info[i].pad); /* the lowest free one, not the old one */
        if (info[i].id == other) CHECK(info[i].pad == 1, "%d", info[i].pad);
    }
    ready_input_service_configuration(service, a, &back);
    CHECK(back.raw && back.remap[12] == 13);             /* the profile came back too */
    uint64_t twin = ready_input_service_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    uint64_t fifth = ready_input_service_synthetic_add(service, 0x054c, 0x09cc, READY_TRANSPORT_USB, NULL, 0);
    ready_input_service_controllers(service, info, 16);
    for (int i = 0; i < 5; i++) {
        if (info[i].id == twin) CHECK(info[i].pad == 3 && strstr(info[i].key, "#2"), "%d %s", info[i].pad, info[i].key);
        if (info[i].id == fifth) CHECK(info[i].pad == -1);
    }
    ready_input_service_synthetic_remove(service, other);   /* who waits gets the slot */
    ready_input_service_controllers(service, info, 16);
    for (int i = 0; i < 4; i++) if (info[i].id == fifth) CHECK(info[i].pad == 1, "%d", info[i].pad);

    /* Latency numbers, with a consumer. */
    ready_input_service_latency_reset(service, b);
    for (int i = 0; i < 200; i++) {
        report(service, b, (uint8_t)i, 0, 8, 0, 0);
        usleep(1000);
        uint32_t head = atomic_load(&bus->pads[0].head);
        atomic_store(&bus->pads[0].consumed_time, mach_absolute_time());
        atomic_store(&bus->pads[0].consumed_report, head);
    }
    ready_controller_latency latency;
    ready_input_service_latency(service, b, &latency);
    CHECK(latency.count >= 199 && latency.process_average > 0 && latency.process_average < 200 && latency.consume_average > 500 &&
          latency.interval_average > 900, "%u %f %f %f", latency.count, (double)latency.process_average, (double)latency.consume_average, (double)latency.interval_average);
    printf("service: hid %.1f/%.1f us, process %.2f/%.1f us (average/peak)\n", (double)latency.hid_average, (double)latency.hid_peak,
           (double)latency.process_average, (double)latency.process_peak);
done:
    CHECK(atomic_load(&e.controllers) > 0 && !atomic_load(&e.on_hid));
    char path[128];
    strlcpy(path, ready_input_service_bus(service), sizeof(path));
    ready_input_service_stop(service);
    CHECK(bus && atomic_load(&bus->owner_pid) == 0 && !atomic_load(&bus->pads[0].connected) && !atomic_load(&bus->pads[3].connected));
    CHECK(open_bus(path) == NULL);                       /* the name is gone */
    if (bus) munmap(bus, sizeof(*bus));
}

/* ---- Bus ownership ---- */

static void test_bus(void) {
    char file[256], name[40];
    snprintf(file, sizeof(file), "file:%s/ready-bus-%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", getpid());
    snprintf(name, sizeof(name), "shm:/ready-test.%d", getpid());
    const char *paths[2] = { file, name };
    for (int i = 0; i < 2; i++) {
        /* An owner that dies without closing. */
        pid_t child;
        char self[1024]; uint32_t size = sizeof(self);
        _NSGetExecutablePath(self, &size);
        char *arguments[] = { self, "--owner", (char *)paths[i], NULL };
        CHECK(!posix_spawn(&child, self, NULL, NULL, arguments, environ));
        struct ready_input_bus *old = NULL;
        CHECK(UNTIL((old = open_bus(paths[i])) && ready_input_bus_valid(old), 2000));
        if (!old) { kill(child, SIGKILL); continue; }
        struct stat info;
        int fd = i ? shm_open(name + 4, O_RDWR) : open(file + 5, O_RDWR);
        CHECK(!fstat(fd, &info) && (info.st_mode & 0777) == 0600, "%o", info.st_mode);
        close(fd);
        errno = 0;
        CHECK(!ready_input_service_start_isolated(paths[i], NULL, NULL) && errno == EBUSY, "%s", strerror(errno));
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        ready_input_service *service = ready_input_service_start_isolated(paths[i], NULL, NULL);
        CHECK(service && !strcmp(ready_input_service_bus(service), paths[i]), "%s", strerror(errno));
        CHECK(atomic_load(&old->owner_pid) == 0);        /* who still has the old one sees it closed */
        ready_input_service *second = ready_input_service_start_isolated(NULL, NULL, NULL), *third = ready_input_service_start_isolated(NULL, NULL, NULL);
        CHECK(second && third && strcmp(ready_input_service_bus(second), ready_input_service_bus(third)));
        ready_input_service_stop(third); ready_input_service_stop(second); ready_input_service_stop(service);
        munmap(old, sizeof(*old));
    }
    errno = 0;
    CHECK(!ready_input_service_start_isolated("shm:/a-name-that-is-longer-than-31-characters", NULL, NULL) && errno == EINVAL);
    CHECK(!ready_input_service_start_isolated("nonsense", NULL, NULL));
}

static int owner_main(const char *path) {
    ready_input_service *service = ready_input_service_start_isolated(path, NULL, NULL);
    for (;;) pause();
    return service != NULL;
}

/* ---- Second process: no torn state ---- */

/* Report n: every field follows from a 16-bit number, so that a mix of two shows. */
static void race_report(uint8_t r[64], uint32_t n) {
    memset(r, 0, 64);
    uint8_t low = (uint8_t)n, high = (uint8_t)(n >> 8);
    r[0] = 1; r[1] = low; r[2] = high; r[3] = (uint8_t)~low; r[4] = (uint8_t)~high; r[5] = low; r[6] = high;
    r[8] = 8;
    le16(r + 16, (int)(n & 0xffff)); le16(r + 18, (int)(~n & 0xffff)); le16(r + 22, (int)(n & 0xffff));
    r[33] = (uint8_t)(n & 0x7f); r[34] = low; r[37] = (uint8_t)(n & 0x7f); r[38] = low;
}

typedef struct { _Atomic uint64_t read, torn, neutral, control, waits, ready, finish; struct ready_input_state first; } race_result;

static bool race_consistent(const struct ready_input_state *s) {
    uint8_t low = (uint8_t)(s->lt / 257), high = (uint8_t)(s->rt / 257);
    uint16_t n = (uint16_t)(low | high << 8);
    /* Configurations of the swap test: raw with gyro, or raw without gyro and triggers through the curve. */
    if (s->buttons) return false;
    if ((uint16_t)s->gyro[0] != n) return s->gyro[0] == 0 && s->gyro[1] == 0 && s->accel[0] == 0 && !(s->touch[0] & READY_TOUCH_ACTIVE);
    return (uint16_t)s->gyro[1] == (uint16_t)~n && (uint16_t)s->accel[0] == n && (s->touch[0] & 0xff) == low &&
           s->touch[0] == s->touch[1] && abs(s->lx + s->rx) <= 300 && (s->touch[0] & READY_TOUCH_ACTIVE);
}

/* Published on purpose at the connection and when the interface opens: the player's
 * part is zero, and what is left still comes from one report. */
static bool race_neutral(const struct ready_input_state *s) {
    return !s->buttons && !s->lx && !s->ly && !s->rx && !s->ry && !s->lt && !s->rt && !s->gyro[0] && !s->gyro[1] && !s->gyro[2] &&
           !((s->touch[0] | s->touch[1]) & READY_TOUCH_ACTIVE) && s->touch[0] == s->touch[1] &&
           (!s->accel[0] || (s->accel[0] & 0xff) == (int)(s->touch[0] & 0xff));
}

static int reader_main(const char *path, const char *shared) {
    struct ready_input_bus *bus = open_bus(path);
    int fd = open(shared, O_RDWR);
    race_result *result = mmap(NULL, sizeof(*result), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (!bus || result == MAP_FAILED) return 2;
    struct ready_input_pad *pad = &bus->pads[0];
    uint32_t last = 0;
    atomic_store(&result->ready, 1);
    while (!atomic_load(&result->finish)) {
        uint32_t word = atomic_load(&bus->activity);
        struct ready_input_state s;
        uint32_t head = atomic_load_explicit(&pad->head, memory_order_acquire);
        if (head == last) {
            atomic_fetch_add(&bus->activity_waiters, 1);
            os_sync_wait_on_address_with_timeout(&bus->activity, word, 4, OS_SYNC_WAIT_ON_ADDRESS_SHARED, OS_CLOCK_MACH_ABSOLUTE_TIME, 50000000);
            atomic_fetch_sub(&bus->activity_waiters, 1);
            atomic_fetch_add_explicit(&result->waits, 1, memory_order_relaxed);
            continue;
        }
        /* Every report still in the ring, oldest first: the ones most at risk. */
        uint32_t from = head - last > READY_INPUT_RING ? head - READY_INPUT_RING + 1 : last + 1;
        for (uint32_t n = from; n != head + 1; n++) {
            if (!ready_input_read(pad, n, &s)) continue;
            atomic_fetch_add_explicit(&result->read, 1, memory_order_relaxed);
            if (s.report == n && race_neutral(&s)) atomic_fetch_add(&result->neutral, 1);
            else if ((s.report != n || !race_consistent(&s)) && !atomic_fetch_add(&result->torn, 1)) result->first = s;
        }
        last = head;
        /* Control: the same copies without looking at the sequence. The entry about
         * to be overwritten must sometimes be a mix, or this test proves nothing. */
        for (int i = 0; i < 64; i++) {
            memcpy(&s, (const void *)&pad->ring[atomic_load_explicit(&pad->head, memory_order_relaxed) & (READY_INPUT_RING - 1)].state, sizeof(s));
            if (!race_neutral(&s) && !race_consistent(&s)) atomic_fetch_add_explicit(&result->control, 1, memory_order_relaxed);
        }
    }
    return 0;
}

static void run_race(uint32_t reports, bool swap) {
    char shared[256], self[1024]; uint32_t size = sizeof(self);
    _NSGetExecutablePath(self, &size);
    snprintf(shared, sizeof(shared), "%s/ready-race-%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", getpid());
    int fd = open(shared, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, sizeof(race_result)));
    race_result *result = mmap(NULL, sizeof(*result), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ready_input_service *service = ready_input_service_start_isolated(NULL, NULL, NULL);
    uint64_t id = ready_input_service_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    ready_controller_config *a = malloc(sizeof(*a)), *b = malloc(sizeof(*b));
    ready_controller_config_default(a);
    a->raw = true;
    *b = *a;
    b->motion = b->touchpad = false;
    b->left.deadzone = 0.3f;
    ready_input_service_configure(service, id, a);
    uint8_t r[64];
    race_report(r, 0);
    ready_input_service_synthetic_report(service, id, r, 64, 0);
    pause_ms(50);                                       /* the states before this one are not numbered */
    pid_t child[2];
    char *arguments[] = { self, "--reader", (char *)ready_input_service_bus(service), shared, NULL };
    for (int i = 0; i < 2; i++) CHECK(!posix_spawn(&child[i], self, NULL, NULL, arguments, environ));
    CHECK(UNTIL(atomic_load(&result->ready), 5000));
    uint32_t swaps = 0;
    for (uint32_t n = 1; n <= reports; n++) {
        race_report(r, n);
        if (!ready_input_service_synthetic_report(service, id, r, 64, 0)) { CHECK(false, "report refused"); break; }
        if (swap && n % 64 == 0) { ready_input_service_configure(service, id, ++swaps & 1 ? b : a); }
        if (swap && n % 4096 == 0) ready_input_service_set_interface(service, n / 4096 & 1);
    }
    pause_ms(100);
    atomic_store(&result->finish, 1);
    int status[2] = {0};
    for (int i = 0; i < 2; i++) waitpid(child[i], &status[i], 0);
    CHECK(!status[0] && !status[1], "%x %x", status[0], status[1]);
    ready_controller_latency latency;
    ready_input_service_latency(service, id, &latency);
    printf("%s: %u reports, %llu reads in 2 other processes, %llu torn (%llu without the sequence check), %llu neutral, %u configuration swaps, process %.2f us average\n", swap ? "swap" : "race",
           latency.count, atomic_load(&result->read), atomic_load(&result->torn), atomic_load(&result->control), atomic_load(&result->neutral), swaps, (double)latency.process_average);
    CHECK(latency.count >= reports && atomic_load(&result->read) > reports / 20);
    CHECK(atomic_load(&result->neutral) <= 2 * (2 + (swap ? reports / 4096 : 0)), "%llu", atomic_load(&result->neutral));
    CHECK(atomic_load(&result->control) > 0);
    const struct ready_input_state *f = &result->first;
    CHECK(atomic_load(&result->torn) == 0, "first: report %u buttons %x sticks %d %d %d %d triggers %x %x gyro %d %d %d accel %d %d %d touch %x %x", f->report, f->buttons,
          f->lx, f->ly, f->rx, f->ry, f->lt, f->rt, f->gyro[0], f->gyro[1], f->gyro[2], f->accel[0], f->accel[1], f->accel[2], f->touch[0], f->touch[1]);
    ready_input_service_stop(service);
    munmap(result, sizeof(*result));
    close(fd);
    unlink(shared);
    free(a); free(b);
}

/* ---- Start and stop ---- */

static void *feed(void *context) {
    ready_input_service *service = ((void **)context)[0];
    uint64_t id = *(uint64_t *)((void **)context)[1];
    _Atomic bool *stop = ((void **)context)[2];
    uint8_t r[64];
    for (uint32_t n = 0; !atomic_load(stop); n++) { race_report(r, n); ready_input_service_synthetic_report(service, id, r, 64, 0); }
    return NULL;
}

static void test_restart(int cycles) {
    uint64_t start = mach_absolute_time();
    for (int i = 0; i < cycles; i++) {
        ready_input_service *service = ready_input_service_start_isolated(NULL, NULL, NULL);
        CHECK(service != NULL, "cycle %d %s", i, strerror(errno));
        if (!service) return;
        uint64_t id = ready_input_service_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
        _Atomic bool stop = false;
        void *context[3] = { service, &id, &stop };
        pthread_t thread;
        pthread_create(&thread, NULL, feed, context);
        usleep((useconds_t)(i * 37 % 1500));
        if (i & 1) ready_input_service_synthetic_remove(service, id); /* while reports arrive */
        atomic_store(&stop, true);
        pthread_join(thread, NULL);
        ready_input_service_stop(service);
    }
    printf("restart: %d cycles, %.2f ms each\n", cycles, us(mach_absolute_time() - start) / 1000 / cycles);
}

/* ---- Feedback, end to end ---- */

static void ask(struct ready_input_bus *bus, int slot, const struct ready_input_feedback *f) {
    struct ready_input_pad *pad = &bus->pads[slot];
    uint32_t lock = ready_input_feedback_begin(pad, 10000);
    memcpy(&pad->feedback, f, sizeof(*f));
    if (ready_input_feedback_end(bus, pad, lock))
        os_sync_wake_by_address_all(&bus->feedback_activity, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED);
}

static ready_simulated_output got(ready_input_simulator *simulator, int index) {
    ready_simulated_output o;
    ready_input_simulator_output(simulator, index, &o);
    return o;
}

static void test_output(void) {
    ready_input_service *service = ready_input_service_start_isolated(NULL, NULL, NULL);
    struct ready_input_bus *bus = open_bus(ready_input_service_bus(service));
    ready_input_simulator *simulator = ready_input_simulator_start(service, "dualsense-bt;dualsense-usb;ds4-bt;xbox-bt");
    CHECK(simulator != NULL);
    for (int i = 0; i < 4; i++) CHECK(UNTIL(got(simulator, i).reports > 0, 1000), "%d", i);
    ready_simulated_output o = got(simulator, 0);
    CHECK(o.feedback.blue == 64 && o.feedback.player_leds == 4 && !o.feedback.low_motor && o.feedback.valid & READY_FEEDBACK_LEFT_TRIGGER);
    CHECK(got(simulator, 2).poll_interval == 1);

    struct ready_input_feedback f = { .valid = 0x7f, .low_motor = 65535, .high_motor = 0x4040, .left_trigger_motor = 65535,
        .left_trigger = { 0x21, 1, 2, 3 }, .right_trigger = { 0x26, 9 }, .red = 1, .green = 2, .blue = 3, .player_leds = 0x1f, .mute_led = 1 };
    uint64_t start = mach_absolute_time();
    for (int i = 0; i < 4; i++) ask(bus, i, &f);
    for (int i = 0; i < 4; i++) CHECK(UNTIL(got(simulator, i).feedback.low_motor == 65535, 200), "%d", i);
    o = got(simulator, 0);
    printf("output: request to the pad %.0f us\n", us(o.time - start));
    CHECK(!memcmp(o.feedback.left_trigger, f.left_trigger, 11) && !memcmp(o.feedback.right_trigger, f.right_trigger, 11));
    CHECK(o.feedback.red == 1 && o.feedback.player_leds == 0x1f && o.feedback.mute_led == 1 && o.feedback.high_motor == 0x4040);
    CHECK(UNTIL(got(simulator, 3).feedback.left_trigger_motor == 65535, 200));

    /* Many requests in a row: few reports, the last one wins. */
    uint32_t before = got(simulator, 0).reports;
    start = mach_absolute_time();
    for (int i = 0; i < 2000; i++) { f.low_motor = (uint16_t)(i * 30); ask(bus, 0, &f); usleep(20); }
    f.low_motor = 0x8080;
    ask(bus, 0, &f);
    CHECK(UNTIL(got(simulator, 0).feedback.low_motor == 0x8080, 200));
    uint32_t sent = got(simulator, 0).reports - before;
    double ms = us(mach_absolute_time() - start) / 1000;
    printf("output: 2001 requests in %.0f ms, %u reports sent\n", ms, sent);
    CHECK(sent >= 2 && sent <= ms / 8 + 4);

    /* Profile: half rumble, no trigger effects, own colour. */
    ready_controller_config config;
    uint64_t id = ready_input_simulator_controller(simulator, 0);
    ready_input_service_configuration(service, id, &config);
    config.rumble = 0.5f; config.adaptive_triggers = config.lightbar_from_game = false; config.lightbar[0] = 99;
    ready_input_service_configure(service, id, &config);
    CHECK(UNTIL(got(simulator, 0).feedback.low_motor == 0x4040, 200));
    o = got(simulator, 0);
    CHECK(o.feedback.red == 99 && !o.feedback.left_trigger[0]);

    /* Interface: quiet, and its own test rumble; then the game's request again. */
    ready_input_service_set_interface(service, true);
    CHECK(UNTIL(!got(simulator, 1).feedback.low_motor && !got(simulator, 1).feedback.left_trigger[0], 200));
    struct ready_input_feedback local = { .valid = READY_FEEDBACK_RUMBLE, .high_motor = 65535 };
    ready_input_service_feedback(service, ready_input_simulator_controller(simulator, 1), &local);
    CHECK(UNTIL(got(simulator, 1).feedback.high_motor == 65535 && !got(simulator, 1).feedback.low_motor, 200));
    ready_input_service_set_interface(service, false);
    CHECK(UNTIL(got(simulator, 1).feedback.low_motor == 65535, 200));

    /* The game dies: nobody reads the pad any more. */
    ready_input_service_feedback(service, ready_input_simulator_controller(simulator, 1), NULL);
    uint64_t died = mach_absolute_time();
    CHECK(UNTIL(!got(simulator, 1).feedback.low_motor && !got(simulator, 3).feedback.low_motor, 4000));
    printf("output: quiet %.1f s after the last read\n", us(mach_absolute_time() - died) / 1e6);
    /* It was only paused. */
    atomic_store(&bus->pads[1].consumed_report, atomic_load(&bus->pads[1].head));
    CHECK(UNTIL(got(simulator, 1).feedback.low_motor == 65535, 1500));
    /* The session ended: the next game must not inherit the rumble. */
    ready_input_service_clear_feedback(service);
    CHECK(UNTIL(!got(simulator, 1).feedback.low_motor && !got(simulator, 1).feedback.left_trigger[0], 200));
    CHECK(!bus->pads[1].feedback.valid && !(atomic_load(&bus->pads[1].feedback_sequence) & 1));
    for (int i = 0; i < 4; i++) CHECK(got(simulator, i).corrupt == 0, "%d: %u of %u", i, got(simulator, i).corrupt, got(simulator, i).reports);
    ready_input_simulator_stop(simulator);
    ready_input_service_stop(service);
    munmap(bus, sizeof(*bus));
}

/* What the pad receives last, when the service stops with a game still rumbling. */
static ready_decoder stop_decoder;
static uint8_t stop_last[96];
static size_t stop_size;
static int stop_output(void *context, const uint8_t *data, size_t size) { (void)context; memcpy(stop_last, data, size); stop_size = size; return 0; }
static void test_stop_quiet(void) {
    static const ready_device_operations operations = { .output = stop_output };
    ready_input_service *service = ready_input_service_start_isolated(NULL, NULL, NULL);
    struct ready_input_bus *bus = open_bus(ready_input_service_bus(service));
    ready_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_BLUETOOTH, NULL, 0, "stop", &operations, &stop_decoder);
    struct ready_input_feedback f = { .valid = 0x7f, .low_motor = 65535, .left_trigger = { 0x21, 1 }, .red = 200 };
    ask(bus, 0, &f);
    pause_ms(50);
    ready_input_service_stop(service);
    CHECK(stop_size == 78 && stop_last[6] == 0 && stop_last[5] == 0 && stop_last[24] == 0 && stop_last[47] == 0 && stop_last[4] & 0x04);
    munmap(bus, sizeof(*bus));
}

/* ---- Calibration wizard against a worn simulated pad ---- */

typedef struct { float centre, shortest, longest, speed_mismatch; } roundness;

/* Follows the output for a while and compares it with where the thumb is. */
static roundness observe(ready_input_service *service, ready_input_simulator *simulator, int stick, const char *script, int ms) {
    roundness result = { .shortest = 9 };
    uint64_t id = ready_input_simulator_controller(simulator, 0);
    ready_input_simulator_script(simulator, 0, "idle");
    pause_ms(150);
    for (int i = 0; i < 100; i++) {
        struct ready_input_state s;
        ready_input_service_latest(service, id, &s, NULL);
        float x = (float)(stick ? s.rx : s.lx) / 32767, y = (float)(stick ? s.ry : s.ly) / 32767;
        result.centre = fmaxf(result.centre, hypotf(x, y));
        pause_ms(2);
    }
    ready_input_simulator_script(simulator, 0, script);
    pause_ms(50);
    uint64_t end = mach_absolute_time();
    while (us(mach_absolute_time() - end) < ms * 1000.0) {
        struct ready_input_state s;
        ready_input_service_latest(service, id, &s, NULL);
        float size = hypotf((float)(stick ? s.rx : s.lx), (float)(stick ? s.ry : s.ly)) / 32767;
        result.shortest = fminf(result.shortest, size);
        result.longest = fmaxf(result.longest, size);
        usleep(500);
    }
    return result;
}

static bool wizard(ready_input_service *service, ready_input_simulator *simulator, int stick, ready_flick_result *flick) {
    uint64_t id = ready_input_simulator_controller(simulator, 0);
    ready_input_simulator_script(simulator, 0, "idle");
    pause_ms(200);
    ready_input_service_capture_begin(service, id, stick, READY_CAPTURE_CENTER);
    int sessions = 0;
    for (int attempt = 0; attempt < 40 && sessions < 8; attempt++) {
        pause_ms(250);
        sessions += ready_input_service_capture_center_session(service, id, stick);
    }
    ready_capture_snapshot snapshot;
    CHECK(ready_input_service_capture_snapshot(service, id, stick, &snapshot) && snapshot.center_sessions == sessions && sessions >= 6, "%d", sessions);
    if (!ready_input_service_capture_finish(service, id, stick, NULL)) return false;

    ready_input_service_capture_begin(service, id, stick, READY_CAPTURE_CIRCULARITY);
    CHECK(!ready_input_service_capture_finish(service, id, stick, NULL));  /* nothing captured yet */
    ready_input_simulator_script(simulator, 0, "circle");
    int waited = 0;
    do { pause_ms(100); waited += 100; ready_input_service_capture_snapshot(service, id, stick, &snapshot); }
    while ((snapshot.circularity < 0.999f || waited < 12000) && waited < 30000);
    printf("wizard: stick %d circularity %.1f%% after %.1f s\n", stick, (double)snapshot.circularity * 100, waited / 1000.0);
    if (!ready_input_service_capture_finish(service, id, stick, NULL)) return false;

    ready_input_service_capture_begin(service, id, stick, READY_CAPTURE_FLICK);
    ready_input_simulator_script(simulator, 0, "flick");
    pause_ms(16000);
    ready_input_service_capture_snapshot(service, id, stick, &snapshot);
    printf("wizard: stick %d flicks out %d in %d, coverage %.0f%% of the travel, %.0f%% of the directions\n", stick, snapshot.outbound_samples,
           snapshot.inbound_samples, (double)snapshot.magnitude_coverage * 100, (double)snapshot.angular_coverage * 100);
    return ready_input_service_capture_finish(service, id, stick, flick);
}

static void test_wizard(const char *model) {
    char spec[128];
    snprintf(spec, sizeof(spec), "%s,wear=1,center=0.06:-0.05", model);
    events e = {0};
    ready_input_service *service = ready_input_service_start_isolated(NULL, on_event, &e);
    ready_input_simulator *simulator = ready_input_simulator_start(service, spec);
    CHECK(simulator != NULL);
    uint64_t id = ready_input_simulator_controller(simulator, 0);
    ready_controller_config config;
    ready_input_service_configuration(service, id, &config);
    config.left.deadzone = config.right.deadzone = 0;    /* to see the centre itself */
    ready_input_service_configure(service, id, &config);
    roundness before = observe(service, simulator, 0, "circle", 3000);
    ready_flick_result flick[2] = {{0}};
    for (int stick = 0; stick < 2; stick++) CHECK(wizard(service, simulator, stick, &flick[stick]) && flick[stick].applied, "%s stick %d", model, stick);
    CHECK(UNTIL(atomic_load(&e.settings) > 0, 3000));
    ready_input_service_configuration(service, id, &config);
    CHECK(config.left.center_calibrated && config.left.circularity_calibrated && config.left.bidirectional_calibrated && config.right.center_calibrated);
    for (int stick = 0; stick < 2; stick++) {
        roundness after = observe(service, simulator, stick, "circle", 3000);
        printf("wizard %s stick %d: centre off by %.3f%s, edge %.3f-%.3f; before %.3f, %.3f-%.3f; flick mismatch %.3f -> %.3f quality %.2f\n", model, stick,
               (double)after.centre, "", (double)after.shortest, (double)after.longest, (double)before.centre, (double)before.shortest,
               (double)before.longest, (double)flick[stick].mismatch_before, (double)flick[stick].mismatch_after, (double)flick[stick].quality);
        /* 1.00003: each axis is a whole number of 32767 on the bus */
        CHECK(after.centre < 0.03f && after.shortest > 0.96f && after.longest <= 1.00003f, "%f %f %.7f", (double)after.centre, (double)after.shortest, (double)after.longest);
        CHECK(flick[stick].mismatch_after < flick[stick].mismatch_before);
    }
    CHECK(before.shortest < 0.90f && before.centre > 0.05f, "the simulated stick was not worn: %f %f", (double)before.shortest, (double)before.centre);

    /* What was learned survives a save, a new connection and a load. */
    ready_input_service_configure(service, id, &config);
    ready_controller_config again;
    ready_input_service_configuration(service, id, &again);
    CHECK(!memcmp(again.left.map, config.left.map, sizeof(config.left.map)) && again.left.center_x == config.left.center_x &&
          !memcmp(again.right.outbound, config.right.outbound, sizeof(config.right.outbound)));
    /* A cancelled step changes nothing, and raw mode feeds a capture too. */
    config.raw = true;
    ready_input_service_configure(service, id, &config);
    ready_input_service_capture_begin(service, id, 0, READY_CAPTURE_CIRCULARITY);
    ready_input_simulator_script(simulator, 0, "circle");
    pause_ms(800);
    ready_capture_snapshot snapshot;
    ready_input_service_capture_snapshot(service, id, 0, &snapshot);
    CHECK(snapshot.circularity > 0.2f, "%f", (double)snapshot.circularity);
    ready_input_service_capture_cancel(service, id, 0);
    ready_input_service_configuration(service, id, &again);
    CHECK(!memcmp(again.left.map, config.left.map, sizeof(config.left.map)));
    ready_input_simulator_stop(simulator);
    ready_input_service_stop(service);
}

/* ---- Simulator ---- */

typedef struct { uint64_t hash; uint32_t count, decoded, corrupt; uint32_t buttons; ready_decoder decoder; float low, high; } stream;
static void hash_report(void *context, uint32_t index, const uint8_t *data, size_t size) {
    stream *s = context;
    (void)index;
    for (size_t i = 0; i < size; i++) s->hash = (s->hash ^ data[i]) * 0x100000001b3ull;
    ready_report_result result = ready_decoder_input(&s->decoder, data, size);
    s->count++;
    s->decoded += result == READY_REPORT_INPUT;
    s->corrupt += result == READY_REPORT_CORRUPT;
    s->buttons |= s->decoder.raw.buttons;
    s->low = fminf(s->low, s->decoder.raw.stick[0]); s->high = fmaxf(s->high, s->decoder.raw.stick[0]);
}

static void test_simulator(void) {
    static const struct { const char *name; uint16_t vendor, product; ready_controller_transport transport; uint32_t missing; float rate; int bits; } all[] = {
        { "dualsense-usb", 0x054c, 0x0ce6, READY_TRANSPORT_USB, READY_BUTTON_SHARE | 0x3c0000, 250, 8 },
        { "dualsense-bt", 0x054c, 0x0ce6, READY_TRANSPORT_BLUETOOTH, READY_BUTTON_SHARE | 0x3c0000, 800, 8 },
        { "edge-bt", 0x054c, 0x0df2, READY_TRANSPORT_BLUETOOTH, READY_BUTTON_SHARE, 800, 8 },
        { "ds4-usb", 0x054c, 0x09cc, READY_TRANSPORT_USB, READY_BUTTON_SHARE | READY_BUTTON_MUTE | 0x3c0000, 250, 8 },
        { "ds4-bt", 0x054c, 0x05c4, READY_TRANSPORT_BLUETOOTH, READY_BUTTON_SHARE | READY_BUTTON_MUTE | 0x3c0000, 800, 8 },
        { "elite-bt", 0x045e, 0x0b22, READY_TRANSPORT_BLUETOOTH, READY_BUTTON_SHARE | READY_BUTTON_MUTE | READY_BUTTON_TOUCHPAD, 125, 16 },
        { "xboxone-bt", 0x045e, 0x02e0, READY_TRANSPORT_BLUETOOTH, 0x3f0000 | READY_BUTTON_TOUCHPAD, 125, 16 },
        { "xbox-usb", 0x045e, 0x0b12, READY_TRANSPORT_USB, 0x3d0000 | READY_BUTTON_TOUCHPAD, 250, 16 },
        { "xbox360-usb", 0x045e, 0x028e, READY_TRANSPORT_USB, 0x3f0000 | READY_BUTTON_TOUCHPAD, 250, 16 },
        { "xbox-bt", 0x045e, 0x0b13, READY_TRANSPORT_BLUETOOTH, 0x3d0000 | READY_BUTTON_TOUCHPAD, 125, 16 },
        { "switchpro-usb", 0x057e, 0x2009, READY_TRANSPORT_USB, 0x3d0000 | READY_BUTTON_TOUCHPAD, 67, 12 },
        { "switchpro-bt", 0x057e, 0x2009, READY_TRANSPORT_BLUETOOTH, 0x3d0000 | READY_BUTTON_TOUCHPAD, 120, 12 },
        { "generic", 0x0079, 0x0006, READY_TRANSPORT_USB, 0x3f0000 | READY_BUTTON_TOUCHPAD | READY_BUTTON_GUIDE, 125, 8 },
        { "generic-1000", 0x3537, 0x1001, READY_TRANSPORT_USB, 0x3f0000 | READY_BUTTON_TOUCHPAD, 1000, 16 },
        { "generic-combined", 0x3537, 0x1093, READY_TRANSPORT_USB, 0x3f0000 | READY_BUTTON_TOUCHPAD | READY_BUTTON_GUIDE, 1000, 16 },
    };
    for (size_t i = 0; i < 12; i++) {                   /* those whose layout needs no descriptor */
        char spec[128];
        uint64_t hash[3];
        for (int run = 0; run < 3; run++) {
            stream s = { .low = 999 };
            ready_decoder_init(&s.decoder, all[i].vendor, all[i].product, all[i].transport, NULL, 0);
            snprintf(spec, sizeof(spec), "%s,script=buttons,seed=%d", all[i].name, run == 2 ? 8 : 7);
            CHECK(ready_input_simulator_generate(spec, (uint32_t)(all[i].rate * 8), hash_report, &s));
            CHECK(s.corrupt == 0 && s.decoded == s.count, "%s", spec);
            CHECK(s.buttons == (0x3fffffu & ~all[i].missing & ~0xc00u | ((READY_BUTTON_GUIDE | READY_BUTTON_TOUCHPAD) & ~all[i].missing)), "%s %x", spec, s.buttons);
            hash[run] = s.hash;
        }
        CHECK(hash[0] == hash[1] && hash[0] != hash[2], "%s", spec);
    }
    CHECK(!ready_input_simulator_generate("nothing", 1, hash_report, NULL));
    CHECK(!ready_input_simulator_generate("ds4-usb,script=/nonexistent", 1, hash_report, NULL));

    /* Every model live, four at a time, at its rate. */
    ready_input_service *service = ready_input_service_start_isolated(NULL, NULL, NULL);
    for (size_t i = 0; i < sizeof(all) / sizeof(*all); i += 4) {
        char spec[512] = "";
        for (size_t j = i; j < i + 4 && j < sizeof(all) / sizeof(*all); j++) {
            strlcat(spec, all[j].name, sizeof(spec)); strlcat(spec, ",script=buttons;", sizeof(spec));
        }
        ready_input_simulator *simulator = ready_input_simulator_start(service, spec);
        CHECK(simulator != NULL, "%s", spec);
        uint32_t seen[4] = {0};
        for (uint64_t start = mach_absolute_time(); us(mach_absolute_time() - start) < 7.6e6;)
            for (int k = 0; k < 4; k++) {
                struct ready_input_state s;
                if (ready_input_service_latest(service, ready_input_simulator_controller(simulator, k), &s, NULL)) seen[k] |= s.buttons;
                usleep(500);
            }
        ready_controller_info info[4];
        int count = ready_input_service_controllers(service, info, 4);
        for (int k = 0; k < count; k++) {
            uint32_t expected = 0x3fffffu & ~all[i + (size_t)k].missing;
            CHECK(seen[k] == expected, "%s %x not %x", all[i + (size_t)k].name, seen[k], expected);
            CHECK(fabsf(info[k].report_rate / all[i + (size_t)k].rate - 1) < 0.05f, "%s %f Hz", all[i + (size_t)k].name, (double)info[k].report_rate);
            CHECK(info[k].axis_bits == all[i + (size_t)k].bits, "%s %d", info[k].name, info[k].axis_bits);
            ready_controller_latency l;
            ready_input_service_latency(service, info[k].id, &l);
            printf("simulator %-17s %6.1f Hz, interval %5.0f us peak %5.0f, hid %4.1f/%6.1f us, process %.2f/%5.1f us\n", all[i + (size_t)k].name,
                   (double)info[k].report_rate, (double)l.interval_average, (double)l.interval_peak, (double)l.hid_average, (double)l.hid_peak,
                   (double)l.process_average, (double)l.process_peak);
        }
        ready_input_simulator_stop(simulator);
    }

    /* Calibrated motion, touch and battery through the Bluetooth feature report; a script file. */
    char path[256];
    snprintf(path, sizeof(path), "%s/ready-script-%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", getpid());
    FILE *file = fopen(path, "w");
    fputs("# test\nbattery 42\ngyro 100 -50 25\naccel 0 1 0.5\ntouch 0 960 540\nstick left 1 0\ntrigger right 0.5\npress north\nwait 500\n", file);
    fclose(file);
    char spec[512];
    snprintf(spec, sizeof(spec), "dualsense-bt,script=%s;ds4-dongle;ds4-bt,script=%s;switchpro-usb,script=%s", path, path, path);
    ready_input_simulator *simulator = ready_input_simulator_start(service, spec);
    pause_ms(400);
    for (int k = 0; k < 4; k += k ? 1 : 2) {
        struct ready_input_state s;
        CHECK(ready_input_service_latest(service, ready_input_simulator_controller(simulator, k), &s, NULL));
        CHECK(abs(s.gyro[0] - 1600) < 8 && abs(s.gyro[1] + 800) < 8 && abs(s.gyro[2] - 400) < 8, "%d %d %d", s.gyro[0], s.gyro[1], s.gyro[2]);
        CHECK(abs(s.accel[0]) < 20 && abs(s.accel[1] - 8192) < 20 && abs(s.accel[2] - 4096) < 20, "%d %d %d", s.accel[0], s.accel[1], s.accel[2]);
        CHECK(s.buttons == READY_BUTTON_NORTH && s.lx > 31000 && s.ly > -2000 && s.battery == (k == 3 ? 25 : 45), "%x %d %d %d", s.buttons, s.lx, s.ly, s.battery);
        if (k < 3) CHECK((s.touch[0] & READY_TOUCH_ACTIVE) && (s.touch[0] & 0xfff) == 960 && abs((int)(s.touch[0] >> 12 & 0xfff) - 540) < 3, "%x", s.touch[0]);
    }
    /* The adapter's pad goes away and comes back. */
    ready_controller_info info[4];
    CHECK(ready_input_service_controllers(service, info, 4) == 4);
    struct ready_input_bus *bus = open_bus(ready_input_service_bus(service));
    file = fopen(path, "w"); fputs("disconnect\nwait 400\nconnect\n", file); fclose(file);
    ready_input_simulator_script(simulator, 1, path);
    uint64_t dongle = ready_input_simulator_controller(simulator, 1);
    int slot = -1;
    for (int k = 0; k < 4; k++) if (info[k].id == dongle) slot = info[k].pad;
    CHECK(slot >= 0 && UNTIL(ready_input_service_controllers(service, info, 4) == 3 && !atomic_load(&bus->pads[slot].connected), 300));
    CHECK(UNTIL(ready_input_service_controllers(service, info, 4) == 4 && atomic_load(&bus->pads[slot].connected), 800));
    ready_input_simulator_stop(simulator);
    unlink(path);

    /* Reconnection: same slot, neutral while away although a button was held. */
    simulator = ready_input_simulator_start(service, "xbox-bt;dualsense-bt,script=reconnect");
    CHECK(UNTIL(buttons_of(bus, 1) == READY_BUTTON_SOUTH, 3000));
    uint32_t generation = atomic_load(&bus->pads[1].generation);
    CHECK(UNTIL(!atomic_load(&bus->pads[1].connected), 3000) && buttons_of(bus, 1) == 0);
    CHECK(UNTIL(atomic_load(&bus->pads[1].connected), 2000) && atomic_load(&bus->pads[1].generation) == generation + 2);
    ready_input_simulator_stop(simulator);
    CHECK(ready_input_service_controllers(service, info, 4) == 0);
    ready_input_service_stop(service);
    munmap(bus, sizeof(*bus));
}

/* ---- Slots, links and pads nobody understands ---- */

static ready_input_service *fresh(struct ready_input_bus **bus) {
    ready_input_service *service = ready_input_service_start_isolated(NULL, NULL, NULL);
    *bus = open_bus(ready_input_service_bus(service));
    return service;
}
static void finish(ready_input_service *service, struct ready_input_bus *bus) { ready_input_service_stop(service); munmap(bus, sizeof(*bus)); }

static _Atomic int recorded;
static _Atomic uint8_t recorded_last[96];
static _Atomic int recorded_result;
static int record(void *context, const uint8_t *data, size_t size) {
    (void)context;
    recorded++;
    for (size_t i = 0; i < size && !atomic_load(&recorded_result); i++) recorded_last[i] = data[i];
    return atomic_load(&recorded_result);
}

static void test_slots(void) {
    struct ready_input_bus *bus;
    ready_input_service *service = fresh(&bus);
    ready_controller_info info[8];
    /* One pad leaves and another comes: it is player one. */
    uint64_t a = ready_input_service_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    ready_input_service_synthetic_remove(service, a);
    uint64_t b = ready_input_service_synthetic_add(service, 0x045e, 0x0b13, READY_TRANSPORT_BLUETOOTH, NULL, 0);
    CHECK(atomic_load(&bus->pads[0].connected) && !atomic_load(&bus->pads[1].connected));
    ready_input_service_synthetic_remove(service, b);
    /* An adapter with no pad takes nothing; when its pad comes it gets the next slot, with its lights set again. */
    static const ready_device_operations operations = { .output = record };
    uint64_t dongle = ready_synthetic_add(service, 0x054c, 0x0ba0, READY_TRANSPORT_USB, NULL, 0, "dongle", &operations, NULL);
    a = ready_input_service_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    CHECK(ready_input_service_controllers(service, info, 8) == 1 && info[0].id == a && info[0].pad == 0);
    uint8_t r[64] = { 1, 128, 128, 128, 128, 0x28 };
    r[31] = 4;                                           /* no pad */
    ready_input_service_synthetic_report(service, dongle, r, 64, 0);
    pause_ms(30);
    CHECK(!ready_input_service_assign(service, dongle, 2) && recorded == 0);
    for (int round = 1; round <= 2; round++) {
        int before = recorded;
        r[31] = 0;
        ready_input_service_synthetic_report(service, dongle, r, 64, 0);
        CHECK(UNTIL(atomic_load(&bus->pads[1].connected) && buttons_of(bus, 1) == READY_BUTTON_SOUTH, 500));
        CHECK(UNTIL(recorded > before, 500), "round %d", round);
        r[31] = 4;
        ready_input_service_synthetic_report(service, dongle, r, 64, 0);
        CHECK(UNTIL(!atomic_load(&bus->pads[1].connected) && buttons_of(bus, 1) == 0, 500));
    }
    finish(service, bus);

    /* A wheel that got here anyway sends reports that mean nothing to us; a still Xbox pad sends none. */
    service = fresh(&bus);
    static const uint8_t strange[] = { 0x05,0x01,0x09,0x05,0xa1,0x01,0x06,0x00,0xff,0x09,0x01,0x15,0x00,0x26,0xff,0x00,0x75,0x08,0x95,0x20,0x81,0x02,0xc0 };
    a = ready_input_service_synthetic_add(service, 0x1234, 0x0001, READY_TRANSPORT_USB, strange, sizeof(strange));
    b = ready_input_service_synthetic_add(service, 0x045e, 0x0b13, READY_TRANSPORT_BLUETOOTH, NULL, 0);
    uint64_t start = mach_absolute_time();
    bool denied = false;
    while (us(mach_absolute_time() - start) < 5e6 && !denied) {
        uint8_t noise_report[32] = { (uint8_t)mach_absolute_time() };
        ready_input_service_synthetic_report(service, a, noise_report, 32, 0);
        pause_ms(10);
        ready_input_service_controllers(service, info, 8);
        denied = info[0].access == READY_ACCESS_DENIED;
    }
    double waited = us(mach_absolute_time() - start) / 1e6;
    printf("slots: a pad with meaningless reports is released after %.1f s\n", waited);
    CHECK(denied && waited > 1.9 && waited < 3.6 && info[0].error == kIOReturnUnsupported && info[0].pad == -1 && info[1].access == READY_ACCESS_EXCLUSIVE);
    CHECK(UNTIL(!atomic_load(&bus->pads[1].connected) || !atomic_load(&bus->pads[0].connected), 100));
    finish(service, bus);
}

/* A pad that leaves while it rumbles: the next one in its place is quiet. */
static void test_slot_feedback(void) {
    struct ready_input_bus *bus;
    ready_input_service *service = fresh(&bus);
    for (int round = 0; round < 50; round++) {
        uint64_t id = ready_input_service_synthetic_add(service, 0x045e, 0x0b13, READY_TRANSPORT_BLUETOOTH, NULL, 0);
        CHECK(UNTIL(atomic_load(&bus->pads[0].connected), 500));
        CHECK(!bus->pads[0].feedback.valid && !bus->pads[0].feedback.low_motor && !(atomic_load(&bus->pads[0].feedback_sequence) & 1));
        struct ready_input_feedback f = { .valid = READY_FEEDBACK_RUMBLE, .low_motor = 65535 };
        ask(bus, 0, &f);
        CHECK(bus->pads[0].feedback.low_motor == 65535);
        ready_input_service_synthetic_remove(service, id);
        CHECK(UNTIL(!atomic_load(&bus->pads[0].connected), 500));
    }
    finish(service, bus);
}

static void test_merge(void) {
    struct ready_input_bus *bus;
    ready_input_service *service = fresh(&bus);
    ready_controller_info info[8];
    static const char *const pairs[2][2] = { { "dualsense-bt,serial=5,script=circle,noise=0", "dualsense-usb,serial=5,script=circle,noise=0" },
                                             { "switchpro-bt,serial=6,script=circle,noise=0", "switchpro-usb,serial=6,script=circle,noise=0" } };
    for (int i = 0; i < 2; i++) {
        ready_input_simulator *first = ready_input_simulator_start(service, pairs[i][0]);
        CHECK(UNTIL(atomic_load(&bus->pads[0].connected), 2000));
        CHECK(ready_input_service_controllers(service, info, 8) == 1 && info[0].transport == READY_TRANSPORT_BLUETOOTH && !strchr(info[0].key, '#'));
        uint64_t id = info[0].id;
        char key[64];
        strlcpy(key, info[0].key, sizeof(key));
        ready_controller_config *config = malloc(sizeof(*config)), *again = malloc(sizeof(*again));
        ready_input_service_configuration(service, id, config);
        config->left.center_calibrated = true; config->left.center_x = 131; config->remap[12] = 13;
        ready_input_service_configure(service, id, config);
        ready_input_service_capture_begin(service, id, 1, READY_CAPTURE_CIRCULARITY);
        pause_ms(300);
        uint32_t generation = atomic_load(&bus->pads[0].generation);

        /* The cable goes in: one controller, the same, now on USB, and nothing of it is lost. */
        ready_input_simulator *second = ready_input_simulator_start(service, pairs[i][1]);
        CHECK(UNTIL(ready_input_service_controllers(service, info, 8) == 1 && info[0].transport == READY_TRANSPORT_USB, 3000), "%d", info[0].transport);
        CHECK(info[0].id == id && info[0].pad == 0 && !strcmp(info[0].key, key), "%s %s", info[0].key, key);
        CHECK(atomic_load(&bus->pads[0].generation) == generation || i == 1, "%u %u", atomic_load(&bus->pads[0].generation), generation);
        for (int k = 1; k < 4; k++) CHECK(!atomic_load(&bus->pads[k].connected));
        ready_input_service_configuration(service, id, again);
        CHECK(again->left.center_x == 131 && again->remap[12] == 13);
        uint32_t head = atomic_load(&bus->pads[0].head);
        pause_ms(300);
        head = atomic_load(&bus->pads[0].head) - head;
        CHECK(i ? head >= 14 && head <= 30 : head >= 60 && head <= 90, "%u reports: one link only", head);
        ready_capture_snapshot snapshot;
        CHECK(ready_input_service_capture_snapshot(service, id, 1, &snapshot) && snapshot.step == READY_CAPTURE_CIRCULARITY && snapshot.circularity > 0.1f);
        ready_input_service_capture_cancel(service, id, 1);
        struct ready_input_feedback f = { .valid = READY_FEEDBACK_RUMBLE, .low_motor = 65535 };
        ask(bus, 0, &f);
        CHECK(UNTIL(got(second, 0).feedback.low_motor == 65535, 300) && !got(first, 0).feedback.low_motor && !got(second, 0).corrupt);
        ready_input_service_clear_feedback(service);

        /* And out again: back on Bluetooth. */
        generation = atomic_load(&bus->pads[0].generation);
        ready_input_simulator_stop(second);
        CHECK(UNTIL(ready_input_service_controllers(service, info, 8) == 1 && info[0].transport == READY_TRANSPORT_BLUETOOTH, 2000));
        CHECK(info[0].id == id && info[0].pad == 0 && atomic_load(&bus->pads[0].generation) == generation && atomic_load(&bus->pads[0].connected));
        head = atomic_load(&bus->pads[0].head);
        pause_ms(300);
        CHECK(atomic_load(&bus->pads[0].head) - head > 20);
        ready_input_service_configuration(service, id, again);
        CHECK(again->left.center_x == 131);
        ready_input_simulator_stop(first);
        CHECK(ready_input_service_controllers(service, info, 8) == 0 && !atomic_load(&bus->pads[0].connected));
        free(config); free(again);
    }
    /* Bluetooth after USB stays in reserve. */
    uint64_t cable = ready_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0, "both", NULL, NULL);
    uint64_t radio = ready_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_BLUETOOTH, NULL, 0, "both", NULL, NULL);
    CHECK(ready_input_service_controllers(service, info, 8) == 1 && info[0].id == cable && info[0].transport == READY_TRANSPORT_USB && info[0].pad == 0);
    uint8_t r[64] = { 1, 128, 128, 128, 128, 0, 0, 0, 0x28 };
    CHECK(!ready_input_service_synthetic_report(service, radio, r, 64, 0) && ready_input_service_synthetic_report(service, cable, r, 64, 0));
    CHECK(ready_input_service_latest(service, radio, NULL, NULL));  /* the other link's id leads to the controller */
    finish(service, bus);                                /* with both there */
}

static void test_switch(void) {
    struct ready_input_bus *bus;
    ready_input_service *service = fresh(&bus);
    ready_controller_info info[8];
    ready_input_simulator *simulator = ready_input_simulator_start(service, "switchpro-usb,noise=0,center=0:0;switchpro-bt,noise=0,center=0:0");
    CHECK(UNTIL(ready_input_service_controllers(service, info, 8) == 2 && atomic_load(&bus->pads[1].connected), 1000));
    CHECK(strcmp(info[0].key, info[1].key) && info[0].capabilities == (READY_CAP_RUMBLE | READY_CAP_PLAYER_LEDS | READY_CAP_MOTION | READY_CAP_BATTERY));
    for (int i = 0; i < 2; i++) {
        /* Its own calibration was read: a stick at rest is exactly in the middle, at the end exactly there. */
        float raw[4];
        struct ready_input_state s;
        CHECK(UNTIL((ready_input_service_latest(service, ready_input_simulator_controller(simulator, i), &s, raw), s.accel[1]), 300)); /* first full report */
        CHECK(raw[0] == 128 && raw[1] == 128 && raw[2] == 128 && raw[3] == 128 && s.accel[1] == 8192, "%f %f %f %f %d", (double)raw[0], (double)raw[1], (double)raw[2], (double)raw[3], s.accel[1]);
        ready_input_simulator_script(simulator, i, "circle");
    }
    float low = 999, high = 0;
    for (int n = 0; n < 1500; n++) {
        float raw[4];
        ready_input_service_latest(service, ready_input_simulator_controller(simulator, 1), NULL, raw);
        for (int i = 0; i < 4; i++) { low = fminf(low, raw[i]); high = fmaxf(high, raw[i]); }
        pause_ms(1);
    }
    CHECK(fabsf(low - (128 - 127 * 0.97f)) < 0.5f && fabsf(high - (128 + 127 * 0.97f)) < 0.5f, "%f %f", (double)low, (double)high);
    struct ready_input_feedback f = { .valid = READY_FEEDBACK_RUMBLE, .low_motor = 65535, .high_motor = 65535 };
    ask(bus, 0, &f); ask(bus, 1, &f);
    for (int i = 0; i < 2; i++) CHECK(UNTIL(got(simulator, i).feedback.low_motor == 65535 && got(simulator, i).feedback.high_motor == 65535, 300), "%d", i);
    CHECK(got(simulator, 0).feedback.player_leds == 1 && got(simulator, 1).feedback.player_leds == 3);
    uint32_t sent = got(simulator, 0).reports;
    pause_ms(500);                                       /* the motors are fed while they run */
    sent = got(simulator, 0).reports - sent;
    CHECK(sent >= 8 && sent <= 12, "%u", sent);
    ready_input_service_clear_feedback(service);
    CHECK(UNTIL(!got(simulator, 0).feedback.low_motor && !got(simulator, 1).feedback.high_motor, 300));
    sent = got(simulator, 0).reports;
    pause_ms(200);
    CHECK(got(simulator, 0).reports == sent && !got(simulator, 0).corrupt && !got(simulator, 1).corrupt);
    ready_input_simulator_stop(simulator);

    /* Over USB a pad that answers nothing is useless: released. Over Bluetooth its short reports are enough. */
    simulator = ready_input_simulator_start(service, "switchpro-usb,mute=1;switchpro-bt,mute=1,script=buttons");
    uint64_t start = mach_absolute_time();
    CHECK(UNTIL(ready_input_service_controllers(service, info, 8) == 2 && (info[0].access == READY_ACCESS_DENIED || info[1].access == READY_ACCESS_DENIED), 6000));
    printf("switch: a pad that does not answer is released after %.1f s\n", us(mach_absolute_time() - start) / 1e6);
    int silent = info[0].access == READY_ACCESS_DENIED ? 0 : 1;
    CHECK(info[silent].error == kIOReturnNotResponding && info[silent].pad == -1 && info[!silent].pad == 0 && info[!silent].transport == READY_TRANSPORT_BLUETOOTH);
    CHECK(atomic_load(&bus->pads[0].connected) && !atomic_load(&bus->pads[1].connected));
    uint32_t seen = 0;
    for (int n = 0; n < 8000; n++) { seen |= buttons_of(bus, 0); pause_ms(1); }
    CHECK((seen & 0xf33f) == 0xf33f, "%x", seen);
    ready_input_simulator_stop(simulator);
    finish(service, bus);
}

/* ---- What a filter owes a pad that sends only changes ---- */

static void test_settle(void) {
    struct ready_input_bus *bus;
    ready_input_service *service = fresh(&bus);
    uint64_t id = ready_input_service_synthetic_add(service, 0x045e, 0x0b13, READY_TRANSPORT_BLUETOOTH, NULL, 0);
    ready_controller_config *config = malloc(sizeof(*config));
    for (int mode = 0; mode < 4; mode++) {              /* off, smoothing, angular filter, both */
        ready_input_service_configuration(service, id, config);
        config->left.deadzone = config->right.deadzone = 0;
        config->left.smoothing = config->right.smoothing = mode & 1;
        config->left.smoothing_factor = config->right.smoothing_factor = 1;
        config->left.angular_filter = mode >> 1;
        config->left.angular_filter_strength = 1;
        config->left.angular_filter_adaptive = false;
        ready_input_service_configure(service, id, config);
        uint32_t start = atomic_load(&bus->pads[0].head);
        uint8_t r[17] = { 1 };
        const int moves[3][2] = { { 65535, 32768 }, { 32768, 0 }, { 32768, 32768 } }; /* right, up, let go */
        struct ready_input_state s = {0};
        int sent = 0;
        for (int step = 0; step < 3; step++) {
            for (int n = 0; n < 12; n++) {               /* the thumb moves there, then the pad says nothing more */
                int from[2] = { step ? moves[step - 1][0] : 32768, step ? moves[step - 1][1] : 32768 };
                for (int axis = 0; axis < 2; axis++) le16(r + 1 + 2 * axis, from[axis] + (moves[step][axis] - from[axis]) * (n + 1) / 12);
                le16(r + 5, 32768); le16(r + 7, 32768);
                ready_input_service_synthetic_report(service, id, r, 17, 0);
                sent++;
                pause_ms(8);
            }
            uint32_t last;
            int quiet = 0;
            do { last = atomic_load(&bus->pads[0].head); pause_ms(100); } while (last != atomic_load(&bus->pads[0].head) && ++quiet < 40);
            ready_input_latest(&bus->pads[0], &s);
            /* Where the output is without any filter. */
            const int want[3][2] = { { 32639, 0 }, { 0, 32639 }, { 0, 0 } };
            CHECK(abs(s.lx - want[step][0]) < 8 && abs(s.ly - want[step][1]) < 8, "mode %d step %d: %d %d", mode, step, s.lx, s.ly);
        }
        uint32_t head = atomic_load(&bus->pads[0].head);
        pause_ms(200);
        CHECK(atomic_load(&bus->pads[0].head) == head, "the timer did not stop");
        printf("settle: mode %d, %d reports from the pad, %u states published\n", mode, sent, head - start);
        if (!mode) CHECK(head - start == (uint32_t)sent, "%u", head - start);
        else CHECK(head - start > (uint32_t)sent);
    }
    /* Detached while it still moves. */
    uint8_t r[17] = { 1, 0xff, 0xff, 0, 0x80, 0, 0x80, 0, 0x80 };
    ready_input_service_synthetic_report(service, id, r, 17, 0);
    ready_input_service_synthetic_remove(service, id);
    pause_ms(50);
    struct ready_input_state s;
    CHECK(ready_input_latest(&bus->pads[0], &s) && !s.lx && !s.ly && !atomic_load(&bus->pads[0].connected));
    free(config);
    finish(service, bus);
}

/* ---- Output that fails, and the last word at the end ---- */

static void *quiet_thread(void *device) { ready_output_quiet(device); return NULL; }

static void test_retry(void) {
    struct ready_input_bus *bus;
    ready_input_service *service = fresh(&bus);
    static const ready_device_operations operations = { .output = record };
    recorded = 0;
    uint64_t id = ready_synthetic_add(service, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0, "retry", &operations, NULL);
    struct ready_input_feedback f = { .valid = READY_FEEDBACK_RUMBLE, .low_motor = 65535 };
    ready_input_service_feedback(service, id, &f);
    CHECK(UNTIL(recorded_last[4] == 255, 300));
    atomic_store(&recorded_result, kIOReturnTimeout);
    int before = recorded;
    f.low_motor = 0;
    ready_input_service_feedback(service, id, &f);
    pause_ms(1000);
    int attempts = recorded - before;
    CHECK(attempts >= 4 && attempts <= 9, "%d", attempts);   /* 10 ms, doubled up to half a second */
    CHECK(recorded_last[4] == 255);
    atomic_store(&recorded_result, 0);
    CHECK(UNTIL(recorded_last[4] == 0, 700));
    pause_ms(50);
    before = recorded;
    pause_ms(700);
    CHECK(recorded == before);
    printf("retry: %d attempts in the first second of a failing link\n", attempts);

    /* The output thread is late: it decided to rumble and waits for the link while the pad is being silenced. */
    ready_device *device = ready_device_find(service, id);
    int wrong = 0;
    for (int i = 0; i < 100; i++) {
        pthread_t thread;
        f.low_motor = (uint16_t)(0x8000 + i * 257);
        pthread_mutex_lock(&device->io);
        ready_input_service_feedback(service, id, &f);
        usleep(2500);                                    /* past the gap between two writes: it is at the lock */
        pthread_create(&thread, NULL, quiet_thread, device);
        usleep(200);
        pthread_mutex_unlock(&device->io);
        pthread_join(thread, NULL);
        usleep(3000);
        wrong += recorded_last[4] != 0;
        atomic_store(&device->quiet, false);
        atomic_store(&device->forget, true);
    }
    CHECK(wrong == 0, "%d of 100 pads left rumbling", wrong);
    ready_device_release(device);
    finish(service, bus);
}

/* ---- Garbage ---- */

static void test_fuzz(uint32_t rounds) {
    uint64_t state = 42;
    static const uint16_t ids[][2] = { { 0x054c, 0x0ce6 }, { 0x054c, 0x05c4 }, { 0x054c, 0x0ba0 }, { 0x045e, 0x0b13 }, { 0x045e, 0x0b12 },
                                       { 0x045e, 0x028e }, { 0x3537, 0x1093 }, { 1, 2 }, { 0x057e, 0x2009 } };
    static const uint8_t seed[] = { 0x05,0x01,0x09,0x05,0xa1,0x01,0x85,0x01,0x15,0x00,0x27,0xff,0xff,0x00,0x00,0x75,0x10,0x95,0x04,0x09,0x30,0x09,0x31,0x09,0x33,
        0x09,0x34,0x81,0x02,0x75,0x08,0x95,0x02,0x09,0x32,0x09,0x35,0x81,0x02,0x25,0x07,0x75,0x04,0x95,0x01,0x09,0x39,0x81,0x42,0x25,0x01,0x75,0x01,0x95,0x0b,
        0x05,0x09,0x19,0x01,0x29,0x0b,0x81,0x02,0xc0 };
#define NEXT (state = state * 6364136223846793005ull + 1442695040888963407ull, (uint32_t)(state >> 33))
    uint32_t usable = 0;
    for (uint32_t n = 0; n < rounds; n++) {
        size_t size = NEXT % 200;
        uint8_t *descriptor = malloc(size ? size : 1);   /* exact size, for the address sanitizer */
        for (size_t i = 0; i < size; i++) descriptor[i] = i < sizeof(seed) && n % 4 ? seed[i] : (uint8_t)NEXT;
        for (uint32_t i = 0; size && i < n % 5; i++) { size_t at = NEXT % size; descriptor[at] = (uint8_t)NEXT; }
        const uint16_t *id = ids[NEXT % 9];
        ready_decoder d;
        ready_decoder_init(&d, id[0], id[1], NEXT % 3, descriptor, size);
        usable += d.plan.usable;
        ready_claims_pad(id[0], id[1], false, descriptor, size);
        for (int k = 0; k < 8; k++) {
            size_t length = NEXT % 100 + 1;
            uint8_t *r = malloc(length);
            for (size_t i = 0; i < length; i++) r[i] = (uint8_t)NEXT;
            if (k & 1) r[0] = (uint8_t[]){ 1, 2, 4, 7, 0x11, 0x20, 0x31, 0, 0x30, 0x21, 0x3f }[NEXT % 11];
            ready_decoder_input(&d, r, length);
            for (int i = 0; i < 4; i++) CHECK(d.raw.stick[i] >= 0 && d.raw.stick[i] <= 255, "%f", (double)d.raw.stick[i]);
            ready_motion_calibration m;
            ready_motion_parse(d.family, k & 2, r, length, &m);
            free(r);
        }
        free(descriptor);
    }
    printf("fuzz: %u descriptors, %u usable, 8 reports each\n", rounds, usable);
}

/* ---- Opening a real HID device ---- */

/* Any device that is neither keyboard nor pointer and needs no permission, opened
 * shared: nothing is taken from the user. It covers the code a pad goes through,
 * except exclusive access and the reports. */
static void test_link(void) {
    io_iterator_t iterator;
    io_service_t entry = 0;
    IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(kIOHIDDeviceKey), &iterator);
    for (io_service_t service; (service = IOIteratorNext(iterator)); IOObjectRelease(service)) {
        CFTypeRef permission = IORegistryEntryCreateCFProperty(service, CFSTR("RequiresTCCAuthorization"), NULL, 0);
        CFTypeRef page = IORegistryEntryCreateCFProperty(service, CFSTR(kIOHIDPrimaryUsagePageKey), NULL, 0);
        int number = 0;
        if (page) CFNumberGetValue(page, kCFNumberIntType, &number);
        if (!permission && number == kHIDPage_Consumer && !entry) { entry = service; IOObjectRetain(entry); }
        if (permission) CFRelease(permission);
        if (page) CFRelease(page);
    }
    IOObjectRelease(iterator);
    if (!entry) { printf("link: skipped, no harmless HID device here\n"); return; }

    for (ready_hid_path path = READY_PATH_DEVICE; path <= READY_PATH_LEGACY; path++) {
        ready_hid_link link;
        ready_hid_clients clients;
        IOReturn result = ready_link_open(&link, entry, false, path, &clients);
        CHECK(!result && link.path == path && clients.known && clients.ours_open && !clients.ours_exclusive && !clients.ours_silenced, "path %d %x", path, result);
        printf("link: path %d opened shared, kernel lists us %d, others %d\n", path, clients.ours_open, clients.others);
        ready_link_close(&link);
        CHECK(!ready_link_clients(entry).ours_open);
    }
    dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_NOW);
    uint64_t identifier;
    IORegistryEntryGetRegistryEntryID(entry, &identifier);
    ready_input_service *service = ready_input_service_start_isolated(NULL, NULL, NULL);
    ready_input_service_set_exclusive(service, false);
    struct ready_input_bus *bus = open_bus(ready_input_service_bus(service));
    /* Not a pad: on the list for Windows, and never opened. */
    uint32_t generation = atomic_load(&bus->others_generation), activity = atomic_load(&bus->activity);
    ready_devices_add(service, entry);
    ready_devices_add(service, entry);                  /* twice: one entry */
    int listed = 0;
    for (unsigned i = 0; i < READY_INPUT_OTHERS; i++) listed += atomic_load(&bus->others[i]) == identifier;
    CHECK(listed == 1 && atomic_load(&bus->others_generation) == generation + 1 && atomic_load(&bus->activity) != activity);
    CHECK(!ready_link_clients(entry).ours_open);
    ready_devices_remove(service, identifier);
    for (unsigned i = 0; i < READY_INPUT_OTHERS; i++) CHECK(atomic_load(&bus->others[i]) != identifier);
    CHECK(atomic_load(&bus->others_generation) == generation + 2);
    munmap(bus, sizeof(*bus));
    ready_devices_open(service, entry, 0x1234, 1, READY_TRANSPORT_OTHER, NULL, 0); /* as if it were one */
    ready_controller_info info[16];
    int count = ready_input_service_controllers(service, info, 16), found = -1;
    for (int i = 0; i < count; i++) if (info[i].key[0] && strncmp(info[i].key, "synthetic", 9)) found = i;
    CHECK(found >= 0 && info[found].access == READY_ACCESS_SHARED && !info[found].error && info[found].pad >= 0);
    CHECK(service->activity != NULL);                   /* App Nap is held off */
    ready_device *device = found < 0 ? NULL : ready_device_find(service, info[found].id);
    CHECK(device && device->scheduled && device->entry == identifier);
    if (device) {
        ready_device_pause(device);
        CHECK(!device->scheduled);
        ready_device_resume(device);
        CHECK(device->scheduled);
    }
    ready_device_release(device);
    ready_devices_remove(service, identifier);
    CHECK(ready_input_service_controllers(service, info, 16) == count - 1 && !service->activity && !ready_link_clients(entry).ours_open);
    ready_devices_open(service, entry, 0x1234, 1, READY_TRANSPORT_OTHER, NULL, 0); /* and stop with it open */
    ready_input_service_stop(service);
    CHECK(!ready_link_clients(entry).ours_open);
    IOObjectRelease(entry);
}

/* ---- Cost of the report path ---- */

/* malloc calls it for every allocation and release of the process. */
extern void (*malloc_logger)(uint32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t);
static pthread_t path_thread;
static uint32_t path_allocations;
static void count_allocation(uint32_t type, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uint32_t e) {
    (void)type; (void)a; (void)b; (void)c; (void)d; (void)e;
    if (pthread_equal(pthread_self(), path_thread)) path_allocations++;
}

typedef struct { ready_device *device; uint8_t (*reports)[96]; uint8_t *sizes; int count; double average, worst; } path_call;
static void path_run(void *argument) {
    path_call *call = argument;
    uint64_t total = 0, worst = 0;
    path_thread = pthread_self();
    path_allocations = 0;
    malloc_logger = count_allocation;
    for (int i = 0; i < call->count; i++) {
        uint64_t start = mach_absolute_time();
        ready_hid_report(call->device, call->reports[i], call->sizes[i], start);
        uint64_t spent = mach_absolute_time() - start;
        total += spent;
        if (spent > worst) worst = spent;
    }
    malloc_logger = NULL;
    call->average = us(total) / call->count;
    call->worst = us(worst);
}
static void keep_report(void *context, uint32_t index, const uint8_t *data, size_t size) {
    path_call *call = context;
    memcpy(call->reports[index], data, size);
    call->sizes[index] = (uint8_t)size;
}

static void test_path(void) {
    static const struct { const char *name; uint16_t vendor, product; ready_controller_transport transport; } models[] = {
        { "dualsense-bt", 0x054c, 0x0ce6, READY_TRANSPORT_BLUETOOTH }, { "ds4-usb", 0x054c, 0x09cc, READY_TRANSPORT_USB },
        { "elite-bt", 0x045e, 0x0b22, READY_TRANSPORT_BLUETOOTH } };
    ready_input_service *service = ready_input_service_start_isolated(NULL, NULL, NULL);
    for (int i = 0; i < 3; i++) {
        uint64_t id = ready_input_service_synthetic_add(service, models[i].vendor, models[i].product, models[i].transport, NULL, 0);
        ready_controller_config *config = malloc(sizeof(*config));
        ready_input_service_configuration(service, id, config);
        config->left.smoothing = config->left.angular_filter = config->right.angular_filter = true; /* everything on */
        config->left.angle_snapping = config->left.backlash = 0.02f;
        config->left.curve = READY_CURVE_WIDE;
        config->remap[0] = 1; config->remap[1] = 0;
        ready_input_service_configure(service, id, config);
        free(config);
        path_call call = { .device = ready_device_find(service, id), .count = 20000 };
        call.reports = calloc((size_t)call.count, 96);
        call.sizes = calloc((size_t)call.count, 1);
        char spec[64];
        snprintf(spec, sizeof(spec), "%s,script=circle", models[i].name);
        CHECK(ready_input_simulator_generate(spec, (uint32_t)call.count, keep_report, &call));
        ready_hid_call(service, path_run, &call);
        printf("path: %-13s %.3f us for a report, worst %.1f us of %d, %u allocations\n", models[i].name, call.average, call.worst, call.count, path_allocations);
        CHECK(path_allocations == 0);
        free(call.reports); free(call.sizes);
        ready_device_release(call.device);
        ready_input_service_synthetic_remove(service, id);
    }
    ready_input_service_stop(service);
}

/* ---- Latency of the bus ---- */

typedef struct { _Atomic uint64_t count, ready, finish; uint32_t ns[1 << 18]; } latency_result;

static int latency_main(const char *path, const char *shared, bool realtime) {
    struct ready_input_bus *bus = open_bus(path);
    int fd = open(shared, O_RDWR);
    latency_result *result = mmap(NULL, sizeof(*result), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (!bus || result == MAP_FAILED) return 2;
    if (realtime) ready_thread_realtime(); else pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint32_t last = atomic_load(&bus->pads[0].head);
    atomic_fetch_add(&bus->activity_waiters, 1);
    atomic_store(&result->ready, 1);
    while (!atomic_load(&result->finish)) {
        uint32_t word = atomic_load(&bus->activity);
        struct ready_input_state s;
        if (!ready_input_latest(&bus->pads[0], &s) || s.report == last) {
            os_sync_wait_on_address_with_timeout(&bus->activity, word, 4, OS_SYNC_WAIT_ON_ADDRESS_SHARED, OS_CLOCK_MACH_ABSOLUTE_TIME, 100000000);
            continue;
        }
        uint64_t now = mach_absolute_time();
        last = s.report;
        atomic_store_explicit(&bus->pads[0].consumed_time, now, memory_order_relaxed);
        atomic_store_explicit(&bus->pads[0].consumed_report, s.report, memory_order_release);
        uint64_t index = atomic_fetch_add(&result->count, 1);
        if (index < 1 << 18) result->ns[index] = (uint32_t)(us(now - s.publish_time) * 1000);
    }
    atomic_fetch_sub(&bus->activity_waiters, 1);
    return 0;
}

static int by_value(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return (x > y) - (x < y); }

static void test_latency(double seconds) {
    char shared[256], self[1024]; uint32_t size = sizeof(self);
    _NSGetExecutablePath(self, &size);
    static const char *const specs[] = { "dualsense-usb,script=circle", "dualsense-bt,script=circle" };
    for (int load = 0; load < 2; load++)
        for (int spec = 0; spec < 2; spec++)
            for (int realtime = 0; realtime < 2; realtime++) {
                snprintf(shared, sizeof(shared), "%s/ready-latency-%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", getpid());
                int fd = open(shared, O_RDWR | O_CREAT | O_TRUNC, 0600);
                if (ftruncate(fd, sizeof(latency_result))) return;
                latency_result *result = mmap(NULL, sizeof(*result), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                ready_input_service *service = ready_input_service_start_isolated(NULL, NULL, NULL);
                pid_t child, busy[16];
                int cores = (int)sysconf(_SC_NPROCESSORS_ONLN), workers = load ? (cores > 16 ? 16 : cores) : 0;
                char *spin[] = { self, "--spin", NULL };
                for (int i = 0; i < workers; i++) posix_spawn(&busy[i], self, NULL, NULL, spin, environ);
                ready_input_simulator *simulator = ready_input_simulator_start(service, specs[spec]);
                char *arguments[] = { self, realtime ? "--latency-rt" : "--latency", (char *)ready_input_service_bus(service), shared, NULL };
                posix_spawn(&child, self, NULL, NULL, arguments, environ);
                CHECK(UNTIL(atomic_load(&result->ready), 5000));
                uint64_t id = ready_input_simulator_controller(simulator, 0);
                ready_input_service_latency_reset(service, id);
                usleep((useconds_t)(seconds * 1e6));
                ready_controller_latency l;
                ready_input_service_latency(service, id, &l);
                atomic_store(&result->finish, 1);
                waitpid(child, NULL, 0);
                for (int i = 0; i < workers; i++) { kill(busy[i], SIGKILL); waitpid(busy[i], NULL, 0); }
                size_t count = atomic_load(&result->count);
                if (count > 1 << 18) count = 1 << 18;
                CHECK(count > 100);
                qsort(result->ns, count, 4, by_value);
                printf("latency %-13.13s consumer %s, %s: publish->read p50 %.1f p99 %.1f p99.9 %.1f max %.1f us (%zu); hand-off->HID thread %.1f/%.1f, process %.2f/%.1f us\n",
                       specs[spec], realtime ? "real-time" : "user-inter", load ? "all cores busy" : "idle machine ", result->ns[count / 2] / 1e3,
                       result->ns[count * 99 / 100] / 1e3, result->ns[count * 999 / 1000] / 1e3, result->ns[count - 1] / 1e3, count,
                       (double)l.hid_average, (double)l.hid_peak, (double)l.process_average, (double)l.process_peak);
                ready_input_simulator_stop(simulator);
                ready_input_service_stop(service);
                munmap(result, sizeof(*result));
                close(fd);
                unlink(shared);
            }
}

/* ---- The socket of the Linux Wine: this is the client side of its winebus ---- */

struct wire { uint32_t type, size; uint8_t payload[1024]; };
static char socket_path[128];
static int wire_connect(void) {
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    strlcpy(address.sun_path, socket_path, sizeof(address.sun_path));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0), one = 1;
    struct timeval limit = { .tv_sec = 2 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    if (connect(fd, (struct sockaddr *)&address, sizeof(address))) { close(fd); return -1; }
    return fd;
}
static bool wire_read(int fd, struct wire *message) {
    message->type = 0;
    if (recv(fd, message, 8, MSG_WAITALL) != 8 || message->size > sizeof(message->payload)) return false;
    return !message->size || recv(fd, message->payload, message->size, MSG_WAITALL) == (ssize_t)message->size;
}
static void wire_write(int fd, uint32_t type, const void *payload, uint32_t size) {
    uint8_t bytes[64];
    memcpy(bytes, &type, 4); memcpy(bytes + 4, &size, 4); memcpy(bytes + 8, payload, size);
    (void)!send(fd, bytes, 8 + size, 0);
}
static int wire_greet(void) {
    struct wire message;
    int fd = wire_connect();
    wire_write(fd, 1, (uint32_t[]){ 1, 77 }, 8);
    CHECK(wire_read(fd, &message) && message.type == 101 && message.size == 8);
    uint32_t hello[2]; memcpy(hello, message.payload, 8);
    CHECK(hello[0] == 1 && hello[1] == (uint32_t)getpid());
    return fd;
}
static uint32_t wire_word(const struct wire *message, size_t offset) { uint32_t v; memcpy(&v, message->payload + offset, 4); return v; }
static int wire_axis(const struct wire *message, int axis) { int16_t v; memcpy(&v, message->payload + 8 + 2 * axis, 2); return v; }
static bool wire_quiet(int fd) { pause_ms(30); char byte; return recv(fd, &byte, 1, MSG_DONTWAIT | MSG_PEEK) < 0 && errno == EAGAIN; }
static void socket_publish(struct ready_input_bus *bus, unsigned pad, struct ready_input_state state) {
    if (ready_input_publish(bus, pad, &state)) ready_bus_wake(&bus->activity);
}
static void socket_plug(struct ready_input_bus *bus, unsigned pad, bool connected, uint32_t capabilities) {
    atomic_store(&bus->pads[pad].capabilities, capabilities);
    atomic_store(&bus->pads[pad].connected, connected);
    atomic_fetch_add(&bus->pads[pad].generation, 1);
    ready_bus_signal(bus);
}
static void wire_rumble(int fd, uint32_t id, uint16_t low, uint16_t high, uint32_t ms) {
    struct { uint32_t id; uint16_t motors[4]; uint32_t ms; } request = { id, { low, high, 0, 0 }, ms };
    wire_write(fd, 2, &request, sizeof(request));
}
#define MOTORS(low, high) ({ struct ready_input_feedback f_; uint32_t s_; \
    ready_input_feedback_read(&bus->pads[0], &f_, &s_) && f_.low_motor == (low) && f_.high_motor == (high); })

static struct ready_input_bus *socket_bus(char name[64], int *lock) {
    char wanted[40];
    snprintf(wanted, sizeof(wanted), "shm:/ready-socket.%d", getpid());
    snprintf(socket_path, sizeof(socket_path), "/tmp/ready-socket-%d", getpid());
    unlink(socket_path);
    struct ready_input_bus *bus = ready_bus_create(wanted, name, 64, lock);
    CHECK(bus != NULL, "%s", strerror(errno));
    return bus;
}

static void test_socket(void) {
    char name[64];
    int lock;
    struct wire message;
    struct ready_input_bus *bus = socket_bus(name, &lock);
    CHECK(!ready_input_socket_start("shm:/ready-nothing", socket_path) && errno == ENOENT);
    CHECK(access(socket_path, F_OK) != 0);
    ready_input_socket *server = ready_input_socket_start(name, socket_path);
    CHECK(server != NULL, "%s", strerror(errno));
    CHECK(!ready_input_socket_start(name, socket_path) && errno == EADDRINUSE);
    struct stat info;
    CHECK(!stat(socket_path, &info) && S_ISSOCK(info.st_mode) && (info.st_mode & 0777) == 0600);

    /* A pad that was there before Wine, with something held. */
    socket_publish(bus, 0, (struct ready_input_state){ .buttons = READY_BUTTON_L1, .lx = 5, .battery = 255 });
    socket_plug(bus, 0, true, READY_CAP_RUMBLE);
    int fd = wire_greet();
    CHECK(wire_read(fd, &message) && message.type == 102 && message.size == 208);
    uint32_t id = wire_word(&message, 0);
    CHECK(id && wire_word(&message, 4) == 0x028e045e && wire_word(&message, 8) == 0x00010114 && wire_word(&message, 12) == 3);
    CHECK(!strcmp((char *)message.payload + 16, "Xbox 360 Controller") && !message.payload[144]);
    CHECK(wire_read(fd, &message) && message.type == 104 && message.size == 20 && wire_word(&message, 0) == id);
    CHECK(wire_word(&message, 4) == 1u << 9 && wire_axis(&message, 0) == 5 && wire_axis(&message, 1) == -1);
    CHECK(UNTIL(ready_input_socket_clients(server) == 1, 100));

    /* Every button has its place, in the order of SDL_GamepadButton. */
    static const uint32_t order[] = { READY_BUTTON_SOUTH, READY_BUTTON_EAST, READY_BUTTON_WEST, READY_BUTTON_NORTH, READY_BUTTON_BACK,
        READY_BUTTON_GUIDE, READY_BUTTON_START, READY_BUTTON_L3, READY_BUTTON_R3, READY_BUTTON_L1, READY_BUTTON_R1,
        READY_BUTTON_UP, READY_BUTTON_DOWN, READY_BUTTON_LEFT, READY_BUTTON_RIGHT };
    for (unsigned i = 0; i < 15; i++) {
        socket_publish(bus, 0, (struct ready_input_state){ .buttons = order[i] });
        CHECK(wire_read(fd, &message) && message.type == 104 && wire_word(&message, 4) == 1u << i, "button %u", i);
    }
    /* Mute and the touchpad have SDL's places of misc1 and the touchpad, for the PlayStation pads. */
    socket_publish(bus, 0, (struct ready_input_state){ .buttons = READY_BUTTON_MUTE | READY_BUTTON_TOUCHPAD });
    CHECK(wire_read(fd, &message) && message.type == 104 && wire_word(&message, 4) == (1u << 15 | 1u << 20));
    /* What winebus makes of an axis is what was on the bus: it computes -y - 1 again. */
    static const int16_t values[] = { -32768, -32767, -1, 0, 1, 32766, 32767 };
    for (unsigned i = 0; i < 7; i++) {
        int16_t v = values[i], w = values[6 - i];
        socket_publish(bus, 0, (struct ready_input_state){ .lx = v, .ly = v, .rx = w, .ry = w, .lt = (uint16_t)(i * 10922), .rt = 65535 });
        CHECK(wire_read(fd, &message) && wire_axis(&message, 0) == v && -wire_axis(&message, 1) - 1 == v && wire_axis(&message, 2) == w &&
              -wire_axis(&message, 3) - 1 == w && wire_axis(&message, 4) == (int)(i * 10922) / 2 && wire_axis(&message, 5) == 32767, "axis %d", v);
    }
    /* Motion, touch and buttons that the format lacks are not a change. */
    struct ready_input_state same = { .lx = 32767, .ly = 32767, .rx = -32768, .ry = -32768, .lt = 65532, .rt = 65535 };
    for (int i = 0; i < 50; i++) { same.gyro[0] = (int16_t)i; same.buttons = i & 1 ? READY_BUTTON_SHARE | READY_BUTTON_PADDLE1 : 0; socket_publish(bus, 0, same); }
    CHECK(wire_quiet(fd));
    CHECK(UNTIL(atomic_load(&bus->pads[0].consumed_report) == atomic_load(&bus->pads[0].head), 100));

    /* A second Wine process gets everything too; one that leaves takes its rumble along. */
    int other = wire_greet();
    CHECK(wire_read(other, &message) && message.type == 102);
    uint32_t other_id = wire_word(&message, 0);
    CHECK(wire_read(other, &message) && message.type == 104 && wire_axis(&message, 0) == 32767);
    wire_rumble(other, other_id, 40000, 100, 1000);
    CHECK(UNTIL(MOTORS(40000, 100), 500));
    close(other);
    CHECK(UNTIL(MOTORS(0, 0), 500));
    wire_rumble(fd, id, 1, 2, 1000);
    CHECK(UNTIL(MOTORS(1, 2), 500));
    wire_rumble(fd, id + 1000, 9, 9, 1000);          /* no such pad */
    wire_rumble(fd, 0, 9, 9, 1000);
    pause_ms(1100);
    CHECK(MOTORS(1, 2));                              /* runs until it is told to stop */
    wire_rumble(fd, id, 5, 5, 0);
    CHECK(UNTIL(MOTORS(0, 0), 500));

    /* Another controller in the slot, or the same one back in time, keeps the Windows device. */
    wire_rumble(fd, id, 7, 7, 1000);
    CHECK(UNTIL(MOTORS(7, 7), 500));
    socket_publish(bus, 0, (struct ready_input_state){ .buttons = READY_BUTTON_EAST });
    CHECK(wire_read(fd, &message) && wire_word(&message, 4) == 2);
    socket_plug(bus, 0, false, 0);
    CHECK(wire_read(fd, &message) && message.type == 104 && wire_word(&message, 0) == id && !wire_word(&message, 4)); /* at rest */
    pause_ms(500);
    socket_publish(bus, 0, (struct ready_input_state){ .lx = 99 });
    socket_plug(bus, 0, true, 0);
    CHECK(wire_read(fd, &message) && message.type == 104 && wire_word(&message, 0) == id && wire_axis(&message, 0) == 99);
    for (int i = 0; i < 20; i++) { socket_plug(bus, 0, false, 0); pause_ms(i % 3); socket_plug(bus, 0, true, 0); }
    pause_ms(50);
    bool same_device = true;
    while (!wire_quiet(fd)) same_device &= wire_read(fd, &message) && message.type == 104 && wire_word(&message, 0) == id;
    CHECK(same_device);
    socket_publish(bus, 0, (struct ready_input_state){ .lx = 100 });
    CHECK(wire_read(fd, &message) && wire_word(&message, 0) == id && wire_axis(&message, 0) == 100);
    wire_rumble(fd, id, 8, 8, 1000);                  /* and the new one gets its rumble */
    CHECK(UNTIL(MOTORS(8, 8), 500));
    wire_rumble(fd, id, 0, 0, 0);

    /* One that is gone is unplugged after a while, two not at the same time. */
    socket_plug(bus, 2, true, 0);
    socket_plug(bus, 3, true, 0);
    CHECK(wire_read(fd, &message) && message.type == 102 && wire_word(&message, 12) == 3);
    uint32_t second = wire_word(&message, 0);
    CHECK(wire_read(fd, &message) && message.type == 104 && wire_word(&message, 0) == second);
    CHECK(wire_read(fd, &message) && message.type == 102);
    uint32_t third = wire_word(&message, 0);
    CHECK(wire_read(fd, &message) && message.type == 104 && third != second && third != id);
    uint64_t gone = mach_absolute_time();
    socket_plug(bus, 2, false, 0);
    socket_plug(bus, 3, false, 0);
    CHECK(!wire_read(fd, &message));                  /* two seconds of nothing */
    CHECK(wire_read(fd, &message) && message.type == 103 && message.size == 4 && wire_word(&message, 0) == second);
    double first_ms = us(mach_absolute_time() - gone) / 1000;
    socket_plug(bus, 1, true, 0);                     /* waits for its turn */
    CHECK(wire_read(fd, &message) && message.type == 102, "%u", message.type);
    uint32_t fourth = wire_word(&message, 0);
    double next_ms = us(mach_absolute_time() - gone) / 1000;
    CHECK(wire_read(fd, &message) && message.type == 104);
    CHECK(wire_read(fd, &message) && message.type == 103 && wire_word(&message, 0) == third);
    CHECK(first_ms > 2990 && first_ms < 3200 && next_ms > first_ms + 990 && next_ms < first_ms + 1200, "%.0f %.0f", first_ms, next_ms);
    socket_plug(bus, 1, false, 0);
    CHECK(!wire_read(fd, &message));
    CHECK(wire_read(fd, &message) && message.type == 103 && wire_word(&message, 0) == fourth);
    /* Back in its place after its device was removed: the same id, so the same Windows device path,
     * which a game that lost the pad opens again (DirectInput's Acquire). */
    socket_plug(bus, 1, true, 0);
    CHECK(wire_read(fd, &message) && message.type == 102 && wire_word(&message, 0) == fourth, "%u", wire_word(&message, 0));
    CHECK(wire_read(fd, &message) && message.type == 104 && wire_word(&message, 0) == fourth);
    socket_plug(bus, 1, false, 0);
    CHECK(!wire_read(fd, &message));
    CHECK(wire_read(fd, &message) && message.type == 103 && wire_word(&message, 0) == fourth);

    /* Wrong version, nonsense, too long, byte by byte. The good client does not notice. */
    int bad = wire_connect();
    wire_write(bad, 1, (uint32_t[]){ 2, 1 }, 8);
    CHECK(wire_read(bad, &message) && message.type == 101 && wire_word(&message, 0) == 1);
    CHECK(recv(bad, &message, 1, 0) == 0);
    close(bad);
    bad = wire_connect();
    wire_write(bad, 1, (uint32_t[]){ 1, 1 }, 4);      /* short hello: ignored */
    wire_write(bad, 55, "abc", 3);
    CHECK(wire_quiet(bad));
    (void)!send(bad, (uint32_t[]){ 2, 5000 }, 8, 0);
    CHECK(recv(bad, &message, 1, 0) == 0);
    close(bad);
    bad = wire_connect();
    const uint32_t hello[] = { 1, 8, 1, 5 };
    for (unsigned i = 0; i < sizeof(hello); i++) { (void)!send(bad, (const char *)hello + i, 1, 0); usleep(500); }
    CHECK(wire_read(bad, &message) && message.type == 101);
    close(bad);
    int many[12];
    for (int i = 0; i < 12; i++) many[i] = wire_connect();
    pause_ms(20);
    for (int i = 0; i < 12; i++) if (many[i] >= 0) close(many[i]);
    CHECK(UNTIL(ready_input_socket_clients(server) == 1, 500));
    socket_publish(bus, 0, (struct ready_input_state){ .lx = 1234 });
    CHECK(wire_read(fd, &message) && message.type == 104 && wire_axis(&message, 0) == 1234);

    /* A client that stops reading gets what fits, and after that the newest state. */
    for (int i = 0; i < 20000; i++) { socket_publish(bus, 0, (struct ready_input_state){ .lx = (int16_t)(i + 1) }); if (i % 50 == 0) usleep(200); }
    pause_ms(50);
    int value = 0, backwards = 0, received = 0;
    do { if (!wire_read(fd, &message)) break; received++; backwards += wire_axis(&message, 0) <= value; value = wire_axis(&message, 0); } while (value != 20000);
    CHECK(value == 20000 && !backwards && received > 64, "last %d, %d backwards, %d received", value, backwards, received);

    /* No press is lost at 8 kHz, in order. */
    int wrong = 0;
    pid_t child = fork();
    if (!child) {
        uint64_t next = mach_absolute_time();
        for (int i = 1; i <= 16000; i++) {
            socket_publish(bus, 0, (struct ready_input_state){ .buttons = i & 1 ? READY_BUTTON_SOUTH : 0, .lx = (int16_t)i });
            next += 3000; /* 125 us at 24 MHz */
            mach_wait_until(next);
        }
        _exit(0);
    }
    for (int i = 1; i <= 16000; i++) if (!wire_read(fd, &message) || wire_axis(&message, 0) != i || wire_word(&message, 4) != (uint32_t)(i & 1)) wrong++;
    waitpid(child, NULL, 0);
    CHECK(!wrong, "%d wrong", wrong);

    /* Behind, only the newest sticks go out, but every press and release does, in order:
     * a full socket holds back a script, which then leaves at once. */
    int waiting = -1, still = 0;
    for (int i = 1; i <= 20000 && still < 3; i++) {
        socket_publish(bus, 0, (struct ready_input_state){ .lx = (int16_t)(i % 20000 + 1) });
        usleep(200);
        int queued = 0;
        if (i % 20 == 0 && !ioctl(fd, FIONREAD, &queued)) { still = queued == waiting ? still + 1 : 0; waiting = queued; }
    }
    CHECK(still == 3, "the socket did not fill");
    pause_ms(20);
    for (int i = 1; i <= 40; i++) {
        bool held = (i > 10 && i <= 20) || i == 31; /* pressed at 11, released at 21, pressed and released at 31-32 */
        socket_publish(bus, 0, (struct ready_input_state){ .buttons = held ? READY_BUTTON_SOUTH : 0, .lx = (int16_t)(30000 + i) });
    }
    int script[8][2], scripted = 0, older = 0;
    do {
        if (!wire_read(fd, &message)) break;
        value = wire_axis(&message, 0);
        if (value <= 30000) { older += scripted != 0; continue; }
        if (scripted < 8) { script[scripted][0] = value; script[scripted][1] = (int)wire_word(&message, 4); }
        scripted++;
    } while (value != 30040);
    CHECK(!older && scripted == 4 && script[0][0] == 30020 && script[0][1] == 1 && script[1][0] == 30030 && !script[1][1] &&
          script[2][0] == 30031 && script[2][1] == 1 && script[3][0] == 30040 && !script[3][1],
          "%d sent, %d older after them", scripted, older);

    /* The service closes the bus, then the socket goes. */
    ready_bus_destroy(bus, name, lock);
    CHECK(wire_read(fd, &message) && message.type == 104 && !wire_axis(&message, 0));
    ready_input_socket_stop(server);
    CHECK(recv(fd, &message, 1, 0) == 0);
    CHECK(access(socket_path, F_OK) != 0);
    close(fd);

    /* With the real service, again and again, while a pad plays. */
    ready_input_service *service = ready_input_service_start_isolated(NULL, NULL, NULL);
    ready_input_simulator *simulator = ready_input_simulator_start(service, "dualsense-bt,script=buttons;ds4-usb,script=reconnect");
    ready_input_service_set_interface(service, false);
    for (int i = 0; i < 100; i++) {
        server = ready_input_socket_start(ready_input_service_bus(service), socket_path);
        CHECK(server != NULL);
        if (i % 3) { fd = wire_greet(); for (int n = 0; n < i % 7; n++) wire_read(fd, &message); if (i % 2) close(fd); }
        ready_input_socket_stop(server);
        if (i % 3 && !(i % 2)) close(fd);
    }
    ready_input_simulator_stop(simulator);
    ready_input_service_stop(service);
}

/* The kind of pad the profile chooses is the one announced; another kind is another device. */
static void expect_added(int fd, uint32_t ids, uint32_t version, const char *name, uint32_t *id) {
    struct wire message;
    CHECK(wire_read(fd, &message) && message.type == 102 && message.size == 208, "type %u", message.type);
    *id = wire_word(&message, 0);
    CHECK(*id && wire_word(&message, 4) == ids && wire_word(&message, 8) == version, "%08x %08x", wire_word(&message, 4), wire_word(&message, 8));
    CHECK(!strcmp((char *)message.payload + 16, name), "%s", (char *)message.payload + 16);
    CHECK(wire_read(fd, &message) && message.type == 104 && wire_word(&message, 0) == *id);
}
static void test_socket_identity(void) {
    char name[64];
    int lock;
    struct wire message;
    uint32_t id, before;
    struct ready_input_bus *bus = socket_bus(name, &lock);
    ready_input_socket *server = ready_input_socket_start(name, socket_path);
    CHECK(server != NULL, "%s", strerror(errno));
    atomic_store(&bus->pads[0].identity, READY_IDENTITY_DUALSENSE);
    socket_publish(bus, 0, (struct ready_input_state){ .battery = 255 });
    socket_plug(bus, 0, true, READY_CAP_RUMBLE);
    int fd = wire_greet();
    expect_added(fd, 0x0ce6054c, 0x00010100, "DualSense Wireless Controller", &id);
    static const struct { uint32_t identity, ids; const char *name; } next[] = {
        { READY_IDENTITY_DUALSHOCK4, 0x09cc054c, "Wireless Controller" },
        { READY_IDENTITY_XBOX360, 0x028e045e, "Xbox 360 Controller" },
    };
    for (unsigned i = 0; i < 2; i++) {
        before = id;
        atomic_store(&bus->pads[0].identity, next[i].identity);
        socket_plug(bus, 0, true, READY_CAP_RUMBLE);
        CHECK(wire_read(fd, &message) && message.type == 103 && wire_word(&message, 0) == before, "type %u", message.type);
        expect_added(fd, next[i].ids, next[i].identity == READY_IDENTITY_XBOX360 ? 0x00010114 : 0x00010100, next[i].name, &id);
        CHECK(id != before);
    }
    /* The same kind again in its place keeps the device. */
    socket_plug(bus, 0, true, READY_CAP_RUMBLE);
    CHECK(wire_quiet(fd));
    close(fd);
    ready_input_socket_stop(server);
    ready_bus_destroy(bus, name, lock);
}

static void test_socket_latency(int count) {
    char name[64];
    int lock, pace;
    struct wire message;
    struct ready_input_bus *bus = socket_bus(name, &lock);
    ready_input_socket *server = ready_input_socket_start(name, socket_path);
    socket_plug(bus, 0, true, 0);
    int fd = wire_greet();
    wire_read(fd, &message); wire_read(fd, &message);
    uint32_t *ns = malloc((size_t)count * 4);
    for (int load = 0; load < 2; load++) {
        pid_t busy[16];
        char self[1024]; uint32_t size = sizeof(self);
        _NSGetExecutablePath(self, &size);
        int workers = load ? (int)sysconf(_SC_NPROCESSORS_ONLN) : 0;
        for (int i = 0; i < workers && i < 16; i++) posix_spawn(&busy[i], self, NULL, NULL, (char *[]){ self, "--spin", NULL }, environ);
        ready_thread_realtime();
        /* Two threads would hide nothing: the answer is awaited before the next report. */
        uint64_t next = mach_absolute_time();
        for (pace = 0; pace < count; pace++) {
            next += 24000;
            mach_wait_until(next);
            uint64_t start = mach_absolute_time();
            socket_publish(bus, 0, (struct ready_input_state){ .lx = (int16_t)(pace % 30000 + 1 + load) });
            if (!wire_read(fd, &message)) break;
            ns[pace] = (uint32_t)(us(mach_absolute_time() - start) * 1000);
        }
        for (int i = 0; i < workers && i < 16; i++) { kill(busy[i], SIGKILL); waitpid(busy[i], NULL, 0); }
        CHECK(pace == count);
        qsort(ns, (size_t)pace, 4, by_value);
        printf("socket latency, %s: publish->read p50 %.1f p99 %.1f max %.1f us (%d)\n", load ? "all cores busy" : "idle machine",
               ns[pace / 2] / 1e3, ns[pace * 99 / 100] / 1e3, ns[pace - 1] / 1e3, pace);
    }
    free(ns);
    close(fd);
    ready_input_socket_stop(server);
    ready_bus_destroy(bus, name, lock);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 2 && !strcmp(argv[1], "--owner")) return owner_main(argv[2]);
    if (argc > 3 && !strcmp(argv[1], "--reader")) return reader_main(argv[2], argv[3]);
    if (argc > 3 && !strncmp(argv[1], "--latency", 9)) return latency_main(argv[2], argv[3], argv[1][9] != 0);
    if (argc > 1 && !strcmp(argv[1], "--spin")) { alarm(60); for (volatile uint64_t x = 0;; x++) {} }
    double scale = getenv("READY_TEST_SCALE") ? atof(getenv("READY_TEST_SCALE")) : 1;
    const char *const all[] = { "golden", "fuzz", "service", "bus", "race", "swap", "restart", "output", "simulator", "wizard", "path", "link", "slots", "merge", "switch", "settle", "retry", "socket" };
    int names = argc > 1 ? argc - 1 : (int)(sizeof(all) / sizeof(*all));
    for (int i = 0; i < names; i++) {
        const char *name = argc > 1 ? argv[i + 1] : all[i];
        int before = failures;
        if (!strcmp(name, "golden")) test_golden();
        else if (!strcmp(name, "fuzz")) test_fuzz((uint32_t)(200000 * scale));
        else if (!strcmp(name, "service")) test_service();
        else if (!strcmp(name, "bus")) test_bus();
        else if (!strcmp(name, "race")) run_race((uint32_t)(3000000 * scale), false);
        else if (!strcmp(name, "swap")) run_race((uint32_t)(1000000 * scale), true);
        else if (!strcmp(name, "restart")) test_restart((int)(200 * scale));
        else if (!strcmp(name, "output")) { test_output(); test_stop_quiet(); }
        else if (!strcmp(name, "simulator")) test_simulator();
        else if (!strcmp(name, "wizard")) { test_wizard("dualsense-bt"); test_wizard("generic-1000"); }
        else if (!strcmp(name, "path")) test_path();
        else if (!strcmp(name, "link")) test_link();
        else if (!strcmp(name, "slots")) { test_slots(); test_slot_feedback(); }
        else if (!strcmp(name, "merge")) test_merge();
        else if (!strcmp(name, "switch")) test_switch();
        else if (!strcmp(name, "settle")) test_settle();
        else if (!strcmp(name, "retry")) test_retry();
        else if (!strcmp(name, "socket")) { test_socket(); test_socket_identity(); }
        else if (!strcmp(name, "socket-latency")) { test_socket_latency(i + 2 < argc ? atoi(argv[i + 2]) : 5000); i++; }
        else if (!strcmp(name, "latency")) { test_latency(i + 2 < argc ? atof(argv[i + 2]) : 10); i++; }
        else { printf("unknown test %s\n", name); return 2; }
        printf("%s %s\n", failures == before ? "ok  " : "FAIL", name);
    }
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
