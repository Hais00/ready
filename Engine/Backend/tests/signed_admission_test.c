/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * What the owner's service asks about a running title, asked here about this very process.
 * Scripts/test_title_door.py runs it, and then the same with processes that are not what they say. */
#include "SignedAdmission.h"
#include <assert.h>
#include <mach/task_info.h>

static void hashes(void)
{
    unsigned char hash[RK_CODE_HASH];
    assert(rk_parse_cdhash("01aa23456789abcdef0123456789ABCDEF012345", hash));
    assert(hash[0] == 0x01 && hash[1] == 0xaa && hash[19] == 0x45);
    const char *const bad[] = {"", "01", "01xx23456789abcdef0123456789abcdef012345", "0000000000000000000000000000000000000000",
                               "01aa23456789abcdef0123456789abcdef0123456", "01aa23456789abcdef0123456789abcdef01234 "};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) assert(!rk_parse_cdhash(bad[i], hash));
}

static void files(const char *self)
{
    char link[] = "/private/tmp/rk-title.XXXXXX", path[PATH_MAX];
    const int fd = mkstemp(link);
    assert(fd >= 0 && rk_title_file(self, path) && !strcmp(path, self));
    assert(!rk_title_file(link, path)); /* nothing to start */
    assert(!fchmod(fd, 0700) && rk_title_file(link, path));
    assert(!fchmod(fd, 04700) && !rk_title_file(link, path));
    close(fd);
    assert(!unlink(link) && !rk_title_file(link, path) && !symlink(self, link) && !rk_title_file(link, path) && !unlink(link));
    assert(!rk_title_file("title", path) && !rk_title_file("/private/tmp", path) && !rk_title_file("", path));
    /* The spelling of an accent is the disk's, and nothing else may differ. */
    static const char *const names[] = {"/private/tmp/rk-title-\u00fc", "/private/tmp/rk-title-u\u0308"};
    for (unsigned i = 0; i < 2; ++i) {
        const int made = open(names[i], O_CREAT | O_EXCL, 0700);
        assert(made >= 0 && !close(made));
        for (unsigned j = 0; j < 2; ++j) assert(rk_title_file(names[j], path) && !strcmp(path, names[i]));
        assert(!rk_title_file("/private/tmp/RK-title-\u00fc", path) && !rk_title_file("/tmp/rk-title-\u00fc", path));
        assert(!unlink(names[i]));
    }
}

/* Who started whom, by the machine's own time. */
static void origins(void)
{
    RKOrigin own, parent, again;
    assert(rk_origin(getpid(), &own) && own.pid == getpid() && own.parent == getppid() && own.started);
    assert(rk_parent(&own, &parent) && parent.pid == getppid() && parent.started <= own.started);
    assert(rk_started_by(getpid(), &parent) && !rk_started_by(getpid(), &own));
    const pid_t child = fork();
    if (!child) _exit(rk_started_by(getpid(), &own) && rk_started_by(getpid(), &parent) ? 0 : 1);
    int status = 1;
    assert(waitpid(child, &status, 0) == child && !status);
    /* A number that went to a younger process is not the parent. */
    again = own;
    again.started = parent.started - 1;
    assert(!rk_parent(&again, &parent) && !rk_origin(1, &again) && !rk_origin(child, &again));
    again = own;
    ++again.started;
    assert(!rk_started_by(getpid(), &again));
}

static void running(const char *self)
{
    enum { CDHASH = 5, EUID = 1, PID = 5, VERSION = 7 };
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    unsigned char hash[RK_CODE_HASH], other[RK_CODE_HASH];
    assert(!task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count));
    assert(!csops(getpid(), CDHASH, hash, sizeof(hash)));
    assert(rk_running(&token, self) && rk_running_title(&token, self, hash));
    assert(!rk_running(&token, "/usr/bin/true") && !rk_running_title(&token, "/usr/bin/true", hash));
    memcpy(other, hash, sizeof(other));
    other[RK_CODE_HASH - 1] ^= 1;
    assert(!rk_running_hash(&token, other) && !rk_signed_guest(&token, self, other) && !rk_running_title(&token, self, other));
    /* The same number, another execution. Another user. */
    audit_token_t stale = token;
    ++stale.val[VERSION];
    assert(!rk_running(&stale, self) && !rk_running_hash(&stale, hash) && !rk_signed_guest(&stale, self, hash));
    stale = token;
    ++stale.val[EUID];
    assert(!rk_running(&stale, self));
    stale = token;
    stale.val[PID] = 1;
    assert(!rk_running(&stale, self));
}

/* The right goes by the reply port alone, and only from the process that the socket named. */
static void hand_over(void)
{
    enum { VERSION = 7 };
    audit_token_t own, other;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    assert(!task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&own, &count));
    other = own;
    ++other.val[VERSION];
    for (unsigned i = 0; i < 4; ++i) {
        mach_port_t port, reply, answer, got = 1;
        assert(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) &&
               !mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) &&
               !mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply));
        mach_msg_type_name_t type;
        assert(!mach_port_extract_right(mach_task_self(), reply, MACH_MSG_TYPE_MAKE_SEND_ONCE, &answer, &type));
        const mach_port_t name = reply;
        if (i == 3) (void)mach_port_deallocate(mach_task_self(), answer); /* the service threw the number away */
        else assert(!rk_title_give(&answer, 7, port) && answer == MACH_PORT_NULL);
        const int error = rk_title_take(&reply, i == 1 ? 8 : 7, i == 2 ? &other : &own, &got);
        assert(reply == MACH_PORT_NULL && (i ? error == EACCES && got == MACH_PORT_NULL : !error && got == port));
        mach_port_type_t left;
        assert(mach_port_type(mach_task_self(), name, &left) == KERN_INVALID_NAME);
        mach_port_urefs_t sends = 0;
        assert(!mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, &sends) && sends == (i ? 1u : 2u));
        assert(!mach_port_destruct(mach_task_self(), port, -(mach_port_delta_t)sends, 0));
    }
}

int main(void)
{
    char self[PROC_PIDPATHINFO_MAXSIZE], path[PATH_MAX];
    assert(proc_pidpath(getpid(), self, sizeof(self)) > 0 && realpath(self, path));
    hashes();
    files(path);
    origins();
    running(path);
    hand_over();
    puts("signed admission ok");
    return 0;
}
