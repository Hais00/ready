/* SPDX-License-Identifier: GPL-3.0-only */
#include "../src/nvml_elf_probe.c"
#include <assert.h>

static long (*read_slot)(void);
static void (*write_slot)(long);
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static unsigned arrived;
static void *task(void *opaque)
{
    assert(read_slot() == 0x1234);
    long value = 0x5221 + (long)opaque;
    write_slot(value);
    pthread_mutex_lock(&gate);
    ++arrived;
    pthread_cond_broadcast(&cv);
    while (arrived < 2) pthread_cond_wait(&cv, &gate);
    pthread_mutex_unlock(&gate);
    assert(read_slot() == value);
    return NULL;
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    struct loaded_elf image = {0};
    assert(!elf_load_image(argv[1], &image));
    elf_run_initializers(&image);
    read_slot = elf_symbol(&image, "read_tls");
    write_slot = elf_symbol(&image, "write_tls");
    assert(read_slot && write_slot && read_slot() == 0x1234);
    write_slot(0xf00);
    pthread_t workers[2];
    for (long i = 0; i < 2; ++i) assert(!pthread_create(&workers[i], NULL, task, (void *)i));
    for (unsigned i = 0; i < 2; ++i) assert(!pthread_join(workers[i], NULL));
    assert(read_slot() == 0xf00);
    puts("TLS independent_threads=3 template_restored=1 isolation=1");
}
