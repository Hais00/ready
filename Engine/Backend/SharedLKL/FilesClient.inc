/* SPDX-License-Identifier: GPL-3.0-only
 * The Linux that a client's libraries see has a closed set of names: the files of Control.h, which the
 * owner's kernel serves to an ordinary user, and the directories above them. This file answers the calls
 * that would change that set the way that kernel answers an ordinary user: a client makes, removes,
 * renames and mounts nothing of the owner's. Nothing here reaches the owner except the question whether a
 * name of the set is there. The private directories of the process on the Mac never come this far. */
static unsigned exact_path(long address);

/* The name without the slashes at its end; false when it is not a name this file can judge. */
static bool view_name(long address, char *name, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        if (!address || (uintptr_t)address > UINTPTR_MAX - i || load_data(name + i, (void *)((uintptr_t)address + i), 1)) return false;
        if (name[i]) continue;
        while (i > 1 && name[i - 1] == '/') name[--i] = 0;
        return name[0] == '/' && !strstr(name, "/../") && !strstr(name, "/./");
    }
    return false;
}

/* The list of PCI devices is a directory on every Linux with a card. The libraries look at it before they ask the
 * kernel to scan the bus again (when a module is not loaded), which only root may do. Nothing is in it for a client:
 * a device's entry holds its bus address and the place of its BARs. */
static const char view_pci[] = "/sys/bus/pci/devices";

/* A directory above one of the names. */
static bool view_directory(const char *name)
{
    const size_t length = strlen(name);
    if (length == 1 || !strcmp(name, view_pci)) return true;
    if (!strncmp(view_pci, name, length) && view_pci[length] == '/') return true;
    for (unsigned j = 1; j < RK_END_PATH; ++j)
        if (!strncmp(rk_path(j), name, length) && rk_path(j)[length] == '/') return true;
    return false;
}

/* udev's links to /dev/nvidia-uvm and /dev/nvidia-uvm-tools, "/dev/char/<major>:0" and ":1". nvidia-uvm takes whatever major the kernel has free, so the
 * name is not one of Control.h: the major is read from the owner's /proc/devices, once, and the link is there when
 * the node is, as udev keeps it on Linux. The libraries look for it as soon as they know the major. */
static unsigned view_uvm_link(const char *name)
{
    static int major; /* 0: not read yet */
    unsigned first, second;
    char extra;
    if (sscanf(name, "/dev/char/%u:%u%c", &first, &second, &extra) != 2 || second > 1 || first == 195) return NO_NODE;
    if (!major) {
        uint64_t id = 0, done = 0;
        char text[4097] = "";
        if (rk_call(service, RK_FS_OPEN, RK_PROC_DEVICES, LKL_O_RDONLY, 0, &id)) return NO_NODE;
        if (!rk_call(service, RK_FS_READ, id, 0, sizeof(text) - 1, &done) && done < sizeof(text)) memcpy(text, service->stage, done);
        (void)rk_call(service, RK_FS_CLOSE, id, 0, 0, NULL);
        for (const char *line = text; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
            char device[32];
            int number;
            if (sscanf(line, " %d %31s", &number, device) == 2 && !strcmp(device, "nvidia-uvm")) major = number;
        }
        if (!major) return NO_NODE;
    }
    return (int)first != major ? NO_NODE : second ? RK_UVM_TOOLS : UVM;
}

/* 1 when the name is there, 0 when it is not, -1 when the client itself may change it (its own identity files). */
static int view_has(const char *name)
{
    unsigned node = view_uvm_link(name);
    for (unsigned j = 1; j < RK_END_PATH; ++j) if (!strcmp(rk_path(j), name)) node = j;
    if (node >= RK_RUN && node <= RK_CPUINFO) return -1;
    if (!node) return view_directory(name);
    return rk_call(service, RK_FS_STAT, node, LKL_AT_SYMLINK_NOFOLLOW, 0, NULL) != -LKL_ENOENT;
}

static bool view_parent(const char *name)
{
    char parent[96];
    const char *slash = strrchr(name, '/');
    const size_t length = slash == name ? 1 : (size_t)(slash - name);
    memcpy(parent, name, length);
    parent[length] = 0;
    return view_has(parent) != 0;
}

/* With the lock. True when the call is answered here. */
static bool view_change(long nr, const long *a, long *out)
{
    if (nr == __lkl__NR_mount || nr == __lkl__NR_umount2) {
        *out = -LKL_EPERM; /* may_mount(): CAP_SYS_ADMIN, before any name is looked at */
        printf("RK_LINUX_USER number=%ld status=%d\n", nr, (int)*out);
        return true;
    }
    const bool made = nr == __lkl__NR_mkdirat || nr == __lkl__NR_symlinkat || nr == __lkl__NR_mknodat;
    const bool removed = nr == __lkl__NR_unlinkat || nr == __lkl__NR_renameat;
    const bool marked = nr == __lkl__NR_fchmodat || nr == __lkl__NR_fchownat;
    if (!made && !removed && !marked) return false;
    const unsigned at = nr == __lkl__NR_symlinkat ? 1 : 0; /* symlinkat(target, directory, name) */
    char name[96], first = 1;
    if ((int)a[at] != LKL_AT_FDCWD) return false;
    if (a[at + 1] && !load_data(&first, (void *)a[at + 1], 1) && !first) {
        *out = -LKL_ENOENT; /* the empty name: libcuda unlinks its socket's name before it binds, an abstract one too */
        return true;
    }
    if (!view_name(a[at + 1], name, sizeof(name))) return false;
    const int has = view_has(name);
    if (has < 0) return false;
    /* Linux looks the name up first, then asks whether the caller may write its directory: the directories
     * here are root's and the caller is not. Only an owner changes mode and owner (EPERM). */
    if (made) *out = has ? -LKL_EEXIST : view_parent(name) ? -LKL_EACCES : -LKL_ENOENT;
    else *out = !has ? -LKL_ENOENT : marked ? -LKL_EPERM : -LKL_EACCES;
    printf("RK_LINUX_USER number=%ld path=%s status=%d\n", nr, name, (int)*out);
    return true;
}

/* With the lock. stat and access of one of those directories, and the files that ask for a new scan of the bus. */
static bool view_query(long nr, const long *a, long *out)
{
    char name[96];
    if ((nr != __lkl__NR_newfstatat && nr != __lkl__NR_faccessat && nr != __lkl__NR_openat) || (int)a[0] != LKL_AT_FDCWD ||
        !view_name(a[1], name, sizeof(name))) return false;
    const size_t length = strlen(name);
    if (nr == __lkl__NR_openat) {
        if (!strcmp(name, view_pci)) {
            /* The list itself, to read: open, and empty. A client's Linux shows no device entry. */
            if ((a[2] & 3) != LKL_O_RDONLY || (a[2] & (LKL_O_CREAT | LKL_O_TRUNC))) { *out = a[2] & LKL_O_CREAT ? -LKL_EEXIST : -LKL_EISDIR; return true; }
            const int number = local_counter(0, (int)a[2] & (LKL_O_CLOEXEC | LKL_O_NONBLOCK));
            if (number >= 0) {
                Pipe *p = (*lookup(-1, number))->pipe;
                p->counter = false;
                p->directory = true;
            }
            *out = number;
            return true;
        }
        /* /sys/bus/pci/rescan and /sys/bus/pci/devices/<address>/rescan: write-only, for root. */
        if (strncmp(name, "/sys/bus/pci/", 13) || length < 19 || strcmp(name + length - 7, "/rescan")) return false;
        *out = -LKL_EACCES;
        printf("RK_LINUX_USER number=%ld path=%s status=%d\n", nr, name, (int)*out);
        return true;
    }
    for (unsigned j = 1; j < RK_END_PATH; ++j) if (!strcmp(rk_path(j), name)) return false; /* a name of the owner's */
    const unsigned linked = view_uvm_link(name);
    if (linked) { /* what the link leads to */
        int rc = nr == __lkl__NR_faccessat ? rk_call(service, RK_FS_ACCESS, linked, a[2], 0, NULL) : rk_call(service, RK_FS_STAT, linked, 0, 0, NULL);
        if (!rc && nr == __lkl__NR_newfstatat) rc = store_data((void *)a[2], service->stage, sizeof(struct lkl_stat));
        *out = rc;
        return true;
    }
    if (!view_directory(name)) return false;
    if (nr == __lkl__NR_faccessat) *out = a[2] & 2 ? -LKL_EACCES : 0;
    else {
        struct lkl_stat st = {.st_ino = 2, .st_mode = LKL_S_IFDIR | 0755, .st_nlink = 2, .st_blksize = 4096};
        *out = store_data((void *)a[2], &st, sizeof(st));
    }
    return true;
}

/* With the lock. An open directory of this file: nothing to list, and it says what it is. */
static bool view_listing(long nr, const long *a, long *out)
{
    if (nr != __lkl__NR_getdents64 && nr != __lkl__NR_fstat) return false;
    LocalObject *file = *lookup(-1, (int)a[0]);
    if (!file || !file->pipe || !file->pipe->directory) return false;
    if (nr == __lkl__NR_getdents64) *out = 0;
    else {
        struct lkl_stat st = {.st_ino = 2, .st_mode = LKL_S_IFDIR | 0755, .st_nlink = 2, .st_blksize = 4096};
        *out = store_data((void *)a[1], &st, sizeof(st));
    }
    return true;
}
