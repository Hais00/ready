// SPDX-License-Identifier: GPL-3.0-only
// The place of ReadyGPUOwner in the process tree: starts the client with its own
// environment, without any descriptor but the standard ones, and waits for it.
// Same command line: --program LOADER BACKEND CLIENT ARGUMENTS
#include <spawn.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
int main(int argc, char **argv)
{
    if (argc < 6 || strcmp(argv[1], "--program")) return 64;
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addinherit_np(&actions, STDOUT_FILENO);
    posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
    pid_t child;
    int status = 0;
    if (posix_spawn(&child, argv[4], &actions, &attributes, argv + 4, environ)) return 71;
    while (waitpid(child, &status, 0) < 0) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : 70;
}
