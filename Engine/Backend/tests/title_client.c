/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * A stand-in for a title of a store: built with the current SDK, hardened runtime and the
 * two entitlements of one. The service did not start it. It comes to the door that Ready
 * put in its environment and then does what service_client.c does.
 *
 *   MODE NUMBER      a mode of service_client.c, after rk_join() by the door
 *   step NUMBER      goes as far as that step of the admission by hand, says so and waits
 *   nonce, borrowed  says a wrong number; lets a child send the right one
 *   refused 0        must not get in
 *   child 0          joins, then starts /usr/bin/env
 *   become 0         joins, then puts another program in its own place
 *   moved 0          its own file gets another name while it is at the door; joins and waits
 *   twice 0          comes to two doors at once, the second is READY_SECOND_DOOR */
#define main service_client_main
#include "service_client.c"
#undef main
#include "Join.h"
#include <servers/bootstrap.h>
#include <spawn.h>

extern char **environ;

/* What Ready's injected library does before main(). */
static void consume(void)
{
    static const char *const names[] = {
        "READY_NATIVE_LOCAL", "READY_NATIVE_LOCAL_LIBRARY", "READY_SHARED_DOOR", "READY_SHARED_OWNER", "READY_SHARED_GPU",
        "READY_SHARED_ROLE", "READY_SHARED_QUIET", "READY_AMD_ICD", "READY_NVIDIA_ICD", "READY_ELF_AOT_MANIFEST"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); ++i) unsetenv(names[i]);
}

static int stay(unsigned step)
{
    printf("TITLE_STEP pid=%d step=%u\n", getpid(), step);
    for (;;) pause();
}

static bool moved; /* a store's update, or a user in the Finder */

/* 0: started. 1: connected. 2: has the number and the name. 3: has asked. 4: has the right
 * to its port. 5: has everything, in and silent. */
static int by_hand(unsigned step, bool wrong, bool borrowed)
{
    if (!step) return stay(step);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    strlcpy(address.sun_path, getenv("READY_SHARED_DOOR"), sizeof(address.sun_path));
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    NEED(fd >= 0 && !connect(fd, (struct sockaddr *)&address, sizeof(address)));
    if (step == 1) return stay(step);
    RKTitleTurn turn;
    if (!recv_all(fd, &turn, sizeof(turn))) { printf("TITLE_REFUSED pid=%d\n", getpid()); return 0; }
    NEED(turn.version == RK_TITLE_VERSION && turn.size == sizeof(turn));
    if (step == 2) return stay(step);
    if (moved) {
        char here[PROC_PIDPATHINFO_MAXSIZE], there[PROC_PIDPATHINFO_MAXSIZE + 4];
        NEED(proc_pidpath(getpid(), here, sizeof(here)) > 0);
        (void)snprintf(there, sizeof(there), "%s.old", here);
        NEED(!rename(here, there));
    }
    mach_port_t once, reply;
    audit_token_t service;
    socklen_t length = sizeof(service);
    NEED(!getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &service, &length));
    if (borrowed) { /* the number is right, the hands are not */
        const pid_t other = fork();
        if (!other) {
            NEED(!bootstrap_look_up(bootstrap_port, turn.name, &once) && !rk_view_request(once, turn.nonce, &reply));
            NEED(rk_title_take(&reply, turn.nonce, &service, &once));
            _exit(0);
        }
        NEED(!ended(other));
        printf("TITLE_REFUSED pid=%d\n", getpid());
        return 0;
    }
    NEED(!bootstrap_look_up(bootstrap_port, turn.name, &once) && !rk_view_request(once, turn.nonce ^ wrong, &reply));
    if (step == 3) return stay(step);
    if (rk_title_take(&reply, turn.nonce, &service, &c.grants)) { printf("TITLE_REFUSED pid=%d\n", getpid()); return 0; }
    if (step == 4) return stay(step);
    RKJoin join;
    NEED(recv(fd, &join, sizeof(join), MSG_WAITALL) == (ssize_t)sizeof(join));
    return stay(step);
}

/* One visit by hand at the door in `path`: 1 when it got everything. */
static void *visit(void *path)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    strlcpy(address.sun_path, path, sizeof(address.sun_path));
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    NEED(fd >= 0 && !connect(fd, (struct sockaddr *)&address, sizeof(address)));
    audit_token_t service;
    socklen_t length = sizeof(service);
    NEED(!getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &service, &length));
    RKTitleTurn turn;
    RKJoin join;
    mach_port_t once, reply, grants;
    return (void *)(intptr_t)(recv_all(fd, &turn, sizeof(turn)) && !bootstrap_look_up(bootstrap_port, turn.name, &once) &&
                              !rk_view_request(once, turn.nonce, &reply) && !rk_title_take(&reply, turn.nonce, &service, &grants) &&
                              recv(fd, &join, sizeof(join), MSG_WAITALL) == (ssize_t)sizeof(join));
}

static int twice(void)
{
    pthread_t other;
    void *first, *second;
    NEED(!pthread_create(&other, NULL, visit, getenv("READY_SECOND_DOOR")));
    first = visit(getenv("READY_SHARED_DOOR"));
    NEED(!pthread_join(other, &second));
    printf("TITLE_TWICE pid=%d in=%d\n", getpid(), (int)(intptr_t)first + (int)(intptr_t)second);
    for (;;) pause();
}

/* The injected library's own check before anything else: nothing of ours is there for a child. */
static int start_child(void)
{
    char *args[] = {"/usr/bin/env", NULL};
    pid_t pid;
    NEED(!rk_join(&c));
    NEED(!getenv("READY_SHARED_DOOR")); /* used up, whatever the library does */
    consume();
    NEED(!posix_spawn(&pid, args[0], NULL, NULL, args, environ) && !ended(pid));
    /* A copy has the numbers and the socket, but no session and no stage. */
    const unsigned char *stage = c.stage;
    if (!(pid = fork())) {
        const kern_return_t kr = mach_vm_read_overwrite(mach_task_self(), (uintptr_t)stage, 1, (uintptr_t)&args, &(mach_vm_size_t){0});
        _exit(kr && rk_call(&c, RK_FS_OPEN, CONTROL, LKL_O_RDWR, 0, NULL) == -LKL_EIO ? 0 : 1);
    }
    NEED(!ended(pid));
    printf("TITLE_CHILDREN done\n");
    end();
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) return 64;
    mode = argv[1];
    const unsigned number = (unsigned)atoi(argv[2]);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!strcmp(mode, "step")) return by_hand(number, false, false);
    if (!strcmp(mode, "twice")) return twice();
    if (!strcmp(mode, "moved")) { moved = true; return by_hand(5, false, false); }
    if (!strcmp(mode, "nonce")) return by_hand(6, true, false);
    if (!strcmp(mode, "borrowed")) return by_hand(6, false, true);
    if (!strcmp(mode, "refused")) {
        const int rc = rk_join(&c);
        printf("TITLE_REFUSED pid=%d rc=%d door=%d\n", getpid(), rc, getenv("READY_SHARED_DOOR") != NULL);
        return rc ? 0 : 1;
    }
    if (!strcmp(mode, "child")) return start_child();
    if (!strcmp(mode, "become")) {
        begin();
        char *args[] = {"/bin/sleep", argv[2], NULL};
        printf("TITLE_BECOMES pid=%d\n", getpid());
        execv(args[0], args);
        return 1;
    }
    return service_client_main(argc, argv);
}
