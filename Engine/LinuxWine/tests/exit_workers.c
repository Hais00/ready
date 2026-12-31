// SPDX-License-Identifier: GPL-3.0-only
// Exercise Linux exit_group with live pthreads, including one created just
// before exit. A late wakeup must never become a host SIGUSR2.
#include <pthread.h>
#include <unistd.h>

static pthread_barrier_t ready;

static void *worker(void *wait)
{
    if (wait) pthread_barrier_wait(&ready);
    for (;;) pause();
    return NULL;
}

int main(void)
{
    enum { count = 12 };
    pthread_t thread;
    if (pthread_barrier_init(&ready, NULL, count + 1)) return 50;
    for (int i = 0; i < count; ++i)
        if (pthread_create(&thread, NULL, worker, &ready)) return 51;
    pthread_barrier_wait(&ready);
    if (pthread_create(&thread, NULL, worker, NULL)) return 52;
    _exit(0);
}
