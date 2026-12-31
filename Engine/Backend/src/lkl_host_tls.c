/* SPDX-License-Identifier: MIT */
#include <lkl_host.h>
#include "ready_driver_memory.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

struct lkl_tls_key {
    uint64_t generation;
    void (*destructor)(void *);
};

struct thread_task {
    uint64_t generation;
    void *value;
};

/* LKL has one task key. Keep the Darwin key for the host process so retiring
 * a kernel never walks Darwin's list of unrelated pthreads. */
static pthread_once_t task_key_once = PTHREAD_ONCE_INIT;
static pthread_key_t task_key;
static int task_key_status;
static pthread_rwlock_t lifetime = PTHREAD_RWLOCK_INITIALIZER;
static struct lkl_tls_key active_key;
static uint64_t next_generation;
static atomic_bool quiescing;

static void release_thread_task(void *opaque)
{
    struct thread_task *task = opaque;
    pthread_rwlock_rdlock(&lifetime);
    if (!atomic_load_explicit(&quiescing, memory_order_acquire) &&
        task->generation == active_key.generation && active_key.destructor && task->value)
        active_key.destructor(task->value);
    if (active_key.generation && task->generation == active_key.generation)
        ready_driver_unpin(task);
    pthread_rwlock_unlock(&lifetime);
    free(task);
}

static void create_task_key(void)
{
    Dl_info image;
    void *owner = dladdr((const void *)release_thread_task, &image)
        ? dlopen(image.dli_fname, RTLD_LAZY | RTLD_NOLOAD) : NULL;
    if (owner) {
        /* Darwin can call the key destructor after LKL and Qt have left the
         * backend. Keep the code mapped while the pthread key is installed. */
        task_key_status = pthread_key_create(&task_key, release_thread_task);
        if (task_key_status) dlclose(owner);
    } else {
        task_key_status = -1;
    }
}

static struct lkl_tls_key *allocate_lkl_key(void (*destructor)(void *))
{
    if (pthread_once(&task_key_once, create_task_key) || task_key_status) return NULL;
    pthread_rwlock_wrlock(&lifetime);
    if (active_key.generation) {
        pthread_rwlock_unlock(&lifetime);
        return NULL;
    }
    active_key = (struct lkl_tls_key){++next_generation, destructor};
    atomic_store_explicit(&quiescing, false, memory_order_release);
    pthread_rwlock_unlock(&lifetime);
    return &active_key;
}

void ready_lkl_quiesce_host_tasks(void)
{
    /* Shutdown joins native helpers before halting LKL. Let the kernel clean
     * up their host tasks at halt so their pthread exit cannot wait on LKL. */
    atomic_store_explicit(&quiescing, true, memory_order_release);
}

static void retire_lkl_key(struct lkl_tls_key *key)
{
    if (key != &active_key) return;
    /* syscalls_cleanup runs after the LKL CPU shutdown gate has closed. Wait
     * for any in-progress destructor before Linux releases the task memory. */
    pthread_rwlock_wrlock(&lifetime);
    active_key = (struct lkl_tls_key){0};
    pthread_rwlock_unlock(&lifetime);

    struct thread_task *task = pthread_getspecific(task_key);
    if (task && pthread_setspecific(task_key, NULL) == 0) {
        ready_driver_unpin(task);
        free(task);
    }
}

/* LKL calls set/get under CPU ownership. Kernel shutdown stops these
 * accesses before retiring the generation, so only destructors take a lock. */
static int set_lkl_task(struct lkl_tls_key *key, void *value)
{
    struct thread_task *task = pthread_getspecific(task_key);
    if (!task) {
        task = malloc(sizeof(*task));
        if (!task) return -1;
        if (pthread_setspecific(task_key, task)) {
            free(task);
            return -1;
        }
        ready_driver_pin_control(task);
    } else if (task->generation != key->generation) {
        ready_driver_pin_control(task);
    }
    *task = (struct thread_task){key->generation, value};
    return 0;
}

static void *get_lkl_task(struct lkl_tls_key *key)
{
    const struct thread_task *task = pthread_getspecific(task_key);
    return task && task->generation == key->generation ? task->value : NULL;
}

void ready_lkl_install_host_tls(struct lkl_host_operations *operations)
{
    ready_driver_pin_static(&active_key, sizeof(active_key));
    ready_driver_pin_static(&task_key, sizeof(task_key));
    operations->tls_alloc = allocate_lkl_key;
    operations->tls_free = retire_lkl_key;
    operations->tls_set = set_lkl_task;
    operations->tls_get = get_lkl_task;
}
