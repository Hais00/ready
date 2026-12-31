// SPDX-License-Identifier: GPL-3.0-only
/* Stands in for Ready's controller service in the Wine tests: owns a bus and
 * publishes what the commands on its standard input say.
 *
 * cc -O2 -I../../../../Sources/ReadyInput/include feeder.c -o feeder
 * feeder shm:/name | file:/path
 *
 * With -DREADY_SOCKET, the headers and every .c of ReadyInput, a second argument is a
 * socket path: the same bus also serves the Linux Wine (Engine/LinuxWine/test_controllers.py).
 */
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "ready_input_protocol.h"
#ifdef READY_SOCKET
#include "ready_input_socket.h"
#endif

static struct ready_input_bus *bus;
static struct ready_input_state states[READY_INPUT_PADS];
static double tick_us;

static void wake(void)
{
    os_sync_wake_by_address_all(&bus->activity, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED);
}

static const char *bus_name;

static void publish(unsigned pad)
{
    states[pad].publish_time = states[pad].arrival_time = mach_absolute_time();
    states[pad].sensor_time = (uint32_t)(uint64_t)(states[pad].publish_time * tick_us);
    if (ready_input_publish(bus, pad, &states[pad])) wake();
#ifdef READY_SOCKET
    /* as the service does: the page of Ready's XInput at once (READY_DIRECT_MIRROR=0 leaves it to the sender) */
    if (!getenv("READY_DIRECT_MIRROR") || strcmp(getenv("READY_DIRECT_MIRROR"), "0"))
        ready_input_socket_mirror(bus_name, pad, &states[pad]);
#endif
}

static void topology(void)
{
    atomic_fetch_add(&bus->activity, 1);
    wake();
}

/* Apple's fixed 24 MHz counter: cntvct_el0 runs at another rate in some processes. */
static uint64_t counter(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, s3_4_c15_c10_6" : "=r"(value));
    return value;
}

static void *feedback_thread(void *arg)
{
    uint32_t seen[READY_INPUT_PADS] = {0};
    (void)arg;
    for (;;) {
        const uint32_t activity = atomic_load(&bus->feedback_activity);
        for (unsigned i = 0; i < READY_INPUT_PADS; i++) {
            struct ready_input_feedback f;
            uint32_t sequence;
            if (!ready_input_feedback_read(&bus->pads[i], &f, &sequence) || sequence == seen[i]) continue;
            seen[i] = sequence;
            flockfile(stdout); /* one line, not mixed with the main thread's acknowledgements */
            printf("feedback pad=%u valid=%02x motors=%04x,%04x triggers=%04x,%04x rgb=%02x%02x%02x player=%02x mute=%u L=",
                   i, f.valid, f.low_motor, f.high_motor, f.left_trigger_motor, f.right_trigger_motor,
                   f.red, f.green, f.blue, f.player_leds, f.mute_led);
            for (int b = 0; b < 11; b++) printf("%02x", f.left_trigger[b]);
            printf(" R=");
            for (int b = 0; b < 11; b++) printf("%02x", f.right_trigger[b]);
            printf("\n");
            fflush(stdout);
            funlockfile(stdout);
        }
        atomic_fetch_add(&bus->feedback_waiters, 1);
        if (atomic_load(&bus->feedback_activity) == activity)
            os_sync_wait_on_address(&bus->feedback_activity, activity, 4, OS_SYNC_WAIT_ON_ADDRESS_SHARED);
        atomic_fetch_sub(&bus->feedback_waiters, 1);
    }
}

static int by_time(const void *a, const void *b) { return *(const float *)a < *(const float *)b ? -1 : 1; }

/* "probe echo" answers a press with rumble: from here to the game and back. */
static void echo(unsigned pad, unsigned count)
{
    static float times[20000];
    unsigned answered = 0;
    if (count > 20000) count = 20000;
    for (unsigned i = 0; i < count && i - answered < 20; i++) {
        const uint32_t before = atomic_load(&bus->pads[pad].feedback_sequence);
        const uint64_t start = mach_absolute_time();
        uint64_t now;
        states[pad].buttons ^= READY_BUTTON_SOUTH;
        publish(pad);
        now = mach_absolute_time();
        while (atomic_load(&bus->pads[pad].feedback_sequence) < before + 2 && (now - start) * tick_us < 200000) now = mach_absolute_time();
        if ((now - start) * tick_us < 200000) times[answered++] = (now - start) * tick_us;
        usleep(2000);
    }
    qsort(times, answered, sizeof(*times), by_time);
    printf("echo %u of %u, p50 %.1f p90 %.1f p99 %.1f max %.1f us\n", answered, count, answered ? times[answered / 2] : 0,
           answered ? times[answered * 9 / 10] : 0, answered ? times[answered * 99 / 100] : 0, answered ? times[answered - 1] : 0);
}

/* The same, answered through a file the game maps (probe pageecho): only the way in is measured. */
static void echo_file(unsigned pad, unsigned count, const char *path)
{
    static float times[20000];
    unsigned answered = 0;
    int fd = open(path, O_RDWR);
    _Atomic uint32_t *answer = fd < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fd >= 0) close(fd);
    if (answer == MAP_FAILED) { printf("echo file: %s\n", strerror(errno)); return; }
    if (count > 20000) count = 20000;
    for (unsigned i = 0; i < count && i - answered < 20; i++) {
        const uint32_t before = atomic_load(answer);
        const uint64_t start = mach_absolute_time();
        uint64_t now;
        states[pad].buttons ^= READY_BUTTON_SOUTH;
        publish(pad);
        now = mach_absolute_time();
        while (atomic_load(answer) == before && (now - start) * tick_us < 200000) now = mach_absolute_time();
        if ((now - start) * tick_us < 200000) times[answered++] = (now - start) * tick_us;
        usleep(2000);
    }
    munmap((void *)answer, 4096);
    qsort(times, answered, sizeof(*times), by_time);
    printf("echo %u of %u, p50 %.1f p90 %.1f p99 %.1f max %.1f us\n", answered, count, answered ? times[answered / 2] : 0,
           answered ? times[answered * 9 / 10] : 0, answered ? times[answered * 99 / 100] : 0, answered ? times[answered - 1] : 0);
}

static void sleep_until(uint64_t time) { while (mach_absolute_time() < time) mach_wait_until(time); }

static void set_others(const uint64_t *ids, unsigned count)
{
    for (unsigned i = 0; i < READY_INPUT_OTHERS; i++) atomic_store(&bus->others[i], i < count ? ids[i] : 0);
    atomic_fetch_add(&bus->others_generation, 1);
    topology();
}

int main(int argc, char **argv)
{
#ifdef READY_SOCKET
    if (argc != 3) return 64;
#else
    if (argc != 2) return 64;
#endif
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    tick_us = (double)timebase.numer / timebase.denom / 1000;

    const char *path = bus_name = argv[1];
    int fd = -1;
    if (!strncmp(path, "shm:", 4)) { shm_unlink(path + 4); fd = shm_open(path + 4, O_RDWR | O_CREAT | O_EXCL, 0600); }
    else if (!strncmp(path, "file:", 5)) { unlink(path + 5); fd = open(path + 5, O_RDWR | O_CREAT | O_EXCL, 0600); }
    if (fd < 0 || ftruncate(fd, sizeof(*bus))) { perror("bus"); return 1; }
    bus = mmap(NULL, sizeof(*bus), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (bus == MAP_FAILED) { perror("mmap"); return 1; }
    bus->version = READY_INPUT_VERSION;
    bus->size = sizeof(*bus);
    atomic_store(&bus->owner_pid, (uint32_t)getpid());
    atomic_store(&bus->magic, READY_INPUT_MAGIC);
#ifdef READY_SOCKET
    unlink(argv[2]);
    if (!ready_input_socket_start(path, argv[2])) { perror("socket"); return 1; }
#endif

    /* the real service publishes from a real-time thread */
    thread_time_constraint_policy_data_t policy = {0, (uint32_t)(200 / tick_us), (uint32_t)(500 / tick_us), 1};
    thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&policy,
                      THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    pthread_t thread;
    pthread_create(&thread, NULL, feedback_thread, NULL);

    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        unsigned pad = 0, a = 0, b = 0, c = 0;
        char word[16] = "";
        if (sscanf(line, "%15s %u %i %u %u", word, &pad, (int *)&a, &b, &c) < 1) continue;
        if (pad >= READY_INPUT_PADS && strcmp(word, "sleep")) continue;
        struct ready_input_pad *p = &bus->pads[pad % READY_INPUT_PADS];
        struct ready_input_state *s = &states[pad % READY_INPUT_PADS];
        if (!strcmp(word, "connect")) {               /* pad identity */
            /* as the service does when a pad takes the slot */
            if (p->feedback.valid) {
                uint32_t locked = ready_input_feedback_begin(p, 100000);
                memset(&p->feedback, 0, sizeof(p->feedback));
                if (ready_input_feedback_end(bus, p, locked))
                    os_sync_wake_by_address_all(&bus->feedback_activity, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED);
            }
            memset(s, 0, sizeof(*s));
            s->battery = 80;
            s->accel[1] = 8192;
            publish(pad);
            atomic_store(&p->identity, a);
            atomic_store(&p->capabilities, 0xff);
            atomic_store(&p->connected, 1);
            atomic_fetch_add(&p->generation, 1);
            topology();
        } else if (!strcmp(word, "disconnect")) {
            atomic_store(&p->connected, 0);
            atomic_fetch_add(&p->generation, 1);
            topology();
        } else if (!strcmp(word, "replug")) {         /* pad count seed max_gap_ms: random identities and times, 1 kHz reports */
            const unsigned gap = c ? c : 20;
            srand(b);
            for (unsigned i = 0; i < a; i++) {
                memset(s, 0, sizeof(*s));
                publish(pad);
                atomic_store(&p->identity, (uint32_t)rand() % 3);
                atomic_store(&p->connected, 1);
                atomic_fetch_add(&p->generation, 1);
                topology();
                if (i % 4 == 0) { /* the list of other devices changes too; no device has these numbers */
                    const uint64_t ids[2] = {UINT64_MAX - i, rand() % 2 ? 1 : 0};
                    set_others(ids, i % 8 ? 2 : 0);
                }
                for (unsigned ms = (unsigned)rand() % (gap + 1); ms; ms--) {
                    usleep(1000);
                    s->buttons ^= READY_BUTTON_SOUTH;
                    publish(pad);
                }
                if (rand() % 4) { /* else straight to the next identity */
                    atomic_store(&p->connected, 0);
                    atomic_fetch_add(&p->generation, 1);
                    topology();
                    usleep((unsigned)rand() % (gap * 1000 + 1));
                }
            }
            atomic_store(&p->connected, 0);
            atomic_fetch_add(&p->generation, 1);
            topology();
        } else if (!strcmp(word, "others")) {         /* 0 and up to three registry entry IDs */
            unsigned long long ids[3] = {0};
            uint64_t list[3];
            const int count = sscanf(line, "%*s %*u %lli %lli %lli", (long long *)ids, (long long *)ids + 1, (long long *)ids + 2);
            for (int i = 0; i < 3; i++) list[i] = ids[i];
            set_others(list, count > 0 ? count : 0);
        } else if (!strcmp(word, "sleep")) {          /* ms */
            usleep(pad * 1000);
        } else if (!strcmp(word, "buttons")) {        /* pad mask */
            s->buttons = a; publish(pad);
        } else if (!strcmp(word, "sticks")) {         /* pad lx ly rx ry, then triggers follow the sticks */
            int v[4] = {0};
            sscanf(line, "%*s %*u %d %d %d %d", v, v + 1, v + 2, v + 3);
            s->lx = v[0]; s->ly = v[1]; s->rx = v[2]; s->ry = v[3]; publish(pad);
        } else if (!strcmp(word, "triggers")) {       /* pad lt rt */
            s->lt = a; s->rt = b; publish(pad);
        } else if (!strcmp(word, "motion")) {
            int v[6] = {0};
            sscanf(line, "%*s %*u %d %d %d %d %d %d", v, v + 1, v + 2, v + 3, v + 4, v + 5);
            for (int i = 0; i < 3; i++) { s->gyro[i] = v[i]; s->accel[i] = v[i + 3]; }
            publish(pad);
        } else if (!strcmp(word, "touch")) {          /* pad id x y */
            s->touch[0] = READY_TOUCH(1, a, b, c); publish(pad);
        } else if (!strcmp(word, "pulse")) {          /* pad mask presses interval_us; 0: bursts of 16 reports */
            uint64_t next = mach_absolute_time();
            for (unsigned i = 0; i < 2 * b; i++) {
                s->buttons = i & 1 ? 0 : a;
                publish(pad);
                if (c) sleep_until(next += (uint64_t)(c / tick_us));
                else if (i % 16 == 15) usleep(4000);
            }
        } else if (!strcmp(word, "stamp")) {          /* pad reports interval_us: the counter travels in sticks and motion */
            uint64_t next = mach_absolute_time();
            float consume = 0, peak = 0;
            unsigned seen = 0;
            for (unsigned i = 0; i < (unsigned)a; i++) {
                const uint64_t now = counter();
                memcpy(&s->lx, &now, 8);
                memcpy(s->gyro, &now, 8);
                publish(pad);
                const uint32_t report = s->report;
                const uint64_t published = s->publish_time;
                sleep_until(next += (uint64_t)((b + rand() % (b / 4 + 1)) / tick_us));
                if (atomic_load(&p->consumed_report) == report) {
                    const float us = (atomic_load(&p->consumed_time) - published) * tick_us;
                    consume += us; seen++;
                    if (us > peak) peak = us;
                }
            }
            s->lx = s->ly = s->rx = s->ry = 0;
            memset(s->gyro, 0, 6);
            publish(pad);
            printf("consumed %u of %u, average %.1f us, peak %.1f us\n", seen, (unsigned)a, seen ? consume / seen : 0, peak);
        } else if (!strcmp(word, "echo")) {           /* pad presses */
            echo(pad, a);
        } else if (!strcmp(word, "echofile")) {       /* pad presses file: answered in the file */
            char file[1024] = "";
            if (sscanf(line, "%*s %*u %*u %1023s", file) == 1) echo_file(pad, a, file);
        } else if (!strcmp(word, "close")) {
            atomic_store(&bus->owner_pid, 0);
            topology();
            if (!strncmp(path, "shm:", 4)) shm_unlink(path + 4); else unlink(path + 5);
            printf("closed\n"); fflush(stdout);
            _exit(0);
        } else if (!strcmp(word, "die")) {
            printf("died\n"); fflush(stdout);
            _exit(1);
        }
        printf("ok %s", line);
        fflush(stdout);
    }
    return 0;
}
