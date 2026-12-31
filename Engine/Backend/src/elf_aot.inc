/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* Linux libraries translated ahead of time (Engine/NativeGames/aot): for a process that may not make code
 * executable and in which macOS clears x18 at any interrupt.
 *
 * Each library is a signed dylib that holds the ELF image, every PT_LOAD at its own distance and with its own
 * protection. dyld maps it, so no page of code is written, copied or made executable here. The instructions that name
 * x18 use a thread slot instead, [TPIDRRO_EL0, #READY_GUEST_X18_KEY * 8], and Darwin code may clobber the register at
 * will. So calls go straight in both directions: imports are plain pointers, and a function of a library can be called
 * by any thread. The few pieces the loader used to generate are in elf_static.S. */
#include <limits.h>

#if !defined(NVML_EMBEDDED) || !defined(VULKAN_ELF_PROBE) || !defined(READY_ISOLATED_ICD_LAB) || defined(LEGACY_X18)
#error READY_ELF_AOT is for the client library in a process with the present macOS ABI
#endif

enum { READY_GUEST_X18_KEY = 508 };
struct ready_aot_image {
    uint32_t magic, version, x18_key, flags;
    uint8_t elf_sha256[32];
    int64_t image_base;  /* address of ELF address 0 minus the address of this struct */
    uint64_t image_span; /* end of the last PT_LOAD, rounded up */
    uint64_t ehdr_vaddr;
    int64_t sequences;   /* start of the out-of-line code minus the address of this struct */
    uint64_t sequences_size;
    uint32_t patched, tpidr;
};
_Static_assert(sizeof(struct ready_aot_image) == 96, "ready_aot_image");
#define READY_AOT_MAGIC UINT32_C(0x544f4152) /* 'RAOT' */

static inline uint8_t *elf_thread_slots(void)
{
    uint8_t *slots;
    __asm__("mrs %0, tpidrro_el0" : "=r"(slots));
    return slots;
}
static inline uint64_t *elf_x18_slot(void) { return (uint64_t *)(elf_thread_slots() + READY_GUEST_X18_KEY * 8); }

/* The translated code has the key's number in its instructions. macOS gives keys in order: take them until that one
 * comes, give the others back. Early, while the numbers this high are still free. */
static bool elf_x18_owned;
__attribute__((constructor)) static void elf_x18_take(void)
{
    pthread_key_t others[PTHREAD_KEYS_MAX], key = 0;
    unsigned count = 0;
    while (count < PTHREAD_KEYS_MAX && pthread_key_create(&key, NULL) == 0) {
        if (key == READY_GUEST_X18_KEY) {
            /* A value set through the key must be where the code looks for it. */
            const uint64_t mark = UINT64_C(0x5245414459583138);
            elf_x18_owned = pthread_setspecific(key, (const void *)(uintptr_t)mark) == 0 && *elf_x18_slot() == mark;
            (void)pthread_setspecific(key, NULL);
            break;
        }
        others[count++] = key;
    }
    while (count) (void)pthread_key_delete(others[--count]);
}

/* READY_ELF_AOT_MANIFEST: "ready-elf-aot 1", then "<sha256>\t<ELF path>\t<dylib path>" for each library. One that is
 * not named here is not installed, whatever is on the disk. */
struct elf_aot_line { char *digest, *elf, *dylib; };
static struct elf_aot_line elf_aot_lines[32];
static unsigned elf_aot_count;
static char *elf_aot_text(const char *path)
{
    FILE *file = path ? fopen(path, "rb") : NULL;
    struct stat info;
    char *text = NULL;
    if (file && !fstat(fileno(file), &info) && info.st_size > 0 && info.st_size < 1 << 20 &&
        (text = calloc(1, (size_t)info.st_size + 1)) && fread(text, 1, (size_t)info.st_size, file) != (size_t)info.st_size) {
        free(text);
        text = NULL;
    }
    if (file) fclose(file);
    return text;
}
/* The pages of a library come from its file when they are first used, the code of a shader compiler in the middle of a
 * game. Ask for every library of the manifest as soon as it is known: the reads go on while the loader works on the first
 * ones, and the memory stays the system's to take. */
static void elf_aot_read_ahead(const char *dylib)
{
    const int file = open(dylib, O_RDONLY | O_CLOEXEC);
    struct stat info;
    if (file >= 0 && !fstat(file, &info) && info.st_size < INT_MAX) {
        struct radvisory whole = {0, (int)info.st_size};
        (void)fcntl(file, F_RDADVISE, &whole);
    }
    if (file >= 0) close(file);
}

static bool elf_aot_read_manifest(void)
{
    static int state; /* 0 not read, 1 good, -1 bad; one thread opens the driver */
    if (state) return state > 0;
    state = -1;
    const char *path = getenv("READY_ELF_AOT_MANIFEST");
    char *rest = elf_aot_text(path); /* the lines point into it */
    const char *first = strsep(&rest, "\n");
    if (!first || strcmp(first, "ready-elf-aot 1")) {
        fprintf(stderr, "READY_ELF_AOT manifest=%s error=unreadable\n", path ? path : "<unset>");
        return false;
    }
    for (char *line; (line = strsep(&rest, "\n"));) {
        if (!*line) continue;
        struct elf_aot_line entry = {.digest = strsep(&line, "\t")};
        entry.elf = strsep(&line, "\t");
        entry.dylib = strsep(&line, "\t");
        if (!entry.dylib || line || strlen(entry.digest) != 64 || *entry.elf != '/' || *entry.dylib != '/' ||
            elf_aot_count == sizeof(elf_aot_lines) / sizeof(elf_aot_lines[0])) {
            fprintf(stderr, "READY_ELF_AOT manifest=%s error=line\n", path);
            elf_aot_count = 0;
            return false;
        }
        elf_aot_lines[elf_aot_count++] = entry;
    }
    for (unsigned i = 0; i < elf_aot_count; ++i) elf_aot_read_ahead(elf_aot_lines[i].dylib);
    state = 1;
    return true;
}
static const struct elf_aot_line *elf_aot_find(const char *path)
{
    if (!elf_aot_read_manifest()) return NULL;
    for (unsigned i = 0; i < elf_aot_count; ++i)
        if (!strcmp(elf_aot_lines[i].elf, path)) return &elf_aot_lines[i];
    /* The same file under another spelling (a link in the path). */
    char wanted[PATH_MAX], named[PATH_MAX];
    if (!realpath(path, wanted)) return NULL;
    for (unsigned i = 0; i < elf_aot_count; ++i)
        if (realpath(elf_aot_lines[i].elf, named) && !strcmp(named, wanted)) return &elf_aot_lines[i];
    return NULL;
}

static const struct ready_aot_image *elf_aot_open(const char *path)
{
    const char *error = NULL;
    const struct ready_aot_image *found = NULL;
    const struct elf_aot_line *line = NULL;
    char digest[65];
    if (!elf_x18_owned) error = "thread key 508 is taken";
    else if (!(line = elf_aot_find(path))) error = "not in the manifest";
    else {
        void *handle = dlopen(line->dylib, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!handle) error = dlerror();
        else if (!(found = dlsym(handle, "ready_aot_image"))) error = "no ready_aot_image";
        else if (found->magic != READY_AOT_MAGIC || found->version != 1 || found->flags) error = "another format";
        else if (found->x18_key != READY_GUEST_X18_KEY) error = "another thread key";
        else {
            for (unsigned i = 0; i < 32; ++i) snprintf(digest + i * 2, 3, "%02x", found->elf_sha256[i]);
            if (strcmp(digest, line->digest)) error = "made from another library";
        }
    }
    for (unsigned i = 0; !error && i < elf_range_count; ++i)
        if (elf_ranges[i].sequences == (uintptr_t)found + (uintptr_t)found->sequences) error = "loaded twice";
    if (!error) return found;
    fprintf(stderr, "READY_ELF_AOT library=%s error=%s\n", path, error);
    return NULL;
}

/* An address in the out-of-line code: it belongs to the library, which its image's range does not say. */
static bool elf_aot_sequence(uintptr_t address)
{
    for (unsigned i = 0; i < elf_range_count; ++i)
        if (address >= elf_ranges[i].sequences && address < elf_ranges[i].sequences_end) return true;
    return false;
}

/* How many dynamic symbols there are. The section headers, which say it, are not mapped; the hash table is. */
static size_t elf_aot_symbols(uintptr_t bias, const Elf64_Dyn *dynamic)
{
    const uint32_t *gnu = NULL, *old = NULL;
    for (; dynamic->d_tag != DT_NULL; ++dynamic) {
        if (dynamic->d_tag == DT_HASH) old = (const uint32_t *)(bias + dynamic->d_un.d_ptr);
        else if (dynamic->d_tag == 0x6ffffef5 /* DT_GNU_HASH */) gnu = (const uint32_t *)(bias + dynamic->d_un.d_ptr);
    }
    if (old) return old[1]; /* nchain */
    if (!gnu) return 0;
    /* buckets, first hashed symbol, bloom words of 8 bytes, shift; then the bloom, the buckets, the chains. */
    const uint32_t *buckets = gnu + 4 + (size_t)gnu[2] * 2, *chains = buckets + gnu[0];
    size_t last = 0;
    for (uint32_t i = 0; i < gnu[0]; ++i) if (buckets[i] > last) last = buckets[i];
    if (last < gnu[1]) return gnu[1];
    while (!(chains[last - gnu[1]] & 1)) ++last;
    return last + 1;
}

/* An import nobody answers gets an entry of a fixed table, which names it when it is called. */
enum { ELF_UNRESOLVED = 1024 }; /* as in elf_static.S */
extern const uint32_t elf_unresolved_pool[ELF_UNRESOLVED][2];
