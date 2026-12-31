/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "lab_service.h"
#include "lab_lkl.h"
#include "lab_dma.h"
#include <lkl/linux/stat.h>
#include <spawn.h>
#include <sys/wait.h>

extern char **environ;
typedef struct Entry { uint64_t id; int fd; struct Entry *next; } Entry;
typedef struct {
    Hello hello;
    pid_t pid;
    int socket;
    Entry *entries;
    uint64_t page;
    unsigned char *bytes;
    char name[28];
    unsigned denied, probes, closes, opens;
} Peer;
/* The paired test is the only allowed transfer relationship. Outside the
 * invite, identical LKL descriptors cannot be addressed by another client. */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t cv;
    uint64_t foreign;
    int granted;
    bool aborted;
} pair = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, -1, false};

static int32_t add_fd(Peer *p, long fd, Reply *out)
{
    if (fd < 0) return (int32_t)fd;
    Entry *e = calloc(1, sizeof(*e));
    if (!e) { lkl_sys_close((unsigned)fd); return -ENOMEM; }
    e->fd = (int)fd;
    do {
        e->id = token();
        Entry *other = p->entries;
        while (other && other->id != e->id) other = other->next;
        if (!other && p->page != e->id) break;
    } while (true);
    e->next = p->entries;
    p->entries = e;
    ++p->opens;
    out->token = e->id;
    return 0;
}
static void close_fd(Peer *p, Entry **cursor)
{
    Entry *e = *cursor;
    assert(!lkl_sys_close(e->fd));
    *cursor = e->next;
    free(e);
    ++p->closes;
}
static bool wait_grant(void)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 5;
    while (pair.granted < 0 && !pair.aborted) {
        if (pthread_cond_timedwait(&pair.cv, &pair.lock, &deadline)) return false;
    }
    return pair.granted >= 0;
}

static int32_t handle(Peer *p, const Request *r, Reply *out)
{
    if (r->version != VERSION || r->size != sizeof(*r) || r->client != p->hello.client ||
        r->generation != p->hello.generation) return -EACCES;
    if (r->direction != (r->op == VERIFY || r->op == POST || r->op == MAPPED ? TO_OWNER : FROM_OWNER))
        return -EINVAL;
    if (r->op != VERIFY && (r->offset || r->length)) return -EINVAL;
    switch (r->op) {
    case PROBE: {
        static const char *const paths[NODE_COUNT] = {NULL, "/dev/nvidiactl", "/dev/nvidia0",
            "/dev/nvidia-uvm", "/dev/nvidia-modeset", "/dev/dri/renderD128", "/dev/dri/card0",
            "/dev/mods", "/proc/driver/nvidia/params", "/sys/module/nvidia/initstate"};
        if (!r->resource || r->resource >= NODE_COUNT) return -EINVAL;
        ++p->probes;
        struct lkl_stat st = {0};
        /* Existence only. Even a present node is not an authorization to
         * open a device, disclose a stat structure or issue an ioctl. */
        long result = lkl_sys_fstatat(LKL_AT_FDCWD, paths[r->resource], &st, 0);
        return result < 0 ? (int)result : -1;
    }
    case MAKE_EVENT:
        if (r->resource) return -EINVAL;
        return add_fd(p, lkl_sys_eventfd2(0, LKL_O_NONBLOCK | LKL_O_CLOEXEC), out);
    case MAP_TEST: {
        if (r->resource || p->bytes) return -EINVAL;
        char name[28];
        snprintf(name, sizeof(name), "/rd%08x%08x%08x", arc4random(), arc4random(), arc4random());
        int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0) return -ENOMEM;
        memcpy(p->name, name, sizeof(name));
        void *mapping = MAP_FAILED;
        if (!ftruncate(fd, SHM_SIZE))
            mapping = mmap(NULL, SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (mapping == MAP_FAILED) return -ENOMEM;
        p->bytes = mapping;
        memset(p->bytes, 0x39, SHM_SIZE);
        p->page = token();
        out->token = p->page;
        address_tag(&p->hello, p->bytes, out->digest);
        memcpy(out->mapping, name, sizeof(name));
        return 0;
    }
    case MAPPED:
        if (!p->bytes || !*p->name || r->resource != p->page || shm_unlink(p->name)) return -EINVAL;
        p->name[0] = 0;
        return 0;
    case VERIFY:
        if (!p->bytes || *p->name || r->resource != p->page || r->offset > SHM_SIZE ||
            r->length > SHM_SIZE - r->offset || r->offset != PAYLOAD_OFFSET || r->length != PAYLOAD_SIZE)
            return -EINVAL;
        for (size_t i = 0; i < SHM_SIZE; ++i) {
            unsigned char expected = i >= r->offset && i - r->offset < r->length
                ? (unsigned char)(0x81 + p->hello.role) : 0x39;
            if (p->bytes[i] != expected) return -EIO;
        }
        p->bytes[r->offset] = 0x71;
        return 0;
    case TEST_FOREIGN_ID:
    case ACCEPT_EVENT: {
        if (!p->hello.role || r->resource) return -EINVAL;
        pthread_mutex_lock(&pair.lock);
        bool ready = wait_grant();
        if (ready) out->token = pair.foreign;
        int shared = -1;
        if (ready && r->op == ACCEPT_EVENT) { shared = pair.granted; pair.granted = -1; }
        pthread_mutex_unlock(&pair.lock);
        if (!ready) return -ETIMEDOUT;
        return shared < 0 ? 0 : add_fd(p, shared, out);
    }
    case DUP_EVENT: case POST: case WAIT: case DROP: case GRANT_EVENT: break;
    case CLOSE_SESSION: return r->resource ? -EINVAL : 0;
    default: return -ENOTSUP;
    }
    Entry **link = &p->entries;
    while (*link && (*link)->id != r->resource) link = &(*link)->next;
    if (!*link) return -EBADF;
    int fd = (*link)->fd;
    if (r->op == DROP) { close_fd(p, link); return 0; }
    if (r->op == DUP_EVENT) return add_fd(p, lkl_sys_dup(fd), out);
    if (r->op == GRANT_EVENT) {
        if (p->hello.role) return -EPERM;
        int shared = (int)lkl_sys_dup(fd);
        if (shared < 0) return shared;
        pthread_mutex_lock(&pair.lock);
        if (pair.foreign) {
            pthread_mutex_unlock(&pair.lock);
            lkl_sys_close(shared);
            return -EALREADY;
        }
        pair.granted = shared;
        pair.foreign = r->resource;
        pthread_cond_broadcast(&pair.cv);
        pthread_mutex_unlock(&pair.lock);
        return 0;
    }
    uint64_t value = 1;
    if (r->op == POST) return lkl_sys_write(fd, (char *)&value, 8) == 8 ? 0 : -EIO;
    struct lkl_pollfd poll = {fd, LKL_POLLIN, 0};
    if (lkl_sys_poll(&poll, 1, 5000) != 1) return -ETIMEDOUT;
    return lkl_sys_read(fd, (char *)&value, 8) == 8 && value == 1 ? 0 : -EIO;
}
static void *serve(void *opaque)
{
    Peer *p = opaque;
    uint64_t serial = 0;
    Request r;
    bool done = false;
    while (recv_all(p->socket, &r, sizeof(r))) {
        if (serial == UINT64_MAX || r.serial != ++serial) break;
        Reply reply = {.version = VERSION, .size = sizeof(reply),
                       .generation = p->hello.generation, .serial = serial};
        reply.status = handle(p, &r, &reply);
        if (reply.status && r.op != PROBE) ++p->denied;
        if (!send_all(p->socket, &reply, sizeof(reply))) break;
        if (r.op == CLOSE_SESSION && !reply.status) { done = true; break; }
    }
    if (!done) {
        pthread_mutex_lock(&pair.lock);
        pair.aborted = true;
        pthread_cond_broadcast(&pair.cv);
        pthread_mutex_unlock(&pair.lock);
    }
    while (p->entries) close_fd(p, &p->entries);
    if (*p->name) shm_unlink(p->name);
    if (p->bytes) assert(!munmap(p->bytes, SHM_SIZE));
    close(p->socket);
    return done ? p : NULL;
}

int main(int argc, char **argv)
{
    const bool local_icd = argc == 4 && !strcmp(argv[1], "--fex-icd");
    const bool fex = local_icd || (argc == 3 && !strcmp(argv[1], "--fex"));
    const bool drop = argc == 2 && !strcmp(argv[1], "--drop-test");
    assert(argc == 1 || argc == 2 || fex);
    assert(!kernel_up());
    assert(!lab_dma_begin(2));
    char directory[] = "./owner.XXXXXXXX";
    assert(mkdtemp(directory));
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    assert(snprintf(address.sun_path, sizeof(address.sun_path), "%s/owner", directory) < (int)sizeof(address.sun_path));
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(listener >= 0);
    deadline_socket(listener);
    assert(!bind(listener, (struct sockaddr *)&address, sizeof(address)) && !listen(listener, 4));
    uint64_t generation = token();
    Peer peers[2] = {0};
    pthread_t workers[2];
    for (unsigned i = 0; i < 2; ++i) {
        Peer *p = &peers[i];
        p->hello = (Hello){VERSION, sizeof(Hello), generation, token(), {0}, {0}, i, 0};
        assert(!i || peers[0].hello.client != p->hello.client);
        arc4random_buf(p->hello.challenge, sizeof(p->hello.challenge));
        strlcpy(p->hello.path, address.sun_path, sizeof(p->hello.path));
        int auth[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, auth));
        deadline_socket(auth[0]);
        deadline_socket(auth[1]);
        posix_spawn_file_actions_t actions;
        assert(!posix_spawn_file_actions_init(&actions));
        assert(!posix_spawn_file_actions_addinherit_np(&actions, STDOUT_FILENO));
        assert(!posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO));
        assert(!posix_spawn_file_actions_adddup2(&actions, auth[1], 3));
        posix_spawnattr_t attr;
        assert(!posix_spawnattr_init(&attr));
        assert(!posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT));
        char *args[] = {local_icd ? "./lab-fex-icd" : fex ? "./lab-fex" : "./lab-peer",
                        fex ? argv[2] : argc == 2 ? argv[1] : NULL, local_icd ? argv[3] : NULL, NULL};
        assert(!posix_spawn(&p->pid, args[0], &actions, &attr, args, environ));
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        close(auth[1]);
        assert(send_all(auth[0], &p->hello, sizeof(p->hello)));
        close(auth[0]);
        p->socket = accept(listener, NULL, NULL);
        assert(p->socket >= 0 && trusted(p->socket, p->pid, args[0]));
        deadline_socket(p->socket);
        if (fex) {
            struct timeval boot_limit = {180, 0};
            assert(!setsockopt(p->socket, SOL_SOCKET, SO_RCVTIMEO, &boot_limit, sizeof(boot_limit)));
        }
        Hello h;
        assert(recv_all(p->socket, &h, sizeof(h)) && !timingsafe_bcmp(&h, &p->hello, sizeof(h)));
        assert(!pthread_create(workers + i, NULL, serve, p));
    }
    close(listener);
    int diagnostic_status = 0;
    for (unsigned i = 0; i < 2; ++i) {
        void *done = NULL;
        assert(!pthread_join(workers[i], &done));
        int status = 0;
        assert(waitpid(peers[i].pid, &status, 0) == peers[i].pid);
        const bool abandoned = drop && i == 0;
        printf("PEER role=%u exit=%d signal=%d closed=%d\n", i, WIFEXITED(status) ? WEXITSTATUS(status) : -1,
               WIFSIGNALED(status) ? WTERMSIG(status) : 0, done == &peers[i]);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != (abandoned ? 42 : 0) ||
            done != (abandoned ? NULL : &peers[i]) || peers[i].denied < 7 ||
            peers[i].opens != peers[i].closes) diagnostic_status = 72;
        printf("CLIENT role=%u rejected=%u node_checks=%u entries=%u residual=%u\n", i,
               peers[i].denied, peers[i].probes, peers[i].opens, peers[i].opens - peers[i].closes);
    }
    if (pair.granted != -1) { lkl_sys_close(pair.granted); diagnostic_status = 72; }
    if (pair.aborted != drop) diagnostic_status = 72;
    unlink(address.sun_path);
    rmdir(directory);
    lab_dma_finish();
    kernel_down();
    if (diagnostic_status) return diagnostic_status;
    puts("PASS single offline LKL owner, independent exec peers, no device access");
}
