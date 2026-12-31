/* SPDX-License-Identifier: MIT
 * Card lighting: see ready_gpu_led.h. Register maps are those of the
 * controllers' public descriptions (as used by OpenRGB); only volatile
 * registers are written. */
#include "ready_gpu_led.h"
#include "ready_gpu_tuning.h"
#include "ready_host_format.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PCI_DEVICE "/sys/bus/pci/devices/0000:00:00.0/"

enum { PROTOCOL_MSI_V1 = 1, PROTOCOL_SAPPHIRE_GLOW_V1 };

typedef struct {
    uint16_t vendor, device, subvendor, subdevice;
    int protocol;
    uint8_t address;
    const char *name;
} board;

/* Boards whose controller and address are known. */
static const board boards[] = {
    {0x10de, 0x1e07, 0x1462, 0x3715, PROTOCOL_MSI_V1, 0x68, "MSI GeForce RTX 2080 Ti Gaming X Trio"},
    {0x10de, 0x1e04, 0x1462, 0x3715, PROTOCOL_MSI_V1, 0x68, "MSI GeForce RTX 2080 Ti Gaming X Trio"},
    {0x10de, 0x1e07, 0x1462, 0x3716, PROTOCOL_MSI_V1, 0x68, "MSI GeForce RTX 2080 Ti Gaming X Trio"},
    {0x1002, 0x687f, 0x1da2, 0xe37f, PROTOCOL_SAPPHIRE_GLOW_V1, 0x55, "Sapphire Radeon RX Vega 56/64 Nitro+"},
};

static struct {
    const board *board;
    int vendor;
    long fd;
    unsigned bus;
    bool saved, changed;
    uint8_t original[8];
    char reason[96];
} led = {.fd = -1};

void ready_gpu_led_request_defaults(ready_gpu_led_request *r)
{
    r->mode = READY_LED_DEFAULT;
    r->color = 0xffffff;
    r->brightness = 100;
    r->speed = 1;
}

bool ready_gpu_led_parse(ready_gpu_led_request *r, const char *key, const char *value)
{
    if (!strcmp(key, "led.mode")) {
        r->mode = !strcmp(value, "off") ? READY_LED_OFF : !strcmp(value, "static") ? READY_LED_STATIC
                : !strcmp(value, "breathing") ? READY_LED_BREATHING : !strcmp(value, "cycle") ? READY_LED_CYCLE
                : READY_LED_DEFAULT;
    } else if (!strcmp(key, "led.color")) r->color = (unsigned)strtoul(value[0] == '#' ? value + 1 : value, NULL, 16) & 0xffffff;
    else if (!strcmp(key, "led.brightness")) { const int b = atoi(value); r->brightness = b < 0 ? 0 : b > 100 ? 100 : b; }
    else if (!strcmp(key, "led.speed")) { const int s = atoi(value); r->speed = s < 0 ? 0 : s > 2 ? 2 : s; }
    else return false;
    return true;
}

static unsigned sysfs_hex(const char *name)
{
    char path[160], text[32];
    ready_host_snprintf(path, sizeof(path), PCI_DEVICE "%s", name);
    return ready_linux_sysfs_read(path, text, sizeof(text)) > 0 ? (unsigned)strtoul(text, NULL, 16) : 0;
}

/* --- SMBus through i2c-dev ------------------------------------------------- */

struct smbus_ioctl {
    uint8_t read_write, command;
    uint32_t size;
    void *data;
};
#define I2C_SLAVE 0x0703
#define I2C_SMBUS 0x0720
#define SMBUS_READ 1
#define SMBUS_WRITE 0
#define SMBUS_BYTE 1
#define SMBUS_BYTE_DATA 2

static long smbus(uint8_t read_write, uint8_t command, uint32_t size, uint8_t *byte)
{
    uint8_t data[34] = {0};
    if (byte) data[0] = *byte;
    struct smbus_ioctl call = {read_write, command, size, size == SMBUS_BYTE && read_write == SMBUS_WRITE ? NULL : data};
    const long r = ready_linux_ioctl(led.fd, I2C_SMBUS, &call);
    if (r == 0 && byte && read_write == SMBUS_READ) *byte = data[0];
    return r;
}
static long write_byte(uint8_t reg, uint8_t value) { return smbus(SMBUS_WRITE, reg, SMBUS_BYTE_DATA, &value); }
static int read_byte(uint8_t reg)
{
    uint8_t value = 0;
    return smbus(SMBUS_READ, reg, SMBUS_BYTE_DATA, &value) == 0 ? value : -1;
}

/* The adapter the board's controller hangs off. */
static bool adapter_matches(const char *name)
{
    if (led.vendor == READY_GPU_LED_NVIDIA) return !strncmp(name, "NVIDIA i2c adapter 1 at", 23);
    return !strncmp(name, "AMDGPU DM i2c OEM bus", 21) || !strncmp(name, "AMDGPU i2c bit bus OEM 0x97", 27);
}

void ready_gpu_led_start(int vendor)
{
    if (led.fd >= 0) ready_linux_close(led.fd);
    memset(&led, 0, sizeof(led));
    led.fd = -1;
    led.vendor = vendor;
    const unsigned v = sysfs_hex("vendor"), d = sysfs_hex("device"), sv = sysfs_hex("subsystem_vendor"),
                   sd = sysfs_hex("subsystem_device");
    for (size_t i = 0; i < sizeof(boards) / sizeof(boards[0]); ++i)
        if (boards[i].vendor == v && boards[i].device == d && boards[i].subvendor == sv && boards[i].subdevice == sd)
            led.board = &boards[i];
    if (!led.board) {
        ready_host_snprintf(led.reason, sizeof(led.reason), "board %04x:%04x %04x:%04x not in the table", v, d, sv, sd);
        return;
    }
    char path[160], name[96];
    bool found = false;
    for (unsigned bus = 0; bus < 64 && !found; ++bus) {
        ready_host_snprintf(path, sizeof(path), "/sys/bus/i2c/devices/i2c-%u/name", bus);
        if (ready_linux_sysfs_read(path, name, sizeof(name)) <= 0) continue;
        if (adapter_matches(name)) { led.bus = bus; found = true; }
    }
    if (!found) { ready_host_snprintf(led.reason, sizeof(led.reason), "the driver offers no LED bus"); led.board = NULL; return; }
    led.fd = ready_linux_i2c_open(led.bus);
    if (led.fd < 0) {
        ready_host_snprintf(led.reason, sizeof(led.reason), "i2c-%u unavailable (%ld)", led.bus, led.fd);
        led.board = NULL;
        return;
    }
    if (ready_linux_ioctl(led.fd, I2C_SLAVE, (void *)(uintptr_t)led.board->address) != 0) {
        ready_host_snprintf(led.reason, sizeof(led.reason), "address 0x%02x refused", led.board->address);
        goto unusable;
    }
    if (led.board->protocol == PROTOCOL_SAPPHIRE_GLOW_V1) {
        uint8_t probe = 0;
        if (smbus(SMBUS_READ, 0, SMBUS_BYTE, &probe) != 0) {
            ready_host_snprintf(led.reason, sizeof(led.reason), "no controller at 0x%02x", led.board->address);
            goto unusable;
        }
    }
    /* What the board shows now, to put back on release. */
    static const uint8_t msi[] = {0x22, 0x36, 0x38, 0x30, 0x31, 0x32};
    static const uint8_t glow[] = {0x00, 0x01, 0x03, 0x04, 0x05};
    const uint8_t *regs = led.board->protocol == PROTOCOL_MSI_V1 ? msi : glow;
    const size_t count = led.board->protocol == PROTOCOL_MSI_V1 ? sizeof(msi) : sizeof(glow);
    led.saved = true;
    for (size_t i = 0; i < count; ++i) {
        const int value = read_byte(regs[i]);
        if (value < 0) { led.saved = false; break; }
        led.original[i] = (uint8_t)value;
    }
    if (!led.saved && led.board->protocol == PROTOCOL_MSI_V1) {
        ready_host_snprintf(led.reason, sizeof(led.reason), "no controller at 0x%02x", led.board->address);
        goto unusable;
    }
    fprintf(stderr, "READY_GPU_LED %s on i2c-%u at 0x%02x saved=%d\n", led.board->name, led.bus, led.board->address, led.saved);
    return;
unusable:
    ready_linux_close(led.fd);
    led.fd = -1;
    led.board = NULL;
}

void ready_gpu_led_probe(char *out, size_t size)
{
    if (!led.board) {
        ready_host_snprintf(out, size, "led=0\nled.reason=%s\n", led.reason[0] ? led.reason : "none");
        return;
    }
    const bool msi = led.board->protocol == PROTOCOL_MSI_V1;
    ready_host_snprintf(out, size, "led=1\nled.name=%s\nled.modes=%s\nled.brightness=%s\nled.speed=%d\n", led.board->name,
                        msi ? "off,static,breathing,cycle" : "off,static,cycle", msi ? "static,breathing,cycle" : "static", msi);
}

static long msi_apply(const ready_gpu_led_request *r)
{
    long e = 0;
    const uint8_t brightness = (uint8_t)((r->brightness + 10) / 20 * 20);
    static const uint8_t speeds[] = {0x04, 0x02, 0x01};
    switch (r->mode) {
    case READY_LED_OFF:
        return write_byte(0x22, 0x01);
    case READY_LED_CYCLE:
        e |= write_byte(0x36, brightness);
        e |= write_byte(0x38, speeds[r->speed]);
        return e | write_byte(0x22, 0x08);
    default:
        e |= write_byte(0x36, brightness);
        if (r->mode == READY_LED_BREATHING) e |= write_byte(0x38, speeds[r->speed]);
        e |= write_byte(0x22, r->mode == READY_LED_BREATHING ? 0x04 : 0x13);
        usleep(35000);
        e |= write_byte(0x26, 0x00);
        e |= write_byte(0x30, (uint8_t)(r->color >> 16));
        e |= write_byte(0x31, (uint8_t)(r->color >> 8));
        return e | write_byte(0x32, (uint8_t)r->color);
    }
}

static long glow_apply(const ready_gpu_led_request *r)
{
    long e = 0;
    switch (r->mode) {
    case READY_LED_OFF:
        return write_byte(0x00, 0x05);
    case READY_LED_CYCLE:
        return write_byte(0x00, 0x01);
    default: /* static (no breathing on this controller) */
        e |= write_byte(0x00, 0x04);
        e |= write_byte(0x01, r->brightness >= 67 ? 0 : r->brightness >= 34 ? 1 : 2); /* 0 brightest */
        e |= write_byte(0x03, (uint8_t)(r->color >> 16));
        e |= write_byte(0x04, (uint8_t)(r->color >> 8));
        return e | write_byte(0x05, (uint8_t)r->color);
    }
}

static long restore_original(void)
{
    if (!led.saved) return 0;
    const uint8_t *o = led.original;
    if (led.board->protocol == PROTOCOL_MSI_V1) {
        long e = write_byte(0x36, o[1]) | write_byte(0x38, o[2]) | write_byte(0x22, o[0]);
        return e | write_byte(0x26, 0x00) | write_byte(0x30, o[3]) | write_byte(0x31, o[4]) | write_byte(0x32, o[5]);
    }
    return write_byte(0x00, o[0]) | write_byte(0x01, o[1]) | write_byte(0x03, o[2]) | write_byte(0x04, o[3]) |
           write_byte(0x05, o[4]);
}

bool ready_gpu_led_apply(const ready_gpu_led_request *r, bool force, char *detail, size_t size)
{
    if (size) detail[0] = 0;
    if (!led.board || led.fd < 0) {
        if (r->mode != READY_LED_DEFAULT && size) ready_host_snprintf(detail, size, "unsupported");
        return r->mode == READY_LED_DEFAULT;
    }
    if (r->mode == READY_LED_DEFAULT) {
        if (!led.changed && !force) return true;
        const long e = restore_original();
        led.changed = false;
        ready_host_snprintf(detail, size, e == 0 ? "default" : "default failed");
        return e == 0;
    }
    const long e = led.board->protocol == PROTOCOL_MSI_V1 ? msi_apply(r) : glow_apply(r);
    led.changed = true;
    ready_host_snprintf(detail, size, e == 0 ? "applied" : "write failed");
    return e == 0;
}

void ready_gpu_led_stop(void)
{
    if (led.fd >= 0) ready_linux_close(led.fd);
    led.fd = -1;
    led.board = NULL;
}
