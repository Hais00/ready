/* SPDX-License-Identifier: GPL-3.0-only
 * A program like a game with the client library itself: admission, the vendor's driver, an instance, the card, a device,
 * then the work that elf-aot-client.txt beside it names (elf_aot_work.inc): a line each for JOBS, DIRECTORY, THREADS, OUT,
 * SECONDS, the directory for the binaries, and the µs between signals.
 * Started by an owner: the made-up card of nv_uvm_test.c offline (test_elf_aot.py --made-up-card). It gets the client's
 * path as its argument, and the manifest from elf-aot-manifest.txt beside it, because that owner gives its clients a
 * fixed environment. What it prints is the same for the ordinary client in a program with the macOS 11 ABI. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "ReadyDirectVulkanLibraryProbe.h"
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

/* --- what elf_aot_work.inc expects ---------------------------------------------------------------------------------- */
static PFN_vkGetInstanceProcAddr get;
static VkInstance instance;
static VkPhysicalDevice physical;
static VkDevice device;
static VkQueue queues[1];
static uint32_t families[1];
static unsigned failures;
#define VK(name) ((PFN_##name)get(instance, #name))
#define FAIL(...) do { ++failures; printf("FAIL " __VA_ARGS__); printf("\n"); } while (0)
#define OK(expression) do { const VkResult r__ = (expression); if (r__) { FAIL("%s = %d (line %d)", #expression, r__, __LINE__); } } while (0)
static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags wanted)
{
    VkPhysicalDeviceMemoryProperties p;
    VK(vkGetPhysicalDeviceMemoryProperties)(physical, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; ++i) if ((bits >> i & 1) && (p.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    FAIL("no memory type");
    return 0;
}
static VkCommandPool new_pool(unsigned queue)
{
    VkCommandPool pool = VK_NULL_HANDLE;
    const VkCommandPoolCreateInfo p = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = families[queue]};
    OK(VK(vkCreateCommandPool)(device, &p, NULL, &pool));
    return pool;
}
static void allocate(VkCommandPool pool, bool secondary, uint32_t count, VkCommandBuffer *out)
{
    const VkCommandBufferAllocateInfo a = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = secondary ? VK_COMMAND_BUFFER_LEVEL_SECONDARY : VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = count};
    OK(VK(vkAllocateCommandBuffers)(device, &a, out));
}
/* What the card gets is in another process: only that it comes back. */
static void sent_open(void) {}
static void sent_close(unsigned char *whole, unsigned char *packets) { memset(whole, 0, 32); memset(packets, 0, 32); }
#include "elf_aot_work.inc"

static void *create_instance(void *status)
{
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "elf-aot-client", .apiVersion = VK_API_VERSION_1_3};
    const VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
    *(VkResult *)status = create ? create(&ci, NULL, &instance) : VK_ERROR_INITIALIZATION_FAILED;
    return NULL;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    char manifest[PATH_MAX];
    if (argc != 2) return 2;
    if (realpath("elf-aot-manifest.txt", manifest)) setenv("READY_ELF_AOT_MANIFEST", manifest, 1);
    setenv("__GL_SHADER_DISK_CACHE", "0", 1); /* every pipeline is compiled here and now */
#ifndef LEGACY_X18 /* the ordinary client has Darwin's read-write locks: who waits there and is interrupted sleeps for ever */
    const struct sigaction action = {.sa_handler = interrupted, .sa_flags = SA_RESTART};
    (void)sigaction(SIGALRM, &action, NULL);
    const struct itimerval often = {{0, 200}, {0, 200}};
    (void)setitimer(ITIMER_REAL, &often, NULL);
#endif
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!library) { printf("ELF_AOT_CLIENT %s\n", dlerror()); return 3; }
    ReadyDirectVulkanAcquireBackendV1 acquire = (ReadyDirectVulkanAcquireBackendV1)dlsym(library, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL);
    ReadyDirectVulkanBackendV1 backend = {.version = READY_DIRECT_VULKAN_BACKEND_VERSION, .size = sizeof(backend)};
    VkResult status = acquire ? acquire(&backend) : VK_ERROR_INCOMPATIBLE_DRIVER;
    printf("ELF_AOT_CLIENT acquire=%d vendor=%04x\n", status, backend.vendor_id);
    if (status) return 4;
    get = (PFN_vkGetInstanceProcAddr)backend.icd_resolver;
    uint32_t version = 7;
    int (*negotiate)(uint32_t *) = (int (*)(uint32_t *))get(NULL, "vk_icdNegotiateLoaderICDInterfaceVersion");
    const int negotiated = negotiate ? negotiate(&version) : -1;
    /* On a thread of its own: a game's render thread is not the one that opened the driver. */
    pthread_t thread;
    pthread_create(&thread, NULL, create_instance, &status);
    pthread_join(thread, NULL);
    printf("ELF_AOT_CLIENT negotiate=%d interface=%u instance=%d\n", negotiated, version, status);
    if (status) return 5;
    uint32_t count = 1;
    VkPhysicalDevice card = NULL;
    status = VK(vkEnumeratePhysicalDevices)(instance, &count, &card);
    printf("ELF_AOT_CLIENT cards=%u status=%d\n", count, status);
    if (count && card) {
        VkPhysicalDeviceProperties p;
        VK(vkGetPhysicalDeviceProperties)(card, &p);
        uint32_t extensions = 0;
        VK(vkEnumerateDeviceExtensionProperties)(card, NULL, &extensions, NULL);
        printf("ELF_AOT_CLIENT card=%04x:%04x name=\"%s\" api=%u.%u extensions=%u\n", p.vendorID, p.deviceID, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), extensions);
        VkPhysicalDeviceMemoryProperties m;
        VK(vkGetPhysicalDeviceMemoryProperties)(card, &m);
        for (uint32_t i = 0; i < m.memoryHeapCount; ++i) printf("ELF_AOT_CLIENT heap=%u bytes=%llu flags=%u\n", i, m.memoryHeaps[i].size, m.memoryHeaps[i].flags);
        for (uint32_t i = 0; i < m.memoryTypeCount; ++i) printf("ELF_AOT_CLIENT type=%u heap=%u flags=%#x\n", i, m.memoryTypes[i].heapIndex, m.memoryTypes[i].propertyFlags);
        VkQueueFamilyProperties family[8];
        uint32_t families = 8;
        VK(vkGetPhysicalDeviceQueueFamilyProperties)(card, &families, family);
        for (uint32_t i = 0; i < families; ++i) printf("ELF_AOT_CLIENT family=%u queues=%u flags=%#x\n", i, family[i].queueCount, family[i].queueFlags);
        const float priority = 1;
        const VkDeviceQueueCreateInfo q = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
        const VkDeviceCreateInfo d = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q};
        VkDevice device = NULL;
        status = VK(vkCreateDevice)(card, &d, NULL, &device);
        printf("ELF_AOT_CLIENT device=%d\n", status);
        if (!status) VK(vkDestroyDevice)(device, NULL);
    }
    VK(vkDestroyInstance)(instance, NULL);
    char line[7][PATH_MAX] = {{0}};
    FILE *file = fopen("elf-aot-client.txt", "r");
    for (unsigned i = 0; file && i < 7 && fgets(line[i], sizeof(line[i]), file); ++i) line[i][strcspn(line[i], "\n")] = 0;
    if (file) {
        fclose(file);
        instance = VK_NULL_HANDLE;
        binaries = line[5];
        storm = (unsigned)atoi(line[6]);
        const int wrong = do_work("made-up", line[0], line[1], (unsigned)atoi(line[2]), line[3], (unsigned)atoi(line[4]));
        printf("ELF_AOT_CLIENT work=%d\n", wrong);
        if (wrong) return 6;
    }
    printf("ELF_AOT_CLIENT done\n");
    backend.release(backend.context);
    return 0;
}
