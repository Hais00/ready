/* SPDX-License-Identifier: GPL-3.0-only
 * The work a driver is given by elf_aot_radv.c (RADV on a made-up card in the same program) and by elf_aot_client.c (the
 * vendor's driver through the client library and an owner): pipelines from SPIR-V and command buffers, from several
 * threads that signals and other work interrupt all the time. For each pipeline the machine code the driver made is
 * digested, for each command buffer what the card got, where that can be seen. The same work is done with the libraries
 * translated ahead of time and with the ordinary loader, and the two lists must be equal.
 *
 * JOBS has one pipeline per line, paths from DIRECTORY:
 *   C name shader.spv    -             set:binding:type:count,...|-   -        -
 *   G name vertex.spv    fragment.spv|-  the same                     f4f4u1|- location:f3,...|-
 *   S name vert=vertex.spv,tesc=control.spv,...  -  the same as G: any stages of a graphics pipeline
 *   R name rgen=raygen.spv,rmiss=miss.spv,...    -  the same as C: a ray tracing pipeline
 * The last two are the colour formats and the vertex attributes: f, u or i and the number of components. A pipeline
 * with a stage the card does not have is "unsupported". Command buffers use the S pipelines named draw-* and the C ones
 * named compute-*; without them none is recorded.
 *
 * Who includes this has: get, instance, device, physical, queues, families, failures, FAIL, OK, VK, memory_type, new_pool,
 * allocate, and sent_open and sent_close around a submission. */
#include <CommonCrypto/CommonDigest.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>

/* --- interruptions ------------------------------------------------------------------------------------------------- */
static atomic_ulong interruptions;
static void interrupted(int number)
{
    (void)number;
    atomic_fetch_add_explicit(&interruptions, 1, memory_order_relaxed);
#ifndef LEGACY_X18
    __asm__ volatile("mov x18, #0x5a5a" ::: "memory"); /* as any Darwin code may leave it */
#endif
}
static atomic_bool pestering;
static unsigned storm = 50; /* µs between two signals to each worker; every other time the process gets one too. 0: none, for the time alone */
static struct { pthread_t threads[16]; unsigned count; } workers;
static void *pester(void *unused)
{
    (void)unused;
    while (atomic_load(&pestering)) {
        for (unsigned i = 0; i < workers.count; ++i) (void)pthread_kill(workers.threads[i], SIGUSR1);
        usleep(storm);
    }
    return NULL;
}
/* Takes the workers off their cores: short bursts of work, more of them than the Mac has cores. */
enum { CROWD = 12 };
static void *crowd(void *seed)
{
    unsigned state = (unsigned)(uintptr_t)seed | 1;
    while (atomic_load(&pestering)) {
        const uint64_t until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (state = state * 1103515245 + 12345, state >> 16) % 300000;
        while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < until) {}
        if (state >> 8 & 1) usleep(state >> 20 & 0xff); else sched_yield();
    }
    return NULL;
}

/* --- the device ---------------------------------------------------------------------------------------------------- */
static bool has_mesh, has_rays; /* wanted by a job at first, then also there */
static bool full_device(void)
{
    const bool want_mesh = has_mesh, want_rays = has_rays;
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    const VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    if (((PFN_vkCreateInstance)get(NULL, "vkCreateInstance"))(&ci, NULL, &instance)) return false;
    uint32_t count = 1;
    VK(vkEnumeratePhysicalDevices)(instance, &count, &physical);
    if (!count) return false;
    static VkPhysicalDeviceMeshShaderFeaturesEXT mesh = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    static VkPhysicalDeviceAccelerationStructureFeaturesKHR as = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &mesh};
    static VkPhysicalDeviceRayTracingPipelineFeaturesKHR rt = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR, .pNext = &as};
    static VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR ex = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, .pNext = &rt};
    static VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR bary = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR, .pNext = &ex};
    static VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR mr = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR, .pNext = &bary};
    static VkPhysicalDeviceShaderQuadControlFeaturesKHR qc = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR, .pNext = &mr};
    static VkPhysicalDeviceVulkan13Features v13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &qc};
    static VkPhysicalDeviceVulkan12Features v12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &v13};
    static VkPhysicalDeviceVulkan11Features v11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &v12};
    static VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &v11};
    VK(vkGetPhysicalDeviceFeatures2)(physical, &f);
    v12.bufferDeviceAddressCaptureReplay = 0;
    mesh.primitiveFragmentShadingRateMeshShader = mesh.multiviewMeshShader = 0; /* they need features left out here */
    has_mesh = want_mesh && mesh.taskShader && mesh.meshShader;
    has_rays = want_rays && rt.rayTracingPipeline && as.accelerationStructure;
    if (!has_mesh) memset(&mesh.taskShader, 0, sizeof(mesh) - offsetof(__typeof__(mesh), taskShader));
    if (!has_rays) {
        memset(&rt.rayTracingPipeline, 0, sizeof(rt) - offsetof(__typeof__(rt), rayTracingPipeline));
        memset(&as.accelerationStructure, 0, sizeof(as) - offsetof(__typeof__(as), accelerationStructure));
    }
    static const char *const wanted[] = {"VK_KHR_pipeline_executable_properties", "VK_KHR_fragment_shader_barycentric",
                                         "VK_KHR_shader_maximal_reconvergence", "VK_KHR_shader_quad_control", "VK_EXT_mesh_shader",
                                         "VK_KHR_deferred_host_operations", "VK_KHR_acceleration_structure", "VK_KHR_ray_tracing_pipeline"};
    enum { MESH = 4, RAYS = 5, WANTED = sizeof(wanted) / sizeof(*wanted) };
    const char *names[WANTED]; uint32_t used = 0, total = 0;
    VK(vkEnumerateDeviceExtensionProperties)(physical, NULL, &total, NULL);
    VkExtensionProperties *have = calloc(total, sizeof(*have));
    VK(vkEnumerateDeviceExtensionProperties)(physical, NULL, &total, have);
    for (unsigned i = 0; i < (has_rays ? WANTED : RAYS); ++i) for (uint32_t j = 0; j < total && (i != MESH || has_mesh); ++j) if (!strcmp(wanted[i], have[j].extensionName)) { names[used++] = wanted[i]; break; }
    free(have);
    const float priority = 1;
    const VkDeviceQueueCreateInfo q = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
    const VkDeviceCreateInfo d = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                                  .enabledExtensionCount = used, .ppEnabledExtensionNames = names};
    const VkResult r = VK(vkCreateDevice)(physical, &d, NULL, &device);
    if (r) FAIL("device %d", r);
    else VK(vkGetDeviceQueue)(device, families[0] = 0, 0, &queues[0]);
    return !r;
}

/* --- one pipeline ---------------------------------------------------------------------------------------------------- */
enum { STAGES = 6 };
struct code { char name[256]; uint32_t *words; size_t bytes; };
struct job {
    char kind, name[80], first[512], second[160], sets[2048], colors[32], attributes[512], result[CC_SHA256_DIGEST_LENGTH * 2 + 1], expected[CC_SHA256_DIGEST_LENGTH * 2 + 1];
    unsigned stages; VkShaderStageFlagBits stage[STAGES]; unsigned code[STAGES]; /* places in `codes` */
};
static struct code *codes; static unsigned code_count;

/* Read before the clock starts. */
static bool read_code(const char *directory, const char *name, unsigned *place)
{
    for (*place = 0; *place < code_count; ++*place) if (!strcmp(codes[*place].name, name)) return true;
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", *name == '/' ? "" : directory, name);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    codes = realloc(codes, (code_count + 1) * sizeof(*codes));
    struct code *c = &codes[code_count++];
    snprintf(c->name, sizeof(c->name), "%s", name);
    fseek(f, 0, SEEK_END);
    c->bytes = (size_t)ftell(f);
    rewind(f);
    c->words = malloc(c->bytes + 4);
    const bool good = c->bytes && c->bytes % 4 == 0 && fread(c->words, 1, c->bytes, f) == c->bytes;
    fclose(f);
    return good;
}
static bool stages_of(struct job *j, const char *directory)
{
    static const struct { const char *name; VkShaderStageFlagBits bit; } known[] = {
        {"vert", VK_SHADER_STAGE_VERTEX_BIT}, {"tesc", VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT}, {"tese", VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT},
        {"geom", VK_SHADER_STAGE_GEOMETRY_BIT}, {"frag", VK_SHADER_STAGE_FRAGMENT_BIT}, {"task", VK_SHADER_STAGE_TASK_BIT_EXT}, {"mesh", VK_SHADER_STAGE_MESH_BIT_EXT},
        {"rgen", VK_SHADER_STAGE_RAYGEN_BIT_KHR}, {"rmiss", VK_SHADER_STAGE_MISS_BIT_KHR}, {"rchit", VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR},
        {"rahit", VK_SHADER_STAGE_ANY_HIT_BIT_KHR}, {"rint", VK_SHADER_STAGE_INTERSECTION_BIT_KHR}, {"rcall", VK_SHADER_STAGE_CALLABLE_BIT_KHR}};
    if (j->kind == 'C' || j->kind == 'G') {
        j->stage[0] = j->kind == 'C' ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        j->stage[1] = VK_SHADER_STAGE_FRAGMENT_BIT;
        j->stages = *j->second == '-' ? 1 : 2;
        return read_code(directory, j->first, &j->code[0]) && (j->stages == 1 || read_code(directory, j->second, &j->code[1]));
    }
    char list[sizeof(j->first)], *rest = list;
    strcpy(list, j->first);
    for (char *item; (item = strsep(&rest, ",")) && j->stages < STAGES; ++j->stages) {
        char *file = strchr(item, '=');
        if (!file) return false;
        *file++ = 0;
        for (unsigned i = 0; i < sizeof(known) / sizeof(*known); ++i) if (!strcmp(item, known[i].name)) j->stage[j->stages] = known[i].bit;
        if (!j->stage[j->stages] || !read_code(directory, file, &j->code[j->stages])) return false;
    }
    return (j->kind == 'S' || j->kind == 'R') && j->stages;
}

static VkShaderModule shader(unsigned place)
{
    const VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = codes[place].bytes, .pCode = codes[place].words};
    VkShaderModule m = VK_NULL_HANDLE;
    return VK(vkCreateShaderModule)(device, &ci, NULL, &m) ? VK_NULL_HANDLE : m;
}
static VkFormat format(const char *o, bool attribute)
{
    static const VkFormat f[] = {VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT},
        wide[] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT},
        u[] = {VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_UINT},
        s[] = {VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32G32B32A32_SINT};
    const unsigned n = (unsigned)(o[1] - '1') & 3;
    return o[0] == 'f' ? (attribute ? wide[n] : f[n]) : o[0] == 'u' ? u[n] : o[0] == 'i' ? s[n] : VK_FORMAT_UNDEFINED;
}
/* The renderer's shape: set 1 is one large table of each type, the others hold what the shader names. */
static VkPipelineLayout layout(const char *text, VkDescriptorSetLayout *sets, unsigned *top)
{
    VkDescriptorSetLayoutBinding *b[4];
    unsigned n[4] = {0};
    for (unsigned i = 0; i < 4; ++i) b[i] = calloc(512, sizeof(**b));
    static const struct { VkDescriptorType type; unsigned count; } arrays[] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 65536}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 65536}, {VK_DESCRIPTOR_TYPE_SAMPLER, 4000}, {VK_DESCRIPTOR_TYPE_SAMPLER, 4000},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 4000}, {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 65536}, {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 65536}};
    for (unsigned i = 0; i < 7; ++i) b[1][n[1]++] = (VkDescriptorSetLayoutBinding){i, arrays[i].type, arrays[i].count, VK_SHADER_STAGE_ALL, NULL};
    *top = 2;
    for (const char *t = text; t && *t != '-'; t = strchr(t, ',') ? strchr(t, ',') + 1 : NULL) {
        unsigned s, at, type, count;
        if (sscanf(t, "%u:%u:%u:%u", &s, &at, &type, &count) != 4 || s == 1 || s > 3 || n[s] == 512) continue;
        if (s + 1 > *top) *top = s + 1;
        b[s][n[s]++] = (VkDescriptorSetLayoutBinding){at, (VkDescriptorType)type, count ? count : 1, VK_SHADER_STAGE_ALL, NULL};
    }
    VkDescriptorBindingFlags *flags = calloc(512, sizeof(*flags));
    bool good = true;
    for (unsigned s = 0; s < *top; ++s) {
        for (unsigned i = 0; i < n[s]; ++i) flags[i] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | (s == 1 ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT : 0);
        const VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = n[s], .pBindingFlags = flags};
        const VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &fi,
            .flags = s == 1 ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT : 0, .bindingCount = n[s], .pBindings = b[s]};
        good = good && !VK(vkCreateDescriptorSetLayout)(device, &ci, NULL, &sets[s]);
    }
    const VkPushConstantRange push = {VK_SHADER_STAGE_ALL, 0, 256};
    const VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = *top, .pSetLayouts = sets, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    VkPipelineLayout l = VK_NULL_HANDLE;
    good = good && !VK(vkCreatePipelineLayout)(device, &ci, NULL, &l);
    for (unsigned i = 0; i < 4; ++i) free(b[i]);
    free(flags);
    return good ? l : VK_NULL_HANDLE;
}
/* One group for each shader; what happens at a hit is one group together. */
static VkResult create_rays(const struct job *j, VkPipelineCreateFlags flags, VkPipelineLayout l, VkPipelineCache cache, const VkPipelineShaderStageCreateInfo *stages, VkPipeline *p)
{
    VkRayTracingShaderGroupCreateInfoKHR group[STAGES + 1], hit = {.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
        .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR, .generalShader = VK_SHADER_UNUSED_KHR, .closestHitShader = VK_SHADER_UNUSED_KHR,
        .anyHitShader = VK_SHADER_UNUSED_KHR, .intersectionShader = VK_SHADER_UNUSED_KHR};
    const VkRayTracingShaderGroupCreateInfoKHR empty = hit;
    uint32_t groups = 0;
    bool any = false;
    for (uint32_t i = 0; i < j->stages; ++i) switch (j->stage[i]) {
    case VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR: hit.closestHitShader = i; any = true; break;
    case VK_SHADER_STAGE_ANY_HIT_BIT_KHR: hit.anyHitShader = i; any = true; break;
    case VK_SHADER_STAGE_INTERSECTION_BIT_KHR: hit.intersectionShader = i; hit.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR; any = true; break;
    default: group[groups] = empty; group[groups].type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR; group[groups++].generalShader = i;
    }
    if (any) group[groups++] = hit;
    const VkRayTracingPipelineCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR, .flags = flags, .stageCount = j->stages, .pStages = stages,
        .groupCount = groups, .pGroups = group, .maxPipelineRayRecursionDepth = 1, .layout = l};
    return VK(vkCreateRayTracingPipelinesKHR)(device, VK_NULL_HANDLE, cache, 1, &ci, NULL, p);
}
static VkResult create(const struct job *j, VkPipelineCreateFlags flags, VkPipelineLayout l, VkPipelineCache cache, const VkShaderModule *m, VkPipeline *p)
{
    VkPipelineShaderStageCreateInfo stages[STAGES];
    bool mesh = false, tessellated = false;
    for (unsigned i = 0; i < j->stages; ++i) {
        stages[i] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = j->stage[i], .module = m[i], .pName = "main"};
        mesh = mesh || j->stage[i] == VK_SHADER_STAGE_MESH_BIT_EXT;
        tessellated = tessellated || j->stage[i] == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
    }
    if (j->kind == 'R') return create_rays(j, flags, l, cache, stages, p);
    if (j->kind == 'C') {
        const VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .flags = flags, .layout = l, .stage = stages[0]};
        return VK(vkCreateComputePipelines)(device, cache, 1, &ci, NULL, p);
    }
    VkFormat formats[8]; VkPipelineColorBlendAttachmentState blend[8] = {0}; unsigned colors = 0;
    for (const char *o = j->colors; *o && o[1] && colors < 8; o += 2, ++colors) { formats[colors] = format(o, false); blend[colors].colorWriteMask = 15; }
    const VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = colors, .pColorAttachmentFormats = formats,
        .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT, .stencilAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT};
    VkVertexInputAttributeDescription attribute[32]; VkVertexInputBindingDescription binding[32]; unsigned nv = 0;
    for (const char *t = j->attributes; t && *t != '-' && nv < 32; t = strchr(t, ',') ? strchr(t, ',') + 1 : NULL) {
        unsigned place; char type[3] = {0};
        if (sscanf(t, "%u:%2s", &place, type) != 2) continue;
        attribute[nv] = (VkVertexInputAttributeDescription){place, place, format(type, true), 0};
        binding[nv++] = (VkVertexInputBindingDescription){place, 16, VK_VERTEX_INPUT_RATE_VERTEX};
    }
    const VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = nv, .pVertexBindingDescriptions = binding,
        .vertexAttributeDescriptionCount = nv, .pVertexAttributeDescriptions = attribute};
    const VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = tessellated ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkPipelineTessellationStateCreateInfo ts = {.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, .patchControlPoints = 3};
    const VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
    const VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = 1, .depthWriteEnable = 1, .depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL};
    const VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = colors, .pAttachments = blend};
    const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dynamic};
    const VkGraphicsPipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering, .flags = flags, .layout = l,
        .stageCount = j->stages, .pStages = stages, .pVertexInputState = mesh ? NULL : &vi, .pInputAssemblyState = mesh ? NULL : &ia,
        .pTessellationState = tessellated ? &ts : NULL, .pViewportState = &vp,
        .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy};
    return VK(vkCreateGraphicsPipelines)(device, cache, 1, &ci, NULL, p);
}

static void hex(const unsigned char *digest, char *text) { for (unsigned i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) snprintf(text + i * 2, 3, "%02x", digest[i]); }
static atomic_ulong code_bytes, text_bytes;
/* A driver that writes times into its binaries: they go to this directory, one file for each time a job is done, and are
 * compared outside (test_elf_aot.py). The result says only that there is one. */
static const char *binaries;
static void keep(const struct job *j, const void *data, size_t bytes, unsigned time)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.%u", binaries, j->name, time);
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(data, 1, bytes, f) != bytes) FAIL("%s cannot be written", path);
    if (f) fclose(f);
}
/* The driver's binary of the pipeline (the contents of a cache that holds it alone) and, compiled again, its listing.
 * RADV has one object for equal machine code, with the listing of the pipeline that came first: while another thread has
 * a pipeline of another source but the same code, that one's NIR would be read. So only a thread alone reads all of it,
 * several read the assembly. */
static bool alone;
static bool supported(const struct job *j)
{
    for (unsigned i = 0; i < j->stages; ++i) if (j->stage[i] == VK_SHADER_STAGE_MESH_BIT_EXT && !has_mesh) return false;
    return j->kind != 'R' || has_rays;
}
/* All that is digested, to look at it when the digest is not the expected one. */
struct output { char *data; size_t bytes, room; };
static void collect(CC_SHA256_CTX *sum, struct output *o, const void *data, size_t bytes)
{
    CC_SHA256_Update(sum, data, (CC_LONG)bytes);
    if (o->bytes + bytes > o->room) o->data = realloc(o->data, o->room = (o->bytes + bytes) * 2);
    memcpy(o->data + o->bytes, data, bytes);
    o->bytes += bytes;
}
static const char *odd; /* a directory for what is not as expected */
static void compile(const struct job *j, unsigned time, char result[static CC_SHA256_DIGEST_LENGTH * 2 + 1])
{
    if (!supported(j)) { strcpy(result, "unsupported"); return; }
    CC_SHA256_CTX sum;
    CC_SHA256_Init(&sum);
    struct output all = {0};
    VkDescriptorSetLayout sets[4] = {0}; unsigned top = 0;
    const VkPipelineLayout l = layout(j->sets, sets, &top);
    VkShaderModule m[STAGES] = {0};
    bool good = l != VK_NULL_HANDLE;
    for (unsigned i = 0; i < j->stages; ++i) good = (m[i] = shader(j->code[i])) && good;
    VkPipelineCache cache = VK_NULL_HANDLE;
    const VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    VkPipeline p = VK_NULL_HANDLE, listed = VK_NULL_HANDLE;
    size_t bytes = 0;
    if (!good || VK(vkCreatePipelineCache)(device, &ci, NULL, &cache)) { strcpy(result, "not made"); return; }
    VkResult r = create(j, 0, l, cache, m, &p);
    if (!r) r = VK(vkGetPipelineCacheData)(device, cache, &bytes, NULL);
    void *data = malloc(bytes + 1);
    if (!r) r = VK(vkGetPipelineCacheData)(device, cache, &bytes, data);
    if (binaries && !r) keep(j, data, bytes, time); else collect(&sum, &all, data, bytes);
    atomic_fetch_add(&code_bytes, bytes);
    free(data);
    if (!r) r = create(j, VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR, l, VK_NULL_HANDLE, m, &listed);
    if (!r) {
        const VkPipelineInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = listed};
        uint32_t executables = 0;
        VK(vkGetPipelineExecutablePropertiesKHR)(device, &pi, &executables, NULL);
        for (uint32_t e = 0; e < executables; ++e) {
            const VkPipelineExecutableInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = listed, .executableIndex = e};
            VkPipelineExecutableInternalRepresentationKHR text[8]; uint32_t k = 8;
            memset(text, 0, sizeof(text));
            for (unsigned i = 0; i < 8; ++i) text[i].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR;
            VK(vkGetPipelineExecutableInternalRepresentationsKHR)(device, &info, &k, text);
            for (uint32_t i = 0; i < k; ++i) text[i].pData = calloc(1, text[i].dataSize + 1);
            VK(vkGetPipelineExecutableInternalRepresentationsKHR)(device, &info, &k, text);
            for (uint32_t i = 0; i < k; ++i) {
                if (alone || strstr(text[i].name, "Assembly")) collect(&sum, &all, text[i].pData, strnlen(text[i].pData, text[i].dataSize));
                atomic_fetch_add(&text_bytes, text[i].dataSize);
                free(text[i].pData);
            }
        }
    }
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &sum);
    if (r) snprintf(result, sizeof(j->result), "error %d", r); else hex(digest, result);
    if (odd && *j->expected && strcmp(result, j->expected)) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s.%u", odd, j->name, time);
        FILE *f = fopen(path, "wb");
        if (f) { (void)fwrite(all.data, 1, all.bytes, f); fclose(f); }
    }
    free(all.data);
    VK(vkDestroyPipeline)(device, p, NULL); VK(vkDestroyPipeline)(device, listed, NULL);
    VK(vkDestroyPipelineCache)(device, cache, NULL); VK(vkDestroyPipelineLayout)(device, l, NULL);
    for (unsigned i = 0; i < top; ++i) VK(vkDestroyDescriptorSetLayout)(device, sets[i], NULL);
    for (unsigned i = 0; i < j->stages; ++i) VK(vkDestroyShaderModule)(device, m[i], NULL);
}

static struct job *work; static unsigned amount;

/* --- command buffers ------------------------------------------------------------------------------------------------- */
enum { SIDE = 256, LEVELS = 4, DRAWS = 400, BUFFERS = 8, SETS = 16, PIPELINES = 8, MEMORY = 1 << 20 };
#define CALLS(X) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) \
    X(vkCmdPushConstants) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDrawIndirect) X(vkCmdDrawIndexedIndirect) \
    X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) X(vkCmdClearAttachments) X(vkCmdPipelineBarrier) X(vkCmdDispatch) \
    X(vkCmdDispatchIndirect) X(vkCmdCopyBuffer) X(vkCmdFillBuffer) X(vkCmdUpdateBuffer) X(vkCmdBlitImage) X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) \
    X(vkCmdClearColorImage) X(vkCmdCopyQueryPoolResults) X(vkUpdateDescriptorSets) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkQueueWaitIdle)
static struct {
#define X(name) PFN_##name name;
    CALLS(X)
#undef X
    VkPipeline draw[PIPELINES], compute[PIPELINES];
    unsigned draws, computes;
    VkDescriptorSetLayout sets[4];
    VkPipelineLayout layout;
    VkSampler sampler;
} cmd;
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_ulong recorded, drawn, differences;
static const char resources[] = "0:0:6:1,0:1:7:1,0:2:1:1"; /* those of elf_aot_stages.glsl */

/* What one thread records with: nothing of it is shared but the pipelines and the queue. */
struct recorder {
    VkBuffer buffer; VkImage color, depth; VkImageView color_view, depth_view; VkDeviceMemory memory[3];
    VkDescriptorPool descriptors; VkDescriptorSet sets[SETS]; VkQueryPool queries[2];
    VkCommandPool pool; VkCommandBuffer buffers[BUFFERS];
    unsigned char packets[BUFFERS][CC_SHA256_DIGEST_LENGTH];
};
static VkDeviceMemory memory_for(VkMemoryRequirements need, VkMemoryPropertyFlags wanted)
{
    const VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size, .memoryTypeIndex = memory_type(need.memoryTypeBits, wanted)};
    VkDeviceMemory m = VK_NULL_HANDLE;
    OK(VK(vkAllocateMemory)(device, &ai, NULL, &m));
    return m;
}
static VkImageView target(VkImage *image, VkDeviceMemory *memory, bool color)
{
    const VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = color ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_D32_SFLOAT_S8_UINT,
        .extent = {SIDE, SIDE, 1}, .mipLevels = color ? LEVELS : 1, .arrayLayers = 2, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT};
    OK(VK(vkCreateImage)(device, &ii, NULL, image));
    VkMemoryRequirements need;
    VK(vkGetImageMemoryRequirements)(device, *image, &need);
    OK(VK(vkBindImageMemory)(device, *image, *memory = memory_for(need, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0));
    const VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ii.format,
        .subresourceRange = {color ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1}};
    VkImageView view = VK_NULL_HANDLE;
    OK(VK(vkCreateImageView)(device, &vi, NULL, &view));
    return view;
}
static struct recorder *new_recorder(void)
{
    struct recorder *r = calloc(1, sizeof(*r));
    const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = MEMORY, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    OK(VK(vkCreateBuffer)(device, &bi, NULL, &r->buffer));
    VkMemoryRequirements need;
    VK(vkGetBufferMemoryRequirements)(device, r->buffer, &need);
    OK(VK(vkBindBufferMemory)(device, r->buffer, r->memory[0] = memory_for(need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT), 0));
    void *view = NULL;
    OK(VK(vkMapMemory)(device, r->memory[0], 0, VK_WHOLE_SIZE, 0, &view));
    if (view) memset(view, 0, MEMORY);
    r->color_view = target(&r->color, &r->memory[1], true);
    r->depth_view = target(&r->depth, &r->memory[2], false);
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, SETS}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SETS}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, SETS}};
    const VkDescriptorPoolCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = SETS, .poolSizeCount = 3, .pPoolSizes = sizes};
    OK(VK(vkCreateDescriptorPool)(device, &di, NULL, &r->descriptors));
    VkDescriptorSetLayout same[SETS];
    for (unsigned i = 0; i < SETS; ++i) same[i] = cmd.sets[0];
    const VkDescriptorSetAllocateInfo da = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = r->descriptors, .descriptorSetCount = SETS, .pSetLayouts = same};
    OK(VK(vkAllocateDescriptorSets)(device, &da, r->sets));
    for (unsigned i = 0; i < 2; ++i) {
        const VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = i ? VK_QUERY_TYPE_TIMESTAMP : VK_QUERY_TYPE_OCCLUSION, .queryCount = DRAWS};
        OK(VK(vkCreateQueryPool)(device, &qi, NULL, &r->queries[i]));
    }
    r->pool = new_pool(0);
    allocate(r->pool, false, BUFFERS, r->buffers);
    return r;
}
static void image_moves(VkCommandBuffer c, VkImage image, VkImageAspectFlags aspect, uint32_t level, uint32_t levels, VkImageLayout from, VkImageLayout to)
{
    const VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .oldLayout = from, .newLayout = to, .image = image,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .subresourceRange = {aspect, level, levels, 0, 2}};
    cmd.vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static uint32_t next(uint32_t *state, uint32_t below)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state % below;
}
/* A frame of a game in small. `seed` decides everything in it. */
static void record(struct recorder *r, VkCommandBuffer c, unsigned seed)
{
    uint32_t state = seed * 2654435761u | 1;
#define NEXT(below) next(&state, below)
    const VkImageAspectFlags both = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    for (unsigned i = 0; i < SETS; ++i) {
        const VkDescriptorBufferInfo uniform = {r->buffer, NEXT(64) * 256, 4096}, storage = {r->buffer, 65536 + NEXT(64) * 256, 131072};
        const VkDescriptorImageInfo picture = {cmd.sampler, r->color_view, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet w[] = {
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = r->sets[i], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &uniform},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = r->sets[i], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &storage},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = r->sets[i], .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &picture}};
        cmd.vkUpdateDescriptorSets(device, 3, w, 0, NULL);
    }
    const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    OK(cmd.vkBeginCommandBuffer(c, &bi));
    cmd.vkCmdResetQueryPool(c, r->queries[0], 0, DRAWS);
    cmd.vkCmdResetQueryPool(c, r->queries[1], 0, 2);
    cmd.vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, r->queries[1], 0);
    image_moves(c, r->color, VK_IMAGE_ASPECT_COLOR_BIT, 0, LEVELS, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    image_moves(c, r->depth, both, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    if (cmd.draws) {
        const bool clear = NEXT(2);
        const VkRenderingAttachmentInfo color = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = r->color_view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
            .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue.color.float32 = {0.1f, 0.2f, 0.3f, 1}};
        VkRenderingAttachmentInfo depth = color;
        depth.imageView = r->depth_view; depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; depth.clearValue.depthStencil = (VkClearDepthStencilValue){1, 0};
        const VkRenderingInfo pass = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea.extent = {SIDE, SIDE}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &color,
            .pDepthAttachment = &depth, .pStencilAttachment = &depth};
        cmd.vkCmdBeginRendering(c, &pass);
        const VkViewport viewport = {0, 0, SIDE, SIDE, 0, 1};
        cmd.vkCmdSetViewport(c, 0, 1, &viewport);
        cmd.vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, cmd.layout, 0, 1, &r->sets[0], 0, NULL);
        for (unsigned i = 0; i < DRAWS; ++i) {
            if (i == 0 || NEXT(8) == 0) cmd.vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, cmd.draw[NEXT(cmd.draws)]);
            if (i == 0 || NEXT(16) == 0) { const VkRect2D scissor = {{(int)NEXT(64), (int)NEXT(64)}, {64 + NEXT(64), 64 + NEXT(64)}}; cmd.vkCmdSetScissor(c, 0, 1, &scissor); }
            if (NEXT(2)) cmd.vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, cmd.layout, 0, 1, &r->sets[NEXT(SETS)], 0, NULL);
            const uint32_t push[8] = {NEXT(1000), NEXT(1000), NEXT(1000), NEXT(1000), NEXT(16)};
            cmd.vkCmdPushConstants(c, cmd.layout, VK_SHADER_STAGE_ALL, 0, sizeof(push), push);
            const VkBuffer three[3] = {r->buffer, r->buffer, r->buffer};
            const VkDeviceSize at[3] = {NEXT(1024) * 16, NEXT(1024) * 16, NEXT(1024) * 16};
            cmd.vkCmdBindVertexBuffers(c, 0, 3, three, at);
            const bool indexed = NEXT(4), query = NEXT(32) == 0;
            if (indexed) cmd.vkCmdBindIndexBuffer(c, r->buffer, NEXT(1024) * 4, NEXT(2) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
            if (query) cmd.vkCmdBeginQuery(c, r->queries[0], i, NEXT(2) ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
            if (NEXT(16) == 0) {
                if (indexed) cmd.vkCmdDrawIndexedIndirect(c, r->buffer, NEXT(256) * 32, 1 + NEXT(4), 32); else cmd.vkCmdDrawIndirect(c, r->buffer, NEXT(256) * 32, 1 + NEXT(4), 32);
            } else if (indexed) cmd.vkCmdDrawIndexed(c, 3 * (1 + NEXT(1000)), 1 + NEXT(3), NEXT(100), (int)NEXT(100), NEXT(4));
            else cmd.vkCmdDraw(c, 3 * (1 + NEXT(1000)), 1 + NEXT(3), NEXT(100), NEXT(4));
            if (query) cmd.vkCmdEndQuery(c, r->queries[0], i);
            if (NEXT(100) == 0) {
                const VkClearAttachment what = {NEXT(2) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, {.depthStencil = {1, 0}}};
                const VkClearRect where = {{{(int)NEXT(64), (int)NEXT(64)}, {32, 32}}, 0, 1};
                cmd.vkCmdClearAttachments(c, 1, &what, 1, &where);
            }
        }
        cmd.vkCmdEndRendering(c);
        atomic_fetch_add_explicit(&drawn, DRAWS, memory_order_relaxed);
    }
    image_moves(c, r->color, VK_IMAGE_ASPECT_COLOR_BIT, 0, LEVELS, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    for (unsigned i = 0; i < 24 && cmd.computes; ++i) {
        const uint32_t push[8] = {NEXT(1000), NEXT(1000), NEXT(1000), NEXT(1000), NEXT(16)};
        cmd.vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, cmd.compute[NEXT(cmd.computes)]);
        cmd.vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, cmd.layout, 0, 1, &r->sets[NEXT(SETS)], 0, NULL);
        cmd.vkCmdPushConstants(c, cmd.layout, VK_SHADER_STAGE_ALL, 0, sizeof(push), push);
        if (NEXT(4)) cmd.vkCmdDispatch(c, 1 + NEXT(32), 1 + NEXT(32), 1); else cmd.vkCmdDispatchIndirect(c, r->buffer, NEXT(256) * 16);
        const VkBufferMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = r->buffer, .size = VK_WHOLE_SIZE};
        cmd.vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, 0, NULL, 1, &b, 0, NULL);
    }
    uint32_t words[256];
    for (unsigned i = 0; i < 256; ++i) words[i] = NEXT(1u << 31);
    cmd.vkCmdUpdateBuffer(c, r->buffer, NEXT(256) * 1024, sizeof(words), words);
    cmd.vkCmdFillBuffer(c, r->buffer, NEXT(256) * 1024, 4 * (1 + NEXT(4096)), 7);
    const VkBufferCopy copies[2] = {{NEXT(1024) * 4, 262144 + NEXT(1024) * 4, 4 * (1 + NEXT(4096))}, {65536, 393216, 65536}};
    cmd.vkCmdCopyBuffer(c, r->buffer, r->buffer, 2, copies);
    for (int level = 1; level < LEVELS; ++level) {
        const VkImageBlit blit = {{VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)level - 1, 0, 2}, {{0, 0, 0}, {SIDE >> (level - 1), SIDE >> (level - 1), 1}},
                                  {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)level, 0, 2}, {{0, 0, 0}, {SIDE >> level, SIDE >> level, 1}}};
        cmd.vkCmdBlitImage(c, r->color, VK_IMAGE_LAYOUT_GENERAL, r->color, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
        image_moves(c, r->color, VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)level, 1, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    }
    const VkBufferImageCopy area = {524288, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {128 + NEXT(64), 128, 1}};
    cmd.vkCmdCopyImageToBuffer(c, r->color, VK_IMAGE_LAYOUT_GENERAL, r->buffer, 1, &area);
    cmd.vkCmdCopyBufferToImage(c, r->buffer, r->color, VK_IMAGE_LAYOUT_GENERAL, 1, &area);
    const VkClearColorValue black = {{0}};
    const VkImageSubresourceRange last = {VK_IMAGE_ASPECT_COLOR_BIT, LEVELS - 1, 1, 0, 2};
    cmd.vkCmdClearColorImage(c, r->color, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &last);
    cmd.vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r->queries[1], 1);
    cmd.vkCmdCopyQueryPoolResults(c, r->queries[1], 0, 2, r->buffer, 917504, 8, VK_QUERY_RESULT_64_BIT);
    OK(cmd.vkEndCommandBuffer(c));
    atomic_fetch_add_explicit(&recorded, 1, memory_order_relaxed);
}
static void submit_one(VkCommandBuffer c, unsigned char *whole, unsigned char *packets)
{
    const VkSubmitInfo s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c};
    pthread_mutex_lock(&queue_lock);
    sent_open();
    OK(cmd.vkQueueSubmit(queues[0], 1, &s, VK_NULL_HANDLE));
    unsigned char unused[CC_SHA256_DIGEST_LENGTH];
    sent_close(whole ? whole : unused, packets);
    OK(cmd.vkQueueWaitIdle(queues[0]));
    pthread_mutex_unlock(&queue_lock);
}
/* The same command buffer again: other threads change the addresses in it, nothing else may be different. */
static void record_again(struct recorder *r, unsigned which)
{
    unsigned char packets[CC_SHA256_DIGEST_LENGTH];
    record(r, r->buffers[which], which);
    submit_one(r->buffers[which], NULL, packets);
    if (memcmp(packets, r->packets[which], sizeof(packets))) { atomic_fetch_add(&differences, 1); printf("FAIL command buffer %u has other packets\n", which); }
}
static void open_commands(void)
{
#define X(name) cmd.name = VK(name);
    CALLS(X)
#undef X
    unsigned top;
    const VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR, .maxLod = LEVELS};
    OK(VK(vkCreateSampler)(device, &si, NULL, &cmd.sampler));
    cmd.layout = layout(resources, cmd.sets, &top);
    for (unsigned i = 0; i < amount; ++i) {
        const struct job *j = &work[i];
        const bool draw = !strncmp(j->name, "draw-", 5), compute = !strncmp(j->name, "compute-", 8);
        if ((!draw && !compute) || strcmp(j->sets, resources) || !supported(j) || (draw ? cmd.draws : cmd.computes) == PIPELINES) continue;
        VkShaderModule m[STAGES] = {0};
        for (unsigned k = 0; k < j->stages; ++k) m[k] = shader(j->code[k]);
        OK(create(j, 0, cmd.layout, VK_NULL_HANDLE, m, draw ? &cmd.draw[cmd.draws++] : &cmd.compute[cmd.computes++]));
        for (unsigned k = 0; k < j->stages; ++k) VK(vkDestroyShaderModule)(device, m[k], NULL);
    }
}

/* --- the work --------------------------------------------------------------------------------------------------------- */
static atomic_ulong next_job, compiled;
static uint64_t deadline; /* 0: every job once */
static unsigned long least; /* so many jobs, however long they take */
static void *worker(void *recorder)
{
    char result[sizeof(work->result)];
    for (unsigned long i; i = atomic_fetch_add(&next_job, 1), i < least || clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline;) {
        struct job *j = &work[i % amount];
        compile(j, (unsigned)(i / amount), result);
        atomic_fetch_add_explicit(&compiled, 1, memory_order_relaxed);
        if (i < amount) strcpy(j->result, result);
        else if (*j->result && strcmp(j->result, result)) { atomic_fetch_add(&differences, 1); printf("FAIL %s is %s, was %s\n", j->name, result, j->result); }
        if (recorder && i % 4 == 0) for (unsigned k = 0; k < 4; ++k) record_again(recorder, (unsigned)(i / 4 + k) % BUFFERS);
    }
    return NULL;
}
static uint64_t cpu_us(void)
{
    struct rusage u;
    (void)getrusage(RUSAGE_SELF, &u);
    return (uint64_t)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000000 + (uint64_t)(u.ru_utime.tv_usec + u.ru_stime.tv_usec);
}
/* SECONDS 0: every job once and each command buffer once. More: again and again until then, against the first results. */
static int do_work(const char *card_name, const char *jobs, const char *directory, unsigned threads, const char *out, unsigned seconds)
{
    FILE *list = fopen(jobs, "r"), *result = fopen(out, "w");
    if (!list || !result || threads < 1 || threads > 16) return 1;
    char *line = NULL; size_t room = 0;
    for (; getline(&line, &room, list) > 0; ++amount) {
        work = realloc(work, (amount + 1) * sizeof(*work));
        struct job *j = &work[amount];
        memset(j, 0, sizeof(*j));
        if (sscanf(line, "%c %79s %511s %159s %2047s %31s %511s", &j->kind, j->name, j->first, j->second, j->sets, j->colors, j->attributes) != 7 || !stages_of(j, directory)) {
            FAIL("job %u", amount + 1);
            return 1;
        }
        has_rays = has_rays || j->kind == 'R';
        for (unsigned i = 0; i < j->stages; ++i) has_mesh = has_mesh || j->stage[i] == VK_SHADER_STAGE_MESH_BIT_EXT;
    }
    free(line);
    fclose(list);
    /* The results of another run: "ELF_AOT_EXPECTED=file ELF_AOT_ODD=directory" */
    odd = getenv("ELF_AOT_ODD");
    FILE *known = getenv("ELF_AOT_EXPECTED") ? fopen(getenv("ELF_AOT_EXPECTED"), "r") : NULL;
    char name[80], digest[sizeof(work->expected)];
    for (unsigned i = 0; known && i < amount && fscanf(known, "%79s %64[^\n]", name, digest) == 2; ++i) if (!strcmp(name, work[i].name)) strcpy(work[i].expected, digest);
    if (known) fclose(known);
    /* Interrupted from the start: making the device compiles shaders too. */
    alone = threads == 1;
    const struct sigaction action = {.sa_handler = interrupted, .sa_flags = SA_RESTART};
    (void)sigaction(SIGUSR1, &action, NULL);
    (void)sigaction(SIGALRM, &action, NULL);
    const struct itimerval often = {{0, (int)storm * 2}, {0, (int)storm * 2}}, never = {{0, 0}, {0, 0}};
    const bool quiet = !storm;
    (void)setitimer(ITIMER_REAL, quiet ? &never : &often, NULL);
    if (!full_device()) return 1;
    open_commands();
    struct recorder *recorders[16] = {0};
    char whole[BUFFERS][CC_SHA256_DIGEST_LENGTH * 2 + 1] = {{0}};
    for (unsigned t = 0; t < threads && cmd.draws + cmd.computes; ++t) {
        recorders[t] = new_recorder();
        /* Twice: the first time the queue gets what it keeps. */
        for (unsigned again = 0; again < 2; ++again) for (unsigned i = 0; i < BUFFERS; ++i) {
            unsigned char digest[CC_SHA256_DIGEST_LENGTH];
            record(recorders[t], recorders[t]->buffers[i], i);
            submit_one(recorders[t]->buffers[i], digest, recorders[t]->packets[i]);
            if (!t && again) hex(digest, whole[i]);
        }
    }
    const uint64_t spent = cpu_us(), began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (seconds) deadline = began + seconds * 1000000000ull;
    least = amount * (seconds && binaries ? 3ul : 1ul); /* which words are times shows only when a job is done again */
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8 << 20);
    for (; workers.count < threads; ++workers.count)
        if (pthread_create(&workers.threads[workers.count], &attr, worker, seconds ? recorders[workers.count] : NULL)) return 1;
    pthread_t others[CROWD + 1];
    atomic_store(&pestering, !quiet);
    (void)pthread_create(&others[CROWD], NULL, pester, NULL);
    for (unsigned i = 0; i < CROWD; ++i) (void)pthread_create(&others[i], NULL, crowd, (void *)(uintptr_t)(i * 7919 + 1));
    for (unsigned i = 0; i < threads; ++i) pthread_join(workers.threads[i], NULL);
    const uint64_t compile_ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1000000, compile_cpu = cpu_us() - spent;
    atomic_store(&pestering, false);
    for (unsigned i = 0; i < CROWD + 1; ++i) pthread_join(others[i], NULL);
    (void)setitimer(ITIMER_REAL, &never, NULL);
    double draw_ns = 0;
    if (quiet && recorders[0]) { /* recording alone, on this thread */
        const uint64_t before = atomic_load(&drawn), start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        for (unsigned i = 0; i < 400; ++i) record(recorders[0], recorders[0]->buffers[i % BUFFERS], i % BUFFERS);
        draw_ns = (double)(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - start) / (double)(atomic_load(&drawn) - before + !cmd.draws);
    }
    unsigned good = 0, refused = 0;
    for (unsigned i = 0; i < amount; ++i) {
        good += strlen(work[i].result) == 64; refused += !strcmp(work[i].result, "unsupported");
        fprintf(result, "%s %s\n", work[i].name, work[i].result);
    }
    for (unsigned i = 0; i < BUFFERS && recorders[0]; ++i) fprintf(result, "command-buffer-%u %s\n", i, whole[i]);
    fclose(result);
    failures += (unsigned)atomic_load(&differences);
    printf("PIPELINES card=%s made=%u unsupported=%u of=%u threads=%u seconds=%u compiled=%lu command_buffers=%lu draws=%lu interruptions=%lu binary_bytes=%lu text_bytes=%lu "
           "ms=%llu cpu_ms=%llu draw_ns=%.1f failures=%u\n", card_name, good, refused, amount, threads, seconds, atomic_load(&compiled), atomic_load(&recorded), atomic_load(&drawn),
           atomic_load(&interruptions), atomic_load(&code_bytes), atomic_load(&text_bytes), compile_ms, compile_cpu / 1000, draw_ns, failures);
    VK(vkDestroyDevice)(device, NULL); /* with all that was made: this process ends here */
    VK(vkDestroyInstance)(instance, NULL);
    return (int)failures;
}
