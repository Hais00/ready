// SPDX-License-Identifier: GPL-3.0-only
// CPU fixture for the Darwin-backed descriptors in a Linux guest and child.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int check_files(const char *role)
{
    struct rlimit limits;
    if (getrlimit(RLIMIT_NOFILE, &limits) || limits.rlim_cur < 768) return 1;
    int files[768], count = 0, error = 0;
    for (; count < 768; ++count) {
        files[count] = open("/game/open-files", O_RDONLY | O_CLOEXEC);
        if (files[count] == -1) {
            error = errno;
            break;
        }
    }
    for (int i = 0; i < count; ++i) close(files[i]);
    fprintf(stderr, "READY_LINUX_IO role=%s opened=%d error=%d\n", role, count, error);
    return count == 768 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc == 2) return check_files(argv[1]);
    pid_t pid = fork();
    if (pid < 0) return 2;
    if (!pid) {
        execl("/game/open-files", "/game/open-files", "child", (char *)NULL);
        _exit(3);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) return 4;
    return check_files("owner");
}
