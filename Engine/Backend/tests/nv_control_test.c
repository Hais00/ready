/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "NVScope.h"
#include <assert.h>
#include <limits.h>
#include <string.h>

static void scanout_allocations(void)
{
    /* A 3840 x 2160 XRGB image, pitch 15360, 256-line block rows. */
    const uint64_t bytes = 15360ull * 2304;
    RKReserve frame = {.type = NVOS32_TYPE_TEXTURE, .size = bytes, .flags = 0xc00d, .attr = 0x08020004};
    assert(!rk_scanout_contiguous(&frame));
    const RKReserve original = frame;
    rk_request_scanout(&frame, 0); /* offscreen */
    assert(!memcmp(&frame, &original, sizeof(frame)));
    rk_request_scanout(&frame, bytes + 1); /* smaller helper object */
    assert(!memcmp(&frame, &original, sizeof(frame)));
    frame.flags |= NVOS32_ALLOC_FLAGS_VIRTUAL;
    rk_request_scanout(&frame, bytes);
    assert(frame.attr == original.attr);
    frame = original;
    frame.attr |= DRF_DEF(OS32, _ATTR, _LOCATION, _PCI);
    rk_request_scanout(&frame, bytes);
    assert(!rk_scanout_contiguous(&frame));
    frame = original;
    frame.flags |= NVOS32_ALLOC_FLAGS_NO_SCANOUT;
    rk_request_scanout(&frame, bytes);
    assert(rk_scanout_contiguous(&frame));
    assert(frame.flags == original.flags && frame.attr == 0x10020004 && frame.size == bytes);
    rk_request_scanout(&frame, bytes);
    assert(frame.attr == 0x10020004);
}

int main(void)
{
    scanout_allocations();
    RmChild child = {.kind = NV01_DEVICE_0, .domain = 23};
    RmClient first = {.alias = 10, .handle = 601, .children = &child};
    RmClient second = {.alias = 11, .handle = 602};
    child.handle = 1;
    assert(next_memory_name(&first, 2) == 3);
    assert(next_memory_name(&second, 2) == 1);
    File one = {.node = CONTROL, .roots = &first};
    File two = {.node = CONTROL, .roots = &second, .next = &one};
    Session local = {.files = &two, .have_instance = true}, foreign = {.have_instance = true};
    uint64_t domain = 0;
    NV0080_ALLOC_PARAMETERS a = {.hClientShare = 10};
    assert(!private_share(&foreign, &second, &a, &domain));
    assert(private_share(&local, &second, &a, &domain));
    assert(domain == child.domain && a.hClientShare == first.handle);
    a.hClientShare = 10;
    first.children = NULL;
    assert(!private_share(&local, &second, &a, &domain));
    first.children = &child;
    two.next = NULL;
    assert(!private_share(&local, &second, &a, &domain));
    a.hClientShare = 11;
    assert(!private_share(&foreign, &second, &a, &domain));
    a.hClientShare = 0;
    assert(private_share(&local, &second, &a, &domain));
    assert(a.hClientShare == second.handle && domain != 0);
    NVOS64_PARAMETERS root = {.hClass = NV01_ROOT_CLIENT};
    assert(rk_plain_root(&root));
    root.pAllocParms = (NvP64)(uintptr_t)1;
    assert(!rk_plain_root(&root));
    root.pAllocParms = (NvP64)0;
    root.pRightsRequested = (NvP64)(uintptr_t)1;
    assert(!rk_plain_root(&root));
    root.pRightsRequested = (NvP64)0;
    root.flags = NVOS64_FLAGS_FINN_SERIALIZED;
    assert(!rk_plain_root(&root));
    root.flags = 0;
    root.hClass = 0x80;
    assert(!rk_plain_root(&root));
    assert(rk_info_size(NV0000_CTRL_CMD_GPU_GET_ID_INFO) == 40);
    assert(rk_info_size(NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2) == 32);
    assert(rk_info_size(NV0000_CTRL_CMD_GPU_GET_ACTIVE_DEVICE_IDS) == 3076);
    assert(!rk_info_size(0xffffffff));
    assert(rk_own_gpu(47, NV0000_CTRL_GPU_INVALID_ID, 47));
    assert(!rk_own_gpu(48, NV0000_CTRL_GPU_INVALID_ID, 47));
    assert(!rk_own_gpu(47, 48, 47));
    assert(!rk_own_gpu(47, 47, 47));
    NV0080_ALLOC_PARAMETERS dev = {.hClientShare = 25};
    assert(rk_private_device(&dev, 25));
    assert(!rk_private_device(&dev, 26));
    dev.hTargetClient = 19;
    assert(!rk_private_device(&dev, 25));
    dev.hTargetClient = 0;
    dev.flags = NV_DEVICE_ALLOCATION_FLAGS_MAP_PTE_GLOBALLY;
    assert(!rk_private_device(&dev, 25));
    NV_VASPACE_ALLOCATION_PARAMETERS va = {0};
    assert(rk_private_va(&va));
    va.index = NV_VASPACE_ALLOCATION_INDEX_GPU_HOST;
    assert(!rk_private_va(&va));
    va.index = NV_VASPACE_ALLOCATION_INDEX_GPU_GLOBAL;
    assert(!rk_private_va(&va));
    va.index = NV_VASPACE_ALLOCATION_INDEX_GPU_NEW;
    va.flags = NV_VASPACE_ALLOCATION_FLAGS_IS_EXTERNALLY_OWNED;
    assert(!rk_private_va(&va));
    assert(!rk_object_size(NV04_DISPLAY_COMMON)); /* no allocation parameters */
    assert(rk_read_form(NV0073_CTRL_CMD_SYSTEM_GET_CAPS_V2).size == 2);
    assert(!rk_read_form(NV0073_CTRL_CMD_SYSTEM_GET_NUM_HEADS).size);
    assert(rk_read_form(NV2080_CTRL_CMD_BUS_GET_PCI_BAR_INFO).size == 200);
    assert(rk_info_size(NV0000_CTRL_CMD_GPU_GET_DEVICE_IDS) == 4);
    assert(rk_object_size(NV01_MEMORY_VIRTUAL) == sizeof(NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS));
    assert(rk_child_info_size(NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2) == 804);
    assert(rk_child_info_size(NV2080_CTRL_CMD_GPU_GET_INFO_V2) == 588);
    assert(!rk_child_info_size(UINT32_MAX));
    unsigned no_map = (unsigned)NVOS02_FLAGS_MAPPING_NO_MAP << 30;
    assert(rk_sysmem_policy(no_map, 4095));
    assert(!rk_sysmem_policy(no_map, UINT64_MAX));
    assert(!rk_sysmem_policy(no_map, 65536));
    assert(rk_sysmem_policy(no_map, 175) && rk_sysmem_policy(no_map, 0) && rk_sysmem_policy(no_map, 65535)); /* RM rounds up */
    assert(!rk_sysmem_policy(no_map | 1u << 19, 4095));
    assert(!rk_sysmem_policy(no_map | 1u << 16, 4095));
    assert(!rk_sysmem_policy(0, 4095));
    /* A view (MAPPING_DEFAULT) may cover several pages of its own, up to what one grant carries. */
    assert(rk_sysmem_view(0, 175) && rk_sysmem_view(0x2010, 393215) && rk_sysmem_view(0, RK_SYSMEM_VIEW_MOST - 1));
    assert(!rk_sysmem_view(0, RK_SYSMEM_VIEW_MOST) && !rk_sysmem_view(0, UINT64_MAX) && !rk_sysmem_view(no_map, 4095));
    assert(!rk_sysmem_view(1u << 19, 4095) && !rk_sysmem_policy(no_map, 393215));
    RKSystem extent = {.kind = NV01_MEMORY_LOCAL_USER, .flags = NVOS02_FLAGS_ALLOC_NONE << 16};
    assert(rk_extent_only(&extent));
    extent.bytes = 4096;
    assert(!rk_extent_only(&extent));
    extent.bytes = 0;
    extent.mapping_file = 1;
    assert(!rk_extent_only(&extent));
    assert(!rk_read_form(NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE).size);
    assert(!rk_object_size(VOLTA_USERMODE_A));
    RKRead r = rk_read_form(NV2080_CTRL_CMD_GR_GET_INFO);
    assert(!rk_list_bytes(r, 0));
    assert(!rk_list_bytes(r, UINT_MAX));
    assert(!rk_list_bytes(r, r.capacity + 1));
    assert(rk_list_bytes(r, r.capacity) == r.capacity * sizeof(NV2080_CTRL_GR_INFO));
    assert(!rk_list_bytes(rk_read_form(NV2080_CTRL_CMD_GPU_GET_ID), 1));
    /* libnvcuvid: the old class list (count first, then at most 200 classes) and the clock pairs. */
    r = rk_read_form(NV0080_CTRL_CMD_GPU_GET_CLASSLIST);
    assert(r.target == NV01_DEVICE_0 && r.size == 16 && r.stride == sizeof(NvU32) && r.capacity == NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE);
    assert(rk_counts_only(NV0080_CTRL_CMD_GPU_GET_CLASSLIST, 0) && !rk_counts_only(NV0080_CTRL_CMD_GPU_GET_CLASSLIST, 1));
    /* The firmware's controls (bit 15, and those of a BINAPI object) are never "unknown to RM": RM hands
     * them over. Only a command it would look up itself and not find is. */
    assert(rk_rm_firmware(0x20809001) && rk_rm_firmware(0x2080a028) && rk_rm_firmware(0x20808165) && !rk_rm_firmware(0x20800406));
    assert(!rk_rm_unknown(0x20809001) && !rk_rm_unknown(0x2080ffff) && !rk_rm_unknown(0x8001) && !rk_rm_unknown(0x20810107));
    assert(rk_rm_unknown(0x20807f01) && rk_rm_unknown(0x00807f01) && rk_rm_unknown(0x7f01));
    assert(!rk_rm_unknown(NV0000_CTRL_CMD_GPU_ATTACH_IDS) && !rk_rm_unknown(NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS) &&
           !rk_rm_unknown(NV2080_CTRL_CMD_BUS_GET_INFO) && !rk_rm_unknown(0xa0bc0101));
    /* The firmware reads the owner forwards: the sizes of the firmware's table, each on its kind of object. */
    r = rk_read_form(RK_FW_CLOCK_DOMAINS);
    assert(r.target == NV20_SUBDEVICE_0 && r.size == 8 && !r.stride && rk_read_form(RK_FW_CLOCK_KINDS).size == 8);
    assert(rk_read_form(RK_FW_CLOCK_STATE).size == 520 && rk_read_form(RK_FW_CLOCK_FIXED).size == 520 &&
           rk_read_form(RK_FW_PERF_STATE).size == 2192 && rk_read_form(RK_FW_GPU_FLAG).size == 1);
    r = rk_read_form(RK_FW_BINAPI_LONG);
    assert(r.target == NV2081_BINAPI && r.size == 1376 && rk_read_form(RK_FW_BINAPI_FLAG).size == 2 &&
           rk_read_form(RK_FW_BINAPI_SHORT).size == 176 && rk_read_form(RK_FW_BINAPI_SHORT).target == NV2081_BINAPI);
    assert(!rk_read_form(0x20809062).size && !rk_read_form(0x2080900a).size && !rk_read_form(0x20810110).size);
    assert(rk_read_form(NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS).size == 27704);
    /* libcuda's two root controls, and the groups of cards the first may name. */
    assert(rk_info_size(NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_MATRIX) == 1352 && rk_info_size(NV0000_CTRL_OS_UNIX_CMD_MEMACCT_GET_LIMITS) == 1032);
    NV0000_CTRL_SYSTEM_GET_P2P_CAPS_MATRIX_PARAMS groups = {.grpACount = 2, .gpuIdGrpA = {47, 47}};
    assert(rk_p2p_groups(&groups, 47) && !rk_p2p_groups(&groups, 48) && !rk_p2p_groups(&groups, NV0000_CTRL_GPU_INVALID_ID));
    groups.gpuIdGrpA[1] = 48;
    assert(!rk_p2p_groups(&groups, 47));
    groups.grpACount = 1;
    groups.grpBCount = 1; /* an empty slot is not the client's card */
    assert(!rk_p2p_groups(&groups, 47));
    groups.gpuIdGrpB[0] = 47;
    assert(rk_p2p_groups(&groups, 47));
    groups.grpACount = 0;
    assert(!rk_p2p_groups(&groups, 47));
    groups.grpACount = NV0000_CTRL_SYSTEM_MAX_P2P_GROUP_GPUS + 1;
    assert(!rk_p2p_groups(&groups, 47));
    r = rk_read_form(NV0080_CTRL_CMD_GPU_GET_CLASSLIST);
    /* RM's own answer for a record of another size: only for the two root controls, only that size. */
    assert(rk_rm_wrong_size(NV0000_CTRL_CMD_GPU_ATTACH_IDS, 128) &&
           !rk_rm_wrong_size(NV0000_CTRL_CMD_GPU_ATTACH_IDS, sizeof(NV0000_CTRL_GPU_ATTACH_IDS_PARAMS)));
    assert(rk_rm_wrong_size(NV0000_CTRL_CMD_GPU_DETACH_IDS, 132) &&
           !rk_rm_wrong_size(NV0000_CTRL_CMD_GPU_DETACH_IDS, sizeof(NV0000_CTRL_GPU_DETACH_IDS_PARAMS)));
    assert(!rk_rm_wrong_size(NV2080_CTRL_CMD_GPU_GET_ENGINES_V2, 4));
    assert(!rk_list_bytes(r, NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE + 1));
    r = rk_read_form(NV2080_CTRL_CMD_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO);
    assert(r.target == NV20_SUBDEVICE_0 && r.size == 264 && !r.stride);
    assert(!rk_read_form(NV0000_CTRL_CMD_GPU_ATTACH_IDS).size && !rk_read_form(NV2080_CTRL_CMD_TIMER_SET_GR_TICK_FREQ).size);
    RKReserve region = {.va = 1, .type = NVOS32_TYPE_IMAGE, .flags = NVOS32_ALLOC_FLAGS_VIRTUAL,
                        .size = 65536, .alignment = 65536};
    assert(rk_virtual_only(&region));
    region.flags = 0;
    assert(!rk_virtual_only(&region));
    region.flags = NVOS32_ALLOC_FLAGS_VIRTUAL | NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE;
    assert(!rk_virtual_only(&region));
    region.flags = NVOS32_ALLOC_FLAGS_VIRTUAL;
    region.attr2 = 1u << 28;
    assert(!rk_virtual_only(&region));
    region.attr2 = 0;
    region.size = UINT64_MAX;
    assert(!rk_virtual_only(&region));
    RKReserve page = {.flags = NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED, .type = NVOS32_TYPE_IMAGE,
                      .attr = (NVOS32_ATTR_LOCATION_PCI << 25) | (NVOS32_ATTR_PHYSICALITY_NONCONTIGUOUS << 27),
                      .size = 4096};
    assert(rk_control_page(&page));
    page.size = 65537;
    assert(!rk_control_page(&page));
    page.size = 65536;
    page.flags |= NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE;
    assert(!rk_control_page(&page));
    page.flags = 0;
    assert(!rk_control_page(&page));
    NV0000_CTRL_GPU_GET_ATTACHED_IDS_PARAMS ids = {.gpuIds = {8}};
    assert(rk_attach_list(&ids, 8) == 1);
    ids.gpuIds[1] = 9;
    assert(rk_attach_list(&ids, 8) == -1);
    ids.gpuIds[1] = 8;
    assert(rk_attach_list(&ids, 8) == 2);
    ids.gpuIds[0] = ids.gpuIds[1] = 0;
    assert(rk_attach_list(&ids, 8) == 0);
    assert(!rk_nv_cards_request(0) && !rk_nv_cards_request(1));
    assert(!rk_nv_cards_request(16384) && !rk_nv_cards_request(ULONG_MAX));
    for (unsigned long i = 1; i < (1 << 14); ++i) {
        unsigned long query = rk_nv_cards_request(i);
        if (i % sizeof(nv_ioctl_card_info_t)) assert(!query);
        else {
            assert(query >> 30 == 3 && ((query >> 16) & 16383) == i);
            assert((query & 255) == NV_ESC_CARD_INFO && (query >> 8 & 255) == NV_IOCTL_MAGIC);
            assert(query != RK_CHECK_VERSION);
        }
    }
    nv_ioctl_card_info_t from, to;
    memset(&from, 0x7d, sizeof(from));
    from.valid = 1;
    rk_nv_card_identity(&to, &from);
    assert(to.valid && to.gpu_id == from.gpu_id && to.reg_size == from.reg_size && to.fb_size == from.fb_size);
    assert(!to.fb_address && !to.reg_address);
    from.valid = 0;
    rk_nv_card_identity(&to, &from);
    for (unsigned i = 0; i < sizeof(to); ++i) assert(!((unsigned char *)&to)[i]);
    return 0;
}
