/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* Entries that tell where in the card's memory something lies. */
static bool memory_place(uint32_t index)
{
    return index == NV2080_CTRL_FB_INFO_INDEX_HEAP_BASE_KB || index == NV2080_CTRL_FB_INFO_INDEX_LARGEST_FREE_REGION_BASE_KB ||
           index == NV2080_CTRL_FB_INFO_INDEX_P2P_MAILBOX_BAR1_MAX_OFFSET_64KB;
}

static int prepare_info(unsigned cmd, RKRead form, unsigned char *local, unsigned char *wire,
                        RmClient *root, RmChild *obj, uint32_t *saved, size_t *tail)
{
    if (form.stride) {
        uint32_t count;
        memcpy(&count, wire, sizeof(count));
        *tail = rk_list_bytes(form, count);
        if (!*tail && !rk_counts_only(cmd, count)) return -LKL_EINVAL;
        unsigned char *list = local + form.size;
        NvP64 address = *tail ? (NvP64)(uintptr_t)list : (NvP64)0;
        memcpy(local, &count, sizeof(count));
        memcpy(local + 8, &address, sizeof(address));
        if (form.stride == sizeof(NVXXXX_CTRL_XXX_INFO)) {
            for (unsigned i = 0; i < count; ++i) {
                unsigned at = i * form.stride;
                uint32_t index;
                memcpy(&index, wire + form.size + at, sizeof(index));
                if (index >= form.capacity) return -LKL_EINVAL;
                if (cmd == NV2080_CTRL_CMD_FB_GET_INFO && memory_place(index)) return -LKL_EACCES;
                memcpy(list + at, &index, sizeof(index));
            }
        }
        /* Only the default GR route is supported. */
        if (cmd == NV2080_CTRL_CMD_GR_GET_INFO) {
            NV2080_CTRL_GR_ROUTE_INFO route;
            memcpy(&route, wire + offsetof(NV2080_CTRL_GR_GET_INFO_PARAMS, grRouteInfo), sizeof(route));
            if (route.flags || route.route) return -LKL_EOPNOTSUPP;
        }
    } else if (cmd == NV2080_CTRL_CMD_GR_GET_SM_ISSUE_RATE_MODIFIER) {
        /* Only the default GR route: the record sent to RM stays all zero. */
        NV2080_CTRL_GR_ROUTE_INFO route;
        memcpy(&route, wire + offsetof(NV2080_CTRL_GR_GET_SM_ISSUE_RATE_MODIFIER_PARAMS, grRouteInfo), sizeof(route));
        if (route.flags || route.route) return -LKL_EOPNOTSUPP;
    } else if (cmd == NV2080_CTRL_CMD_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO) {
        /* Only the two inputs; RM's own checks, so nothing else reaches it. */
        NV2080_CTRL_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO_PARAMS *clock = (void *)local;
        memcpy(&clock->cpuClkId, wire + offsetof(NV2080_CTRL_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO_PARAMS, cpuClkId), 1);
        memcpy(&clock->sampleCount, wire + offsetof(NV2080_CTRL_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO_PARAMS, sampleCount), 1);
        const unsigned source = DRF_VAL(2080, _TIMER_GPU_CPU_TIME_CPU_CLK_ID, _SOURCE, clock->cpuClkId);
        const unsigned processor = DRF_VAL(2080, _TIMER_GPU_CPU_TIME_CPU_CLK_ID, _PROCESSOR, clock->cpuClkId);
        if (clock->sampleCount > NV2080_CTRL_TIMER_GPU_CPU_TIME_MAX_SAMPLES || !source ||
            source > NV2080_TIMER_GPU_CPU_TIME_CPU_CLK_ID_GSP_OS || processor > NV2080_TIMER_GPU_CPU_TIME_CPU_CLK_ID_PROCESSOR_GSP)
            return -LKL_EINVAL;
    } else if (cmd == RK_FW_CLOCK_FIXED || cmd == RK_FW_CLOCK_STATE) {
        /* The flags, the count and the entries in use, which name the clocks asked about. */
        uint32_t count;
        memcpy(&count, wire + 4, sizeof(count));
        if (count > RK_FW_CLOCK_ENTRIES) return -LKL_EINVAL;
        memcpy(local, wire, 8 + count * 16);
    } else if (cmd == RK_FW_PERF_STATE) {
        /* The three leading words and the entries in use of each list. */
        uint32_t pairs, last;
        memcpy(&pairs, wire + 8, sizeof(pairs));
        memcpy(&last, wire + RK_FW_PERF_COUNT, sizeof(last));
        if (pairs > RK_FW_PERF_ENTRIES || last > RK_FW_PERF_ENTRIES) return -LKL_EINVAL;
        memcpy(local, wire, RK_FW_PERF_FIRST + pairs * 16);
        memcpy(local + RK_FW_PERF_SECOND, wire + RK_FW_PERF_SECOND, pairs * 16);
        memcpy(local + RK_FW_PERF_COUNT, wire + RK_FW_PERF_COUNT, 4 + last * 36);
    } else if (cmd == RK_FW_BINAPI_LONG || cmd == RK_FW_BINAPI_SHORT) {
        /* The one number libcuda may put in an otherwise empty record. The firmware gets a flat
         * copy: were it an address, nothing could follow it. */
        const unsigned at = cmd == RK_FW_BINAPI_LONG ? RK_FW_BINAPI_LONG_KEY : RK_FW_BINAPI_SHORT_KEY;
        memcpy(local + at, wire + at, sizeof(uint64_t));
    } else if (cmd == NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS) {
        NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS_PARAMS *links = (void *)local;
        const size_t at = offsetof(NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS_PARAMS, bSublinkStateInst);
        links->bSublinkStateInst = wire[at] != 0;
    } else if (cmd == NV2080_CTRL_CMD_GPU_QUERY_ECC_STATUS) {
        NV2080_CTRL_GPU_QUERY_ECC_STATUS_PARAMS *ecc = (void *)local;
        memcpy(&ecc->flags, wire + offsetof(NV2080_CTRL_GPU_QUERY_ECC_STATUS_PARAMS, flags), sizeof(ecc->flags));
        if (ecc->flags > NV2080_CTRL_GPU_QUERY_ECC_STATUS_FLAGS_TYPE_RAW) return -LKL_EINVAL;
    } else if (cmd == NV0080_CTRL_CMD_DMA_ADV_SCHED_GET_VA_CAPS) {
        NV0080_CTRL_DMA_ADV_SCHED_GET_VA_CAPS_PARAMS *args = (void *)local;
        memcpy(saved, wire + offsetof(NV0080_CTRL_DMA_ADV_SCHED_GET_VA_CAPS_PARAMS, hVASpace), sizeof(*saved));
        if (*saved) {
            RmChild *va = object_for(root, *saved);
            if (!va || va->kind != FERMI_VASPACE_A || va->parent != obj->alias || va->domain != obj->domain)
                return -LKL_EACCES;
            args->hVASpace = va->handle;
        }
    } else if (cmd == NV0080_CTRL_CMD_DMA_GET_CAPS) {
        NV0080_CTRL_DMA_GET_CAPS_PARAMS *caps = (void *)local;
        memcpy(&caps->capsTblSize, wire, sizeof(caps->capsTblSize));
        if (caps->capsTblSize > NV0080_CTRL_DMA_CAPS_TBL_SIZE) return -LKL_EINVAL;
    } else if (cmd == NV2080_CTRL_CMD_GPU_GET_GID_INFO) {
        NV2080_CTRL_GPU_GET_GID_INFO_PARAMS *id = (void *)local;
        memcpy(&id->flags, wire + offsetof(NV2080_CTRL_GPU_GET_GID_INFO_PARAMS, flags), sizeof(id->flags));
        if (id->flags & ~3u) return -LKL_EINVAL;
    } else if (cmd == NV2080_CTRL_CMD_GR_GET_TPC_MASK) {
        NV2080_CTRL_GR_GET_TPC_MASK_PARAMS *unit = (void *)local;
        memcpy(&unit->gpcId, wire + offsetof(NV2080_CTRL_GR_GET_TPC_MASK_PARAMS, gpcId), sizeof(unit->gpcId));
        if (unit->gpcId >= 32) return -LKL_EINVAL;
    } else if (cmd == NV2080_CTRL_CMD_GRMGR_GET_GR_FS_INFO) {
        NV2080_CTRL_GRMGR_GET_GR_FS_INFO_PARAMS *info = (void *)local; /* numbers of units, in and out */
        memcpy(info, wire, sizeof(*info));
        if (info->numQueries > NV2080_CTRL_GRMGR_GR_FS_INFO_MAX_QUERIES) return -LKL_EINVAL;
        memset(info->queries + info->numQueries, 0,
               (NV2080_CTRL_GRMGR_GR_FS_INFO_MAX_QUERIES - info->numQueries) * sizeof(*info->queries));
    } else if (cmd == NV2080_CTRL_CMD_GPU_GET_INFO_V2 || cmd == NV2080_CTRL_CMD_BUS_GET_INFO_V2 ||
               cmd == NV2080_CTRL_CMD_FB_GET_INFO_V2) {
        uint32_t count;
        memcpy(&count, wire, sizeof(count));
        unsigned limit = cmd == NV2080_CTRL_CMD_GPU_GET_INFO_V2 ? NV2080_CTRL_GPU_INFO_MAX_LIST_SIZE :
                         cmd == NV2080_CTRL_CMD_FB_GET_INFO_V2 ? NV2080_CTRL_FB_INFO_MAX_LIST_SIZE :
                                                                NV2080_CTRL_BUS_INFO_MAX_LIST_SIZE;
        if (count > limit || sizeof(count) + count * sizeof(NVXXXX_CTRL_XXX_INFO) > form.size) return -LKL_EINVAL;
        memcpy(local, &count, sizeof(count));
        for (unsigned i = 0; i < count; ++i) {
            unsigned at = sizeof(count) + i * sizeof(NVXXXX_CTRL_XXX_INFO);
            uint32_t index;
            memcpy(&index, wire + at, sizeof(index));
            if (index >= limit) return -LKL_EINVAL;
            if (cmd == NV2080_CTRL_CMD_FB_GET_INFO_V2 && memory_place(index)) return -LKL_EACCES;
            memcpy(local + at, &index, sizeof(index));
        }
    }
    return 0;
}

static int read_info(Session *s, File *file, RmClient *root, RmChild *obj, unsigned cmd, Reply *out)
{
    RKRead form = rk_read_form(cmd);
    if (!form.size || obj->kind != form.target || form.size > RK_LENGTH ||
        (form.stride && form.capacity > (RK_LENGTH - form.size) / form.stride)) return -LKL_EACCES;
    unsigned char *local = calloc(1, form.size + form.capacity * form.stride);
    if (!local) return -LKL_ENOMEM;
    uint32_t saved = 0;
    size_t tail = 0;
    int rc = prepare_info(cmd, form, local, s->worker->stage, root, obj, &saved, &tail);
    if (rc) { free(local); return rc; }
    NVOS54_PARAMETERS info = {.hClient = root->handle, .hObject = obj->handle, .cmd = cmd,
                             .params = (NvP64)(uintptr_t)local, .paramsSize = form.size};
    ++s->worker->queries;
    rc = (int)lkl_sys_ioctl(file->fd, RK_NV_CONTROL, (uintptr_t)&info);
    out->token = info.status;
    if (!rc && !info.status) {
        if (form.stride) {
            uint32_t count;
            memcpy(&count, local, sizeof(count));
            memset(local + 8, 0, sizeof(NvP64));
            if (tail && count && (!rk_list_bytes(form, count) || rk_list_bytes(form, count) > tail)) rc = -LKL_EOVERFLOW;
        } else if (cmd == NV0080_CTRL_CMD_DMA_ADV_SCHED_GET_VA_CAPS) {
            NV0080_CTRL_DMA_ADV_SCHED_GET_VA_CAPS_PARAMS *caps = (void *)local;
            caps->hVASpace = saved;
            if (caps->num4KPageTableFormats > NV0080_CTRL_DMA_ADV_SCHED_GET_VA_CAPS_MAX_NUM_PAGE_TABLE_FORMATS)
                rc = -LKL_EOVERFLOW;
        } else if (cmd == NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2 &&
                   ((NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS *)local)->numClasses > NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE) {
            rc = -LKL_EOVERFLOW;
        } else if (cmd == NV2080_CTRL_CMD_GPU_GET_INFO_V2 &&
                   ((NV2080_CTRL_GPU_GET_INFO_V2_PARAMS *)local)->gpuInfoListSize > NV2080_CTRL_GPU_INFO_MAX_LIST_SIZE) {
            rc = -LKL_EOVERFLOW;
        } else if (cmd == NV2080_CTRL_CMD_FB_GET_INFO_V2 &&
                   ((NV2080_CTRL_FB_GET_INFO_V2_PARAMS *)local)->fbInfoListSize > NV2080_CTRL_FB_INFO_MAX_LIST_SIZE) {
            rc = -LKL_EOVERFLOW;
        } else if (cmd == NV2080_CTRL_CMD_BUS_GET_INFO_V2 &&
                   ((NV2080_CTRL_BUS_GET_INFO_V2_PARAMS *)local)->busInfoListSize > NV2080_CTRL_BUS_INFO_MAX_LIST_SIZE) {
            rc = -LKL_EOVERFLOW;
        } else if (cmd == NV2080_CTRL_CMD_BUS_GET_PCI_BAR_INFO) {
            /* CUDA gives up without the sizes. Where a BAR lies is for the owner only. */
            NV2080_CTRL_BUS_GET_PCI_BAR_INFO_PARAMS *bars = (void *)local;
            if (bars->pciBarCount > NV2080_CTRL_BUS_MAX_PCI_BARS) rc = -LKL_EOVERFLOW;
            for (unsigned i = 0; i < NV2080_CTRL_BUS_MAX_PCI_BARS; ++i) bars->pciBarInfo[i].barOffset = 0;
        }
        if (!rc) memcpy(s->worker->stage, local, form.size + tail);
    }
    free(local);
    return rc;
}
