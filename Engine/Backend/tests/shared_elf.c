/* SPDX-License-Identifier: GPL-3.0-only
 * Exercise the same native Linux ELF loader used by Ready's AArch64 ICDs.
 * A discovery failure is a result, never permission to try another ICD. */
#include "../src/nvml_elf_probe.c"
#include "shared_checks.h"
#include "DriverClient.h"

extern int lab_icd(const char *path, int (*probe)(unsigned));
static RKClient connection;
#ifdef READY_LKL_CONTROL_LAB
unsigned rk_client_role;
bool rk_client_bench;
#endif

#ifdef READY_LKL_CONTROL_LAB
#include "call_time.h"
#endif

static int report_node(unsigned kind)
{
    int rc = cmd(&connection, RK_QUERY_NODE, kind);
    printf("RK_NODE kind=%u status=%d\n", kind, rc);
    /* Only the exact render path gets a file via rk_elf_try. Existence
     * proves neither open permission nor a valid stat representation. */
    return rc < 0 ? rc : -LKL_EOPNOTSUPP;
}

static int run_probe(const char *path)
{
    struct loaded_elf image = {0};
    RK_OK(elf_load_image(path, &image));
    elf_run_initializers(&image);
    int (*probe)(int) = elf_symbol(&image, "ready_drm_probe");
    RK_TRUE(probe);
    int seed = rk_elf_seed();
    RK_TRUE(seed >= 0);
    int status = probe(seed);
    printf("RK_LIBDRM status=%d\n", status);
    RK_OK(status);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 3) return 64;
    setvbuf(stdout, NULL, _IOLBF, 0);
    RK_OK(rk_join(&connection));
    if (connection.join.flags == RK_DISCOVER) {
#ifdef READY_LKL_CONTROL_LAB
        rk_client_bench = !strcmp(argv[1], "bench");
        if (!rk_client_bench)
#endif
        if (strcmp(argv[1], "control")) return 66;
        /* A control client can neither import a GPU buffer nor access
         * a graph of arbitrary descriptor types. Check before discovery. */
        RK_REQUIRE(cmd(&connection, RK_CREATE, 0), -LKL_EBADF);
        RK_REQUIRE(rk_call(&connection, RK_FS_OPEN, MODESET, 0, 0, NULL), -LKL_EACCES);
        RK_REQUIRE(rk_call(&connection, RK_FS_OPEN, PRIMARY, 0, 0, NULL), -LKL_EACCES);
        RK_REQUIRE(rk_call(&connection, RK_FS_OPEN, GPU, 0, 0, NULL), -LKL_EACCES);
        RK_REQUIRE(rk_call(&connection, RK_FS_OPEN, CONTROL, UINT64_MAX, 0, NULL), -LKL_EINVAL);
        rk_elf_start(&connection);
#ifdef READY_LKL_CONTROL_LAB
        rk_client_role = connection.join.hello.role;
#endif
        int stage = lab_icd(argv[2], report_node);
        printf("RK_DISCOVERY stage=%d\n", stage);
        int file = shim_open("/run/ready-identity/comm", LKL_O_RDONLY, 0);
        RK_TRUE(file >= 0);
#ifdef READY_LKL_CONTROL_LAB
        /* One small Linux call, from the ICD's side to the kernel and back. */
        static uint64_t spent[20000];
        long arguments[6] = {file, LKL_F_GETFD};
        for (int i = -500; i < 20000; ++i) {
            const uint64_t began = rk_now();
            RK_TRUE(lkl_syscall(__lkl__NR_fcntl, arguments) >= 0);
            if (i >= 0) spent[i] = rk_now() - began;
        }
        rk_print_calls("isolated", spent, 20000);
#endif
        RK_OK(shim_fcntl(file, LKL_F_SETFD, LKL_FD_CLOEXEC));
        RK_REQUIRE(shim_fcntl(file, LKL_F_GETFD, 0), LKL_FD_CLOEXEC);
        RK_REQUIRE(shim_fcntl(file, LKL_F_SETFD, 2), -1);
        RK_OK(shim_close(file));
        RK_OK(rk_elf_end());
        RK_OK(cmd(&connection, RK_BYE, 0));
        rk_leave(&connection);
        return stage < 2;
    }
    RK_OK(rk_checks(&connection));
    rk_elf_start(&connection);
    if (!strcmp(argv[1], "libdrm")) {
        RK_OK(run_probe(argv[2]));
    } else if (!strcmp(argv[1], "icd")) {
        int stage = lab_icd(argv[2], report_node);
        printf("RK_DISCOVERY stage=%d\n", stage);
        RK_TRUE(stage >= 1 && stage <= 5);
    } else return 65;
    RK_OK(rk_elf_end());
    /* The payload for this control is not a GPU readback. */
    RK_OK(cmd(&connection, RK_TEST_START, 0));
    unsigned char data[RK_IMAGE];
    memset(data, 0x5a, sizeof(data));
    RK_OK(cmd(&connection, RK_TEST_READY, 0));
    RK_OK(rk_exchange_image(&connection, data));
    if (connection.join.hello.role != RK_PRODUCER)
        RK_TRUE(!memcmp(connection.stage, data, sizeof(data)));
    RK_OK(cmd(&connection, RK_BYE, 0));
    rk_leave(&connection);
    return 0;
}
