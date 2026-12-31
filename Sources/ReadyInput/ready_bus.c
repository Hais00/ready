// SPDX-License-Identifier: GPL-3.0-only
/* Creation and ownership of the shared memory of ready_input_protocol.h. */
#include "ready_service_private.h"

#include <errno.h>
#include <fcntl.h>
#include <os/os_sync_wait_on_address.h>
#include <signal.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* os_sync_* exists since macOS 14.4; ready_bus_create refuses to start before. */
static bool supported(void) { if (__builtin_available(macOS 14.4, *)) return true; return false; }

static void wake(_Atomic uint32_t *word, bool shared) {
    if (__builtin_available(macOS 14.4, *))
        os_sync_wake_by_address_all((void *)word, sizeof(*word), shared ? OS_SYNC_WAKE_BY_ADDRESS_SHARED : OS_SYNC_WAKE_BY_ADDRESS_NONE);
}
void ready_bus_wake(_Atomic uint32_t *word) { wake(word, true); }
void ready_wake(_Atomic uint32_t *word) { wake(word, false); }

void ready_wait(_Atomic uint32_t *word, uint32_t value, uint64_t nanoseconds, bool shared) {
    if (__builtin_available(macOS 14.4, *)) {
        os_sync_wait_on_address_flags_t flags = shared ? OS_SYNC_WAIT_ON_ADDRESS_SHARED : OS_SYNC_WAIT_ON_ADDRESS_NONE;
        if (!nanoseconds) os_sync_wait_on_address((void *)word, value, sizeof(*word), flags);
        else os_sync_wait_on_address_with_timeout((void *)word, value, sizeof(*word), flags,
                                                  OS_CLOCK_MACH_ABSOLUTE_TIME, nanoseconds);
    }
}

void ready_bus_signal(struct ready_input_bus *bus) {
    atomic_fetch_add_explicit(&bus->activity, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&bus->activity_waiters, memory_order_seq_cst)) ready_bus_wake(&bus->activity);
}

static void close_bus(struct ready_input_bus *bus) {
    atomic_store_explicit(&bus->owner_pid, 0, memory_order_release);
    ready_bus_signal(bus);
    atomic_fetch_add_explicit(&bus->feedback_activity, 1, memory_order_seq_cst);
    ready_bus_wake(&bus->feedback_activity);
}

/* Is the bus behind this descriptor in use? One left by a dead owner is marked
 * closed first, for the consumers that still have it mapped. */
static bool in_use(int fd) {
    struct stat info;
    if (fstat(fd, &info) || info.st_size < (off_t)sizeof(struct ready_input_bus)) return false;
    struct ready_input_bus *old = mmap(NULL, sizeof(*old), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (old == MAP_FAILED) return false;
    bool used = false;
    if (ready_input_bus_valid(old)) {
        pid_t owner = (pid_t)atomic_load(&old->owner_pid);
        used = owner > 0 && (kill(owner, 0) == 0 || errno == EPERM);
        if (!used && owner) close_bus(old);
    }
    munmap(old, sizeof(*old));
    return used;
}

static struct ready_input_bus *map_bus(int fd) {
    if (ftruncate(fd, sizeof(struct ready_input_bus))) return NULL;
    struct ready_input_bus *bus = mmap(NULL, sizeof(*bus), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (bus == MAP_FAILED) return NULL;
    mlock(bus, sizeof(*bus)); /* best effort: no page fault on the HID thread */
    memset(bus, 0, sizeof(*bus));
    bus->version = READY_INPUT_VERSION;
    bus->size = sizeof(*bus);
    atomic_store(&bus->owner_pid, (uint32_t)getpid());
    atomic_store_explicit(&bus->magic, READY_INPUT_MAGIC, memory_order_release);
    return bus;
}

static struct ready_input_bus *create_shm(const char *name) {
    if (name[0] != '/' || strlen(name) >= 31) { errno = EINVAL; return NULL; }
    for (int attempt = 0; attempt < 2; attempt++) {
        int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            struct ready_input_bus *bus = map_bus(fd);
            int error = errno;
            close(fd);
            if (!bus) { shm_unlink(name); errno = error; }
            return bus;
        }
        if (errno != EEXIST) return NULL;
        fd = shm_open(name, O_RDWR);
        if (fd >= 0) {
            bool used = in_use(fd);
            close(fd);
            if (used) { errno = EBUSY; return NULL; }
        } else if (errno != ENOENT) return NULL;
        shm_unlink(name);
    }
    errno = EBUSY;
    return NULL;
}

/* A file can hold a lock that dies with its owner, so a reused pid cannot be
 * taken for a live one. */
static struct ready_input_bus *create_file(const char *path, int *lock) {
    for (int attempt = 0; attempt < 2; attempt++) {
        int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            struct ready_input_bus *bus = flock(fd, LOCK_EX | LOCK_NB) ? NULL : map_bus(fd);
            if (bus) { *lock = fd; return bus; }
            int error = errno;
            close(fd);
            unlink(path);
            errno = error;
            return NULL;
        }
        if (errno != EEXIST) return NULL;
        fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return NULL;
        struct stat info;
        if (fstat(fd, &info) || !S_ISREG(info.st_mode)) { close(fd); errno = EINVAL; return NULL; }
        if (flock(fd, LOCK_EX | LOCK_NB)) { close(fd); errno = EBUSY; return NULL; }
        struct ready_input_bus *old = info.st_size >= (off_t)sizeof(*old)
            ? mmap(NULL, sizeof(*old), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
        if (old != MAP_FAILED) {
            if (ready_input_bus_valid(old) && atomic_load(&old->owner_pid)) close_bus(old);
            munmap(old, sizeof(*old));
        }
        unlink(path);
        close(fd);
    }
    errno = EBUSY;
    return NULL;
}

struct ready_input_bus *ready_bus_create(const char *path, char *name, size_t name_size, int *lock) {
    struct ready_input_bus *bus = NULL;
    *lock = -1;
    if (!supported()) { errno = ENOTSUP; return NULL; }
    if (path) {
        if (strlen(path) >= name_size) { errno = ENAMETOOLONG; return NULL; }
        if (!strncmp(path, "shm:", 4)) bus = create_shm(path + 4);
        else if (!strncmp(path, "file:", 5)) bus = create_file(path + 5, lock);
        else errno = EINVAL;
        if (bus) strlcpy(name, path, name_size);
        return bus;
    }
    /* Few fixed names instead of random ones: what a crash leaves is found and
     * replaced by the next start. */
    for (int i = 0; i < 8 && !bus; i++) {
        char shm[31];
        snprintf(shm, sizeof(shm), "/ready-input.%u.%d", (unsigned)getuid(), i);
        bus = create_shm(shm);
        if (bus) snprintf(name, name_size, "shm:%s", shm);
        else if (errno != EBUSY && errno != EACCES) return NULL;
    }
    return bus;
}

void ready_bus_destroy(struct ready_input_bus *bus, const char *name, int lock) {
    close_bus(bus);
    munmap(bus, sizeof(*bus));
    if (!strncmp(name, "shm:", 4)) shm_unlink(name + 4);
    else if (!strncmp(name, "file:", 5)) unlink(name + 5);
    if (lock >= 0) close(lock);
}
