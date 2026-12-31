/* SPDX-License-Identifier: GPL-3.0-only */
/* The processor load a shared client reports is the Mac's: every processor is
 * there, the total is their sum, and work done in between is counted. */
#include "CPULoad.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { unsigned long long busy, idle; int cpus; } Load;

static int sample(Load *out)
{
    char text[8192];
    const int fd = rk_cpu_load_open();
    if (fd < 0) return 1;
    size_t at = 0;
    for (ssize_t n; at < sizeof(text) - 1 && (n = read(fd, text + at, 100)) > 0;) at += (size_t)n;
    (void)close(fd);
    text[at] = 0;
    unsigned long long total[4] = {0}, sum[4] = {0};
    *out = (Load){0};
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        unsigned long long v[4], zero[6];
        int cpu = 0;
        if (!strncmp(line, "btime ", 6)) continue;
        if (!strncmp(line, "cpu  ", 5)) {
            if (sscanf(line + 5, "%llu %llu %llu %llu", total, total + 1, total + 2, total + 3) != 4) return 2;
            continue;
        }
        if (sscanf(line, "cpu%d %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu", &cpu, v, v + 1, v + 2, v + 3, zero,
                   zero + 1, zero + 2, zero + 3, zero + 4, zero + 5) != 11 || cpu != out->cpus) return 3;
        ++out->cpus;
        for (int i = 0; i < 4; ++i) sum[i] += v[i];
    }
    if (memcmp(total, sum, sizeof(sum))) return 4;
    out->busy = total[0] + total[1] + total[2];
    out->idle = total[3];
    return 0;
}

int main(void)
{
    int cpus = 0;
    size_t length = sizeof(cpus);
    (void)sysctlbyname("hw.logicalcpu", &cpus, &length, NULL, 0);
    Load before, after;
    int status = sample(&before);
    const clock_t end = clock() + CLOCKS_PER_SEC / 2;
    while (clock() < end) ;
    if (!status) status = sample(&after);
    if (!status && (before.cpus != cpus || after.cpus != cpus)) status = 5;
    if (!status && (after.busy - before.busy < 40 || after.idle < before.idle)) status = 6;
    for (int i = 0; i < 5000 && !status; ++i) status = sample(&after); /* leaves no descriptor behind */
    printf("CPU_LOAD cpus=%d busy_ticks=%llu status=%d\n", cpus, status ? 0 : after.busy - before.busy, status);
    return status;
}
