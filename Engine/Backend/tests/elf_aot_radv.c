/* SPDX-License-Identifier: GPL-3.0-only
 * The work of elf_aot_work.inc through the real RADV on the made-up card of radv_offline.c. For each command buffer every
 * word it gave to the card is digested. */
#define main offline_main
#define rk_elf_ioctl offline_ioctl
#include "radv_offline.c"
#undef rk_elf_ioctl
#undef main
#include <CommonCrypto/CommonDigest.h>

bool aot_radv_card(const char *name);
int aot_radv_pipelines(void *entry, const char *card_name, const char *jobs, const char *directory, unsigned threads, const char *out, unsigned seconds, unsigned signals);

/* --- what the card gets --------------------------------------------------------------------------------------------- */
int rk_elf_ioctl(int fd, unsigned long number, void *arg);
/* All words, and the packets alone: addresses depend on what other threads allocate, packets do not. */
static _Thread_local struct { CC_SHA256_CTX words, packets; bool on; } sent;
static void stream(uint64_t va, uint32_t count, unsigned depth)
{
    const uint32_t *p = words(va, count * 4ull), *end = p + count;
    if (!p || depth > 64) return; /* radv_offline.c says what is wrong with it */
    CC_SHA256_Update(&sent.words, p, count * 4);
    while (p < end) {
        const uint32_t header = *p, body = header >> 30 == 3 && header != 0xffff1000 ? (header >> 16 & 0x3fff) + 1 : 0;
        CC_SHA256_Update(&sent.packets, p, 4);
        if ((header >> 8 & 0xff) == 0x3f && body == 3) stream((uint64_t)p[2] << 32 | p[1], p[3] & 0xfffff, depth + 1);
        p += 1 + body;
    }
}
int rk_elf_ioctl(int fd, unsigned long number, void *arg)
{
    const union drm_amdgpu_cs *cs = arg;
    if (sent.on && (number & 0xff) == DRM_COMMAND_BASE + DRM_AMDGPU_CS) {
        pthread_mutex_lock(&lock);
        const uint64_t *chunks = (const uint64_t *)(uintptr_t)cs->in.chunks;
        for (uint32_t i = 0; i < cs->in.num_chunks; ++i) {
            const struct drm_amdgpu_cs_chunk *c = (const void *)(uintptr_t)chunks[i];
            const struct drm_amdgpu_cs_chunk_ib *ib = (const void *)(uintptr_t)c->chunk_data;
            if (c->chunk_id == AMDGPU_CHUNK_ID_IB) stream(ib->va_start, ib->ib_bytes / 4, 0);
        }
        pthread_mutex_unlock(&lock);
    }
    return offline_ioctl(fd, number, arg);
}
static void sent_open(void) { CC_SHA256_Init(&sent.words); CC_SHA256_Init(&sent.packets); sent.on = true; }
static void sent_close(unsigned char *whole, unsigned char *packets) { sent.on = false; CC_SHA256_Final(whole, &sent.words); CC_SHA256_Final(packets, &sent.packets); }

#include "elf_aot_work.inc"

bool aot_radv_card(const char *name)
{
    trace = getenv("RADV_OFFLINE_TRACE") != NULL;
    for (size_t i = 0; i < num_amdgpu_devices; ++i) if (!strcasecmp(amdgpu_devices[i].name, name)) card = &amdgpu_devices[i];
    if (!card) return false;
    snprintf(pci_ids[0], sizeof(pci_ids[0]), "0x%04x\n", card->dev.device_id);
    snprintf(pci_ids[1], sizeof(pci_ids[1]), "0x%02x\n", card->dev.pci_rev);
    return true;
}
int aot_radv_pipelines(void *entry, const char *card_name, const char *jobs, const char *directory, unsigned threads, const char *out, unsigned seconds, unsigned signals)
{
    get = (PFN_vkGetInstanceProcAddr)entry;
    storm = signals;
    return do_work(card_name, jobs, directory, threads, out, seconds);
}
