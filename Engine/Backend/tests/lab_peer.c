/* SPDX-License-Identifier: GPL-3.0-only */
#include "lab_service.h"
#include <stdatomic.h>
extern int lab_icd(const char *path, int (*probe)(unsigned));
static Hello hello;
static int channel;
static uint64_t serial;
static pthread_mutex_t protocol = PTHREAD_MUTEX_INITIALIZER;

static Request operation(enum Op op, uint64_t id)
{
    return (Request){VERSION, sizeof(Request), op, op == VERIFY || op == POST || op == MAPPED ? TO_OWNER : FROM_OWNER,
                     hello.generation, hello.client, 0, id, 0, 0};
}
static Reply exchange(Request r)
{
    pthread_mutex_lock(&protocol);
    assert(serial != UINT64_MAX);
    r.serial = ++serial;
    Reply out;
    assert(send_all(channel, &r, sizeof(r)) && recv_all(channel, &out, sizeof(out)));
    assert(out.version == VERSION && out.size == sizeof(out) && !out.reserved &&
           out.generation == hello.generation && out.serial == serial);
    pthread_mutex_unlock(&protocol);
    return out;
}
static Reply ok(enum Op op, uint64_t id)
{
    Reply out = exchange(operation(op, id));
    assert(!out.status);
    return out;
}
#ifdef READY_LAB_FEX
extern int lab_fex(const char *, int (*)(void), unsigned, int32_t (*)(uint32_t *));
static int signal_test(void)
{
    uint64_t event = ok(MAKE_EVENT, 0).token;
    ok(POST, event);
    ok(WAIT, event);
    ok(DROP, event);
    return 0;
}
#endif
#if !defined(READY_LAB_FEX) || defined(READY_ISOLATED_ICD_LAB)
static int probe(unsigned node)
{
    Reply out = exchange(operation(PROBE, node));
    assert(out.status < 0 && !out.token);
    static atomic_uint mask;
    if (!(atomic_fetch_or(&mask, 1u << node) & (1u << node)))
        printf("PROBE role=%u class=%u status=%d\n", hello.role, node, out.status);
    return out.status;
}
#endif
static void check_pages(void)
{
    Reply memory = ok(MAP_TEST, 0);
    assert(!strncmp(memory.mapping, "/rd", 3) && !memory.mapping[27] &&
           strspn(memory.mapping + 3, "0123456789abcdef") == 24);
    int fd = shm_open(memory.mapping, O_RDWR, 0);
    assert(fd >= 0);
    struct stat st;
    assert(!fstat(fd, &st) && st.st_uid == geteuid() && !(st.st_mode & 077) && st.st_size == SHM_SIZE);
    unsigned char *local = mmap(NULL, SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(local != MAP_FAILED);
    unsigned char tag[32];
    address_tag(&hello, local, tag);
    if (!memcmp(tag, memory.digest, sizeof(tag))) {
        void *different = mmap(NULL, SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        assert(different != MAP_FAILED && !munmap(local, SHM_SIZE));
        local = different;
        address_tag(&hello, local, tag);
    }
    assert(memcmp(tag, memory.digest, sizeof(tag)));
    close(fd);
    ok(MAPPED, memory.token);
    assert(shm_open(memory.mapping, O_RDONLY, 0) < 0 && errno == ENOENT);
    memset(local + PAYLOAD_OFFSET, 0x81 + hello.role, PAYLOAD_SIZE);
    Request check = operation(VERIFY, memory.token);
    check.offset = UINT64_MAX - 100;
    check.length = PAYLOAD_SIZE;
    assert(exchange(check).status == -EINVAL);
    check.offset = PAYLOAD_OFFSET;
    assert(!exchange(check).status && local[PAYLOAD_OFFSET] == 0x71);
    assert(exchange(operation(POST, memory.token)).status == -EBADF);
    assert(!munmap(local, SHM_SIZE));
}
int main(int argc, char **argv)
{
    assert(argc == 1 || argc == 2 || argc == 3);
    const bool drop = argc == 2 && !strcmp(argv[1], "--drop-test");
    assert(recv_all(3, &hello, sizeof(hello)) && hello.version == VERSION && hello.size == sizeof(hello));
    close(3);
    assert(!hello.reserved && hello.role < 2 && hello.client && hello.generation && !hello.path[103]);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    assert(strlcpy(address.sun_path, hello.path, sizeof(address.sun_path)) < sizeof(address.sun_path));
    channel = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(channel >= 0);
    deadline_socket(channel);
    assert(!connect(channel, (struct sockaddr *)&address, sizeof(address)) &&
           trusted(channel, getppid(), "./lab-owner") && send_all(channel, &hello, sizeof(hello)));
    Request bad = operation(MAKE_EVENT, 0);
    ++bad.version;
    assert(exchange(bad).status == -EACCES);
    bad = operation(MAKE_EVENT, 0);
    ++bad.size;
    assert(exchange(bad).status == -EACCES);
    bad = operation(MAKE_EVENT, 0);
    bad.client ^= 1;
    assert(exchange(bad).status == -EACCES);
    bad = operation(MAKE_EVENT, 0);
    --bad.generation;
    assert(exchange(bad).status == -EACCES);
    bad = operation(MAKE_EVENT, 0);
    bad.direction = TO_OWNER;
    assert(exchange(bad).status == -EINVAL);
    assert(exchange(operation((enum Op)UINT32_MAX, 0)).status == -ENOTSUP);
    check_pages();
    uint64_t local[2] = {ok(MAKE_EVENT, 0).token, 0};
    local[1] = ok(DUP_EVENT, local[0]).token;
    uint64_t stale = local[0];
    ok(DROP, stale);
    local[0] = ok(MAKE_EVENT, 0).token;
    assert(local[0] != stale && exchange(operation(POST, stale)).status == -EBADF);
    if (!hello.role) {
        ok(GRANT_EVENT, local[1]);
        if (drop) _exit(42); // no CLOSE_SESSION, peer owns an explicit duplicate
        ok(WAIT, local[1]);
    } else {
        const uint64_t foreign = ok(TEST_FOREIGN_ID, 0).token;
        assert(exchange(operation(POST, foreign)).status == -EBADF);
        const uint64_t granted = ok(ACCEPT_EVENT, 0).token;
        assert(granted != foreign);
        ok(POST, granted);
        ok(DROP, granted);
    }
    ok(DROP, local[1]);
    int diagnostic_status = 0;
    /* Leave local[0] for the owner's client teardown. */
    printf("SERVICE role=%u local_slot=0 distinct_va=1 transferred=1 stale_rejected=1\n", hello.role);
    if (argc >= 2 && !drop) {
#ifdef READY_LAB_FEX
        int32_t (*provider)(uint32_t *) = NULL;
#ifdef READY_ISOLATED_ICD_LAB
        extern int lab_prepare_icd(const char *, int (*)(unsigned));
        extern void lab_icd_done(int);
        extern int32_t lab_icd_query(uint32_t *);
        assert(argc == 3);
        int stage = lab_prepare_icd(argv[2], probe);
        assert(stage != 1);
        provider = lab_icd_query;
#endif
        int status = lab_fex(argv[1], signal_test, hello.role, provider);
        printf("FEX role=%u status=%d\n", hello.role, status);
#ifdef READY_ISOLATED_ICD_LAB
        lab_icd_done(stage);
        if (status != 37 && status != 39) diagnostic_status = 72;
#else
        if (status != 37) diagnostic_status = 72;
#endif
#else
        int stage = lab_icd(argv[1], probe);
        printf("SERVICE role=%u icd_stop=%d\n", hello.role, stage);
#endif
    }
    ok(CLOSE_SESSION, 0);
    close(channel);
    return diagnostic_status;
}
