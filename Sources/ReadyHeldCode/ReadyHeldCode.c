// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyHeldCode.h"
#include <fcntl.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

/* What a command goes through, and what these open by themselves while they run. The libraries they link
 * follow from them. ReadyEngine is not here: it runs already, so macOS would refuse it.
 * The last one runs every Linux program of a game: its Linux kernel and the translator of its code. A kind of
 * instruction that comes up in the middle of a match needs a part of the translator that has not run for long. */
static const char *const roots[] = {
    "Frameworks/libReadyLauncherUI.dylib", "Frameworks/libReadyResidentDisplay.dylib", "MacOS/ReadyLibraryClient",
    "Helpers/ReadyGPUOwner", "Frameworks/ReadyGPUOwner.dylib", "Frameworks/ReadyGPUClient.dylib",
    "Frameworks/libvulkan.1.dylib", "PlugIns/platforms/libqcocoa.dylib", "PlugIns/platforms/libqoffscreen.dylib",
    "PlugIns/quick/libeffectsplugin.dylib", "PlugIns/quick/libqmlshapesplugin.dylib",
    "PlugIns/quick/libworkerscriptplugin.dylib", "PlugIns/imageformats/libqjpeg.dylib",
    "Frameworks/libReadyLinuxResident.dylib",
};
/* 30 MB of tables for every script in the world, of which the interface reads some 100 KB. */
static const char tables[] = "libicudata.";

enum {
    MAX_FILES = 256,
    MAX_JOBS = 2048,
    WORKERS = 8,             /* Many requests at once are what a busy disk still answers. */
    PIECE = 4 << 20,
    LIMIT = 128 << 20,       /* A new library cannot take the game's memory by surprise. */
};

struct job {
    unsigned file;
    char *start;             /* NULL: look at the file. Else hold these bytes. */
    size_t count;
};

struct work {
    pthread_mutex_t lock;
    pthread_cond_t change;
    char contents[PATH_MAX];
    bool hold;
    unsigned files, first, last, busy;
    size_t bytes, wanted;
    char *paths[MAX_FILES];
    bool program[MAX_FILES], refused[MAX_FILES];
    struct job jobs[MAX_JOBS];
};

static void add_job(struct work *work, struct job job)
{
    if (work->last == MAX_JOBS) { work->refused[job.file] = true; return; }
    work->jobs[work->last++] = job;
    pthread_cond_signal(&work->change);
}

/* A library of the app, once. The system's are outside of it. */
static void add_file(struct work *work, const char *path)
{
    char real[PATH_MAX];
    const size_t inside = strlen(work->contents);
    if (!realpath(path, real) || strncmp(real, work->contents, inside) || real[inside] != '/') return;
    /* The embedded browser and its private framework dependencies used
     * to live outside the bundle. Keep them demand-paged. They are much
     * larger than the fixed UI budget, and not needed to dispatch input. */
    if (!strcmp(real + inside, "/Frameworks/WebKit.framework/Versions/A/WebKit") ||
        !strcmp(real + inside, "/Frameworks/JavaScriptCore.framework/Versions/A/JavaScriptCore"))
        return;
    pthread_mutex_lock(&work->lock);
    unsigned i = 0;
    while (i < work->files && strcmp(work->paths[i], real)) ++i;
    if (i == work->files && i < MAX_FILES && (work->paths[i] = strdup(real))) {
        ++work->files;
        add_job(work, (struct job){.file = i});
    }
    pthread_mutex_unlock(&work->lock);
}

static void add_library(struct work *work, const char *from, const char *name)
{
    static const struct { const char *start, *folder; } places[] = {
        {"@loader_path/", NULL}, {"@executable_path/", "MacOS"}, {"@rpath/", "Frameworks"},
    };
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); ++i) {
        const size_t start = strlen(places[i].start);
        if (strncmp(name, places[i].start, start)) continue;
        char path[2 * PATH_MAX];
        if (places[i].folder) snprintf(path, sizeof(path), "%s/%s/%s", work->contents, places[i].folder, name + start);
        else snprintf(path, sizeof(path), "%.*s/%s", (int)(strrchr(from, '/') - from), from, name + start);
        add_file(work, path);
        return;
    }
}

/* All of a segment but the symbols and the signature, which only the start needs. */
static void add_code(struct work *work, unsigned file, char *start, size_t length, size_t offset, size_t count)
{
    const size_t page = (size_t)getpagesize(), begin = offset / page * page;
    size_t end = (offset + count + page - 1) / page * page;
    const size_t whole = (length + page - 1) / page * page;
    if (end > whole) end = whole;
    pthread_mutex_lock(&work->lock);
    work->wanted += end - begin;
    if (work->wanted > LIMIT) work->refused[file] = true;
    else for (size_t at = begin; at < end; at += PIECE)
        add_job(work, (struct job){file, start + at, end - at < PIECE ? end - at : PIECE});
    pthread_mutex_unlock(&work->lock);
}

/* Follows what one ARM program or library links, and asks for its code to be held. */
static bool read_program(struct work *work, unsigned file, char *start, size_t length)
{
    const struct mach_header_64 *header = (const void *)start;
    if (length < sizeof(*header) || header->magic != MH_MAGIC_64 || header->cputype != CPU_TYPE_ARM64 ||
        header->sizeofcmds > length - sizeof(*header)) return false;
    /* All of it is checked before any of it is used. */
    for (int pass = 0; pass < 2; ++pass) {
        size_t at = sizeof(*header);
        const size_t last = at + header->sizeofcmds;
        for (uint32_t i = 0; i < header->ncmds; ++i) {
            const struct load_command *command = (const void *)(start + at);
            if (last - at < sizeof(*command) || command->cmdsize < sizeof(*command) || command->cmdsize % 8 ||
                command->cmdsize > last - at) return false;
            if (command->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *segment = (const void *)command;
                if (command->cmdsize < sizeof(*segment) || segment->fileoff > length ||
                    segment->filesize > length - segment->fileoff) return false;
                if (pass && work->hold && segment->filesize && strncmp(segment->segname, SEG_LINKEDIT, sizeof(segment->segname)))
                    add_code(work, file, start, length, segment->fileoff, segment->filesize);
            } else if (command->cmd == LC_LOAD_DYLIB || command->cmd == LC_REEXPORT_DYLIB || command->cmd == LC_LOAD_WEAK_DYLIB) {
                const struct dylib_command *library = (const void *)command;
                if (command->cmdsize < sizeof(*library) || library->dylib.name.offset >= command->cmdsize) return false;
                const char *name = start + at + library->dylib.name.offset;
                if (!memchr(name, 0, command->cmdsize - library->dylib.name.offset)) return false;
                if (pass) add_library(work, work->paths[file], name);
            }
            at += command->cmdsize;
        }
    }
    return true;
}

static void look(struct work *work, unsigned file)
{
    const char *path = work->paths[file];
    if (!strncmp(strrchr(path, '/') + 1, tables, sizeof(tables) - 1)) return;
    struct stat status;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    if (!fstat(fd, &status) && S_ISREG(status.st_mode) && status.st_size > 0) {
        char *start = mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_SHARED, fd, 0);
        if (start != MAP_FAILED) {
            const bool program = read_program(work, file, start, (size_t)status.st_size);
            /* A mapping that holds pages stays: without it macOS would have them back. */
            if (!program || !work->hold) munmap(start, (size_t)status.st_size);
            pthread_mutex_lock(&work->lock);
            work->program[file] = program;
            pthread_mutex_unlock(&work->lock);
        }
    }
    close(fd);
}

static void *worker(void *context)
{
    struct work *work = context;
    pthread_mutex_lock(&work->lock);
    for (;;) {
        while (work->first == work->last && work->busy) pthread_cond_wait(&work->change, &work->lock);
        if (work->first == work->last) break;
        const struct job job = work->jobs[work->first++];
        ++work->busy;
        pthread_mutex_unlock(&work->lock);
        bool held = false;
        if (!job.start) look(work, job.file);
        else {
            /* One request for the whole piece first. The lock alone would read it in small steps. */
            madvise(job.start, job.count, MADV_WILLNEED);
            held = !mlock(job.start, job.count);
        }
        pthread_mutex_lock(&work->lock);
        if (held) work->bytes += job.count;
        else if (job.start) work->refused[job.file] = true;
        if (!--work->busy) pthread_cond_broadcast(&work->change);
    }
    pthread_mutex_unlock(&work->lock);
    return NULL;
}

static struct work *run(const char *contents, bool hold)
{
    struct work *work = calloc(1, sizeof(*work));
    if (!work) return NULL;
    pthread_mutex_init(&work->lock, NULL);
    pthread_cond_init(&work->change, NULL);
    work->hold = hold;
    if (realpath(contents, work->contents)) {
        for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); ++i) {
            char path[2 * PATH_MAX];
            snprintf(path, sizeof(path), "%s/%s", work->contents, roots[i]);
            add_file(work, path);
        }
        pthread_t threads[WORKERS - 1];
        bool started[WORKERS - 1];
        for (size_t i = 0; i < WORKERS - 1; ++i) started[i] = !pthread_create(&threads[i], NULL, worker, work);
        worker(work);
        for (size_t i = 0; i < WORKERS - 1; ++i) if (started[i]) pthread_join(threads[i], NULL);
    }
    return work;
}

static void done(struct work *work)
{
    for (unsigned i = 0; i < work->files; ++i) free(work->paths[i]);
    pthread_cond_destroy(&work->change);
    pthread_mutex_destroy(&work->lock);
    free(work);
}

unsigned ready_code_files(const char *contents, void (*found)(void *context, const char *path), void *context)
{
    struct work *work = run(contents, false);
    if (!work) return 0;
    unsigned count = 0;
    for (unsigned i = 0; i < work->files; ++i) {
        if (!work->program[i]) continue;
        ++count;
        if (found) found(context, work->paths[i]);
    }
    done(work);
    return count;
}

ReadyHeldCode ready_hold_code(const char *contents)
{
    ReadyHeldCode result = {0};
    struct work *work = run(contents, true);
    if (!work) return result;
    result.bytes = work->bytes;
    result.wanted = work->wanted;
    for (unsigned i = 0; i < work->files; ++i) {
        result.files += work->program[i];
        result.refused += work->program[i] && work->refused[i];
    }
    done(work);
    return result;
}
