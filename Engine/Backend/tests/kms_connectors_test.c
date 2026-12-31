/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The names and the order of the connected outputs, with a synthetic DRM device. */
#include "../src/ready_kms_output.c"
#include <assert.h>

static const struct { uint32_t id, type, number; int connected; unsigned modes; } outputs[] = {
    {101, 11, 1, 1, 39}, {102, 10, 1, 2, 0}, {103, 3, 1, 1, 12}, {104, 10, 2, 1, 40},
    {105, 18, 1, 1, 1}, {106, 10, 3, 1, 7}, {107, 2, 1, 1, 0}, {108, 2, 2, 1, 5},
};
enum { OUTPUTS = sizeof(outputs) / sizeof(outputs[0]) };
static unsigned present = OUTPUTS, probed;

unsigned ready_lkl_drm_hotplug_generation(void) { return 0; }
void lkl_openpci_bridge_irq_counters(unsigned long counters[4]) { (void)counters; abort(); }
int ready_elf_duplicate_primary_drm(void) { return 9; }
void ready_elf_mark_primary_scanout(void) { abort(); }
int ready_display_library_drm_connector_id(const char *name, uint32_t *id) { (void)name; (void)id; abort(); }

long lkl_syscall(long number, long *arg)
{
    if (number != __lkl__NR_ioctl) return 0;
    assert(arg[0] == 9);
    void *data = (void *)arg[2];
    if (arg[1] == (long)DRM_IOCTL_MODE_GETRESOURCES) {
        struct drm_mode_card_res *res = data;
        for (unsigned i = 0; i < present; ++i) ((uint32_t *)(uintptr_t)res->connector_id_ptr)[i] = outputs[i].id;
        res->count_connectors = present;
    } else if (arg[1] == (long)DRM_IOCTL_MODE_GETCONNECTOR) {
        struct drm_mode_get_connector *info = data;
        const unsigned i = info->connector_id - 101;
        assert(i < present);
        probed += !info->count_modes;
        info->connector_type = outputs[i].type;
        info->connector_type_id = outputs[i].number;
        info->connection = (uint32_t)outputs[i].connected;
        info->count_modes = outputs[i].modes;
    }
    return 0;
}

int main(void)
{
    static const char *const names[] = {"DP-2", "DP-3", "HDMI-A-1", "DVI-D-1", "", "DVI-I-2"};
    static const uint32_t ids[] = {104, 106, 101, 103, 105, 108};
    static const int kinds[] = {2, 2, 1, 1, 0, 1};
    ready_display_state states[8];
    for (int refresh = 1; refresh >= 0; --refresh) {
        memset(states, 0x5a, sizeof(states));
        assert(ready_kms_connectors_v1(states, 8, refresh) == 6);
        for (unsigned i = 0; i < 6; ++i)
            assert(!strcmp(states[i].name, names[i]) && states[i].id == ids[i] && states[i].kind == kinds[i] &&
                   states[i].connected == 1 && states[i].awake == -1 && states[i].locked == -1);
        assert(states[6].id == 0x5a5a5a5a);
    }
    assert(probed == OUTPUTS);
    assert(ready_kms_connectors_v1(states, 6, 0) == 6);
    assert(ready_kms_connectors_v1(states, 5, 0) == -EOVERFLOW);
    present = 1;
    assert(ready_kms_connectors_v1(states, 1, 0) == 1 && !strcmp(states[0].name, "HDMI-A-1"));
    present = 0;
    assert(ready_kms_connectors_v1(states, 1, 1) == 0);
    puts("Passed connector names, DisplayPort first, unnamed outputs and capacity");
}
