/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * All native RM handles and temporary parameter blocks stay in this
 * worker. Explicit device-sharing requests require an existing root
 * in this same worker. All other calls resolve on the original file. */
static RmClient **session_slot(File *file, uint32_t alias)
{
    RmClient **ptr = &file->roots;
    while (*ptr && (*ptr)->alias != alias) ptr = &(*ptr)->next;
    return ptr;
}

#include "NVObjects.inc"

static int release_session(Session *s, File *file, RmClient **ptr, bool parent, unsigned *status)
{
    RmClient *item = *ptr;
    NVOS00_PARAMETERS free_rm = {
        .hRoot = item->handle, .hObjectParent = parent ? item->handle : 0, .hObjectOld = item->handle,
    };
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_CLOSE, (uintptr_t)&free_rm);
    *status = free_rm.status;
    if (!rc && !*status) {
        ++s->worker->retired;
        *ptr = item->next;
        discard_children(s, item, item->alias);
        free(item);
    }
    return rc;
}

static int new_session(Session *s, File *file, const Request *r, Reply *out)
{
    if (!s->identified || r->offset > UINT32_MAX || !rk_session_class((unsigned)r->offset) ||
        (r->length != sizeof(NVOS64_PARAMETERS) && r->length != sizeof(NVOS21_PARAMETERS)))
        return -LKL_EINVAL;
    RmClient *item = calloc(1, sizeof(*item));
    if (!item) return -LKL_ENOMEM;
    int rc;
    unsigned status;
    if (r->length == sizeof(NVOS64_PARAMETERS)) {
        NVOS64_PARAMETERS root = {.hClass = (NvU32)r->offset};
        rc = (int)lkl_sys_ioctl(file->fd, RK_NV_OPEN64, (uintptr_t)&root);
        item->handle = root.hObjectNew;
        status = root.status;
    } else {
        NVOS21_PARAMETERS root = {.hClass = (NvU32)r->offset};
        rc = (int)lkl_sys_ioctl(file->fd, RK_NV_OPEN21, (uintptr_t)&root);
        item->handle = root.hObjectNew;
        status = root.status;
    }
    out->token = (uint64_t)status << 32;
    if (rc || status || !item->handle) {
        free(item);
        return (rc || status) ? rc : -LKL_EIO;
    }
    do { item->alias = arc4random(); }
    while (!item->alias || item->alias == UINT32_MAX || item->alias == item->handle ||
           own_root(s, item->alias));
    item->next = file->roots;
    file->roots = item;
    out->token |= item->alias;
    ++s->worker->sessions;
    return 0;
}

static int rm_request(Session *s, File *file, const Request *r, Reply *out)
{
    if (file->node != CONTROL) return -LKL_EACCES;
    if (r->op == RK_NV_NEW_SESSION) return new_session(s, file, r, out);
    if (!r->offset || r->offset > UINT32_MAX) return -LKL_EINVAL;
    RmClient **ptr = session_slot(file, (uint32_t)r->offset);
    if (!*ptr) return -LKL_EBADF;
    if (r->op == RK_NV_END_SESSION) {
        if (r->length > 1) return -LKL_EINVAL;
        unsigned status = 0;
        int rc = release_session(s, file, ptr, r->length != 0, &status);
        out->token = status;
        return rc;
    }
    if (r->op != RK_NV_QUERY || r->length > UINT32_MAX) return -LKL_EINVAL;
    unsigned cmd = (unsigned)r->length;
    unsigned size = rk_info_size(cmd);
    if (!size) {
        /* A command that is in no table of RM and that RM would not hand to the firmware, on the
         * client's own root: RM's lookup of it fails (resControlLookup) and that is its whole
         * answer. Nothing goes to RM. */
        if (!rk_rm_unknown(cmd)) return -LKL_EOPNOTSUPP;
        out->token = NV_ERR_NOT_SUPPORTED;
        return 0;
    }
    unsigned char *data = calloc(1, size);
    if (!data) return -LKL_ENOMEM;
    char name[NV0000_CTRL_GPU_MAX_SZNAME] = {0};
    if (rk_info_needs_id(cmd)) {
        uint32_t requested;
        memcpy(&requested, s->worker->stage, sizeof(requested));
        if (!s->identified || requested != s->gpu_id) { free(data); return -LKL_EACCES; }
        memcpy(data, &requested, sizeof(requested));
        if (cmd == NV0000_CTRL_CMD_GPU_GET_UUID_FROM_GPU_ID) {
            NV0000_CTRL_GPU_GET_UUID_FROM_GPU_ID_PARAMS *uuid = (void *)data;
            memcpy(&uuid->flags, s->worker->stage + sizeof(requested), sizeof(uuid->flags));
            if (uuid->flags & ~6U) { free(data); return -LKL_EINVAL; }
        }
        if (cmd == NV0000_CTRL_CMD_GPU_GET_ID_INFO && s->worker->stage[sizeof(requested)]) {
            NV0000_CTRL_GPU_GET_ID_INFO_PARAMS *legacy = (void *)data;
            legacy->szName = (NvP64)(uintptr_t)name;
        }
    } else if (rk_membership(cmd)) {
        uint32_t ids[2];
        memcpy(ids, s->worker->stage, sizeof(ids));
        bool attach = cmd == NV0000_CTRL_CMD_GPU_ATTACH_IDS;
        if (!s->identified || !rk_own_gpu(ids[0], ids[1], s->gpu_id) || attach == (*ptr)->attached) {
            free(data);
            return -LKL_EACCES;
        }
        memset(data, 0xff, size);
        memcpy(data, &s->gpu_id, sizeof(s->gpu_id));
    } else if (cmd == NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_MATRIX) {
        /* Counts and card numbers only, and only this client's card. */
        NV0000_CTRL_SYSTEM_GET_P2P_CAPS_MATRIX_PARAMS *pairs = (void *)data, asked;
        memcpy(&asked, s->worker->stage, sizeof(asked));
        if (!s->identified || !rk_p2p_groups(&asked, s->gpu_id)) { free(data); return -LKL_EACCES; }
        pairs->grpACount = asked.grpACount;
        pairs->grpBCount = asked.grpBCount;
        memcpy(pairs->gpuIdGrpA, asked.gpuIdGrpA, sizeof(pairs->gpuIdGrpA));
        memcpy(pairs->gpuIdGrpB, asked.gpuIdGrpB, sizeof(pairs->gpuIdGrpB));
    } else if (cmd == NV0000_CTRL_OS_UNIX_CMD_MEMACCT_GET_LIMITS) {
        /* A descriptor would be one of this Linux task, which a client never names: the owner
         * gives it no cgroup file. RM takes the cgroup of the calling process by itself. */
        NV0000_CTRL_OS_UNIX_MEMACCT_GET_LIMITS_PARAMS *limits = (void *)data;
        memcpy(&limits->cgroupFd, s->worker->stage, sizeof(limits->cgroupFd));
        if (limits->cgroupFd != NV0000_CTRL_CMD_OS_UNIX_MEMACCT_CURRENT_PROCESS) { free(data); return -LKL_EACCES; }
    }
    NVOS54_PARAMETERS info = {.hClient = (*ptr)->handle, .hObject = (*ptr)->handle, .cmd = cmd,
                              .params = (NvP64)(uintptr_t)data, .paramsSize = size};
    ++s->worker->queries;
    int rc = (int)lkl_sys_ioctl(file->fd, RK_NV_CONTROL, (uintptr_t)&info);
    out->token = info.status;
    if (cmd == NV0000_CTRL_CMD_GPU_GET_ID_INFO) {
        NV0000_CTRL_GPU_GET_ID_INFO_PARAMS *legacy = (void *)data;
        legacy->szName = (NvP64)0;
        if (!rc && !info.status) memcpy(s->worker->stage + size, name, sizeof(name));
    }
    if (!rc && !info.status && cmd == NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2) {
        NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS *id = (void *)data;
        s->have_instance = true;
        s->device_instance = id->deviceInstance;
        s->subdevice_instance = id->subDeviceInstance;
    }
    if (!rc && !info.status && rk_membership(cmd))
        (*ptr)->attached = cmd == NV0000_CTRL_CMD_GPU_ATTACH_IDS;
    if (!rc && !info.status && cmd == NV0000_CTRL_CMD_GPU_GET_ACTIVE_DEVICE_IDS) {
        NV0000_CTRL_GPU_GET_ACTIVE_DEVICE_IDS_PARAMS *ids = (void *)data;
        if (ids->numDevices > NV0000_CTRL_GPU_MAX_ACTIVE_DEVICES) rc = -LKL_EIO;
        for (unsigned i = 0; !rc && i < ids->numDevices; ++i)
            if (!s->identified || ids->devices[i].gpuId != s->gpu_id) rc = -LKL_EACCES;
    }
    if (!rc && !info.status && cmd == NV0000_CTRL_OS_UNIX_CMD_MEMACCT_GET_LIMITS) {
        const NV0000_CTRL_OS_UNIX_MEMACCT_GET_LIMITS_PARAMS *limits = (void *)data;
        if (limits->count > NV0000_CTRL_GPU_MAX_ATTACHED_GPUS) rc = -LKL_EIO;
        for (unsigned i = 0; !rc && i < limits->count; ++i)
            if (!s->identified || limits->limits[i].gpuId != s->gpu_id) rc = -LKL_EACCES;
    }
    if (!rc && info.status == NV_OK) memcpy(s->worker->stage, data, size);
    free(data);
    return rc;
}
