/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The owner's own filter between a game and the library, against a kernel driver
 * made of a table: which requests pass, with which fields, and which do not. It says
 * nothing about what NVIDIA's driver does with them. */
#include "../SharedLKL/Control.c"
#undef fprintf

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
enum { FILES = 256, BYTES = 4 << 20, WIDTH = 640, HEIGHT = 480, XRGB = 0x34325258, LIBRARY_TASK = 50, GAME_TASK, OWNER_TASK = 1 };

/* Files and objects of the pretended kernel. Every object is one memory or none. */
static struct { bool open; unsigned memory; uint8_t note[64]; long end; } files_of[FILES];
static unsigned handles = 0x1000, memory_of[0x10000], memories, euid = 100001, elevated, descriptors;
static uint32_t last_flags, last_command;
static bool broken;

static int new_file(void)
{
    for (int i = 3; i < FILES; ++i) if (!files_of[i].open) { memset(&files_of[i], 0, sizeof(files_of[i])); files_of[i].open = true; ++descriptors; return i; }
    abort();
}
static NvHandle new_handle(unsigned memory) { memory_of[++handles] = memory; return handles; }

static long control(NVOS54_PARAMETERS *info)
{
    void *const p = (void *)(uintptr_t)info->params;
    last_command = info->cmd;
    if (info->cmd == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD) {
        NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TO_FD_PARAMS *out = p;
        CHECK(files_of[out->fd].open && !files_of[out->fd].memory);
        files_of[out->fd].memory = memory_of[out->object.data.rmObject.hObject];
    } else if (info->cmd == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECTS_TO_FD) {
        NV0000_CTRL_OS_UNIX_EXPORT_OBJECTS_TO_FD_PARAMS *out = p;
        CHECK(files_of[out->fd].open && !files_of[out->fd].memory && out->numObjects == 1 && out->maxObjects == 1 && !out->index);
        files_of[out->fd].memory = memory_of[out->objects[0]];
        memcpy(files_of[out->fd].note, out->metadata, 64);
    } else if (info->cmd == NV0000_CTRL_CMD_OS_UNIX_GET_EXPORT_OBJECT_INFO) {
        NV0000_CTRL_OS_UNIX_GET_EXPORT_OBJECT_INFO_PARAMS *what = p;
        CHECK(files_of[what->fd].memory);
        what->maxObjects = 1;
        memcpy(what->metadata, files_of[what->fd].note, 64);
    } else if (info->cmd == NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECTS_FROM_FD) {
        NV0000_CTRL_OS_UNIX_IMPORT_OBJECTS_FROM_FD_PARAMS *in = p;
        CHECK(files_of[in->fd].memory && !in->objects[0] && in->numObjects == 1);
        in->objects[0] = new_handle(files_of[in->fd].memory);
        in->objectTypes[0] = broken ? NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_TYPE_SYSMEM : NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_TYPE_VIDMEM;
    } else if (info->cmd == NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_FROM_FD) {
        NV0000_CTRL_OS_UNIX_IMPORT_OBJECT_FROM_FD_PARAMS *in = p;
        CHECK(files_of[in->fd].memory && !in->object.data.rmObject.hObject);
        in->object.data.rmObject.hObject = new_handle(files_of[in->fd].memory);
    } else abort();
    return 0;
}

static long driver(unsigned long request, void *p)
{
    if (request == RK_NV_OPEN64) ((NVOS64_PARAMETERS *)p)->hObjectNew = new_handle(0);
    else if (request == RK_NV_HEAP) {
        NVOS32_PARAMETERS *q = p;
        q->data.AllocSize.hMemory = new_handle(++memories);
        q->data.AllocSize.attr = NVOS32_ATTR_LOCATION_VIDMEM << 25;
    } else if (request == RK_NV_DUP) {
        NVOS55_PARAMETERS *q = p;
        q->hObject = new_handle(memory_of[q->hObjectSrc]);
    } else if (request == RK_NV_BIND_DMA) last_flags = ((NVOS46_PARAMETERS *)p)->flags;
    else if (request == RK_NV_CONTROL) return control(p);
    else if (request == RK_NV_CLOSE) memory_of[((NVOS00_PARAMETERS *)p)->hObjectOld] = 0;
    else CHECK(request == RK_NV_ATTACH || request == RK_NV_CONTEXT_DMA);
    return 0;
}

long lkl_syscall(long nr, long *a)
{
    switch (nr) {
    case __lkl__NR_openat: return new_file();
    case __lkl__NR_close: CHECK(files_of[a[0]].open); files_of[a[0]].open = false; --descriptors; return 0;
    case __lkl__NR_lseek:
        CHECK(files_of[a[0]].open && files_of[a[0]].end && !a[1]);
        CHECK(a[2] == LKL_SEEK_END || a[2] == LKL_SEEK_SET);
        return a[2] == LKL_SEEK_END ? files_of[a[0]].end : 0;
    case __lkl__NR_ioctl: return driver((unsigned long)(unsigned)a[1], (void *)a[2]);
    case __lkl__NR_setresuid: if ((unsigned)a[1] != (unsigned)-1) euid = (unsigned)a[1]; elevated += !euid; return 0;
    case __lkl__NR_geteuid: return euid;
    case __lkl__NR_pidfd_open: CHECK(!euid && (a[0] == OWNER_TASK || a[0] == GAME_TASK)); /* the game: its own page */ return new_file();
    case __lkl__NR_pidfd_getfd: {
        const int copy = new_file();
        CHECK(files_of[a[1]].open);
        files_of[copy].memory = files_of[a[1]].memory;
        files_of[copy].end = files_of[a[1]].end;
        memcpy(files_of[copy].note, files_of[a[1]].note, 64);
        return copy;
    }
    case __lkl__NR_fcntl: CHECK(a[1] == LKL_F_DUPFD_CLOEXEC); return lkl_syscall(__lkl__NR_pidfd_getfd, (long[]){0, a[0]});
    default: fprintf(stderr, "syscall %ld\n", nr); abort();
    }
}
const char *lkl_strerror(int error) { return ""; }

/* No system memory is lent here. */
void rk_export_capture(RKCapture *capture) { abort(); }
void rk_export_scope(uint32_t scope) { abort(); }
int rk_client_hooks(RKClientRevoke revoke, RKClientLate late) { abort(); }

static size_t modifiers(void *context, uint32_t format, uint64_t *out, size_t room) { if (out && room) *out = 0; return 1; }
static int close_framebuffer(void *context, uint32_t framebuffer) { return 0; }
static int submit(void *context, uint32_t framebuffer, int fence, int *flip) { *flip = 7; return 0; }
static int wait_fence(int fence, uint64_t ns) { usleep(200); return 1; }
static void close_fd(int fd) {}
static pthread_mutex_t kernel = PTHREAD_MUTEX_INITIALIZER; /* the broker's thread opens and closes files too */
static int import_image(void *context, const ReadyKmsOutput *output, const RKScanoutImage *image, const RKScanoutFiles *files,
                        uint32_t *framebuffer, RKScanoutFiles *kept)
{
    static uint32_t names;
    pthread_mutex_lock(&kernel);
    *framebuffer = ++names;
    if (kept) {
        *kept = (RKScanoutFiles){OWNER_TASK, {-1, -1}};
        for (unsigned i = 0; i < RK_SCANOUT_FORMS; ++i) if (files->file[i] >= 0)
            kept->file[i] = (int)lkl_syscall(__lkl__NR_pidfd_getfd, (long[]){0, files->file[i]});
    }
    pthread_mutex_unlock(&kernel);
    return 0;
}
static void forget(void *context, const RKScanoutFiles *kept)
{
    for (unsigned i = 0; i < RK_SCANOUT_FORMS; ++i) if (kept->file[i] >= 0) (void)lkl_sys_close((unsigned)kept->file[i]);
}

static int ask(Session *s, unsigned op, uint64_t resource, uint64_t offset, uint64_t length, const void *record, size_t size, uint64_t *token)
{
    Request r = {.version = RK_VERSION, .size = sizeof(r), .op = op, .direction = record ? TO_OWNER : FROM_OWNER,
                 .resource = resource, .offset = offset, .length = length};
    Reply out = {0};
    if (record) memcpy(s->worker->stage, record, size);
    const int rc = request(s, &r, &out);
    if (token) *token = out.token;
    return rc;
}

typedef struct { Session s; RKControl worker; uint64_t control; uint32_t root, device; } Client;
static unsigned char stages[3][RK_STAGE];
static void arrive(Client *c, unsigned slot, RKScanout *broker, unsigned rank, int task)
{
    static const NV0080_ALLOC_PARAMETERS plain;
    uint64_t token;
    c->worker = (RKControl){.stage = stages[slot], .scanout = broker, .scanout_rank = rank, .task = task, .user = 100001, .socket = -1};
    c->s = (Session){.worker = &c->worker, .identified = true, .gpu_zero = true, .have_instance = true, .gpu_id = 1, .root = -1};
    CHECK(!ask(&c->s, RK_FS_OPEN, CONTROL, LKL_O_RDWR, 0, NULL, 0, &c->control));
    CHECK(!ask(&c->s, RK_NV_NEW_SESSION, c->control, NV01_ROOT_CLIENT, sizeof(NVOS64_PARAMETERS), NULL, 0, &token));
    c->root = (uint32_t)token;
    RKCreate device = {.kind = NV01_DEVICE_0, .alias = 77, .bytes = sizeof(plain), .declared = sizeof(plain)};
    CHECK(!ask(&c->s, RK_NV_ALLOC_CHILD, c->control, (uint64_t)c->root << 32 | c->root, sizeof(NVOS64_PARAMETERS), &device, sizeof(device), &token));
    c->device = (uint32_t)token;
    ReadyScanoutMode mode;
    CHECK(!ask(&c->s, RK_SCANOUT_OPEN, 0, 0, 0, &(uint64_t){0}, 8, NULL));
    memcpy(&mode, c->worker.stage, sizeof(mode));
    CHECK(mode.compositor == (rank == RK_SCANOUT_LIBRARY) && mode.width == WIDTH);
}
static uint64_t place(const Client *c, uint32_t object) { return (uint64_t)c->root << 32 | object; }
static uint32_t video_memory(Client *c)
{
    uint64_t token;
    const RKReserve form = {.size = BYTES, .owner = 1};
    CHECK(!ask(&c->s, RK_NV_HEAP_ALLOC, c->control, place(c, c->device), 0, &form, sizeof(form), &token));
    return (uint32_t)token;
}
static uint64_t empty_file(Client *c)
{
    uint64_t token;
    CHECK(!ask(&c->s, RK_FS_OPEN, CONTROL, LKL_O_RDWR, 0, NULL, 0, &token));
    return token;
}

/* RADV asks the kernel for the actual allocation size of a borrowed
 * dma-buf before importing it. It may exceed the page's declared bytes. */
static void amd_page_size(RKScanout *broker)
{
    RKControl writer = {.stage = stages[0], .scanout = broker, .scanout_rank = RK_SCANOUT_GAME, .task = GAME_TASK};
    RKControl reader = {.stage = stages[1], .scanout = broker, .scanout_rank = RK_SCANOUT_LIBRARY, .task = LIBRARY_TASK, .user = euid};
    AmdState producer = {0}, consumer = {0};
    File offer = {.node = RK_AMD_DMABUF, .id = 7, .fd = new_file()};
    Session game = {.worker = &writer, .amd = &producer, .files = &offer};
    Session library = {.worker = &reader, .amd = &consumer};
    files_of[offer.fd].end = 33554432;
    RKScanoutImage image = {.width = 3840, .height = 2160, .pitch = 3840 * 4, .bytes = 3840 * 2160 * 4,
                            .file = offer.id, .usage = 0x17, .fourcc = RK_PAGE_FORMAT};
    uint64_t page, buffer, lent, size;
    CHECK(!ask(&game, RK_PAGE_OPEN, 0, 0, 0, NULL, 0, &page));
    CHECK(!ask(&game, RK_PAGE_ADD, page, 0, 0, &image, sizeof(image), &buffer));
    CHECK(!ask(&game, RK_PAGE_SHOW, page, buffer, 0, NULL, 0, NULL));
    CHECK(!ask(&library, RK_PAGE_TAKE, page, 0, 0, NULL, 0, NULL));
    CHECK(!ask(&library, RK_PAGE_LEND, page, buffer, RK_SCANOUT_OFFER, NULL, 0, &lent));
    CHECK(!ask(&library, RK_FS_SEEK, lent, LKL_SEEK_END, 0, NULL, 0, &size) && size == 33554432);
    CHECK(!ask(&library, RK_FS_SEEK, lent, LKL_SEEK_SET, 0, NULL, 0, NULL));

    /* Return the full off_t in the reply and keep kernel errors distinct. */
    File *borrowed = *find(&library, lent);
    CHECK(borrowed && borrowed->node == RK_LENT_FILE);
    files_of[borrowed->fd].end = (1L << 32) + BYTES;
    CHECK(!ask(&library, RK_FS_SEEK, lent, LKL_SEEK_END, 0, NULL, 0, &size) && size == (1ull << 32) + BYTES);
    files_of[borrowed->fd].end = -LKL_EIO;
    CHECK(ask(&library, RK_FS_SEEK, lent, LKL_SEEK_END, 0, NULL, 0, &size) == -LKL_EIO && !size);
    CHECK(ask(&library, RK_FS_SEEK, lent, LKL_SEEK_END, 1, NULL, 0, NULL) == -LKL_EINVAL);
    CHECK(ask(&library, RK_FS_SEEK, lent, LKL_SEEK_CUR, 0, NULL, 0, NULL) == -LKL_EINVAL);
    CHECK(ask(&game, RK_FS_SEEK, offer.id, LKL_SEEK_END, 0, NULL, 0, NULL) == -LKL_EINVAL);
    CHECK(!ask(&library, RK_FS_CLOSE, lent, 0, 0, NULL, 0, NULL));
    CHECK(ask(&library, RK_FS_SEEK, lent, LKL_SEEK_END, 0, NULL, 0, NULL) == -LKL_EBADF);
    CHECK(!ask(&library, RK_PAGE_LEAVE, page, 0, 0, NULL, 0, NULL));
    CHECK(!ask(&game, RK_PAGE_CLOSE, page, 0, 0, NULL, 0, NULL));
    CHECK(!lkl_sys_close(offer.fd) && !descriptors && reader.opened == reader.closed);
}

/* A picture that a program shows to the library alone. */
static void pages_of(Client *program, Client *library, RKScanoutImage image, uint64_t offer)
{
    uint64_t page, buffer, busy, lent, token;
    ReadyPagePicture picture;
    const unsigned before = descriptors;
    CHECK(!ask(&program->s, RK_PAGE_OPEN, 0, 0, 0, NULL, 0, &page) && page);
    CHECK(ask(&program->s, RK_PAGE_OPEN, 1, 0, 0, NULL, 0, NULL) == -LKL_EINVAL);
    image.file = offer;
    CHECK(ask(&program->s, RK_PAGE_ADD, page, 0, 0, &image, sizeof(image), NULL) == -LKL_EINVAL); /* a page has alpha */
    image.fourcc = RK_PAGE_FORMAT;
    CHECK(ask(&program->s, RK_PAGE_ADD, page, 1, 0, &image, sizeof(image), NULL) == -LKL_EINVAL);
    CHECK(ask(&program->s, RK_PAGE_ADD, page ^ 1, 0, 0, &image, sizeof(image), NULL) == -LKL_ESTALE);
    image.bytes = BYTES + 1; /* the same checks as for the monitor */
    CHECK(ask(&program->s, RK_PAGE_ADD, page, 0, 0, &image, sizeof(image), NULL) == -LKL_EINVAL);
    image.bytes = BYTES;
    ++image.root;
    CHECK(ask(&program->s, RK_PAGE_ADD, page, 0, 0, &image, sizeof(image), NULL) == -LKL_EACCES);
    --image.root;
    CHECK(descriptors == before);
    CHECK(!ask(&program->s, RK_PAGE_ADD, page, 0, 0, &image, sizeof(image), &buffer) && buffer == 1 && descriptors == before + 2);
    CHECK(ask(&library->s, RK_PAGE_SHOW, page, 1, 0, NULL, 0, NULL) == -LKL_ESTALE); /* not its own */
    CHECK(!ask(&program->s, RK_PAGE_SHOW, page, 1, 0, NULL, 0, &busy) && busy == 1);

    CHECK(ask(&program->s, RK_PAGE_TAKE, page, 0, 0, NULL, 0, NULL) == -LKL_EACCES && ask(&program->s, RK_PAGE_LEND, page, 1, 0, NULL, 0, NULL) == -LKL_EACCES);
    CHECK(ask(&library->s, RK_PAGE_LEND, page, 1, 0, NULL, 0, NULL) == -LKL_EACCES);
    CHECK(!ask(&library->s, RK_PAGE_TAKE, page, 0, 0, NULL, 0, NULL));
    memcpy(&picture, library->worker.stage, sizeof(picture));
    CHECK(picture.buffer == 1 && picture.width == WIDTH && picture.height == HEIGHT && picture.serial == 1);
    CHECK(ask(&library->s, RK_PAGE_LEND, page, 1, RK_SCANOUT_FORMS, NULL, 0, NULL) == -LKL_EINVAL);
    CHECK(ask(&library->s, RK_PAGE_LEND, page, 1ull << 32 | 1, 0, NULL, 0, NULL) == -LKL_EINVAL);
    for (unsigned form = 0; form < RK_SCANOUT_FORMS; ++form) {
        CHECK(!ask(&library->s, RK_PAGE_LEND, page, 1, form, NULL, 0, &lent) && euid == 100001 && descriptors == before + 3);
        RKScanoutImage seen;
        memcpy(&seen, library->worker.stage, sizeof(seen));
        CHECK(!seen.root && !seen.memory && !seen.file && seen.bytes == BYTES);
        CHECK(ask(&library->s, RK_FS_SEEK, lent, LKL_SEEK_END, 0, NULL, 0, NULL) == -LKL_EINVAL);
        /* The same kind of file as a game's picture: only an import that the card may read. */
        const RKImport in = {.file = lent};
        uint64_t borrowed;
        CHECK(!ask(&library->s, RK_LENT_IMPORT, library->control, place(library, library->device), 0, &in, sizeof(in), &borrowed) && !(borrowed >> 32));
        CHECK(!ask(&library->s, RK_NV_FREE_CHILD, library->control, place(library, (uint32_t)borrowed), 0, NULL, 0, &token));
        CHECK(!ask(&library->s, RK_FS_CLOSE, lent, 0, 0, NULL, 0, NULL));
    }
    CHECK(!ask(&library->s, RK_PAGE_LEAVE, page, 0, 0, NULL, 0, NULL) && ask(&library->s, RK_PAGE_LEND, page, 1, 0, NULL, 0, NULL) == -LKL_EACCES);
    CHECK(!ask(&program->s, RK_PAGE_CLOSE, page, 0, 0, NULL, 0, NULL) && descriptors == before);
    CHECK(ask(&library->s, RK_PAGE_TAKE, page, 0, 0, NULL, 0, NULL) == -LKL_ESTALE);
    /* One that it leaves open: finish() closes the files. */
    CHECK(!ask(&program->s, RK_PAGE_OPEN, 0, 0, 0, NULL, 0, &page) && !ask(&program->s, RK_PAGE_ADD, page, 0, 0, &image, sizeof(image), NULL));
    RKControl *const worker = program->s.worker;
    RKScanout *const monitor = worker->scanout;
    worker->scanout = NULL; /* an owner without a monitor */
    CHECK(ask(&program->s, RK_PAGE_OPEN, 0, 0, 0, NULL, 0, NULL) == -LKL_EACCES);
    worker->scanout = monitor;
}

int main(void)
{
    static const ReadyKmsOutput output = {.version = READY_KMS_OUTPUT_VERSION, .size = sizeof(output), .width = WIDTH, .height = HEIGHT,
        .modifiers = modifiers, .close_framebuffer = close_framebuffer, .submit = submit, .wait_fence = wait_fence, .close_fd = close_fd};
    RKScanout *broker = rk_scanout_create(import_image, forget, NULL);
    rk_scanout_output(broker, &output, 60000);
    amd_page_size(broker);
    static Client library, game;
    arrive(&library, 0, broker, RK_SCANOUT_LIBRARY, LIBRARY_TASK);
    arrive(&game, 1, broker, RK_SCANOUT_GAME, GAME_TASK);

    /* The game's driver exports two pictures, in both forms, and its memory only. */
    uint32_t memory[3];
    uint64_t file[3], token;
    for (unsigned i = 0; i < 3; ++i) { memory[i] = video_memory(&game); file[i] = empty_file(&game); }
    RKExport out = {.file = file[0], .device = game.device, .parent = game.device, .object = memory[0], .list = 1};
    memset(out.note, 0x5a, sizeof(out.note));
    CHECK(!ask(&game.s, RK_NV_EXPORT_PAGE, game.control, place(&game, game.device), 0, &out, sizeof(out), &token) && !token);
    CHECK(last_command == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECTS_TO_FD);
    CHECK(ask(&game.s, RK_NV_EXPORT_PAGE, game.control, place(&game, game.device), 0, &out, sizeof(out), &token) == -LKL_EACCES); /* once */
    out = (RKExport){.file = file[1], .device = game.device, .parent = game.device, .object = memory[1]};
    CHECK(!ask(&game.s, RK_NV_EXPORT_PAGE, game.control, place(&game, game.device), 0, &out, sizeof(out), &token));
    CHECK(last_command == NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD);

    /* A second name of the memory is the same memory, another file is not. */
    uint64_t copy;
    const RKDup twice = {.src = game.root, .object = memory[0]};
    CHECK(!ask(&game.s, RK_NV_DUP_OBJECT, game.control, place(&game, game.device), 0, &twice, sizeof(twice), &copy));
    RKScanoutImage image = {.root = game.root, .memory = (uint32_t)copy, .width = WIDTH, .height = HEIGHT, .fourcc = XRGB, .pitch = WIDTH * 4,
        .bytes = BYTES, .usage = 4, .type = 1, .flags = RK_SCANOUT_MUTABLE, .file = file[0]};
    /* Only the first name has the size that the owner recorded. */
    CHECK(ask(&game.s, RK_SCANOUT_ADD, 2, 0, 0, &image, sizeof(image), &token) == -LKL_EINVAL);
    image.memory = memory[0];
    CHECK(ask(&game.s, RK_SCANOUT_ADD, 1, 0, 0, &image, sizeof(image), &token) == -LKL_ESTALE);
    image.file = file[1];
    CHECK(ask(&game.s, RK_SCANOUT_ADD, 2, 0, 0, &image, sizeof(image), &token) == -LKL_EACCES);
    image.file = file[2]; /* nothing in it */
    CHECK(ask(&game.s, RK_SCANOUT_ADD, 2, 0, 0, &image, sizeof(image), &token) == -LKL_EACCES);
    image.file = file[0];
    image.bytes = BYTES + 1;
    CHECK(ask(&game.s, RK_SCANOUT_ADD, 2, 0, 0, &image, sizeof(image), &token) == -LKL_EINVAL);
    image.bytes = BYTES;
    image.flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT;
    CHECK(ask(&game.s, RK_SCANOUT_ADD, 2, 0, 0, &image, sizeof(image), &token) == -LKL_EINVAL);
    image.flags = RK_SCANOUT_MUTABLE;
    pages_of(&game, &library, image, file[0]);
    elevated = 0;
    uint64_t buffer;
    CHECK(!ask(&game.s, RK_SCANOUT_ADD, 2, 0, 0, &image, sizeof(image), &buffer));
    CHECK(!ask(&game.s, RK_FS_CLOSE, file[0], 0, 0, NULL, 0, NULL)); /* the owner has its own */
    CHECK(!ask(&game.s, RK_SCANOUT_SHOW, 2, buffer, 1, NULL, 0, NULL));
    image.memory = memory[2];
    image.file = 0; /* a driver that does not export */
    uint64_t plain;
    CHECK(!ask(&game.s, RK_SCANOUT_ADD, 2, 0, 0, &image, sizeof(image), &plain));
    ReadyScanoutState state;
    do { usleep(200); rk_scanout_read(library.s.scanout_page, &state); } while (!state.direct);

    /* The library's requests are not for the game, nor for a program without the monitor. */
    CHECK(ask(&game.s, RK_SCANOUT_LEND, state.images[0], 1, 0, NULL, 0, NULL) == -LKL_EACCES);
    CHECK(ask(&game.s, RK_SCANOUT_COMPOSE, 0, 1, 0, NULL, 0, NULL) == -LKL_EACCES && ask(&game.s, RK_SCANOUT_TAKE, 0, 0, 0, NULL, 0, NULL) == -LKL_EACCES);
    struct { char connector[32]; uint32_t mode[4]; } wish = {.mode = {1, 1, 1}};
    CHECK(ask(&game.s, RK_SCANOUT_CONFIGURE, 0, 0, 0, &wish, sizeof(wish), NULL) == -LKL_EACCES);
    memset(wish.connector, 'x', 32);
    CHECK(ask(&library.s, RK_SCANOUT_CONFIGURE, 0, 0, 0, &wish, sizeof(wish), NULL) == -LKL_EINVAL);

    /* Lending. The library learns a size and a layout, no name of the game. */
    const unsigned before = descriptors;
    uint64_t lent, second;
    CHECK(!elevated && !ask(&library.s, RK_SCANOUT_LEND, state.images[0], RK_SCANOUT_OFFER, 0, NULL, 0, &lent) && elevated == 1 && euid == 100001);
    RKScanoutImage seen;
    memcpy(&seen, library.worker.stage, sizeof(seen));
    CHECK(!seen.root && !seen.memory && !seen.file && seen.width == WIDTH && seen.bytes == BYTES && seen.usage == 4 && seen.type == 1 && seen.flags == RK_SCANOUT_MUTABLE);
    CHECK(descriptors == before + 1);
    CHECK(ask(&library.s, RK_SCANOUT_LEND, state.images[1], RK_SCANOUT_OFFER, 0, NULL, 0, &second) == -LKL_EOPNOTSUPP);
    CHECK(!ask(&library.s, RK_SCANOUT_LEND, state.images[1], RK_SCANOUT_MEMORY, 0, NULL, 0, &second));
    CHECK(ask(&library.s, RK_SCANOUT_LEND, state.images[0], 2, 0, NULL, 0, NULL) == -LKL_EINVAL);

    /* The file is good for one thing. */
    CHECK(ask(&library.s, RK_NV_NEW_SESSION, lent, NV01_ROOT_CLIENT, sizeof(NVOS64_PARAMETERS), NULL, 0, NULL) == -LKL_EACCES);
    CHECK(ask(&library.s, RK_NV_LINK_FD, lent, library.control, 0, NULL, 0, NULL) == -LKL_EINVAL);
    out = (RKExport){.file = lent, .device = library.device, .parent = library.device, .object = video_memory(&library)};
    CHECK(ask(&library.s, RK_NV_EXPORT_PAGE, library.control, place(&library, library.device), 0, &out, sizeof(out), &token) == -LKL_EACCES);
    CHECK(!ask(&library.s, RK_LENT_INFO, library.control, library.root, lent, NULL, 0, &token) && !token);
    NV0000_CTRL_OS_UNIX_GET_EXPORT_OBJECT_INFO_PARAMS what;
    memcpy(&what, library.worker.stage, sizeof(what));
    CHECK(what.fd == -1 && what.maxObjects == 1 && what.metadata[63] == 0x5a);
    /* An import takes nothing else: not a file of the client's own, not another program's. */
    RKImport in = {.file = file[1], .list = 1};
    CHECK(ask(&library.s, RK_LENT_IMPORT, library.control, place(&library, library.device), 0, &in, sizeof(in), NULL) == -LKL_EACCES);
    in.file = empty_file(&library);
    CHECK(ask(&library.s, RK_LENT_IMPORT, library.control, place(&library, library.device), 0, &in, sizeof(in), NULL) == -LKL_EACCES);
    CHECK(ask(&library.s, RK_LENT_INFO, library.control, library.root, in.file, NULL, 0, NULL) == -LKL_EACCES);
    in.file = lent;
    CHECK(ask(&game.s, RK_LENT_IMPORT, game.control, place(&game, game.device), 0, &in, sizeof(in), NULL) == -LKL_EACCES);
    broken = true; /* RM says that it is not video memory */
    CHECK(ask(&library.s, RK_LENT_IMPORT, library.control, place(&library, library.device), 0, &in, sizeof(in), NULL) == -LKL_EIO);
    broken = false;
    uint64_t borrowed, other;
    CHECK(!ask(&library.s, RK_LENT_IMPORT, library.control, place(&library, library.device), 0, &in, sizeof(in), &borrowed) && !(borrowed >> 32));
    in = (RKImport){.file = second};
    CHECK(!ask(&library.s, RK_LENT_IMPORT, library.control, place(&library, library.device), 0, &in, sizeof(in), &other));
    CHECK(last_command == NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_FROM_FD);

    /* Mapped for the card, always for reading, through every name of it. */
    const RKReserve range = {.size = BYTES, .flags = NVOS32_ALLOC_FLAGS_VIRTUAL, .owner = 1};
    uint64_t space;
    CHECK(!ask(&library.s, RK_NV_HEAP_ALLOC, library.control, place(&library, library.device), 0, &range, sizeof(range), &space));
    RKBind bind = {.dma = (uint32_t)space, .memory = (uint32_t)borrowed, .length = BYTES, .flags = 0xe0 /* shader write, kernel view */};
    CHECK(!ask(&library.s, RK_NV_BIND, library.control, place(&library, library.device), 0, &bind, sizeof(bind), &token) && last_flags == 1);
    RKDup again = {.src = library.root, .object = (uint32_t)borrowed};
    CHECK(!ask(&library.s, RK_NV_DUP_OBJECT, library.control, place(&library, library.device), 0, &again, sizeof(again), &copy));
    bind.memory = (uint32_t)copy;
    bind.flags = 2 | 1 << 8;
    CHECK(!ask(&library.s, RK_NV_BIND, library.control, place(&library, library.device), 0, &bind, sizeof(bind), &token) && last_flags == (1 | 1 << 8));
    bind.memory = out.object; /* its own memory is its own */
    bind.flags = 0;
    CHECK(!ask(&library.s, RK_NV_BIND, library.control, place(&library, library.device), 0, &bind, sizeof(bind), &token) && !last_flags);

    /* No other way to it: no CPU view, no context DMA, no export, no place where RM writes, no plane.
     * The third round shows that the same requests pass for the library's own memory. */
    const uint32_t mine_too = out.object;
    for (unsigned i = 0; i < 3; ++i) {
        const bool own = i == 2;
        const uint32_t name = own ? mine_too : (uint32_t)(i ? copy : borrowed);
        const int refused = own ? 0 : -LKL_EACCES;
        const RKMap map = {.file = empty_file(&library), .object = name, .nonce = 1};
        CHECK(ask(&library.s, RK_NV_LEND_REGISTERS, library.control, place(&library, library.device), 65536, &map, sizeof(map), NULL) == -LKL_EACCES); /* VRAM has another way */
        const RKContext context = {.kind = 2, .memory = name};
        CHECK(ask(&library.s, RK_NV_CONTEXT, library.control, place(&library, library.root), 0, &context, sizeof(context), NULL) == refused);
        out = (RKExport){.file = empty_file(&library), .device = library.device, .parent = library.device, .object = name};
        CHECK(ask(&library.s, RK_NV_EXPORT_PAGE, library.control, place(&library, library.device), 0, &out, sizeof(out), NULL) == refused);
        RKCreate channel = {.kind = KEPLER_CHANNEL_GROUP_A, .bytes = sizeof(NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS)};
        ((NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS *)&channel.data)->hObjectError = name;
        CHECK(ask(&library.s, RK_NV_ALLOC_CHILD, library.control, place(&library, library.device), sizeof(NVOS64_PARAMETERS), &channel, sizeof(channel), NULL) == refused);
        RKScanoutImage mine = image;
        mine.root = library.root;
        mine.memory = name;
        CHECK(ask(&library.s, RK_SCANOUT_ADD, 2, 0, 0, &mine, sizeof(mine), NULL) == refused);
    }

    /* The game ends. What was lent is over, what was imported stays only the library's problem. */
    CHECK(!finish(&game.s));
    CHECK(ask(&library.s, RK_SCANOUT_LEND, state.images[0], RK_SCANOUT_MEMORY, 0, NULL, 0, NULL) == -LKL_ESTALE);
    CHECK(!ask(&library.s, RK_NV_FREE_CHILD, library.control, place(&library, (uint32_t)borrowed), 0, NULL, 0, &token) && !token);
    CHECK(!ask(&library.s, RK_FS_CLOSE, lent, 0, 0, NULL, 0, NULL));
    CHECK(!finish(&library.s) && library.worker.opened == library.worker.closed && game.worker.opened == game.worker.closed);
    CHECK(library.worker.objects == library.worker.freed && game.worker.objects == game.worker.freed && !descriptors);
    rk_scanout_destroy(broker);
    printf("LENT_MEMORY passed=1 elevated=%u\n", elevated);
    return 0;
}
