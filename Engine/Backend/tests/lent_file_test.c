/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * How a game's file reaches the library's Linux task, on the real kernel without a
 * card: the monitor's thread copies it from the game's task, the library's worker,
 * an ordinary user, copies it from there. Each step that must fail is tried too. */
#include "lab_lkl.h"
#include "../SharedLKL/Task.h"
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int stage, game_task, game_file, monitor_task, monitor_file;
static void reach(int value) { pthread_mutex_lock(&lock); stage = value; pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock); }
static void await(int value) { pthread_mutex_lock(&lock); while (stage < value) pthread_cond_wait(&changed, &lock); pthread_mutex_unlock(&lock); }

/* As ready_lkl_control_v1() does for every client. */
static unsigned enter(int *task)
{
    int uid;
    CHECK(!rk_enter_task(task, &uid));
    const unsigned user = 100000u + (unsigned)*task;
    CHECK(!lkl_sys_setgroups(0, NULL) && !lkl_sys_setresgid(user, user, user) && !lkl_sys_setresuid(user, user, 0));
    CHECK(lkl_sys_geteuid() == (long)user);
    return user;
}

static void *game(void *unused)
{
    const unsigned user = enter(&game_task);
    (void)user;
    game_file = (int)lkl_sys_open("/lent", LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
    CHECK(game_file >= 0);
    reach(1);
    await(2);
    CHECK(!lkl_sys_close((unsigned)game_file)); /* it dies. The picture's file lives on */
    reach(3);
    return unused;
}

static void *monitor(void *unused)
{
    await(1);
    int stuck;
    monitor_task = (int)lkl_sys_getpid();
    monitor_file = rk_fetch_file(game_task, game_file, 0, &stuck);
    CHECK(monitor_file >= 0 && !stuck);
    reach(2);
    await(5);
    CHECK(!lkl_sys_close((unsigned)monitor_file));
    reach(6);
    return unused;
}

static void *library(void *unused)
{
    int task, stuck;
    const unsigned user = enter(&task);
    await(3);
    /* Without root nobody reaches into another task, whatever number it knows. */
    const int process = (int)lkl_sys_pidfd_open(monitor_task, 0);
    CHECK(process >= 0 && lkl_sys_pidfd_getfd(process, monitor_file, 0) == -LKL_EPERM && !lkl_sys_close((unsigned)process));
    const int file = rk_fetch_file(monitor_task, monitor_file, user, &stuck);
    char text[8] = {0};
    CHECK(file >= 0 && !stuck && lkl_sys_read((unsigned)file, text, 7) == 7 && !strcmp(text, "picture"));
    CHECK(lkl_sys_fcntl((unsigned)file, LKL_F_GETFD, 0) == LKL_FD_CLOEXEC);
    /* And it is the ordinary user again. */
    CHECK(lkl_sys_geteuid() == (long)user && lkl_sys_getuid() == (long)user && lkl_sys_open("/secret", LKL_O_RDONLY, 0) == -LKL_EACCES);
    CHECK(rk_fetch_file(monitor_task, 9999, user, &stuck) == -LKL_EBADF && !stuck && lkl_sys_geteuid() == (long)user);
    reach(5);
    await(6);
    CHECK(lkl_sys_pread64((unsigned)file, text, 7, 0) == 7 && !lkl_sys_close((unsigned)file));
    return unused;
}

int main(void)
{
    CHECK(!kernel_up());
    const int made = (int)lkl_sys_open("/lent", LKL_O_RDWR | LKL_O_CREAT, 0644);
    CHECK(made >= 0 && lkl_sys_write((unsigned)made, "picture", 7) == 7 && !lkl_sys_close((unsigned)made));
    const int secret = (int)lkl_sys_open("/secret", LKL_O_RDWR | LKL_O_CREAT, 0600);
    CHECK(secret >= 0 && !lkl_sys_close((unsigned)secret));
    pthread_t threads[3];
    CHECK(!pthread_create(&threads[0], NULL, game, NULL) && !pthread_create(&threads[1], NULL, monitor, NULL) &&
          !pthread_create(&threads[2], NULL, library, NULL));
    for (unsigned i = 0; i < 3; ++i) pthread_join(threads[i], NULL);
    kernel_down();
    puts("LENT_FILE passed=1");
    return 0;
}
