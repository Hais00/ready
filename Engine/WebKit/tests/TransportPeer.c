// SPDX-License-Identifier: GPL-3.0-only
// Exercise full frame writes without an ICD, PCI access or a codec.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc != 2 || strncmp(argv[1], "/rdv", 4)) return 1;
    int fd = shm_open(argv[1], O_RDWR, 0);
    if (fd < 0) return 2;
    uint32_t req[6], count = 0, bytes = 0;
    uint8_t *mem = NULL;
    while (fread(req, 1, sizeof(req), stdin) == sizeof(req)) {
        if ((req[0] != 5 && req[0] != 2) || req[1] != 3840 || req[2] != 2160 || req[5] > (16u << 20))
            return 3;
        const unsigned pixels = req[1] * req[2];
        const unsigned n = pixels * 3 / (req[0] == 5 ? 1 : 2);
        if (!mem) {
            struct stat st;
            if (fstat(fd, &st) || st.st_size < 2 * n) return 4;
            bytes = n;
            mem = mmap(NULL, n * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            close(fd);
            if (mem == MAP_FAILED) return 5;
        }
        if (n != bytes) return 6;
        char temp[4096];
        for (unsigned remain = req[5]; remain;) {
            size_t chunk = remain > sizeof(temp) ? sizeof(temp) : remain;
            if (fread(temp, 1, chunk, stdin) != chunk) return 7;
            remain -= chunk;
        }
        uint8_t *out = mem + bytes * (count++ & 1);
        if (req[0] == 2) {
            memset(out, 80 + count % 100, pixels);
            memset(out + pixels, 128, pixels / 2);
        } else {
            uint16_t y = (320 + count % 400) << 6, uv = 512 << 6;
            memset_pattern4(out, (uint16_t[]){y, y}, pixels * 2);
            memset_pattern4(out + pixels * 2, (uint16_t[]){uv, uv}, pixels);
        }
        if (write(1, &bytes, sizeof(bytes)) != sizeof(bytes)) return 8;
    }
    return 0;
}
