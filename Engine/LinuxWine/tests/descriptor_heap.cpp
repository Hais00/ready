// SPDX-License-Identifier: GPL-3.0-only
// CPU-only. VK_EXT_descriptor_heap between the guest and a stand-in driver:
// what the driver is given, and what reaches the memory of the guest.
#undef NDEBUG
#include "../vulkan/ReadyLinuxFeatures.hpp"
#include "../vulkan/ReadyLinuxVulkan.hpp"
#include "../vulkan/ReadyVkCommands.h"
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
constexpr size_t imageBytes = 32, bufferBytes = 16, samplerBytes = 32;
constexpr uint64_t base = 0x100000; // guest addresses are not host addresses
uint8_t data[16384];
uint8_t mapped[1024];
uintptr_t nextHandle = 4096;
VkImage image;
VkPipelineLayout layout;
VkResult writing = VK_SUCCESS;
unsigned writes, pipelines, commands;

int copyIn(uint64_t guest, void *target, size_t length)
{
    if (guest < base || guest - base > sizeof(data) || length > sizeof(data) - (guest - base)) return -1;
    std::memcpy(target, data + (guest - base), length);
    return 0;
}
int copyOut(uint64_t guest, const void *source, size_t length)
{
    if (guest < base || guest - base > sizeof(data) || length > sizeof(data) - (guest - base)) return -1;
    std::memcpy(data + (guest - base), source, length);
    return 0;
}
int64_t copyString(uint64_t guest, char *target, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        if (copyIn(guest + i, target + i, 1)) return -1;
        if (!target[i]) return int64_t(i);
    }
    return -1;
}
template<typename T> T *at(uint64_t offset) { return reinterpret_cast<T *>(base + offset); }
template<typename T> void put(uint64_t offset, const T &value) { assert(!copyOut(base + offset, &value, sizeof(value))); }
template<typename T> T read(uint64_t offset)
{
    T value;
    assert(!copyIn(base + offset, &value, sizeof(value)));
    return value;
}
bool native(const void *pointer)
{
    const auto address = uintptr_t(pointer);
    return address && (address < base || address >= base + sizeof(data));
}

VkDeviceSize sizeOf(VkPhysicalDevice, VkDescriptorType type)
{
    switch (type) {
    case VK_DESCRIPTOR_TYPE_SAMPLER: return samplerBytes;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: return bufferBytes;
    default: return imageBytes;
    }
}
VkResult writeResources(VkDevice, uint32_t count, const VkResourceDescriptorInfoEXT *infos, const VkHostAddressRangeEXT *ranges)
{
    ++writes;
    for (uint32_t i = 0; i < count; ++i) {
        assert(native(ranges[i].address) && !(uintptr_t(ranges[i].address) % 64));
        assert(ranges[i].size == sizeOf(nullptr, infos[i].type) && !infos[i].pNext);
        switch (infos[i].type) {
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
            const auto *info = infos[i].data.pImage;
            if (!info) break;
            assert(native(info) && native(info->pView) && info->layout == VK_IMAGE_LAYOUT_GENERAL);
            assert(info->pView->image == image && info->pView->format == VK_FORMAT_R8G8B8A8_UNORM);
            const auto *usage = static_cast<const VkImageViewUsageCreateInfo *>(info->pView->pNext);
            assert(native(usage) && usage->usage == VK_IMAGE_USAGE_SAMPLED_BIT && !usage->pNext);
            break;
        }
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            assert(native(infos[i].data.pTexelBuffer) && infos[i].data.pTexelBuffer->addressRange.address == 0xabc000);
            break;
        default:
            assert(native(infos[i].data.pAddressRange) && infos[i].data.pAddressRange->size == 256);
        }
        std::memset(ranges[i].address, 0x40 + int(i), ranges[i].size);
    }
    return writing;
}
VkResult writeSamplers(VkDevice, uint32_t count, const VkSamplerCreateInfo *infos, const VkHostAddressRangeEXT *ranges)
{
    ++writes;
    assert(count == 2 && infos[0].maxLod == 3.f && !infos[0].pNext && infos[1].maxLod == 5.f);
    const auto *mode = static_cast<const VkSamplerReductionModeCreateInfo *>(infos[1].pNext);
    assert(native(mode) && mode->reductionMode == VK_SAMPLER_REDUCTION_MODE_MIN);
    for (uint32_t i = 0; i < count; ++i) {
        assert(native(ranges[i].address) && ranges[i].size == samplerBytes);
        std::memset(ranges[i].address, 0x60 + int(i), samplerBytes);
    }
    return VK_SUCCESS;
}
void checkStage(const VkPipelineShaderStageCreateInfo &stage)
{
    const VkShaderModuleCreateInfo *module = nullptr;
    const VkShaderDescriptorSetAndBindingMappingInfoEXT *mapping = nullptr;
    for (auto *next = static_cast<const VkBaseInStructure *>(stage.pNext); next; next = next->pNext) {
        assert(native(next));
        if (next->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) module = reinterpret_cast<const VkShaderModuleCreateInfo *>(next);
        else if (next->sType == VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT)
            mapping = reinterpret_cast<const VkShaderDescriptorSetAndBindingMappingInfoEXT *>(next);
        else assert(false);
    }
    assert(module && native(module->pCode) && module->pCode[0] == 0x07230203);
    assert(mapping && native(mapping->pMappings) && mapping->mappingCount == 2);
    const auto &first = mapping->pMappings[0], &second = mapping->pMappings[1];
    assert(first.source == VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT);
    assert(native(first.sourceData.pushIndex.pEmbeddedSampler) && first.sourceData.pushIndex.pEmbeddedSampler->maxLod == 3.f);
    assert(first.sourceData.pushIndex.heapOffset == 64 && first.sourceData.pushIndex.samplerHeapArrayStride == 32);
    assert(second.source == VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT && second.sourceData.pushAddressOffset == 24);
}
VkResult makeCompute(VkDevice, VkPipelineCache, uint32_t count, const VkComputePipelineCreateInfo *infos,
                     const VkAllocationCallbacks *, VkPipeline *out)
{
    assert(count == 1);
    const auto *flags = static_cast<const VkPipelineCreateFlags2CreateInfoKHR *>(infos->pNext);
    assert(native(flags) && (flags->flags & VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT));
    assert(!infos->layout);
    checkStage(infos->stage);
    ++pipelines;
    *out = reinterpret_cast<VkPipeline>(++nextHandle);
    return VK_SUCCESS;
}
VkResult makeGraphics(VkDevice, VkPipelineCache, uint32_t count, const VkGraphicsPipelineCreateInfo *infos,
                      const VkAllocationCallbacks *, VkPipeline *out)
{
    assert(count == 1 && !infos->layout && infos->stageCount == 1);
    checkStage(infos->pStages[0]);
    ++pipelines;
    *out = reinterpret_cast<VkPipeline>(++nextHandle);
    return VK_SUCCESS;
}
void bindHeap(VkCommandBuffer cmd, const VkBindHeapInfoEXT *info)
{
    assert(cmd && native(info) && info->heapRange.address == 0xdef000 && info->heapRange.size == 65536);
    assert(info->reservedRangeOffset == 1024 && info->reservedRangeSize == 512);
    ++commands;
}
void pushData(VkCommandBuffer cmd, const VkPushDataInfoEXT *info)
{
    assert(cmd && native(info) && native(info->data.address) && info->offset == 8 && info->data.size == 12);
    assert(static_cast<const uint32_t *>(info->data.address)[2] == 0x1234567);
    ++commands;
}

#define MAKE(Name, Handle, Info, out_) VkResult Name(VkDevice, const Info *, const VkAllocationCallbacks *, Handle *out) \
    { *out = out_ reinterpret_cast<Handle>(++nextHandle); return VK_SUCCESS; }
MAKE(makeImage, VkImage, VkImageCreateInfo, image =)
MAKE(makeLayout, VkPipelineLayout, VkPipelineLayoutCreateInfo, layout =)
MAKE(makePool, VkCommandPool, VkCommandPoolCreateInfo, )
MAKE(makeFence, VkFence, VkFenceCreateInfo, )
#undef MAKE
VkResult allocate(VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out)
{
    *out = reinterpret_cast<VkDeviceMemory>(++nextHandle);
    return VK_SUCCESS;
}
VkResult map(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **out) { *out = mapped; return VK_SUCCESS; }
VkResult commandBuffers(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *out)
{
    *out = reinterpret_cast<VkCommandBuffer>(++nextHandle);
    return VK_SUCCESS;
}
VkResult signaled(VkDevice, VkFence) { return VK_SUCCESS; }
VkResult beginCommands(VkCommandBuffer, const VkCommandBufferBeginInfo *) { return VK_SUCCESS; }
VkResult idle(VkDevice) { return VK_SUCCESS; }
void bindPipeline(VkCommandBuffer, VkPipelineBindPoint, VkPipeline) { ++commands; }
void destroyed(VkDevice, uint64_t, const VkAllocationCallbacks *) {}
void unmapped(VkDevice, VkDeviceMemory) {}

PFN_vkVoidFunction resolve(VkDevice, const char *name)
{
#define FN(string, fn) if (!std::strcmp(name, string)) return reinterpret_cast<PFN_vkVoidFunction>(fn)
    FN("vkWriteResourceDescriptorsEXT", writeResources);
    FN("vkWriteSamplerDescriptorsEXT", writeSamplers);
    FN("vkCreateComputePipelines", makeCompute);
    FN("vkCreateGraphicsPipelines", makeGraphics);
    FN("vkCmdBindResourceHeapEXT", bindHeap);
    FN("vkCmdBindSamplerHeapEXT", bindHeap);
    FN("vkCmdPushDataEXT", pushData);
    FN("vkCreateImage", makeImage);
    FN("vkCreatePipelineLayout", makeLayout);
    FN("vkCreateCommandPool", makePool);
    FN("vkCreateFence", makeFence);
    FN("vkGetFenceStatus", signaled);
    FN("vkAllocateMemory", allocate);
    FN("vkMapMemory", map);
    FN("vkUnmapMemory", unmapped);
    FN("vkAllocateCommandBuffers", commandBuffers);
    FN("vkBeginCommandBuffer", beginCommands);
    FN("vkCmdBindPipeline", bindPipeline);
    FN("vkDeviceWaitIdle", idle);
    if (!std::strncmp(name, "vkDestroy", 9) || !std::strcmp(name, "vkFreeMemory")) return reinterpret_cast<PFN_vkVoidFunction>(destroyed);
    return nullptr;
}
PFN_vkVoidFunction instanceResolve(VkInstance, const char *name)
{
    FN("vkGetPhysicalDeviceDescriptorSizeEXT", sizeOf);
#undef FN
    return nullptr;
}

// Offers and enables what the driver has, as the display module does.
VkResult extensions(VkPhysicalDevice, const char *, uint32_t *count, VkExtensionProperties *out)
{
    constexpr VkExtensionProperties all[] = {{VK_KHR_MAINTENANCE_5_EXTENSION_NAME, 1}, {VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, 1}};
    if (out) std::copy(std::begin(all), std::end(all), out);
    *count = uint32_t(std::size(all));
    return VK_SUCCESS;
}
void features(VkPhysicalDevice, VkPhysicalDeviceFeatures2 *out)
{
    for (auto *next = static_cast<VkBaseOutStructure *>(out->pNext); next; next = next->pNext)
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT) {
            auto *heap = reinterpret_cast<VkPhysicalDeviceDescriptorHeapFeaturesEXT *>(next);
            heap->descriptorHeap = heap->descriptorHeapCaptureReplay = VK_TRUE;
        }
}

struct Guest {
    ReadyLinuxVulkan state;
    ReadyLinuxMemory memory{copyIn, copyOut, copyString};
    uint64_t physical = 0, device = 0;

    static ReadyLinuxTransfer card()
    {
        ReadyLinuxTransfer gpu{};
        gpu.resolve = resolve;
        gpu.memory.memoryTypeCount = 1;
        gpu.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        return gpu;
    }
    explicit Guest(const ReadyLinuxFeatures *profile)
        : state({}, instanceResolve, {}, card(), [](auto work) { return work(); }, {}, profile)
    {
        put(0, VkInstanceCreateInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO});
        assert(call(RVK_CreateInstance, {base, 0, base + 256}) == VK_SUCCESS);
        put(264, uint32_t(1));
        assert(call(RVK_EnumeratePhysicalDevices, {read<uint64_t>(256), base + 264, base + 272}) == VK_SUCCESS);
        physical = read<uint64_t>(272);
        VkDeviceQueueCreateInfo family{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        family.queueCount = 1;
        put(128, family);
        VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = at<VkDeviceQueueCreateInfo>(128);
        put(0, info);
        assert(call(RVK_CreateDevice, {physical, base, 0, base + 280}) == VK_SUCCESS);
        device = read<uint64_t>(280);
    }
    int32_t call(uint32_t op, std::initializer_list<uint64_t> args, uint64_t *first = nullptr)
    {
        ReadyLinuxMessage request{sizeof(request), READY_LINUX_VULKAN, -1, op};
        std::copy(args.begin(), args.end(), request.args);
        const auto status = state.dispatch(request, memory);
        if (first) *first = request.args[0];
        return status;
    }
    template<typename T> uint64_t create(uint32_t op, const T &info)
    {
        put(0, info);
        assert(call(op, {device, base, 0, base + 512}) == VK_SUCCESS);
        return read<uint64_t>(512);
    }
};

// Addresses of one test. Each record has a page of its own.
enum { Infos = 1024, Ranges = 2048, View = 3072, Usage = 3328, Texel = 3584, Address = 3712, Out = 4096, Chain = 8192, Code = 9216 };

void withoutTheExtension()
{
    Guest guest(nullptr);
    assert(guest.call(RVK_GetPhysicalDeviceDescriptorSizeEXT, {guest.physical, VK_DESCRIPTOR_TYPE_SAMPLER}) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(guest.call(RVK_WriteResourceDescriptorsEXT, {guest.device, 1, base + Infos, base + Ranges}) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(!writes);
}

void sizes(Guest &guest)
{
    uint64_t bytes = 0;
    assert(!guest.call(RVK_GetPhysicalDeviceDescriptorSizeEXT, {guest.physical, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, &bytes) && bytes == imageBytes);
    assert(!guest.call(RVK_GetPhysicalDeviceDescriptorSizeEXT, {guest.physical, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, &bytes) && bytes == bufferBytes);
    assert(guest.call(RVK_GetPhysicalDeviceDescriptorSizeEXT, {guest.physical, 0x12345}) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(guest.call(RVK_GetPhysicalDeviceDescriptorSizeEXT, {guest.device, VK_DESCRIPTOR_TYPE_SAMPLER}) < 0);
}

void resources(Guest &guest)
{
    VkImageCreateInfo picture{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    picture.format = VK_FORMAT_R8G8B8A8_UNORM;
    const auto id = guest.create(RVK_CreateImage, picture);
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, at<void>(Usage)};
    view.image = reinterpret_cast<VkImage>(id);
    view.format = VK_FORMAT_R8G8B8A8_UNORM;
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    put(View, view);
    put(Usage, usage);
    VkImageDescriptorInfoEXT described{VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT};
    described.pView = at<VkImageViewCreateInfo>(View);
    described.layout = VK_IMAGE_LAYOUT_GENERAL;
    put(View + 128, described);
    VkTexelBufferDescriptorInfoEXT texel{VK_STRUCTURE_TYPE_TEXEL_BUFFER_DESCRIPTOR_INFO_EXT};
    texel.format = VK_FORMAT_R32_UINT;
    texel.addressRange = {0xabc000, 4096};
    put(Texel, texel);
    put(Address, VkDeviceAddressRangeEXT{0x789000, 256});

    VkResourceDescriptorInfoEXT infos[4]{};
    for (auto &info : infos) info.sType = VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT;
    infos[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    infos[0].data.pImage = at<VkImageDescriptorInfoEXT>(View + 128);
    infos[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    infos[1].data.pTexelBuffer = at<VkTexelBufferDescriptorInfoEXT>(Texel);
    infos[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    infos[2].data.pAddressRange = at<VkDeviceAddressRangeEXT>(Address);
    infos[3].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; // a null descriptor
    put(Infos, infos);
    // Slots of 64 bytes. The guest keeps its own data behind the descriptor.
    VkHostAddressRangeEXT ranges[4];
    for (unsigned i = 0; i < 4; ++i) ranges[i] = {at<void>(Out + i * 64), 64};
    put(Ranges, ranges);
    std::memset(data + Out, 0xee, 256);
    const auto write = [&] { return guest.call(RVK_WriteResourceDescriptorsEXT, {guest.device, 4, base + Infos, base + Ranges}); };
    assert(write() == VK_SUCCESS && writes == 1);
    const size_t expected[] = {imageBytes, imageBytes, bufferBytes, imageBytes};
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned byte = 0; byte < 64; ++byte) assert(data[Out + i * 64 + byte] == (byte < expected[i] ? 0x40 + i : 0xee));

    // A driver that fails changes nothing, and neither does a bad record.
    std::memset(data + Out, 0xee, 256);
    const auto untouched = [&] { return std::all_of(data + Out, data + Out + 256, [](uint8_t byte) { return byte == 0xee; }); };
    writing = VK_ERROR_OUT_OF_HOST_MEMORY;
    assert(write() == VK_ERROR_OUT_OF_HOST_MEMORY && writes == 2 && untouched());
    writing = VK_SUCCESS;
    ranges[2].size = bufferBytes - 1;
    put(Ranges, ranges);
    assert(write() == VK_ERROR_VALIDATION_FAILED_EXT && writes == 2 && untouched());
    ranges[2].size = 64;
    put(Ranges, ranges);
    // With a YCbCr conversion the driver would write one descriptor per plane.
    put(Usage, VkSamplerYcbcrConversionInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO});
    assert(write() == VK_ERROR_FEATURE_NOT_PRESENT && writes == 2 && untouched());
    put(Usage, usage);
    view.image = reinterpret_cast<VkImage>(id + 1000);
    put(View, view);
    assert(write() == VK_ERROR_VALIDATION_FAILED_EXT && writes == 2 && untouched());
    infos[0].type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    put(Infos, infos);
    assert(write() == VK_ERROR_FEATURE_NOT_PRESENT && writes == 2 && untouched());
    assert(guest.call(RVK_WriteResourceDescriptorsEXT, {guest.device, 0, base + Infos, base + Ranges}) < 0);
    assert(guest.call(RVK_DestroyImage, {guest.device, id}) == VK_SUCCESS);
}

VkSamplerCreateInfo sampler(float lod, const void *next = nullptr)
{
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, next};
    info.maxLod = lod;
    return info;
}

void samplers(Guest &guest)
{
    VkSamplerReductionModeCreateInfo mode{VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO};
    mode.reductionMode = VK_SAMPLER_REDUCTION_MODE_MIN;
    put(Usage, mode);
    const VkSamplerCreateInfo infos[] = {sampler(3.f), sampler(5.f, at<void>(Usage))};
    put(Infos, infos);
    const VkHostAddressRangeEXT ranges[] = {{at<void>(Out), 40}, {at<void>(Out + 40), 40}};
    put(Ranges, ranges);
    std::memset(data + Out, 0xee, 128);
    const auto before = writes;
    assert(guest.call(RVK_WriteSamplerDescriptorsEXT, {guest.device, 2, base + Infos, base + Ranges}) == VK_SUCCESS);
    assert(writes == before + 1 && data[Out + 31] == 0x60 && data[Out + 32] == 0xee && data[Out + 40] == 0x61 && data[Out + 72] == 0xee);
}

// The shader code follows the stage, and the mapping follows the code, which
// is where the pipelines built into DXVK have it.
VkPipelineShaderStageCreateInfo stage(VkDescriptorMappingSourceEXT second = VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT)
{
    put(Code, std::array<uint32_t, 8>{0x07230203, 0x10600, 0, 1, 0, 0x3000e, 0, 1});
    put(Usage, sampler(3.f));
    VkDescriptorSetAndBindingMappingEXT list[2]{};
    for (auto &one : list) one.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT;
    list[0].source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT;
    list[0].sourceData.pushIndex.heapOffset = 64;
    list[0].sourceData.pushIndex.pEmbeddedSampler = at<VkSamplerCreateInfo>(Usage);
    list[0].sourceData.pushIndex.samplerHeapArrayStride = 32;
    list[1].source = second;
    list[1].sourceData.pushAddressOffset = 24;
    put(Chain + 512, list);
    VkShaderDescriptorSetAndBindingMappingInfoEXT mapping{VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT};
    mapping.mappingCount = 2;
    mapping.pMappings = at<VkDescriptorSetAndBindingMappingEXT>(Chain + 512);
    put(Chain + 256, mapping);
    VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, at<void>(Chain + 256)};
    module.codeSize = 32;
    module.pCode = at<uint32_t>(Code);
    put(Chain, module);
    put(Chain + 1000, std::array<char, 5>{"main"});
    VkPipelineShaderStageCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, at<void>(Chain)};
    info.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.pName = at<char>(Chain + 1000);
    return info;
}

uint64_t heapPipelines(Guest &guest)
{
    VkPipelineCreateFlags2CreateInfoKHR flags{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR};
    flags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
    put(View, flags);
    VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, at<void>(View)};
    compute.stage = stage();
    put(Infos, compute);
    const auto make = [&](uint32_t op) { return guest.call(op, {guest.device, 0, 1, base + Infos, 0, base + Out}); };
    assert(make(RVK_CreateComputePipelines) == VK_SUCCESS && pipelines == 1);
    const auto id = read<uint64_t>(Out);
    // Only a pipeline that reads heaps goes without a layout.
    compute.pNext = nullptr;
    put(Infos, compute);
    assert(make(RVK_CreateComputePipelines) == VK_ERROR_VALIDATION_FAILED_EXT && pipelines == 1);
    compute.pNext = at<void>(View);
    compute.stage = stage(VK_DESCRIPTOR_MAPPING_SOURCE_SHADER_RECORD_DATA_EXT);
    put(Infos, compute);
    assert(make(RVK_CreateComputePipelines) == VK_ERROR_FEATURE_NOT_PRESENT && pipelines == 1);

    put(Texel, stage());
    VkGraphicsPipelineCreateInfo graphics{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, at<void>(View)};
    graphics.stageCount = 1;
    graphics.pStages = at<VkPipelineShaderStageCreateInfo>(Texel);
    put(Infos, graphics);
    assert(make(RVK_CreateGraphicsPipelines) == VK_SUCCESS && pipelines == 2);
    assert(guest.call(RVK_DestroyPipeline, {guest.device, read<uint64_t>(Out)}) == VK_SUCCESS);
    return id;
}

void recording(Guest &guest, uint64_t pipeline)
{
    const auto pool = guest.create(RVK_CreateCommandPool, VkCommandPoolCreateInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO});
    VkCommandBufferAllocateInfo request{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    request.commandPool = reinterpret_cast<VkCommandPool>(pool);
    request.commandBufferCount = 1;
    put(0, request);
    assert(guest.call(RVK_AllocateCommandBuffers, {guest.device, base, base + 512}) == VK_SUCCESS);
    const auto cmd = read<uint64_t>(512);
    put(0, VkCommandBufferBeginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO});
    assert(!guest.call(RVK_BeginCommandBuffer, {cmd, base}));
    VkBindHeapInfoEXT heap{VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT, nullptr, {0xdef000, 65536}, 1024, 512};
    put(Infos, heap);
    assert(guest.call(RVK_CmdBindResourceHeapEXT, {cmd, base + Infos}) == VK_SUCCESS);
    assert(guest.call(RVK_CmdBindSamplerHeapEXT, {cmd, base + Infos}) == VK_SUCCESS && commands == 2);
    put(Out, std::array<uint32_t, 3>{1, 2, 0x1234567});
    VkPushDataInfoEXT push{VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, nullptr, 8, {at<void>(Out), 12}};
    put(Infos, push);
    assert(guest.call(RVK_CmdPushDataEXT, {cmd, base + Infos}) == VK_SUCCESS && commands == 3);

    // Shaders write through addresses that no command names. From the first
    // pipeline that reads heaps, every fence compares the whole mapping.
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = sizeof(mapped);
    const auto memory = guest.create(RVK_AllocateMemory, allocation);
    const auto fence = guest.create(RVK_CreateFence, VkFenceCreateInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO});
    constexpr uint64_t view = 12288;
    assert(guest.call(RVK_MapMemory, {guest.device, memory, 0, VK_WHOLE_SIZE, 0, base + view}) == VK_SUCCESS);
    mapped[100] = 0x5a;
    assert(guest.call(RVK_GetFenceStatus, {guest.device, fence}) == VK_SUCCESS && data[view + 100] == 0);
    assert(guest.call(RVK_CmdBindPipeline, {cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline}) == VK_SUCCESS);
    assert(guest.call(RVK_GetFenceStatus, {guest.device, fence}) == VK_SUCCESS && data[view + 100] == 0x5a);

    push.data.address = at<void>(sizeof(data));
    put(Infos, push);
    assert(guest.call(RVK_CmdPushDataEXT, {cmd, base + Infos}) < 0 && commands == 4);
}
}

int main()
{
    withoutTheExtension();
    VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    {
        // Where the guest's devices share one native device, nobody hears of heaps.
        ReadyLinuxFeatures shared;
        assert(shared.prepare({}, extensions, features, device) == VK_SUCCESS);
        assert(shared.supports(VK_KHR_MAINTENANCE_5_EXTENSION_NAME) && !shared.supports(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME));
        assert(!shared.heap.descriptorHeap && device.enabledExtensionCount == 1);
        device = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    }
    ReadyLinuxFeatures offered;
    offered.heaps = true;
    assert(offered.prepare({}, extensions, features, device) == VK_SUCCESS);
    assert(offered.supports(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME) && offered.heap.descriptorHeap);
    assert(!offered.heap.descriptorHeapCaptureReplay && !offered.supports(VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME));
    Guest guest(&offered);
    VkPhysicalDeviceDescriptorHeapFeaturesEXT heap{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT};
    put(Infos, heap);
    put(0, VkPhysicalDeviceFeatures2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, at<void>(Infos)});
    assert(guest.call(RVK_GetPhysicalDeviceFeatures2, {guest.physical, base}) == VK_SUCCESS);
    heap = read<VkPhysicalDeviceDescriptorHeapFeaturesEXT>(Infos);
    assert(heap.descriptorHeap && !heap.descriptorHeapCaptureReplay);
    sizes(guest);
    resources(guest);
    samplers(guest);
    recording(guest, heapPipelines(guest));
    std::puts("descriptor heap decoder ok");
}
