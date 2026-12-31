/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Exercise the kernel boundary before a Vulkan client is even launched. */
#include "lab_lkl.h"
#include "lab_dma.h"
#include "Render.h"
#include "LinuxDRM.h"
#include <lkl/asm-generic/errno.h>
#include <limits.h>
#include <string.h>

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cv;
    unsigned stage;
    RKRender tasks[2];
    RKBuffer backing;
    bool cancel;
} pair = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER};

static void require_result(int result, int expected, int line)
{
    if (result != expected) {
        fprintf(stderr, "LKL_RENDER line=%d status=%d expected=%d\n", line, result, expected);
        abort();
    }
}
#define REQUIRE(expr, expected) require_result((int)(expr), expected, __LINE__)
#define CHECK(expr) REQUIRE(expr, 0)
#define VALID(test) REQUIRE(!!(test), 1)

static void reach(unsigned n)
{
    CHECK(pthread_mutex_lock(&pair.lock));
    pair.stage = n;
    CHECK(pthread_cond_broadcast(&pair.cv));
    CHECK(pthread_mutex_unlock(&pair.lock));
}

static void await(unsigned n)
{
    struct timespec deadline;
    CHECK(clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_sec += 6;
    CHECK(pthread_mutex_lock(&pair.lock));
    while (pair.stage < n) CHECK(pthread_cond_timedwait(&pair.cv, &pair.lock, &deadline));
    CHECK(pthread_mutex_unlock(&pair.lock));
}

static void *task(void *role)
{
    const unsigned i = (unsigned)(uintptr_t)role;
    RKRender *w = pair.tasks + i;
    CHECK(rk_open(w));
    VALID(w->render == 0 && w->exporter == 1);
    /* Both Linux tasks reuse 0 and 1 while the owner's fd 0 stays open. */
    long copy = lkl_sys_dup(w->render);
    REQUIRE(copy, 2);
    CHECK(lkl_sys_close((unsigned)copy));
    REQUIRE(lkl_sys_close((unsigned)copy), -LKL_EBADF);
    RKBuffer *shared = &pair.backing;
    uint8_t bytes[16384] = {0};
    const size_t offset = 4096;
    if (i == 0) {
        CHECK(rk_create(w, shared));
        VALID(shared->storage == copy);
        CHECK(rk_begin_write(w, shared));
        REQUIRE(rk_begin_write(w, shared), -LKL_EINVAL);
        REQUIRE(rk_signal(w, shared), -LKL_EINVAL);
        REQUIRE(rk_wait_sync(w, shared, 0), -LKL_ETIMEDOUT);
        REQUIRE(rk_wait_event(w, shared, RK_WAIT_MS + 1), -LKL_EINVAL);
        REQUIRE(rk_copy(w, shared, SIZE_MAX, bytes, 2, true), -LKL_EINVAL);
        REQUIRE(rk_copy(w, shared, RK_PAGE - 1, bytes, 2, true), -LKL_EINVAL);
        reach(1);
        CHECK(rk_wait_event(w, shared, RK_WAIT_MS));
        if (!pair.cancel) {
            for (size_t j = 0; j < sizeof(bytes); ++j) bytes[j] = (uint8_t)(17 * j + 3);
            CHECK(rk_copy(w, shared, offset, bytes, sizeof(bytes), true));
            CHECK(rk_check_backing(shared, offset, bytes, sizeof(bytes)));
            CHECK(rk_signal(w, shared));
            REQUIRE(rk_signal(w, shared), -LKL_EINVAL);
        }
        CHECK(rk_release(w, shared));
        REQUIRE(rk_release(w, shared), -LKL_EINVAL);
        CHECK(rk_close(w));
        reach(2);
    } else {
        await(1);
        VALID(w->pid != pair.tasks[0].pid && w->uid == pair.tasks[0].uid);
        RKBuffer imported, private_buffer;
        CHECK(rk_create(w, &private_buffer));
        VALID(shared->storage == private_buffer.storage && shared->handle == private_buffer.handle);
        REQUIRE(rk_import(w, w, shared, &imported), -LKL_EPERM);
        CHECK(rk_import(w, pair.tasks, shared, &imported));
        VALID(imported.handle != private_buffer.handle && imported.mapping != shared->mapping);
        REQUIRE(rk_copy(w, &imported, offset, bytes, sizeof(bytes), true), -LKL_EACCES);
        REQUIRE(rk_copy(w, &imported, offset, bytes, sizeof(bytes), false), -LKL_EACCES);
        REQUIRE(rk_wait_sync(w, &imported, 0), -LKL_ETIMEDOUT);
        CHECK(rk_import_sync(private_buffer.dma, imported.sync));
        int sync = rk_export_sync(private_buffer.dma);
        VALID(sync >= 0);
        REQUIRE(rk_sync_status(sync), 0);
        CHECK(rk_post_event(&imported));
        REQUIRE(rk_post_event(&imported), -LKL_EPERM);
        REQUIRE(rk_wait_sync(w, &imported, RK_WAIT_MS), pair.cancel ? -LKL_ECANCELED : 0);
        await(2);
        REQUIRE(rk_sync_status(sync), 1);
        CHECK(lkl_sys_close((unsigned)sync));
        int rc = rk_copy(w, &imported, offset, bytes, sizeof(bytes), false);
        REQUIRE(rc, pair.cancel ? -LKL_EACCES : 0);
        for (size_t j = 0; j < sizeof(bytes); ++j)
            VALID(bytes[j] == (pair.cancel ? 0 : (uint8_t)(17 * j + 3)));
        CHECK(rk_release(w, &private_buffer));
        CHECK(rk_release(w, &imported));
        CHECK(rk_close(w));
    }
    return NULL;
}

int main(void)
{
    CHECK(kernel_up());
    CHECK(lab_dma_begin(2));
    (void)lkl_sys_mkdir("/dev", 0755);
    CHECK(lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
    int root = lkl_sys_open("/", LKL_O_DIRECTORY | LKL_O_RDONLY, 0);
    REQUIRE(root, 0);
    for (unsigned round = 0; round < 4; ++round) {
        pair.cancel = round % 2;
        pair.stage = 0;
        pthread_t threads[2];
        for (uintptr_t i = 0; i < 2; ++i) CHECK(pthread_create(&threads[i], NULL, task, (void *)i));
        for (unsigned i = 0; i < 2; ++i) CHECK(pthread_join(threads[i], NULL));
        RKRender *a = pair.tasks, *b = pair.tasks + 1;
        CHECK(lkl_sys_fcntl(root, LKL_F_GETFD, 0));
        VALID(a->copied == b->copied && a->copied == (pair.cancel ? 0 : 16384));
        printf("LKL_TASK round=%u separate_pid=1 separate_files=1 shared_uid=1 private_fd=0 "
               "cancel=%d transferred=%u copied=%llu ioctls=%u closed=%u\n", round, pair.cancel,
               b->imported, a->copied + b->copied, a->ioctls + b->ioctls, a->releases + b->releases);
    }
    CHECK(lkl_sys_close((unsigned)root));
    CHECK(lkl_sys_umount("/dev", 0));
    lab_dma_finish();
    kernel_down();
    puts("PASS shared Linux kernel and independent file tables");
}
