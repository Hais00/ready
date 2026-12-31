/* SPDX-License-Identifier: MIT
 * Host test of ready_gpu_tuning.c / ready_gpu_led.c with fake NVML, sysfs and SMBus.
 * From the repository root:
 *   clang -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined \
 *     -IEngine/Backend/src -ISources/ReadyTelemetry/include Engine/Backend/tests/gpu_tuning_test.c \
 *     Engine/Backend/src/ready_gpu_tuning.c Engine/Backend/src/ready_gpu_led.c \
 *     Sources/ReadyTelemetry/ReadyTelemetry.c -o /tmp/gpu_tuning_test && /tmp/gpu_tuning_test */
#include "ReadyTelemetry.h"
#include "ready_gpu_tuning.h"
#include "ready_gpu_led.h"
int ready_linux_gpu_low_latency_v1(void);
/* Started and stopped with the tuning (ready_display_probe.c, ready_display_state.c): not under test. */
void ready_display_probe_start(void) {}
void ready_display_probe_stop(void) {}
void ready_display_state_start(void) {}
void ready_display_state_stop(void) {}
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- fake NVML ---- */
static struct { int fan[4], policy[4], power_mw, acoustic, core_off, mem_off, lock_lo, lock_hi; int calls; } nv;
static int nGetThreshold(void *d, int t, unsigned *v) { unsigned m[] = {96, 93, 0, 0, 65, 83, 90}; if (t > 6 || !m[t]) return 3; *v = t == 5 ? (unsigned)nv.acoustic : m[t]; return 0; }
static int nSetThreshold(void *d, int t, int *v) { if (t != 5) return 2; nv.acoustic = *v; return 0; }
static int nNumFans(void *d, unsigned *n) { *n = 2; return 0; }
static int nFanMinMax(void *d, unsigned *a, unsigned *b) { *a = 30; *b = 100; return 0; }
static int nSetFan(void *d, unsigned i, unsigned p) { nv.fan[i] = (int)p; nv.policy[i] = 1; nv.calls++; return 0; }
static int nSetFanDefault(void *d, unsigned i) { nv.fan[i] = -1; nv.policy[i] = 0; return 0; }
static int nSetPolicy(void *d, unsigned i, unsigned p) { nv.policy[i] = (int)p; return 0; }
static int nPowerConstraints(void *d, unsigned *a, unsigned *b) { *a = 100000; *b = 330000; return 0; }
static int nPowerDefault(void *d, unsigned *v) { *v = 260000; return 0; }
static int nSetPower(void *d, unsigned mw) { nv.power_mw = (int)mw; return 0; }
typedef struct { unsigned version; int type, pstate, offset, min, max; } off_t2;
static int nGetOffsets(void *d, void *p) { off_t2 *o = p; assert(o->version == (24u | 1u << 24)); o->offset = o->type ? nv.mem_off : nv.core_off; o->min = o->type ? -2000 : -1000; o->max = o->type ? 6000 : 1000; return 0; }
static int nSetOffsets(void *d, void *p) { off_t2 *o = p; if (o->type) nv.mem_off = o->offset; else nv.core_off = o->offset; return 0; }
static int nSetLocked(void *d, unsigned a, unsigned b) { nv.lock_lo = (int)a; nv.lock_hi = (int)b; return 0; }
static int nResetLocked(void *d) { nv.lock_lo = nv.lock_hi = 0; return 0; }
static int nMaxClock(void *d, int t, unsigned *v) { *v = 2100; return 0; }
static int nPstates(void *d, int *s, unsigned n) { s[0] = 0; s[1] = 8; s[2] = 32; return 0; }
static int nPstateClocks(void *d, int t, int p, unsigned *a, unsigned *b) { *a = p == 8 ? 300 : 1350; *b = p == 8 ? 900 : 2100; return 0; }
void *linux_elf_nvml_symbol(const char *name)
{
    static const struct { const char *n; void *f; } t[] = {
        {"nvmlDeviceGetTemperatureThreshold", nGetThreshold}, {"nvmlDeviceSetTemperatureThreshold", nSetThreshold},
        {"nvmlDeviceGetNumFans", nNumFans}, {"nvmlDeviceGetMinMaxFanSpeed", nFanMinMax}, {"nvmlDeviceSetFanSpeed_v2", nSetFan},
        {"nvmlDeviceSetDefaultFanSpeed_v2", nSetFanDefault}, {"nvmlDeviceSetFanControlPolicy", nSetPolicy},
        {"nvmlDeviceGetPowerManagementLimitConstraints", nPowerConstraints}, {"nvmlDeviceGetPowerManagementDefaultLimit", nPowerDefault},
        {"nvmlDeviceSetPowerManagementLimit", nSetPower}, {"nvmlDeviceGetClockOffsets", nGetOffsets}, {"nvmlDeviceSetClockOffsets", nSetOffsets},
        {"nvmlDeviceSetGpuLockedClocks", nSetLocked}, {"nvmlDeviceResetGpuLockedClocks", nResetLocked}, {"nvmlDeviceGetMaxClockInfo", nMaxClock},
        {"nvmlDeviceGetSupportedPerformanceStates", nPstates}, {"nvmlDeviceGetMinMaxClockOfPState", nPstateClocks}};
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); ++i) if (!strcmp(t[i].n, name)) return t[i].f;
    return NULL;
}

/* ---- fake sysfs ---- */
static struct { char path[160], value[2048]; } fs[64];
static int fs_count;
static unsigned temperatures;
static char od_log[1024];
static void fs_set(const char *p, const char *v) { for (int i = 0; i < fs_count; ++i) if (!strcmp(fs[i].path, p)) { strcpy(fs[i].value, v); return; } strcpy(fs[fs_count].path, p); strcpy(fs[fs_count++].value, v); }
static const char *fs_get(const char *p) { for (int i = 0; i < fs_count; ++i) if (!strcmp(fs[i].path, p)) return fs[i].value; return NULL; }
long ready_linux_sysfs_read(const char *path, char *text, size_t size)
{
    if (strstr(path, "temp1_input")) ++temperatures;
    const char *v = fs_get(path);
    if (!v) { text[0] = 0; return -2; }
    snprintf(text, size, "%s", v);
    return (long)strlen(text);
}
long ready_linux_sysfs_write(const char *path, const char *text)
{
    if (strstr(path, "pp_od_clk_voltage")) { strcat(od_log, text); strcat(od_log, "|"); return (long)strlen(text); }
    if (!fs_get(path)) return -2;
    fs_set(path, text);
    return (long)strlen(text);
}
/* ---- fake SMBus (MSI controller at 0x68) ---- */
static unsigned char regs[256];
static int slave;
long ready_linux_i2c_open(unsigned bus) { return bus == 3 ? 7 : -2; }
void ready_linux_close(long fd) {}
struct call { unsigned char rw, cmd; unsigned size; unsigned char *data; };
long ready_linux_ioctl(long fd, unsigned long req, void *arg)
{
    if (req == 0x0703) { slave = (int)(unsigned long)arg; return 0; }
    struct call *c = arg;
    if (slave != 0x68) return -6;
    if (c->rw) c->data[0] = regs[c->cmd]; else { assert(c->cmd != 0x3f); regs[c->cmd] = c->data[0]; }
    return 0;
}

static ReadyTelemetryReader *reader;
static void request(const char *text) { ready_telemetry_set_tuning(reader, text); }
static void status(char *out) { uint64_t req; ready_telemetry_read_status(reader, &req, out, 4096); }

int main(void)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/ready-tuning-test-XXXXXX", getenv("TMPDIR") ?: "/tmp");
    close(mkstemp(path));
    assert(ready_telemetry_create(path));
    setenv("READY_TELEMETRY_FILE", path, 1);
    reader = ready_telemetry_reader_open(path);
    assert(reader);
    char text[4096];

    /* NVIDIA: board in the LED table, controller on bus 3. */
    fs_set("/sys/bus/pci/devices/0000:00:00.0/vendor", "0x10de\n");
    fs_set("/sys/bus/pci/devices/0000:00:00.0/device", "0x1e07\n");
    fs_set("/sys/bus/pci/devices/0000:00:00.0/subsystem_vendor", "0x1462\n");
    fs_set("/sys/bus/pci/devices/0000:00:00.0/subsystem_device", "0x3715\n");
    fs_set("/sys/bus/i2c/devices/i2c-1/name", "NVIDIA i2c adapter 0 at 0:00.0\n");
    fs_set("/sys/bus/i2c/devices/i2c-3/name", "NVIDIA i2c adapter 1 at 0:00.0\n");
    regs[0x22] = 0x08; regs[0x36] = 100; regs[0x38] = 2; regs[0x30] = 1; regs[0x31] = 2; regs[0x32] = 3;
    nv.acoustic = 83;
    ready_gpu_tuning_start_nvidia((void *)1);
    assert(ready_telemetry_read_capabilities(reader, text, sizeof(text)));
    printf("--- NVIDIA capabilities\n%s", text);
    assert(strstr(text, "power.default=260") && strstr(text, "temperature.control=1") && strstr(text, "led=1"));
    assert(strstr(text, "clock.core_max.min=300") && strstr(text, "fan.min=30"));

    request("fan.mode=curve\nfan.curve=40:30,60:50,80:90\npower.percent=110\ntemperature.limit=78\n"
            "clock.core_offset=120\nclock.memory_offset=500\nclock.core_max=1905\nled.mode=static\nled.color=ff8000\nled.brightness=60\n");
    ready_gpu_tuning_tick(50);
    status(text);
    printf("--- NVIDIA status\n%s", text);
    assert(nv.power_mw == 286000 && nv.acoustic == 78 && nv.core_off == 120 && nv.mem_off == 500 && nv.lock_hi == 1905 && nv.lock_lo == 300);
    assert(nv.fan[0] == 40 && nv.fan[1] == 40);
    assert(regs[0x22] == 0x13 && regs[0x30] == 0xff && regs[0x31] == 0x80 && regs[0x32] == 0 && regs[0x36] == 60);
    ready_gpu_tuning_tick(70); assert(nv.fan[0] == 70);
    ready_gpu_tuning_tick(68); assert(nv.fan[0] == 70);   /* hysteresis */
    ready_gpu_tuning_tick(66); assert(nv.fan[0] == 62);
    ready_gpu_tuning_tick(30); assert(nv.fan[0] == 30);   /* curve minimum, also the card minimum */
    /* Fixed 30% at 88C: emergency 90 (slowdown 93 - 3), floor ramps from 80 -> 80% at 88. */
    request("fan.mode=fixed\nfan.percent=30\n");
    ready_gpu_tuning_tick(88);
    assert(nv.fan[0] == 80);
    assert(nv.power_mw == 260000 && nv.core_off == 0 && nv.lock_hi == 0 && nv.acoustic == 83);
    assert(regs[0x22] == 0x08 && regs[0x30] == 1); /* LED back to what was found */
    /* Automatic, hot: firmware curve below emergency, 100% from it. */
    request("");
    ready_gpu_tuning_tick(85); assert(nv.policy[0] == 0);
    ready_gpu_tuning_tick(91); assert(nv.fan[0] == 100);
    ready_gpu_tuning_tick(70); assert(nv.policy[0] == 0);
    ready_gpu_tuning_tick(91); assert(nv.fan[0] == 100);
    request("library.idle=1\n");
    ready_gpu_tuning_tick(70);
    assert(nv.policy[0] == 0 && !ready_gpu_tuning_monitors_temperature());
    request("fan.mode=fixed\nfan.percent=55\npower.percent=80\nled.mode=cycle\n");
    assert(ready_gpu_tuning_monitors_temperature());
    ready_gpu_tuning_tick(NAN);
    assert(nv.policy[0] == 0);
    ready_gpu_tuning_tick(50);
    assert(nv.fan[0] == 55 && nv.power_mw == 208000 && regs[0x22] == 0x08);
    ready_gpu_tuning_restore();
    assert(nv.policy[0] == 0 && nv.power_mw == 260000);
    printf("NVIDIA ok\n");

    /* AMD Vega 10 */
    fs_count = 0;
    const char *h = "/sys/bus/pci/devices/0000:00:00.0/hwmon/hwmon0/";
    char p[200];
#define H(name, v) (snprintf(p, sizeof(p), "%s%s", h, name), fs_set(p, v))
    H("pwm1_enable", "2\n"); H("pwm1", "80\n"); H("temp1_input", "60000\n"); H("temp1_crit", "85000\n");
    H("temp2_crit", "105000\n"); H("temp2_emergency", "115000\n"); H("power1_cap", "220000000\n");
    H("power1_cap_min", "0\n"); H("power1_cap_max", "330000000\n"); H("power1_cap_default", "220000000\n");
    fs_set("/sys/bus/pci/devices/0000:00:00.0/vendor", "0x1002\n");
    fs_set("/sys/bus/pci/devices/0000:00:00.0/device", "0x687f\n");
    fs_set("/sys/bus/pci/devices/0000:00:00.0/subsystem_vendor", "0x1da2\n");
    fs_set("/sys/bus/pci/devices/0000:00:00.0/subsystem_device", "0xe37f\n");
    fs_set("/sys/bus/pci/devices/0000:00:00.0/pp_od_clk_voltage",
           "OD_SCLK:\n0:        852Mhz        800mV\n1:        991Mhz        900mV\n7:       1630Mhz       1200mV\n"
           "OD_MCLK:\n3:        945Mhz       1100mV\nOD_RANGE:\nSCLK:     852MHz       2400MHz\nMCLK:     167MHz       1500MHz\n"
           "VDDC:     800mV       1200mV\n");
    ready_gpu_tuning_start_amd("/sys/bus/pci/devices/0000:00:00.0/", h);
    ready_telemetry_read_capabilities(reader, text, sizeof(text));
    printf("--- AMD capabilities\n%s", text);
    assert(strstr(text, "amd.sclk=0:852:800;1:991:900;7:1630:1200") && strstr(text, "power.max=330") && strstr(text, "led=0"));
    request("fan.mode=fixed\nfan.percent=50\npower.percent=120\namd.overdrive=1\namd.sclk=7:1600:1100\namd.mclk=3:1100:1050\n");
    ready_gpu_tuning_tick(NAN);
    status(text);
    printf("--- AMD status\n%s", text);
    snprintf(p, sizeof(p), "%spwm1_enable", h); assert(!strcmp(fs_get(p), "1"));
    snprintf(p, sizeof(p), "%spwm1", h); assert(!strcmp(fs_get(p), "128"));
    snprintf(p, sizeof(p), "%spower1_cap", h); assert(!strcmp(fs_get(p), "264000000"));
    assert(strstr(od_log, "s 7 1600 1100|m 3 1100 1050|c|"));
    request("library.idle=1\namd.overdrive=1\n");
    assert(ready_gpu_tuning_wants_overdrive());
    ready_gpu_tuning_tick(NAN);
    unsigned reads = temperatures;
    ready_gpu_tuning_tick(NAN);
    assert(!ready_gpu_tuning_monitors_temperature() && temperatures == reads);
    snprintf(p, sizeof(p), "%spwm1_enable", h); assert(!strcmp(fs_get(p), "2"));
    snprintf(p, sizeof(p), "%spower1_cap", h); assert(!strcmp(fs_get(p), "220000000"));
    request("fan.mode=fixed\nfan.percent=50\npower.percent=120\namd.overdrive=1\namd.sclk=7:1600:1100\n");
    ready_gpu_tuning_tick(NAN);
    assert(temperatures > reads);
    ready_gpu_tuning_restore();
    snprintf(p, sizeof(p), "%spwm1_enable", h); assert(!strcmp(fs_get(p), "2"));
    snprintf(p, sizeof(p), "%spower1_cap", h); assert(!strcmp(fs_get(p), "220000000"));
    assert(strstr(od_log, "|r|c|"));
    printf("AMD ok\n");

    /* Overdrive request read before boot */
    const char stock[] = "amdgpu.ppfeaturemask=0xfff7bfff amdgpu.runpm=0 amdgpu.aspm=0 "
                         "amdgpu.pcie_gen_cap=0x70007 amdgpu.sched_hw_submission=8 amdgpu.dcdebugmask=0x200000";
    request("amd.overdrive=1\n");
    assert(ready_gpu_tuning_wants_overdrive());
    assert(strstr(ready_gpu_tuning_amd_cmdline(stock), "0xfff7ffff"));
    assert(!strcmp(ready_gpu_tuning_amd_cmdline("custom"), "custom"));
    request("fan.mode=auto\n");
    assert(!ready_gpu_tuning_wants_overdrive());
    assert(!strcmp(ready_gpu_tuning_amd_cmdline(NULL), stock));

    /* Low latency mode read by the launcher before the game starts */
    assert(ready_linux_gpu_low_latency_v1() == 0);
    request("latency.mode=on\n");
    assert(ready_linux_gpu_low_latency_v1() == 1);
    request("fan.mode=auto\nlatency.mode=ultra\n");
    assert(ready_linux_gpu_low_latency_v1() == 2);
    unlink(path);
    printf("all ok\n");
    return 0;
}
