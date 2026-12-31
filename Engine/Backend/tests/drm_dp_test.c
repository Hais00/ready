/* SPDX-License-Identifier: GPL-3.0-only */
/* Exercise the stock DRM path with a synthetic amdgpu connector and AUX node. */
#include "ready_display_state.h"
#include "ready_gpu_led.h"
#include "ready_gpu_tuning.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void ready_display_library_drm_dp_compression_v1(const char *connector);

static unsigned opens, closes, reads;
static int available = 1, decoder = 1;

long ready_linux_sysfs_read(const char *path, char *text, size_t size)
{
    if (!strcmp(path, "/sys/class/drm/card0-DP-2/status")) return snprintf(text, size, "connected\n");
    if (available && !strcmp(path, "/sys/class/drm/card0-DP-2/drm_dp_aux5/dev"))
        return snprintf(text, size, "240:5\n");
    return -1;
}

long ready_linux_open_readonly(const char *path)
{
    assert(!strcmp(path, "/dev/drm_dp_aux5"));
    ++opens;
    return 17;
}

long ready_linux_pread(long fd, void *data, size_t length, long long offset)
{
    assert(fd == 17);
    ++reads;
    uint8_t *bytes = data;
    switch (offset) {
    case 0x000: bytes[0] = 0x14; break;
    case 0x600: bytes[0] = 1; break;
    case 0x100: assert(length == 2); bytes[0] = 0x1e; bytes[1] = 4; break;
    case 0x202: assert(length == 4); memcpy(bytes, "\x77\x77\x01\x03", 4); break;
    case 0x060: case 0x090: case 0x120: bytes[0] = 0x81; break;
    case 0x160: if (decoder < 0) return 0; bytes[0] = 2 | decoder; break;
    default: abort();
    }
    return (long)length;
}

void ready_linux_close(long fd) { assert(fd == 17); ++closes; }
long ready_linux_open(const char *path) { assert(!strcmp(path, "/dev/nvidiactl")); return -1; }
long ready_linux_i2c_open(unsigned bus) { (void)bus; abort(); }
long ready_linux_ioctl(long fd, unsigned long request, void *argument)
{
    (void)fd; (void)request; (void)argument;
    abort();
}
void ready_nv_dp_source_caps(uint32_t display, uint32_t (*control)(uint32_t, void *, uint32_t))
{
    (void)display; (void)control;
    abort();
}

static void check_report(int expected)
{
    FILE *log = tmpfile();
    assert(log);
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(fileno(log), STDERR_FILENO) >= 0);
    ready_display_library_drm_dp_compression_v1("DP-2");
    fflush(stderr);
    assert(dup2(saved, STDERR_FILENO) >= 0);
    close(saved);
    rewind(log);
    char line[256], values[128];
    assert(fgets(line, sizeof(line), log));
    fclose(log);
    int cap = available ? 1 : -1;
    snprintf(values, sizeof(values), "connector=DP-2 supported=%d enabled=%d fec=%d fec_ready=%d",
             cap, expected, cap, cap);
    assert(strstr(line, values));
}

int main(void)
{
    unsetenv("READY_DISPLAY_STATE");
    ready_display_state_start();
    ready_display_state state = {0};
    assert(ready_linux_gpu_display_states_v1(&state, 1, 0) == 1);
    assert(!strcmp(state.name, "DP-2") && state.signal == 1 && state.locked == 1);
    assert(opens == 1 && reads == 4 && closes == 1);
    /* DDC/CI asked for: DisplayPort still answers from DPCD only (ready_linux_i2c_open aborts). */
    assert(ready_linux_gpu_display_states_v1(&state, 1, 1) == 1 && state.power_mode == -1 && state.input == -1);
    assert(opens == 2 && reads == 8 && closes == 2);
    check_report(1);
    decoder = 0;
    check_report(0);
    decoder = -1;
    check_report(-1);
    available = 0;
    check_report(-1);
    ready_display_state_stop();
    available = 1;
    ready_display_library_drm_dp_compression_v1("DP-2");
    assert(opens == 5 && reads == 20 && closes == 5);
    puts("Passed DRM AUX selection, no DDC/CI over DisplayPort, DSC/FEC states, short reads and release");
}
