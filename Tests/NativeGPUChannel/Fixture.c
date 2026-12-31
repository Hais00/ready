// SPDX-License-Identifier: GPL-3.0-only
// Executed only in NativeGPUChannelTests. Never opens a device or a named socket.
#include <stdlib.h>

#ifdef TEST_SHIM
__attribute__((constructor)) static void loaded(void) {
    setenv("FIXTURE_LOADED", "1", 1);
}
#else
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "fixture line %d\n", __LINE__); return 43; } } while (0)

static int matches(const char *key, const char *value) {
    return getenv(key) && !strcmp(getenv(key), value);
}

int main(int argc, char **argv) {
    alarm(10);
    if (argc >= 2 && !strcmp(argv[1], "--gpu-service")) {
        CHECK(argc == 3 && strstr(argv[2], "/gpu.sock"));
        CHECK(matches("READY_LINUX_GPU_PCI_ID", "4295006001"));
        CHECK(!getenv("READY_TELEMETRY_FILE") && !getenv("READY_NATIVE_GPU_CACHE") &&
              !getenv("READY_ELF_CACHE_HOME") && !getenv("READY_ELF_HOST_DIRS"));
        CHECK(!getenv("MESA_SHADER_CACHE_DISABLE") && !getenv("READY_NATIVE_GPU_DISPLAY") &&
              !getenv("READY_NATIVE_GPU_PYROWAVE") && !getenv("READY_PRESENT_MODE"));
        puts("initializing");
        puts("RK_SERVICE ready");
        fflush(stdout);
        char ch;
        CHECK(read(0, &ch, 1) == 0);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "--join")) {
        CHECK(argc == 5 && !strcmp(argv[3], "game") && strstr(argv[4], "/MacOS/ReadyNativeGPU"));
        CHECK(!strcmp(argv[2], "resident") || strstr(argv[2], "/gpu.sock"));
        CHECK(matches("READY_LINUX_GPU_PCI_ID", "4295006001"));
        CHECK(!getenv("READY_HOSTED_GAME_NONCE") && !getenv("READY_NATIVE_GPU_FD"));
        int nvidia = matches("READY_LINUX_GPU_VENDOR", "nvidia");
        CHECK(nvidia || matches("READY_LINUX_GPU_VENDOR", "amd"));
        CHECK(nvidia ? !getenv("MESA_SHADER_CACHE_DISABLE") : matches("MESA_SHADER_CACHE_DISABLE", "true"));
        if (getenv("READY_TELEMETRY_FILE")) {
            CHECK(access(getenv("READY_TELEMETRY_FILE"), R_OK | W_OK) == 0);
            CHECK(getenv("READY_NATIVE_GPU_CACHE") && access(getenv("READY_NATIVE_GPU_CACHE"), W_OK) == 0);
            if (nvidia) {
                CHECK(getenv("READY_ELF_CACHE_HOME") && matches("READY_ELF_HOST_DIRS", getenv("READY_ELF_CACHE_HOME")));
            } else {
                CHECK(!getenv("READY_ELF_CACHE_HOME") && !getenv("READY_ELF_HOST_DIRS"));
            }
        }
        uint32_t hello[] = {0x31474e52, 1, 0, nvidia ? 0x10de : 0x1002, nvidia ? 0x1e07 : 0x687f, 1};
        if (matches("READY_NATIVE_GPU_DISPLAY", "1")) {
            CHECK(!strcmp(argv[2], "resident") && !getenv("READY_NATIVE_GPU_PYROWAVE") &&
                  !getenv("READY_NATIVE_GPU_RATE") && !getenv("READY_PRESENT_MODE"));
            hello[5] = 3;
        } else if (matches("READY_NATIVE_GPU_PYROWAVE", "1")) {
            CHECK(matches("READY_NATIVE_GPU_RATE", "1500") && matches("READY_NATIVE_GPU_CHROMA", "420") &&
                  matches("READY_NATIVE_GPU_HZ", "144") && !getenv("READY_NATIVE_GPU_DISPLAY"));
            hello[5] = 5;
        } else {
            CHECK(!getenv("READY_NATIVE_GPU_RATE") && !getenv("READY_NATIVE_GPU_HZ"));
        }
        CHECK(write(1, hello, 7) == 7);
        usleep(1500);
        CHECK(write(1, (char *)hello + 7, 17) == 17);
        char ch[4];
        ssize_t got = recv(0, ch, 4, MSG_WAITALL);
        if (!got) return 0; // Admission failed, not a byte of the logs reached the peer.
        const char *expected = hello[5] == 5 ? "pyro" : hello[5] == 3 ? "disp" : "ping";
        CHECK(got == 4 && !memcmp(ch, expected, 4));
        CHECK(write(1, "pong", 4) == 4);
        CHECK(read(0, ch, 1) == 0);
        return 0;
    }

    if (argc == 2 && !strcmp(argv[1], "plain")) {
        CHECK(!getenv("READY_NATIVE_GPU_FD"));
        return 0;
    }
    CHECK(argc == 3 && !strcmp(argv[1], "two words"));
    CHECK(!strcmp(argv[2], "--pyrowave") || !strcmp(argv[2], "--mock-display") || !strcmp(argv[2], "--external"));
    CHECK(matches("READY_NATIVE_GPU_FD", "3") && matches("FIXTURE_LOADED", "1"));
    CHECK(!getenv("READY_GPU_SERVICE") && !getenv("READY_LINUX_GPU_PCI_ID"));
    CHECK(!getenv("READY_TELEMETRY_FILE") && !getenv("READY_NATIVE_GPU_CACHE") &&
          !getenv("READY_ELF_CACHE_HOME") && !getenv("READY_ELF_HOST_DIRS"));
    CHECK(fcntl(3, F_GETFD) == 0);
    puts("guest stdout");
    fflush(stdout);
    fprintf(stderr, "guest stderr\n");
    const char *request = !strcmp(argv[2], "--pyrowave") ? "pyro" : !strcmp(argv[2], "--mock-display") ? "disp" : "ping";
    CHECK(write(3, request, 4) == 4);
    char ch[4];
    CHECK(recv(3, ch, 4, MSG_WAITALL) == 4 && !memcmp(ch, "pong", 4));
    return 0;
}
#endif
