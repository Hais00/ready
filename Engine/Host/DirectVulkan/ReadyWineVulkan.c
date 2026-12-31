// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyWineVulkan.h"
#include "ReadyDisplayMode.h"
#include "ReadyPortPresent.h"
#include "ReadyVulkanPresent.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static ReadyDirectVulkanLoaderFunctions functions;
static _Atomic(const ReadyDirectVulkanLoaderFunctions *) published;
static pthread_mutex_t lifecycle = PTHREAD_MUTEX_INITIALIZER;

VkResult ready_wine_vulkan_install_v1(PFN_vkGetInstanceProcAddr loader_resolver,
                                      PFN_vkGetDeviceProcAddr device_resolver,
                                      PFN_vk_icdGetInstanceProcAddr icd_resolver,
                                      const ReadyDirectVulkanSelector *selector)
{
    if (selector == NULL || selector->pci_address == NULL || selector->device_id == 0 ||
        selector->device_id >= UINT16_MAX) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const ReadyDirectVulkanPCIAddress *pci = selector->pci_address;
    if (pci->domain == UINT32_MAX || pci->bus > 255 || pci->device > 31 || pci->function > 7) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    pthread_mutex_lock(&lifecycle);
    const VkResult result = ready_direct_vulkan_install_loader(loader_resolver, device_resolver, icd_resolver,
                                                                selector, &functions);
    if (result == VK_SUCCESS) {
        /* Wine sees the driver through the presentation layer: Metal surfaces
         * and swapchains for a driver without macOS WSI. */
        ReadyVulkanPresentFunctions present;
        if (ready_vulkan_present_install(functions.get_instance_proc_addr, functions.get_device_proc_addr,
                                         &present) == VK_SUCCESS) {
            functions.get_instance_proc_addr = present.get_instance_proc_addr;
            functions.get_device_proc_addr = present.get_device_proc_addr;
        }
        atomic_store_explicit(&published, &functions, memory_order_release);
    }
    pthread_mutex_unlock(&lifecycle);
    return result;
}

VkResult ready_wine_vulkan_retire_v1(VkBool32 wine_threads_quiesced)
{
    if (wine_threads_quiesced != VK_TRUE) return VK_NOT_READY;
    pthread_mutex_lock(&lifecycle);
    const VkResult result = ready_direct_vulkan_retire_loader();
    if (result == VK_SUCCESS) {
        atomic_store_explicit(&published, NULL, memory_order_release);
    }
    pthread_mutex_unlock(&lifecycle);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL unavailable_create(const VkInstanceCreateInfo *info,
                                                         const VkAllocationCallbacks *allocator, VkInstance *instance)
{
    (void)info;
    (void)allocator;
    if (instance != NULL) {
        *instance = VK_NULL_HANDLE;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
}

static VKAPI_ATTR VkResult VKAPI_CALL unavailable_extensions(const char *layer, uint32_t *count,
                                                             VkExtensionProperties *properties)
{
    (void)layer;
    (void)properties;
    if (count != NULL) {
        *count = 0;
    }
    return VK_ERROR_INITIALIZATION_FAILED;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *name)
{
    const ReadyDirectVulkanLoaderFunctions *active = atomic_load_explicit(&published, memory_order_acquire);
    if (active == NULL || device == VK_NULL_HANDLE || name == NULL) {
        return NULL;
    }
    return active->get_device_proc_addr(device, name);
}

/* --- GPU identity for the other Windows processes ------------------------------
 * One process owns the GPU (the game). Every other Windows process of the
 * session (explorer, services, launchers) describes the display adapters too,
 * through Vulkan: without a Vulkan GPU there, Wine falls back to the GPU that
 * drives the Mac's displays, which is not the one games render on. The owner
 * publishes the GPU's identity (READY_WINE_GPU_IDENTITY, inherited by the
 * child processes); a child's facade then exposes that physical device for
 * enumeration and queries. It cannot create devices. */
#define IDENTITY_MAGIC 0x52574749u /* "RWGI" */
#define IDENTITY_VERSION 1u
#define IDENTITY_MAX_FAMILIES 16u

typedef struct {
    uint32_t magic, version, instance_api_version;
    VkPhysicalDeviceProperties properties;
    uint8_t device_uuid[VK_UUID_SIZE], driver_uuid[VK_UUID_SIZE], device_luid[VK_LUID_SIZE];
    uint32_t device_node_mask, device_luid_valid;
    VkPhysicalDeviceMemoryProperties memory;
    uint32_t driver_id;
    char driver_name[VK_MAX_DRIVER_NAME_SIZE], driver_info[VK_MAX_DRIVER_INFO_SIZE];
    VkConformanceVersion conformance;
    uint32_t pci_valid, pci_domain, pci_bus, pci_device, pci_function;
    uint32_t family_count;
    VkQueueFamilyProperties families[IDENTITY_MAX_FAMILIES];
} ReadyWineGpuIdentity;

#define IDENTITY_ENV "READY_WINE_GPU_IDENTITY"

static ReadyWineGpuIdentity identity;
static int identity_state; /* 0: not read, 1: valid, -1: none */
static pthread_once_t identity_once = PTHREAD_ONCE_INIT;

static void identity_read(void)
{
    const char *hex = getenv(IDENTITY_ENV);
    identity_state = -1;
    if (hex == NULL || strlen(hex) != 2 * sizeof(identity)) return;
    uint8_t *bytes = (uint8_t *)&identity;
    for (size_t i = 0; i < sizeof(identity); ++i) {
        unsigned value;
        if (sscanf(hex + 2 * i, "%2x", &value) != 1) return;
        bytes[i] = (uint8_t)value;
    }
    if (identity.magic != IDENTITY_MAGIC || identity.version != IDENTITY_VERSION ||
        identity.family_count > IDENTITY_MAX_FAMILIES) return;
    identity_state = 1;
}

static bool identity_available(void)
{
    pthread_once(&identity_once, identity_read);
    return identity_state == 1;
}

/* Dispatchable handles of the identity-only instance and physical device. */
struct identity_object { uintptr_t loader_data; };
static struct identity_object identity_physical_device;

static VKAPI_ATTR VkResult VKAPI_CALL identity_enumerate_instance_version(uint32_t *version)
{
    *version = identity.instance_api_version;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL identity_enumerate_instance_extensions(const char *layer, uint32_t *count,
                                                                            VkExtensionProperties *properties)
{
    static const char *const names[] = {
        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,
        VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME,
    };
    const uint32_t total = sizeof(names) / sizeof(names[0]);
    if (layer != NULL) { *count = 0; return VK_ERROR_LAYER_NOT_PRESENT; }
    if (properties == NULL) { *count = total; return VK_SUCCESS; }
    const uint32_t written = *count < total ? *count : total;
    for (uint32_t i = 0; i < written; ++i) {
        memset(&properties[i], 0, sizeof(properties[i]));
        strncpy(properties[i].extensionName, names[i], sizeof(properties[i].extensionName) - 1);
        properties[i].specVersion = 1;
    }
    *count = written;
    return written < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL identity_create_instance(const VkInstanceCreateInfo *info,
                                                              const VkAllocationCallbacks *allocator,
                                                              VkInstance *instance)
{
    (void)info; (void)allocator;
    struct identity_object *object = calloc(1, sizeof(*object));
    if (object == NULL) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *instance = (VkInstance)object;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL identity_destroy_instance(VkInstance instance, const VkAllocationCallbacks *allocator)
{
    (void)allocator;
    free(instance);
}

static VKAPI_ATTR VkResult VKAPI_CALL identity_enumerate_physical_devices(VkInstance instance, uint32_t *count,
                                                                        VkPhysicalDevice *devices)
{
    (void)instance;
    if (devices == NULL) { *count = 1; return VK_SUCCESS; }
    if (*count == 0) return VK_INCOMPLETE;
    devices[0] = (VkPhysicalDevice)&identity_physical_device;
    *count = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL identity_get_properties(VkPhysicalDevice device, VkPhysicalDeviceProperties *properties)
{
    (void)device;
    *properties = identity.properties;
}

static VKAPI_ATTR void VKAPI_CALL identity_get_properties2(VkPhysicalDevice device, VkPhysicalDeviceProperties2 *properties)
{
    (void)device;
    properties->properties = identity.properties;
    for (VkBaseOutStructure *next = properties->pNext; next != NULL; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES) {
            VkPhysicalDeviceIDProperties *id = (VkPhysicalDeviceIDProperties *)next;
            memcpy(id->deviceUUID, identity.device_uuid, VK_UUID_SIZE);
            memcpy(id->driverUUID, identity.driver_uuid, VK_UUID_SIZE);
            memcpy(id->deviceLUID, identity.device_luid, VK_LUID_SIZE);
            id->deviceNodeMask = identity.device_node_mask;
            id->deviceLUIDValid = identity.device_luid_valid;
        } else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
            VkPhysicalDeviceDriverProperties *driver = (VkPhysicalDeviceDriverProperties *)next;
            driver->driverID = (VkDriverId)identity.driver_id;
            memcpy(driver->driverName, identity.driver_name, sizeof(driver->driverName));
            memcpy(driver->driverInfo, identity.driver_info, sizeof(driver->driverInfo));
            driver->conformanceVersion = identity.conformance;
        } else if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT && identity.pci_valid) {
            VkPhysicalDevicePCIBusInfoPropertiesEXT *pci = (VkPhysicalDevicePCIBusInfoPropertiesEXT *)next;
            pci->pciDomain = identity.pci_domain;
            pci->pciBus = identity.pci_bus;
            pci->pciDevice = identity.pci_device;
            pci->pciFunction = identity.pci_function;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL identity_get_memory_properties(VkPhysicalDevice device,
                                                                VkPhysicalDeviceMemoryProperties *memory)
{
    (void)device;
    *memory = identity.memory;
}

static VKAPI_ATTR void VKAPI_CALL identity_get_memory_properties2(VkPhysicalDevice device,
                                                                 VkPhysicalDeviceMemoryProperties2 *memory)
{
    (void)device;
    memory->memoryProperties = identity.memory;
}

static VKAPI_ATTR void VKAPI_CALL identity_get_queue_families(VkPhysicalDevice device, uint32_t *count,
                                                             VkQueueFamilyProperties *families)
{
    (void)device;
    if (families == NULL) { *count = identity.family_count; return; }
    const uint32_t written = *count < identity.family_count ? *count : identity.family_count;
    memcpy(families, identity.families, written * sizeof(*families));
    *count = written;
}

static VKAPI_ATTR void VKAPI_CALL identity_get_queue_families2(VkPhysicalDevice device, uint32_t *count,
                                                              VkQueueFamilyProperties2 *families)
{
    (void)device;
    if (families == NULL) { *count = identity.family_count; return; }
    const uint32_t written = *count < identity.family_count ? *count : identity.family_count;
    for (uint32_t i = 0; i < written; ++i) families[i].queueFamilyProperties = identity.families[i];
    *count = written;
}

static VKAPI_ATTR void VKAPI_CALL identity_get_features(VkPhysicalDevice device, VkPhysicalDeviceFeatures *features)
{
    (void)device;
    memset(features, 0, sizeof(*features));
}

static VKAPI_ATTR void VKAPI_CALL identity_get_features2(VkPhysicalDevice device, VkPhysicalDeviceFeatures2 *features)
{
    (void)device;
    memset(&features->features, 0, sizeof(features->features));
}

static VKAPI_ATTR void VKAPI_CALL identity_get_format_properties(VkPhysicalDevice device, VkFormat format,
                                                                VkFormatProperties *properties)
{
    (void)device; (void)format;
    memset(properties, 0, sizeof(*properties));
}

static VKAPI_ATTR VkResult VKAPI_CALL identity_enumerate_device_extensions(VkPhysicalDevice device, const char *layer,
                                                                         uint32_t *count, VkExtensionProperties *properties)
{
    (void)device; (void)layer; (void)properties;
    *count = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL identity_external_fence(VkPhysicalDevice device,
                                                         const VkPhysicalDeviceExternalFenceInfo *info,
                                                         VkExternalFenceProperties *properties)
{
    (void)device; (void)info;
    properties->exportFromImportedHandleTypes = 0;
    properties->compatibleHandleTypes = 0;
    properties->externalFenceFeatures = 0;
}

static VKAPI_ATTR void VKAPI_CALL identity_external_semaphore(VkPhysicalDevice device,
                                                             const VkPhysicalDeviceExternalSemaphoreInfo *info,
                                                             VkExternalSemaphoreProperties *properties)
{
    (void)device; (void)info;
    properties->exportFromImportedHandleTypes = 0;
    properties->compatibleHandleTypes = 0;
    properties->externalSemaphoreFeatures = 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL identity_create_device(VkPhysicalDevice device, const VkDeviceCreateInfo *info,
                                                            const VkAllocationCallbacks *allocator, VkDevice *out)
{
    (void)device; (void)info; (void)allocator;
    *out = VK_NULL_HANDLE;
    return VK_ERROR_INITIALIZATION_FAILED; /* the GPU belongs to another process */
}

static PFN_vkVoidFunction identity_proc_addr(VkInstance instance, const char *name);

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL identity_get_instance_proc_addr(VkInstance instance, const char *name)
{
    return identity_proc_addr(instance, name);
}

static PFN_vkVoidFunction identity_proc_addr(VkInstance instance, const char *name)
{
    static const struct { const char *name; PFN_vkVoidFunction function; } global[] = {
        {"vkEnumerateInstanceVersion", (PFN_vkVoidFunction)identity_enumerate_instance_version},
        {"vkEnumerateInstanceExtensionProperties", (PFN_vkVoidFunction)identity_enumerate_instance_extensions},
        {"vkCreateInstance", (PFN_vkVoidFunction)identity_create_instance},
        {"vkGetInstanceProcAddr", (PFN_vkVoidFunction)identity_get_instance_proc_addr},
    }, instance_level[] = {
        {"vkDestroyInstance", (PFN_vkVoidFunction)identity_destroy_instance},
        {"vkEnumeratePhysicalDevices", (PFN_vkVoidFunction)identity_enumerate_physical_devices},
        {"vkGetPhysicalDeviceProperties", (PFN_vkVoidFunction)identity_get_properties},
        {"vkGetPhysicalDeviceProperties2", (PFN_vkVoidFunction)identity_get_properties2},
        {"vkGetPhysicalDeviceProperties2KHR", (PFN_vkVoidFunction)identity_get_properties2},
        {"vkGetPhysicalDeviceMemoryProperties", (PFN_vkVoidFunction)identity_get_memory_properties},
        {"vkGetPhysicalDeviceMemoryProperties2", (PFN_vkVoidFunction)identity_get_memory_properties2},
        {"vkGetPhysicalDeviceMemoryProperties2KHR", (PFN_vkVoidFunction)identity_get_memory_properties2},
        {"vkGetPhysicalDeviceQueueFamilyProperties", (PFN_vkVoidFunction)identity_get_queue_families},
        {"vkGetPhysicalDeviceQueueFamilyProperties2", (PFN_vkVoidFunction)identity_get_queue_families2},
        {"vkGetPhysicalDeviceQueueFamilyProperties2KHR", (PFN_vkVoidFunction)identity_get_queue_families2},
        {"vkGetPhysicalDeviceFeatures", (PFN_vkVoidFunction)identity_get_features},
        {"vkGetPhysicalDeviceFeatures2", (PFN_vkVoidFunction)identity_get_features2},
        {"vkGetPhysicalDeviceFeatures2KHR", (PFN_vkVoidFunction)identity_get_features2},
        {"vkGetPhysicalDeviceFormatProperties", (PFN_vkVoidFunction)identity_get_format_properties},
        {"vkEnumerateDeviceExtensionProperties", (PFN_vkVoidFunction)identity_enumerate_device_extensions},
        {"vkGetPhysicalDeviceExternalFenceProperties", (PFN_vkVoidFunction)identity_external_fence},
        {"vkGetPhysicalDeviceExternalFencePropertiesKHR", (PFN_vkVoidFunction)identity_external_fence},
        {"vkGetPhysicalDeviceExternalSemaphoreProperties", (PFN_vkVoidFunction)identity_external_semaphore},
        {"vkGetPhysicalDeviceExternalSemaphorePropertiesKHR", (PFN_vkVoidFunction)identity_external_semaphore},
        {"vkCreateDevice", (PFN_vkVoidFunction)identity_create_device},
    };
    for (size_t i = 0; i < sizeof(global) / sizeof(global[0]); ++i)
        if (!strcmp(name, global[i].name)) return global[i].function;
    if (instance == VK_NULL_HANDLE) return NULL;
    for (size_t i = 0; i < sizeof(instance_level) / sizeof(instance_level[0]); ++i)
        if (!strcmp(name, instance_level[i].name)) return instance_level[i].function;
    return NULL;
}

/* Owner side: the monitor attached to the GPU as READY_WINE_SCREEN, "WxH@Hz;WxH,WxH,...":
 * its largest mode (highest refresh) or the one READY_DISPLAY_MODE pins, then every size it
 * has. The Windows side then sees this monitor as its screen. Enumeration only: no mode is set. */
__attribute__((visibility("default")))
VkResult ready_wine_vulkan_screen_v1(char *text, size_t capacity)
{
    const ReadyDirectVulkanLoaderFunctions *active = atomic_load_explicit(&published, memory_order_acquire);
    if (active == NULL || text == NULL || capacity < 64) return VK_ERROR_INITIALIZATION_FAILED;
    /* Monitors can be slow to wake: READY_DISPLAY_WAIT_MS (default 8 s). */
    const char *wait_setting = getenv("READY_DISPLAY_WAIT_MS");
    const int wait_ms = wait_setting && *wait_setting ? atoi(wait_setting) : 8000;
    ReadyScanoutMode mode;
    ReadyScanoutOutputs outputs;
    const int shared = ready_vulkan_present_monitor(wait_ms > 0 ? (unsigned)wait_ms : 0, &mode, &outputs);
    if (shared <= 0) { /* the card has another owner, which chose the mode: games of any other size are scaled */
        if (shared) return VK_ERROR_INITIALIZATION_FAILED;
        ready_port_screen(&mode, &outputs, text, capacity);
        return VK_SUCCESS;
    }
    PFN_vkGetInstanceProcAddr gipa = active->get_instance_proc_addr;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (create == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    static const char *const wanted[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME};
    const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                           .pApplicationName = "Ready screen", .apiVersion = VK_API_VERSION_1_2};
    const VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application,
                                       .enabledExtensionCount = 2, .ppEnabledExtensionNames = wanted};
    VkInstance instance = VK_NULL_HANDLE;
    VkResult result = create(&info, NULL, &instance);
    if (result != VK_SUCCESS) return result;
    PFN_vkDestroyInstance destroy = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices enumerate = (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceDisplayPropertiesKHR displays_fn =
        (PFN_vkGetPhysicalDeviceDisplayPropertiesKHR)gipa(instance, "vkGetPhysicalDeviceDisplayPropertiesKHR");
    PFN_vkGetDisplayModePropertiesKHR modes_fn =
        (PFN_vkGetDisplayModePropertiesKHR)gipa(instance, "vkGetDisplayModePropertiesKHR");
    VkPhysicalDevice device = VK_NULL_HANDLE;
    uint32_t count = 1;
    result = enumerate && displays_fn && modes_fn ? enumerate(instance, &count, &device) : VK_ERROR_EXTENSION_NOT_PRESENT;
    if (result == VK_INCOMPLETE) result = VK_SUCCESS;
    VkDisplayPropertiesKHR displays[8];
    uint32_t display_count = 0;
    for (int waited = 0; result == VK_SUCCESS && device != VK_NULL_HANDLE && waited <= wait_ms; waited += 500) {
        display_count = 8;
        if (displays_fn(device, &display_count, displays) < 0) display_count = 0;
        if (display_count) break;
        usleep(500000);
    }
    {
        /* Same monitor as the game's output (ReadyVulkanPresent.m): READY_DISPLAY_CONNECTOR. */
        const char *want = getenv("READY_DISPLAY_CONNECTOR");
        for (uint32_t i = 1; want && i < display_count; ++i)
            if (displays[i].displayName && strstr(displays[i].displayName, want)) {
                const VkDisplayPropertiesKHR first = displays[0]; displays[0] = displays[i]; displays[i] = first; break;
            }
    }
    VkDisplayModePropertiesKHR modes[64];
    uint32_t mode_count = 64;
    if (result == VK_SUCCESS && (!display_count || modes_fn(device, displays[0].display, &mode_count, modes) < 0 || !mode_count))
        result = VK_ERROR_INITIALIZATION_FAILED;
    if (result == VK_SUCCESS) {
    {
        /* Every mode the driver offers, in its order (diagnostics: which refresh rates exist). */
        char list[2048];
        size_t used = 0;
        for (uint32_t i = 0; i < mode_count && used + 24 < sizeof(list); ++i)
            used += (size_t)snprintf(list + used, sizeof(list) - used, " %ux%u@%.3f", modes[i].parameters.visibleRegion.width,
                                     modes[i].parameters.visibleRegion.height, modes[i].parameters.refreshRate / 1000.0);
        fprintf(stderr, "%s modes=%u:%s\n", "READY_WINE_SCREEN", mode_count, list);
    }
        const uint32_t best = ready_display_mode_pick(getenv("READY_DISPLAY_MODE"), modes, mode_count);
        const VkDisplayModeParametersKHR *chosen = &modes[best].parameters;
        size_t used = (size_t)snprintf(text, capacity, "%ux%u@%u", chosen->visibleRegion.width, chosen->visibleRegion.height,
                                       (chosen->refreshRate + 500) / 1000);
        for (uint32_t i = 0; i < mode_count && used + 16 < capacity; ++i) {
            bool seen = false;
            for (uint32_t k = 0; k < i; ++k)
                if (modes[k].parameters.visibleRegion.width == modes[i].parameters.visibleRegion.width &&
                    modes[k].parameters.visibleRegion.height == modes[i].parameters.visibleRegion.height) seen = true;
            if (seen) continue;
            used += (size_t)snprintf(text + used, capacity - used, "%c%ux%u", strchr(text, ';') ? ',' : ';',
                                     modes[i].parameters.visibleRegion.width, modes[i].parameters.visibleRegion.height);
        }
    }
    if (destroy) destroy(instance, NULL);
    return result;
}

/* Owner side: the identity of the installed GPU as READY_WINE_GPU_IDENTITY
 * (hexadecimal), for the child processes to inherit. */
__attribute__((visibility("default")))
VkResult ready_wine_vulkan_identity_v1(char *hex, size_t capacity)
{
    const ReadyDirectVulkanLoaderFunctions *active = atomic_load_explicit(&published, memory_order_acquire);
    if (active == NULL || hex == NULL || capacity < 2 * sizeof(ReadyWineGpuIdentity) + 1)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = active->get_instance_proc_addr;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    PFN_vkEnumerateInstanceVersion version = (PFN_vkEnumerateInstanceVersion)gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    if (create == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    ReadyWineGpuIdentity value = {.magic = IDENTITY_MAGIC, .version = IDENTITY_VERSION,
                                  .instance_api_version = VK_API_VERSION_1_1};
    if (version != NULL) (void)version(&value.instance_api_version);
    const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                           .pApplicationName = "Ready GPU identity", .apiVersion = VK_API_VERSION_1_2};
    const VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
    VkInstance instance = VK_NULL_HANDLE;
    VkResult result = create(&info, NULL, &instance);
    if (result != VK_SUCCESS) return result;
    PFN_vkDestroyInstance destroy = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices enumerate = (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties2 properties2 =
        (PFN_vkGetPhysicalDeviceProperties2)gipa(instance, "vkGetPhysicalDeviceProperties2");
    PFN_vkGetPhysicalDeviceMemoryProperties memory =
        (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties families =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties extensions =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(instance, "vkEnumerateDeviceExtensionProperties");
    VkPhysicalDevice device = VK_NULL_HANDLE;
    uint32_t count = 1;
    result = (enumerate && properties2 && memory && families) ? enumerate(instance, &count, &device) : VK_ERROR_INITIALIZATION_FAILED;
    if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && device != VK_NULL_HANDLE) {
        bool pci_bus_info = false;
        uint32_t extension_count = 0;
        if (extensions && extensions(device, NULL, &extension_count, NULL) == VK_SUCCESS && extension_count) {
            VkExtensionProperties *list = calloc(extension_count, sizeof(*list));
            if (list && extensions(device, NULL, &extension_count, list) == VK_SUCCESS)
                for (uint32_t i = 0; i < extension_count; ++i)
                    if (!strcmp(list[i].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME)) pci_bus_info = true;
            free(list);
        }
        VkPhysicalDevicePCIBusInfoPropertiesEXT pci = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
        VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
                                                   .pNext = pci_bus_info ? &pci : NULL};
        VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, .pNext = &driver};
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
        properties2(device, &props);
        value.properties = props.properties;
        memcpy(value.device_uuid, id.deviceUUID, VK_UUID_SIZE);
        memcpy(value.driver_uuid, id.driverUUID, VK_UUID_SIZE);
        memcpy(value.device_luid, id.deviceLUID, VK_LUID_SIZE);
        value.device_node_mask = id.deviceNodeMask;
        value.device_luid_valid = id.deviceLUIDValid;
        value.driver_id = driver.driverID;
        memcpy(value.driver_name, driver.driverName, sizeof(value.driver_name));
        memcpy(value.driver_info, driver.driverInfo, sizeof(value.driver_info));
        value.conformance = driver.conformanceVersion;
        if (pci_bus_info) {
            value.pci_valid = 1;
            value.pci_domain = pci.pciDomain; value.pci_bus = pci.pciBus;
            value.pci_device = pci.pciDevice; value.pci_function = pci.pciFunction;
        }
        memory(device, &value.memory);
        value.family_count = IDENTITY_MAX_FAMILIES;
        families(device, &value.family_count, value.families);
        result = VK_SUCCESS;
    } else if (result == VK_SUCCESS) {
        result = VK_ERROR_INITIALIZATION_FAILED;
    }
    if (destroy) destroy(instance, NULL);
    if (result != VK_SUCCESS) return result;
    const uint8_t *bytes = (const uint8_t *)&value;
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(value); ++i) {
        hex[2 * i] = digits[bytes[i] >> 4];
        hex[2 * i + 1] = digits[bytes[i] & 15];
    }
    hex[2 * sizeof(value)] = 0;
    return VK_SUCCESS;
}

static void start_on_demand(void)
{
    int (*start)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "ready_wine_gpu_on_demand");
    if (start) (void)start();
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    const ReadyDirectVulkanLoaderFunctions *active = atomic_load_explicit(&published, memory_order_acquire);
    if (active == NULL && identity_available() && instance == VK_NULL_HANDLE) {
        /* A Windows process of the owner's family may open the driver for itself,
         * before its first instance (ReadyWineLauncher.m, ready_wine_gpu_on_demand). */
        static pthread_once_t once = PTHREAD_ONCE_INIT;
        pthread_once(&once, start_on_demand);
        active = atomic_load_explicit(&published, memory_order_acquire);
    }
    if (active == NULL && identity_available()) {
        /* A Windows process that does not own the GPU: the owner's GPU, for
         * enumeration only. */
        return identity_proc_addr(instance, name);
    }
    if (active == NULL) {
        if (instance != VK_NULL_HANDLE) {
            return NULL;
        }
        /* Wine 11.23 calls its global extension entry point after dlsym.
         * A misordered startup must return an error through that entry. */
        if (strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0) {
            return (PFN_vkVoidFunction)unavailable_extensions;
        }
        if (strcmp(name, "vkCreateInstance") == 0) {
            return (PFN_vkVoidFunction)unavailable_create;
        }
        return NULL;
    }
    const PFN_vkVoidFunction function = active->get_instance_proc_addr(instance, name);
    if (function != NULL) {
        if (strcmp(name, "vkGetInstanceProcAddr") == 0) {
            return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
        }
        if (strcmp(name, "vkGetDeviceProcAddr") == 0) {
            return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
        }
    }
    return function;
}
