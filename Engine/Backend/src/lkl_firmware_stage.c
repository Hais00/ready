/* SPDX-License-Identifier: MIT
 * Copy NVIDIA's firmware into LKL's ramfs so Linux request_firmware() finds
 * it during probe. The driver asks for nvidia/<driver version>/<blob>; the
 * host directory is that version's directory (its name is the version), and
 * every blob in it is staged, so any GPU family the release supports works.
 */
#include <dirent.h>   /* before the LKL headers, which redefine Darwin's attribute macros */
#include "lkl_firmware_stage.h"
#include <lkl_host.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static int copy_blob(const char *directory, const char *version, const char *name)
{
    char source[1024], destination[256];
    if (snprintf(source, sizeof(source), "%s/%s", directory, name) >= (int)sizeof(source) ||
        snprintf(destination, sizeof(destination), "/lib/firmware/nvidia/%s/%s", version, name)
            >= (int)sizeof(destination)) return -1;
    FILE *input = fopen(source, "rb");
    if (!input) { perror(source); return -1; }
    long fd = lkl_sys_open(destination, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0644);
    if (fd < 0) { fprintf(stderr, "FIRMWARE_OPEN path=%s linux=%ld\n", destination, fd); fclose(input); return -1; }
    unsigned char buffer[65536];
    uint64_t total = 0;
    size_t read_count;
    while ((read_count = fread(buffer, 1, sizeof(buffer), input)) != 0) {
        size_t offset = 0;
        while (offset < read_count) {
            long written = lkl_sys_write((unsigned int)fd,
                                         (const char *)buffer + offset, read_count - offset);
            if (written <= 0) {
                fprintf(stderr, "FIRMWARE_WRITE path=%s linux=%ld\n", destination, written);
                (void)lkl_sys_close((unsigned int)fd);
                fclose(input);
                return -1;
            }
            offset += (size_t)written;
            total += (uint64_t)written;
        }
    }
    int host_error = ferror(input);
    fclose(input);
    long closed = lkl_sys_close((unsigned int)fd);
    if (host_error || closed != 0) return -1;
    printf("FIRMWARE_STAGED path=%s bytes=%" PRIu64 "\n", destination, total);
    return 0;
}

int lkl_stage_nvidia_firmware(const char *host_directory)
{
    if (!host_directory) return -1;
    /* ".../firmware/nvidia/<version>[/]": the last path component. */
    char version[64];
    {
        size_t end = strlen(host_directory);
        while (end && host_directory[end - 1] == '/') --end;
        size_t start = end;
        while (start && host_directory[start - 1] != '/') --start;
        if (end == start || end - start >= sizeof(version)) return -1;
        memcpy(version, host_directory + start, end - start);
        version[end - start] = 0;
    }
    char target[128];
    if (snprintf(target, sizeof(target), "/lib/firmware/nvidia/%s", version) >= (int)sizeof(target)) return -1;
    const char *const paths[] = {"/lib", "/lib/firmware", "/lib/firmware/nvidia", target};
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        long result = lkl_sys_mkdir(paths[i], 0755);
        if (result != 0 && result != -LKL_EEXIST) {
            fprintf(stderr, "FIRMWARE_MKDIR path=%s linux=%ld\n", paths[i], result);
            return -1;
        }
    }
    DIR *directory = opendir(host_directory);
    if (!directory) { perror(host_directory); return -1; }
    int staged = 0, status = 0;
    for (struct dirent *entry; status == 0 && (entry = readdir(directory)) != NULL;) {
        const size_t length = strlen(entry->d_name);
        if (length < 5 || strcmp(entry->d_name + length - 4, ".bin") != 0) continue;
        status = copy_blob(host_directory, version, entry->d_name);
        if (status == 0) ++staged;
    }
    closedir(directory);
    printf("FIRMWARE_VERSION %s blobs=%d\n", version, staged);
    return status == 0 && staged > 0 ? 0 : -1;
}
