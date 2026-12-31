/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The place of a program in the process tree of whoever started it: this process
 * gives the program's start to the owner's service, passes signals on and ends as the
 * program ends. For a title it asks for a door instead and says on standard output what
 * comes of it. It opens no backend and has no view of the card. */
#include "Join.h"
#include <signal.h>
#include <sys/event.h>
#include <sys/uio.h>
#include <sysexits.h>

extern char **environ;

static bool give(int fd, const void *bytes, size_t count, const int *descriptors, unsigned number)
{
    if (!number) return send_all(fd, bytes, count);
    struct iovec data = {(void *)(uintptr_t)bytes, count};
    union { struct cmsghdr align; char space[CMSG_SPACE((RK_JOIN_EXTRA + 4) * sizeof(int))]; } rights = {0};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = rights.space,
                             .msg_controllen = (socklen_t)CMSG_SPACE(number * sizeof(int))};
    struct cmsghdr *item = CMSG_FIRSTHDR(&message);
    *item = (struct cmsghdr){(socklen_t)CMSG_LEN(number * sizeof(int)), SOL_SOCKET, SCM_RIGHTS};
    memcpy(CMSG_DATA(item), descriptors, number * sizeof(int));
    ssize_t sent;
    do sent = sendmsg(fd, &message, 0); while (sent < 0 && errno == EINTR);
    return sent > 0 && send_all(fd, (const char *)bytes + sent, count - (size_t)sent);
}

/* The numbers in READY_JOIN_FDS. Three and four carry the program's admission. */
static bool extra_numbers(RKJoinRequest *r)
{
    const char *text = getenv("READY_JOIN_FDS");
    while (text && *text) {
        char *end;
        const long value = strtol(text, &end, 10);
        if (end == text || value < 5 || value > 65535 || fcntl((int)value, F_GETFD) < 0 || r->extra == RK_JOIN_EXTRA) return false;
        for (unsigned i = 0; i < r->extra; ++i) if (r->number[i] == value) return false;
        r->number[r->extra++] = (int32_t)value;
        text = end + strspn(end, ", ");
        if (text == end && *end) return false;
    }
    return true;
}

static char *texts(RKJoinRequest *r, char **arguments, char **environment)
{
    size_t bytes = 0;
    char **lists[] = {arguments, environment};
    uint32_t *counts[] = {&r->arguments, &r->variables};
    for (unsigned l = 0; l < 2; ++l)
        for (char **at = lists[l]; *at; ++at) { bytes += strlen(*at) + 1; ++*counts[l]; }
    char *all = bytes <= RK_JOIN_TEXT ? malloc(bytes) : NULL;
    if (!all) return NULL;
    char *next = all;
    for (unsigned l = 0; l < 2; ++l) for (char **at = lists[l]; *at; ++at) next = stpcpy(next, *at) + 1;
    r->bytes = (uint32_t)bytes;
    return all;
}

static int lost(void)
{
    fprintf(stderr, "RK_JOIN service_lost=1\n");
    return EX_SOFTWARE;
}

/* One line for Ready, which reads them from a pipe. */
static bool say_door(int fd, int length)
{
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if (length <= 0 || length >= (int)sizeof(path) || !recv_all(fd, path, (size_t)length)) return false;
    path[length] = 0;
    printf("RK_TITLE door=%s\n", path);
    return !fflush(stdout);
}

static void say_title(const char *what, int value)
{
    printf("RK_TITLE %s=%d\n", what, value);
    fflush(stdout);
}

int rk_join_service(int argc, char **argv)
{
    if (argc < 5) return EX_USAGE;
    RKJoinRequest request = {.version = RK_JOIN_VERSION, .size = sizeof(request)};
    request.kind = !strcmp(argv[3], "family") ? RK_KIND_FAMILY : !strcmp(argv[3], "title") ? RK_KIND_TITLE : RK_KIND_PROGRAM;
    request.role = !strcmp(argv[3], "library") ? RK_ROLE_LIBRARY : !strcmp(argv[3], "recorder") ? RK_ROLE_RECORDER :
        request.kind != RK_KIND_PROGRAM || !strcmp(argv[3], "game") ? RK_ROLE_GAME : 0;
    const bool title = request.kind == RK_KIND_TITLE;
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    char *none[] = {NULL};
    if (!request.role || *argv[4] != '/' || (title && (argc != 6 || getenv("READY_JOIN_FDS"))) || !extra_numbers(&request) ||
        strlcpy(address.sun_path, argv[2], sizeof(address.sun_path)) >= sizeof(address.sun_path)) return EX_USAGE;
    const int queue = kqueue();
    const int caught[] = {SIGTERM, SIGINT, SIGHUP};
    struct kevent event;
    signal(SIGPIPE, SIG_IGN);
    for (unsigned i = 0; i < 3; ++i) {
        signal(caught[i], SIG_IGN); /* the queue sees it all the same */
        EV_SET(&event, caught[i], EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
        if (kevent(queue, &event, 1, NULL, 0, NULL)) return EX_OSERR;
    }
    int given[RK_JOIN_EXTRA + 4] = {open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC), 0, 1, 2};
    for (int i = 0; i < 3; ++i) if (fcntl(i, F_GETFD) < 0) given[1 + i] = open("/dev/null", O_RDWR | O_CLOEXEC);
    for (unsigned i = 0; i < request.extra; ++i) given[4 + i] = request.number[i];
    unsetenv("READY_JOIN_FDS");
    char *text = texts(&request, argv + 4, title ? none : environ);
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    pid_t service = 0;
    if (!text || given[0] < 0 || fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof(address)) ||
        !rk_same_program(fd, &service)) {
        fprintf(stderr, "RK_JOIN service_unavailable=1 errno=%d\n", errno);
        return EX_UNAVAILABLE;
    }
    EV_SET(&event, fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
    if (kevent(queue, &event, 1, NULL, 0, NULL)) return EX_OSERR;
    pid_t admitted = 0;
    for (bool started = false;;) {
        const int n = kevent(queue, NULL, 0, &event, 1, NULL);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) return EX_OSERR;
        if (event.filter == EVFILT_SIGNAL) {
            if (!started) return 128 + (int)event.ident; /* the service sees this end and starts nothing */
            if (!rk_note(fd, RK_JOIN_SIGNAL, (int)event.ident)) return lost();
            continue;
        }
        RKJoinNote note;
        if (!recv_all(fd, &note, sizeof(note)) || note.version != RK_JOIN_VERSION) return lost();
        if (note.kind == RK_JOIN_READY) {
            if (!text || !give(fd, &request, sizeof(request), given, title ? 0 : 4 + request.extra) ||
                !send_all(fd, text, request.bytes)) return lost();
            free(text);
            text = NULL;
        } else if (note.kind == RK_JOIN_STARTED) started = true;
        else if (note.kind == RK_JOIN_DOOR) {
            if (!say_door(fd, note.value)) return lost();
        } else if (note.kind == RK_JOIN_ADMITTED) {
            started = true;
            say_title("admitted", admitted = note.value);
        } else if (note.kind == RK_JOIN_ENDED) {
            if (title) say_title("ended", admitted);
            return rk_exit_code(note.value);
        } else if (note.kind == RK_JOIN_REFUSED) {
            if (title) say_title("refused", note.value);
            fprintf(stderr, "RK_JOIN refused=%d\n", note.value);
            return note.value == RK_JOIN_NOT_STARTED ? EX_OSERR : EX_UNAVAILABLE;
        }
    }
}
