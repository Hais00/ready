// AMD sensors of one dedicated Ready GPU owner, for one run of the lab.
// No driver access, stream policy or tuning requests.
//   sensors init DIR [--no-pcie]    creates DIR/owner.bin, the owner's READY_TELEMETRY_FILE
//   sensors watch DIR [--no-pcie]   records DIR/amd.csv until SIGTERM, SIGINT or two hours
#include "ReadyTelemetry.h"
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const struct { ReadyGPUSensor slot; const char *name; } fields[] = {
    { READY_GPU_LOAD_PERCENT, "busy_pct" },
    { READY_GPU_MEMORY_CONTROLLER_PERCENT, "memory_controller_pct" },
    { READY_GPU_CORE_CLOCK_MHZ, "core_mhz" },
    { READY_GPU_MEMORY_CLOCK_MHZ, "memory_mhz" },
    { READY_GPU_POWER_W, "power_w" },
    { READY_GPU_POWER_INSTANT_W, "power_instant_w" },
    { READY_GPU_POWER_LIMIT_W, "power_limit_w" },
    { READY_GPU_TEMPERATURE_C, "temperature_c" },
    { READY_GPU_HOTSPOT_C, "hotspot_c" },
    { READY_GPU_MEMORY_TEMPERATURE_C, "memory_c" },
    { READY_GPU_VRAM_USED_MIB, "vram_used_mib" },
    { READY_GPU_VRAM_TOTAL_MIB, "vram_total_mib" },
    { READY_GPU_VISIBLE_VRAM_USED_MIB, "visible_vram_used_mib" },
    { READY_GPU_VISIBLE_VRAM_TOTAL_MIB, "visible_vram_total_mib" },
    { READY_GPU_GTT_USED_MIB, "gtt_used_mib" },
    { READY_GPU_GTT_TOTAL_MIB, "gtt_total_mib" },
    { READY_GPU_PCIE_GENERATION, "pcie_gen" },
    { READY_GPU_PCIE_WIDTH, "pcie_width" },
    { READY_GPU_PCIE_RX_MIB_S, "pcie_host_to_gpu_mib_s" },
    { READY_GPU_PCIE_TX_MIB_S, "pcie_gpu_to_host_mib_s" },
};
#define N (sizeof(fields)/sizeof(fields[0]))

/* The owner publishes about once a second. Poll far faster, asleep in between. */
#define POLL_NS 10000000L
#define LIMIT_NS UINT64_C(7200000000000)

/* The driver's pcie_bw read sleeps for one second: --no-pcie does not ask for it. */
static bool no_pcie;
static uint64_t wanted(void) {
    uint64_t mask = 0;
    for (size_t i = 0; i < N; ++i) {
        if (no_pcie && (fields[i].slot == READY_GPU_PCIE_RX_MIB_S || fields[i].slot == READY_GPU_PCIE_TX_MIB_S)) continue;
        mask |= UINT64_C(1) << fields[i].slot;
    }
    return mask;
}
static volatile sig_atomic_t stop;
static void halt(int sig) { (void)sig; stop = 1; }
static int fail(const char *text) { fprintf(stderr, "sensors: %s\n", text); return 1; }

/* DIR must be an absolute path with no symlink in it, ours and mode 0700.
 * It becomes the working directory, held by descriptor. */
static bool enter(const char *path) {
    char real[PATH_MAX];
    if (path[0] != '/' || !realpath(path, real) || strcmp(real, path)) return false;
    const int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat s;
    const bool ok = !fstat(fd, &s) && s.st_uid == geteuid() && (s.st_mode & 0777) == 0700 && !fchdir(fd);
    close(fd);
    return ok;
}
static int setup(void) {
    // The telemetry API truncates its destination: reserve a name that does not exist yet.
    const int fd = open("owner.bin", O_CREAT|O_EXCL|O_NOFOLLOW|O_RDWR|O_CLOEXEC, 0600);
    if (fd < 0) return fail("cannot create a new owner.bin; will not overwrite");
    close(fd);
    if (!ready_telemetry_create("owner.bin")) return fail("telemetry init failed");
    ReadyTelemetryReader *r = ready_telemetry_reader_open("owner.bin");
    if (!r) return fail("cannot set sensor selection");
    ready_telemetry_request_sensors(r, wanted());
    ready_telemetry_reader_close(r);
    r = ready_telemetry_observer_open("owner.bin");
    if (!r) return fail("observer preflight failed");
    ready_telemetry_reader_close(r);
    fprintf(stderr, "sensors: owner.bin initialized, request=0x%016" PRIx64 "\n", wanted());
    return 0;
}
static void emit(FILE *out, const ReadyTelemetryGPU *g, uint64_t previous, uint64_t received, uint64_t wall) {
    const ReadyTelemetryGPUBlock *b = &g->block;
    fprintf(out,"%" PRIu64 ",",g->updated_ns);
    if (previous && previous < g->updated_ns) fprintf(out,"%" PRIu64,previous);
    fprintf(out,",%" PRIu64 ",%" PRIu64 ",0x%04x,%" PRIu64 ",0x%016" PRIx64 ",0x%016" PRIx64
        ",0x%016" PRIx64 ",0x%016" PRIx64,received,wall,g->device,b->queries,
        b->request,b->supported,b->valid,b->retry);
    for (size_t i = 0; i < N; ++i) {
        const unsigned k = fields[i].slot;
        const double v = b->values[k];
        fputc(',',out);
        if ((b->valid & b->supported & (UINT64_C(1)<<k)) && isfinite(v)) fprintf(out,"%.6f",v);
    }
    fputc('\n',out);
}
static int watch(void) {
    ReadyTelemetryReader *r = ready_telemetry_observer_open("owner.bin");
    if (!r) return fail("cannot open a private read-only map; run init first");
    const int fd = open("amd.csv", O_CREAT|O_EXCL|O_WRONLY|O_NOFOLLOW|O_CLOEXEC, 0600);
    if (fd < 0) return fail("cannot create a new amd.csv");
    FILE *out = fdopen(fd,"w");
    if (!out) return fail("fdopen failed");
    signal(SIGINT,halt); signal(SIGTERM,halt);
    fputs("publish_uptime_ns,previous_publish_uptime_ns,read_uptime_ns,read_wall_unix_ns,device,queries,request_tagged,supported,valid,retry",out);
    for (size_t i = 0; i < N; ++i) fprintf(out,",%s",fields[i].name);
    fputc('\n',out);
    if (fflush(out)) return fail("CSV header failed");
    fprintf(stderr, "sensors: watching owner.bin => amd.csv\n");
    uint64_t last = 0;
    size_t rows = 0;
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const struct timespec pause = { 0, POLL_NS };
    while (!stop && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start < LIMIT_NS) {
        ReadyTelemetryGPU g;
        if (ready_telemetry_read_gpu(r,&g) && g.updated_ns && g.updated_ns != last) {
            const uint64_t received = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            const uint64_t wall = clock_gettime_nsec_np(CLOCK_REALTIME);
            if ((g.vendor != 0x1002 && g.vendor != 0x10de) || g.block.schema != READY_GPU_CATALOG_V1 ||
                g.block.request != (READY_GPU_REQUEST_V1 | wanted())) return fail("unexpected owner vendor, schema or mask");
            if (g.block.queries) { // the initial capability scan has no live samples
                emit(out,&g,last,received,wall);
                if (ferror(out) || fflush(out)) return fail("CSV write failed");
                if (!rows++) fprintf(stderr, "sensors: first sample received, valid=0x%016" PRIx64 "\n", g.block.valid);
            }
            last = g.updated_ns;
        }
        nanosleep(&pause, NULL);
    }
    ready_telemetry_reader_close(r);
    if (fclose(out)) return fail("CSV close failed");
    fprintf(stderr, "sensors: %zu samples recorded\n", rows);
    return rows ? 0 : 2;
}
int main(int argc,char **argv) {
    umask(0077);
    no_pcie = argc == 4 && !strcmp(argv[3],"--no-pcie");
    const bool init = argc > 1 && !strcmp(argv[1],"init");
    if ((argc != 3 && !no_pcie) || (!init && strcmp(argv[1],"watch")))
        return fail("usage: sensors init|watch DIR [--no-pcie]");
    if (!enter(argv[2])) return fail("DIR must be an existing private 0700 directory of this user, without symlinks");
    return init ? setup() : watch();
}
