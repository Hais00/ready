// SPDX-License-Identifier: GPL-3.0-only
// Included in the pinned Neptune vtest translation unit. The ordinary
// command-line server, signal handlers and process workers are never run.
#include <dlfcn.h>
#include <errno.h>
#include <libproc.h>
#include <poll.h>
#include <pthread.h>
#include <sys/stat.h>

#if !defined(ENABLE_SAME_PROCESS_RENDER_SERVER) || !defined(ENABLE_RENDER_SERVER_WORKER_THREAD)
#error The Ready Apple backend must use the in-process server and thread workers.
#endif

struct ready_neptune {
    pthread_t thread;
    int listener;
    int wake[2];
    int client;
    bool closing;
    char library[PATH_MAX];
    struct sockaddr_un socket;
    unsigned connections;
    unsigned failures;
};

static pthread_mutex_t ready_neptune_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ready_neptune *ready_neptune_current;

const char *ready_neptune_library(void);
const char *ready_neptune_library(void)
{
    return ready_neptune_current ? ready_neptune_current->library : NULL;
}

static int ready_neptune_poll(struct pollfd *set, nfds_t count)
{
    int result;
    do { result = poll(set, count, -1); } while (result < 0 && errno == EINTR);
    return result;
}

static int ready_neptune_commands(struct ready_neptune *owner, int peer)
{
    const int flags = VIRGL_RENDERER_NO_VIRGL | VIRGL_RENDERER_NEPTUNE | VIRGL_RENDERER_RENDER_SERVER;
    if (vtest_init_renderer(false, flags, NULL)) return -1;
    struct vtest_client client = {
        .in_fd = peer, .out_fd = peer, .context_poll_fd = -1, .context_liveness_fd = -1
    };
    client.input.data.fd = peer;
    client.input.read = vtest_block_read;
    int result = 0;
    for (;;) {
        struct pollfd work[] = {{owner->wake[0], POLLIN, 0}, {peer, POLLIN, 0},
            {client.context_poll_fd, POLLIN, 0}, {client.context_liveness_fd, POLLIN, 0}};
        if (ready_neptune_poll(work, 4) < 0) { result = -1; break; }
        if (work[0].revents) break;
        if (work[3].revents && client.context && vtest_context_is_lost(client.context)) {
            result = -1;
            break;
        }
        if (client.context && (work[2].revents || client.context_poll_fd < 0))
            vtest_poll_context(client.context);
        if (!work[1].revents) continue;
        int rc = vtest_client_dispatch_commands(&client);
        if (rc) {
            if (rc != VTEST_CLIENT_DISCONNECTED) result = rc;
            break;
        }
    }
    if (client.context) vtest_destroy_context(client.context);
    vtest_cleanup_renderer();
    return result;
}

static bool ready_neptune_peer(int peer)
{
    uid_t uid;
    gid_t gid;
    pid_t pid;
    socklen_t length = sizeof(pid);
    char expected[PROC_PIDPATHINFO_MAXSIZE], actual[PROC_PIDPATHINFO_MAXSIZE];
    if (getpeereid(peer, &uid, &gid) || uid != geteuid() ||
        getsockopt(peer, SOL_LOCAL, LOCAL_PEERPID, &pid, &length) || length != sizeof(pid) || pid <= 0)
        return false;
    return pid == getpid() || (proc_pidpath(getpid(), expected, sizeof(expected)) > 0 &&
        proc_pidpath(pid, actual, sizeof(actual)) > 0 && !strcmp(actual, expected));
}

static void *ready_neptune_serve(void *opaque)
{
    struct ready_neptune *owner = opaque;
    pthread_setname_np("Ready Apple D3D11");
    for (;;) {
        struct pollfd waits[] = {{owner->wake[0], POLLIN, 0}, {owner->listener, POLLIN, 0}};
        if (ready_neptune_poll(waits, 2) < 0) { ++owner->failures; break; }
        if (waits[0].revents) break;
        int peer = accept(owner->listener, NULL, NULL);
        if (peer < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            ++owner->failures;
            break;
        }
        int one = 1;
        if (!ready_neptune_peer(peer) || fcntl(peer, F_SETFD, FD_CLOEXEC) ||
            fcntl(peer, F_SETFL, 0) || setsockopt(peer, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one))) {
            close(peer);
            continue;
        }
        pthread_mutex_lock(&ready_neptune_lock);
        if (owner->closing) {
            pthread_mutex_unlock(&ready_neptune_lock);
            close(peer);
            break;
        }
        owner->client = peer;
        pthread_mutex_unlock(&ready_neptune_lock);
        ++owner->connections;
        int rc = ready_neptune_commands(owner, peer);
        pthread_mutex_lock(&ready_neptune_lock);
        if (rc && !owner->closing) ++owner->failures;
        owner->client = -1;
        pthread_mutex_unlock(&ready_neptune_lock);
        close(peer);
    }
    return NULL;
}

__attribute__((visibility("default")))
void *ready_neptune_start_v1(const char *directory, const char *dxmt);
__attribute__((visibility("default")))
int ready_neptune_stop_v1(void *instance);

void *ready_neptune_start_v1(const char *directory, const char *dxmt)
{
    struct stat status;
    if (!directory || !dxmt || directory[0] != '/' || dxmt[0] != '/' ||
        lstat(directory, &status) || !S_ISDIR(status.st_mode) || status.st_uid != geteuid() ||
        (status.st_mode & 077) || lstat(dxmt, &status) || !S_ISREG(status.st_mode) || (status.st_mode & 022))
        return NULL;
    struct ready_neptune *owner = calloc(1, sizeof(*owner));
    if (!owner) return NULL;
    owner->client = owner->listener = owner->wake[0] = owner->wake[1] = -1;
    bool bound = false;
    pthread_mutex_lock(&ready_neptune_lock);
    if (ready_neptune_current || !realpath(dxmt, owner->library) || strcmp(dxmt, owner->library)) goto fail;
    owner->socket.sun_family = AF_UNIX;
    int count = snprintf(owner->socket.sun_path, sizeof(owner->socket.sun_path), "%s/vtest.sock", directory);
    if (count < 0 || (size_t)count >= sizeof(owner->socket.sun_path)) goto fail;
    owner->listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (owner->listener < 0 || fcntl(owner->listener, F_SETFD, FD_CLOEXEC) ||
        fcntl(owner->listener, F_SETFL, O_NONBLOCK) || pipe(owner->wake) ||
        fcntl(owner->wake[0], F_SETFD, FD_CLOEXEC) || fcntl(owner->wake[1], F_SETFD, FD_CLOEXEC)) goto fail;
    if (bind(owner->listener, (struct sockaddr *)&owner->socket, SUN_LEN(&owner->socket))) goto fail;
    bound = true;
    if (chmod(owner->socket.sun_path, 0600) || listen(owner->listener, 8)) goto fail;
    ready_neptune_current = owner;
    if (pthread_create(&owner->thread, NULL, ready_neptune_serve, owner)) {
        ready_neptune_current = NULL;
        goto fail;
    }
    pthread_mutex_unlock(&ready_neptune_lock);
    return owner;
fail:
    if (bound) unlink(owner->socket.sun_path);
    if (owner->listener >= 0) close(owner->listener);
    if (owner->wake[0] >= 0) close(owner->wake[0]);
    if (owner->wake[1] >= 0) close(owner->wake[1]);
    free(owner);
    pthread_mutex_unlock(&ready_neptune_lock);
    return NULL;
}

int ready_neptune_stop_v1(void *instance)
{
    struct ready_neptune *owner = instance;
    pthread_mutex_lock(&ready_neptune_lock);
    if (!owner || owner != ready_neptune_current || owner->closing) {
        pthread_mutex_unlock(&ready_neptune_lock);
        return -EINVAL;
    }
    owner->closing = true;
    if (owner->client >= 0) shutdown(owner->client, SHUT_RDWR);
    close(owner->wake[1]);
    pthread_mutex_unlock(&ready_neptune_lock);
    pthread_join(owner->thread, NULL);
    close(owner->listener);
    close(owner->wake[0]);
    unlink(owner->socket.sun_path);
    const int status = owner->failures ? -EIO : (int)owner->connections;
    fprintf(stderr, "READY_LINUX_APPLE pid=%d clients=%u failures=%u stopped=1\n",
            getpid(), owner->connections, owner->failures);
    pthread_mutex_lock(&ready_neptune_lock);
    ready_neptune_current = NULL;
    free(owner);
    pthread_mutex_unlock(&ready_neptune_lock);
    return status;
}
