/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* Files that Linux makes up for a process, answered here.
 *
 * Included by nvml_elf_probe.c (NVML_EMBEDDED) after the host files and the process identity.
 *
 * 1. The data files of NVIDIA's driver package, /usr/share/nvidia/<name> on Linux (the application profiles
 *    the libraries read at start, and their key documentation): read-only from share/nvidia/ beside the
 *    profile's lib/ directory, when the profile has them. In every process.
 *
 * 2. Where the Linux kernel is in another process (a client of the GPU owner), what describes this process
 *    and this machine. The Linux task that serves the client there is not this process, so the facts are
 *    the Mac's: /proc/self/status, /proc/sys/vm/mmap_min_addr, the processors under
 *    /sys/devices/system/cpu, the names of the threads (/proc/self/task/<tid>/comm), and POSIX shared
 *    memory, which no other process can reach. Only what macOS can say truthfully is in them. */
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <sys/resource.h>

static char package_share[1024]; /* ".../share/nvidia", set when the NVIDIA libraries are loaded */

static void package_share_from(const char *library_directory, size_t bytes)
{
    /* ".../lib/" -> ".../share/nvidia" */
    while (bytes > 1 && library_directory[bytes - 1] == '/') --bytes;
    while (bytes > 1 && library_directory[bytes - 1] != '/') --bytes;
    if (bytes < 2 || bytes + 16 > sizeof(package_share)) return;
    memcpy(package_share, library_directory, bytes);
    memcpy(package_share + bytes, "share/nvidia", 13);
}

/* The file of the package that Linux has at this path, or NULL. */
static const char *package_file(const char *path)
{
    static _Thread_local char host[1024 + 128];
    static const char prefix[] = "/usr/share/nvidia/";
    if (!path || !package_share[0] || strncmp(path, prefix, sizeof(prefix) - 1)) return NULL;
    const char *name = path + sizeof(prefix) - 1;
    if (!*name || strchr(name, '/') || strlen(name) > 100) return NULL;
    snprintf(host, sizeof(host), "%s/%s", package_share, name);
    return host;
}

#ifdef READY_ISOLATED_ICD_LAB
static bool elf_root(void);

static size_t client_append(char *text, size_t size, size_t at, const char *format, ...)
{
    va_list list;
    va_start(list, format);
    const int more = at < size ? vsnprintf(text + at, size - at, format, list) : 0;
    va_end(list);
    return more > 0 && at + (size_t)more < size ? at + (size_t)more : size;
}

/* A processor set as Linux prints it ("%*pb"): hexadecimal, 32 bits a group, the highest first. */
static size_t client_cpu_mask(char *text, size_t size, size_t at, unsigned count, long only)
{
    const unsigned groups = (count + 31) / 32;
    for (unsigned g = groups; g--;) {
        uint32_t bits = 0;
        for (unsigned bit = 0; bit < 32 && g * 32 + bit < count; ++bit)
            if (only < 0 || (long)(g * 32 + bit) == only) bits |= UINT32_C(1) << bit;
        const unsigned digits = g == groups - 1 ? ((count - g * 32) + 3) / 4 : 8;
        at = client_append(text, size, at, "%0*x%s", (int)digits, bits, g ? "," : "");
    }
    return at;
}

static size_t client_status(char *text, size_t size)
{
    const char *name = getprogname();
    struct mach_task_basic_info memory;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    const bool measured = !task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&memory, &count);
    thread_act_array_t threads;
    mach_msg_type_number_t alive = 0;
    if (!task_threads(mach_task_self(), &threads, &alive)) {
        for (mach_msg_type_number_t i = 0; i < alive; ++i) (void)mach_port_deallocate(mach_task_self(), threads[i]);
        (void)vm_deallocate(mach_task_self(), (vm_address_t)threads, alive * sizeof(*threads));
    }
    const unsigned cpus = (unsigned)sysconf(_SC_NPROCESSORS_CONF);
    const unsigned user = elf_root() ? 0 : (unsigned)getuid(), group = elf_root() ? 0 : (unsigned)getgid(); /* as getuid() answers them */
    struct rusage used = {0};
    (void)getrusage(RUSAGE_SELF, &used);
    size_t at = client_append(text, size, 0, "Name:\t%.15s\nState:\tR (running)\nTgid:\t%d\nNgid:\t0\nPid:\t%d\nPPid:\t%d\n"
                              "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\n", name ? name : "", (int)getpid(), (int)getpid(), (int)getppid(),
                              user, user, user, user, group, group, group, group);
    if (measured)
        at = client_append(text, size, at, "VmSize:\t%8llu kB\nVmHWM:\t%8llu kB\nVmRSS:\t%8llu kB\n", (unsigned long long)memory.virtual_size / 1024,
                           (unsigned long long)memory.resident_size_max / 1024, (unsigned long long)memory.resident_size / 1024);
    at = client_append(text, size, at, "Threads:\t%u\nCpus_allowed:\t", alive ? alive : 1);
    at = client_cpu_mask(text, size, at, cpus, -1);
    /* No Mems_allowed: macOS has no memory nodes, like a Linux built without them. */
    return client_append(text, size, at, "\nCpus_allowed_list:\t0%s%.0u\nvoluntary_ctxt_switches:\t%ld\nnonvoluntary_ctxt_switches:\t%ld\n",
                         cpus > 1 ? "-" : "", cpus > 1 ? cpus - 1 : 0, used.ru_nvcsw, used.ru_nivcsw);
}

/* The text of a file of this kind, or 0. */
static size_t client_text(const char *path, char *text, size_t size)
{
    if (!path) return 0;
    const char *entry = self_proc_entry(path);
    if (entry && !strcmp(entry, "status")) return client_status(text, size);
    if (!strcmp(path, "/proc/sys/vm/mmap_min_addr")) {
        /* Linux: the lowest address a process may map. Here macOS decides: nothing below the end of the
         * program's zero page can be mapped. */
        unsigned long long lowest = (unsigned long long)getpagesize();
        const struct mach_header_64 *program = (const struct mach_header_64 *)_dyld_get_image_header(0);
        const struct load_command *command = program ? (const struct load_command *)(program + 1) : NULL;
        for (uint32_t i = 0; command && i < program->ncmds; ++i, command = (const struct load_command *)((const char *)command + command->cmdsize)) {
            const struct segment_command_64 *segment = (const struct segment_command_64 *)command;
            if (command->cmd == LC_SEGMENT_64 && !strcmp(segment->segname, "__PAGEZERO") && segment->vmsize) lowest = segment->vmsize;
        }
        return client_append(text, size, 0, "%llu\n", lowest);
    }
    static const char cpu[] = "/sys/devices/system/cpu/";
    if (strncmp(path, cpu, sizeof(cpu) - 1)) return 0;
    const char *rest = path + sizeof(cpu) - 1;
    const unsigned cpus = (unsigned)sysconf(_SC_NPROCESSORS_CONF);
    if (!strcmp(rest, "possible") || !strcmp(rest, "present") || !strcmp(rest, "online"))
        return client_append(text, size, 0, cpus > 1 ? "0-%u\n" : "0\n", cpus - 1);
    char *end;
    if (strncmp(rest, "cpu", 3) || rest[3] < '0' || rest[3] > '9') return 0;
    const unsigned long number = strtoul(rest + 3, &end, 10);
    if (number >= cpus || *end != '/') return 0;
    /* One package; a core runs one thread (no SMT on a Mac). */
    if (!strcmp(end, "/topology/physical_package_id")) return client_append(text, size, 0, "0\n");
    if (!strcmp(end, "/topology/core_id")) return client_append(text, size, 0, "%lu\n", number);
    if (!strcmp(end, "/topology/core_cpus") || !strcmp(end, "/topology/thread_siblings"))
        return client_append(text, size, client_cpu_mask(text, size, 0, cpus, (long)number), "\n");
    if (!strcmp(end, "/topology/core_cpus_list") || !strcmp(end, "/topology/thread_siblings_list")) return client_append(text, size, 0, "%lu\n", number);
    /* Caches, in the order Linux lists them: first-level data, first-level instructions, second level. Only the
     * level and the kind: sizes differ between the two kinds of core, and macOS does not say which core is which. */
    unsigned index;
    char leaf[16], extra;
    if (sscanf(end, "/cache/index%u/%15[a-z_]%c", &index, leaf, &extra) != 2 || index > 2) return 0;
    static const char *const names[] = {"hw.l1dcachesize", "hw.l1icachesize", "hw.l2cachesize"};
    static const char *const kinds[] = {"Data", "Instruction", "Unified"};
    uint64_t bytes = 0;
    size_t length = sizeof(bytes);
    if (sysctlbyname(names[index], &bytes, &length, NULL, 0) || !bytes) return 0;
    if (!strcmp(leaf, "level")) return client_append(text, size, 0, "%u\n", index < 2 ? 1 : 2);
    if (!strcmp(leaf, "type")) return client_append(text, size, 0, "%s\n", kinds[index]);
    return 0;
}

static bool client_file(const char *path)
{
    char text[2048];
    const size_t length = client_text(path, text, sizeof(text));
    return length && length < sizeof(text);
}

/* A descriptor of the Mac that reads the text of this moment once. -2 when the path is another one. */
static int client_open(const char *path, int flags)
{
    char text[2048];
    const size_t length = client_text(path, text, sizeof(text));
    if (!length || length >= sizeof(text)) return -2;
    if ((flags & 3) != 0 || (flags & (0100 | 01000))) return host_fail(EACCES);
    int ends[2];
    if (pipe(ends)) return host_fail(host_linux_errno(errno));
    const ssize_t wrote = write(ends[1], text, length); /* below what a pipe takes without a reader */
    (void)close(ends[1]);
    if (wrote != (ssize_t)length) { (void)close(ends[0]); return host_fail(EIO); }
    linux_errno = 0;
    return host_wrap(ends[0]);
}

static void client_stat(const char *path, void *stat_buffer)
{
    (void)path;
    struct lkl_stat info = {.st_ino = 1, .st_mode = 0100444, .st_nlink = 1, .st_blksize = 4096};
    memcpy(stat_buffer, &info, sizeof(info));
    linux_errno = 0;
}

/* --- /proc/self/task/<tid>/comm: the name of a thread ---------------------------------------------------
 * The thread number is the one gettid() gives here (pthread_threadid_np). libcuda names the threads it starts
 * from the thread that started them. macOS lets a thread name only itself, so a name for another thread waits
 * here and that thread takes it the next time it waits (poll, a condition, a semaphore); its comm file reads
 * the new name at once, as on Linux. A number that is no thread of this process has no file. */
struct comm_cookie { uint64_t thread; };
static struct { uint64_t thread; char name[16]; } comm_pending[32];
static _Atomic unsigned comm_waiting;
static pthread_mutex_t comm_lock = PTHREAD_MUTEX_INITIALIZER;

/* The thread of this process with that number: its pthread, or NULL. */
static pthread_t comm_find(uint64_t wanted)
{
    thread_act_array_t threads;
    mach_msg_type_number_t alive = 0;
    pthread_t found = NULL;
    if (task_threads(mach_task_self(), &threads, &alive)) return NULL;
    for (mach_msg_type_number_t i = 0; i < alive; ++i) {
        thread_identifier_info_data_t info;
        mach_msg_type_number_t count = THREAD_IDENTIFIER_INFO_COUNT;
        if (!found && !thread_info(threads[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&info, &count) && info.thread_id == wanted)
            found = pthread_from_mach_thread_np(threads[i]);
        (void)mach_port_deallocate(mach_task_self(), threads[i]);
    }
    (void)vm_deallocate(mach_task_self(), (vm_address_t)threads, alive * sizeof(*threads));
    return found;
}
static bool comm_thread(const char *path, uint64_t *thread)
{
    const char *entry = self_proc_entry(path);
    char *end;
    if (!entry || strncmp(entry, "task/", 5) || entry[5] < '0' || entry[5] > '9') return false;
    *thread = strtoull(entry + 5, &end, 10);
    return !strcmp(end, "/comm");
}
/* Called where a thread is about to wait: the name another thread gave it. */
static void comm_pending_apply(void)
{
    if (!atomic_load(&comm_waiting)) return;
    uint64_t self = 0;
    char name[16] = "";
    (void)pthread_threadid_np(NULL, &self);
    pthread_mutex_lock(&comm_lock);
    for (unsigned i = 0; i < sizeof(comm_pending) / sizeof(*comm_pending); ++i)
        if (comm_pending[i].thread == self) {
            memcpy(name, comm_pending[i].name, sizeof(name));
            comm_pending[i].thread = 0;
            atomic_fetch_sub(&comm_waiting, 1);
        }
    pthread_mutex_unlock(&comm_lock);
    if (name[0]) (void)pthread_setname_np(name);
}
static int comm_write(void *cookie, const char *data, int bytes)
{
    const struct comm_cookie *comm = cookie;
    uint64_t self = 0;
    (void)pthread_threadid_np(NULL, &self);
    char name[16] = {0};
    for (int i = 0; i < bytes && i < 15 && data[i] && data[i] != '\n'; ++i) name[i] = data[i]; /* Linux keeps 15 bytes */
    if (self == comm->thread) { (void)pthread_setname_np(name); return bytes; }
    pthread_mutex_lock(&comm_lock);
    unsigned slot = sizeof(comm_pending) / sizeof(*comm_pending);
    for (unsigned i = 0; i < sizeof(comm_pending) / sizeof(*comm_pending); ++i)
        if (comm_pending[i].thread == comm->thread || (!comm_pending[i].thread && slot == sizeof(comm_pending) / sizeof(*comm_pending))) {
            slot = i;
            if (comm_pending[i].thread == comm->thread) break;
        }
    if (slot < sizeof(comm_pending) / sizeof(*comm_pending)) {
        if (!comm_pending[slot].thread) atomic_fetch_add(&comm_waiting, 1);
        comm_pending[slot].thread = comm->thread;
        memcpy(comm_pending[slot].name, name, sizeof(name));
    }
    pthread_mutex_unlock(&comm_lock);
    if (slot == sizeof(comm_pending) / sizeof(*comm_pending)) { errno = ENOMEM; linux_errno = ENOMEM; return -1; }
    return bytes;
}
static int comm_close(void *cookie) { free(cookie); return 0; }
static FILE *comm_fopen(const char *path, const char *mode)
{
    uint64_t thread;
    if (!comm_thread(path, &thread)) return NULL;
    const pthread_t target = comm_find(thread);
    if (!target) { linux_errno = ENOENT; return NULL; }
    if (mode[0] == 'r') {
        /* The name it was given and has not taken yet, or the one macOS has for it; with Linux's newline. */
        char name[64] = "", text[80];
        pthread_mutex_lock(&comm_lock);
        for (unsigned i = 0; i < sizeof(comm_pending) / sizeof(*comm_pending); ++i)
            if (comm_pending[i].thread == thread) memcpy(name, comm_pending[i].name, sizeof(comm_pending[i].name));
        pthread_mutex_unlock(&comm_lock);
        if (!name[0] && pthread_getname_np(target, name, sizeof(name))) { linux_errno = ENOENT; return NULL; }
        const int length = snprintf(text, sizeof(text), "%.15s\n", name);
        FILE *file = fmemopen(NULL, (size_t)length + 1, "w+");
        if (file && (fwrite(text, 1, (size_t)length, file) != (size_t)length || fseek(file, 0, SEEK_SET))) { fclose(file); file = NULL; }
        linux_errno = file ? 0 : ENOMEM;
        return file;
    }
    struct comm_cookie *cookie = malloc(sizeof(*cookie));
    if (!cookie) { linux_errno = ENOMEM; return NULL; }
    cookie->thread = thread;
    FILE *file = funopen(cookie, NULL, comm_write, NULL, comm_close);
    if (!file) { free(cookie); linux_errno = ENOMEM; return NULL; }
    setvbuf(file, NULL, _IOFBF, 64); /* one write when the library closes or flushes it */
    linux_errno = 0;
    return file;
}

static FILE *client_fopen(const char *path, const char *mode)
{
    char text[2048];
    const size_t length = client_text(path, text, sizeof(text));
    if (!length || length >= sizeof(text)) return NULL;
    if (mode[0] != 'r' || strchr(mode, '+')) { linux_errno = EACCES; return NULL; }
    FILE *file = fmemopen(NULL, length + 1, "w+");
    if (file && (fwrite(text, 1, length, file) != length || fseek(file, 0, SEEK_SET))) { fclose(file); file = NULL; }
    linux_errno = file ? 0 : ENOMEM;
    return file;
}

/* --- POSIX shared memory -------------------------------------------------------------------------------
 * On Linux a file in /dev/shm that any process of the user can open. A client shares nothing with another
 * process, so a segment lives in this process alone: a file of the Mac with no name left, kept by its
 * descriptor. A name nobody here made does not exist. */
static struct { char name[64]; int fd; } client_shm[16];
static pthread_mutex_t client_shm_lock = PTHREAD_MUTEX_INITIALIZER;
static int client_shm_open(const char *name, int flags, unsigned mode)
{
    (void)mode;
    while (*name == '/') ++name;
    if (!*name || strchr(name, '/') || strlen(name) >= sizeof(client_shm[0].name)) return host_fail(EINVAL);
    int result = -1, error = ENOENT;
    pthread_mutex_lock(&client_shm_lock);
    unsigned found = 16, empty = 16;
    for (unsigned i = 0; i < 16; ++i) {
        if (client_shm[i].name[0] && !strcmp(client_shm[i].name, name)) found = i;
        else if (!client_shm[i].name[0] && empty == 16) empty = i;
    }
    if (found < 16) {
        if ((flags & 0100) && (flags & 0200)) error = EEXIST; /* O_CREAT | O_EXCL */
        else if ((result = dup(client_shm[found].fd)) < 0) error = host_linux_errno(errno);
        else if (flags & 01000) (void)ftruncate(result, 0); /* O_TRUNC */
    } else if (flags & 0100) {
        char file[1024 + 32];
        const char *tmp = host_tmp();
        if (!tmp || empty == 16) error = tmp ? ENFILE : ENOENT;
        else {
            snprintf(file, sizeof(file), "%s/.shm-XXXXXX", tmp);
            const int made = mkstemp(file);
            if (made < 0) error = host_linux_errno(errno);
            else {
                (void)unlink(file);
                if ((result = dup(made)) < 0) { error = host_linux_errno(errno); (void)close(made); }
                else { client_shm[empty].fd = made; snprintf(client_shm[empty].name, sizeof(client_shm[empty].name), "%s", name); }
            }
        }
    }
    pthread_mutex_unlock(&client_shm_lock);
    if (result < 0) return host_fail(error);
    (void)fcntl(result, F_SETFD, FD_CLOEXEC);
    linux_errno = 0;
    return host_wrap(result);
}
static int client_shm_unlink(const char *name)
{
    while (*name == '/') ++name;
    int error = ENOENT;
    pthread_mutex_lock(&client_shm_lock);
    for (unsigned i = 0; i < 16; ++i)
        if (*name && client_shm[i].name[0] && !strcmp(client_shm[i].name, name)) {
            (void)close(client_shm[i].fd); /* descriptors opened before keep the memory, as on Linux */
            client_shm[i].name[0] = 0;
            error = 0;
        }
    pthread_mutex_unlock(&client_shm_lock);
    return error ? host_fail(error) : 0;
}
#endif
