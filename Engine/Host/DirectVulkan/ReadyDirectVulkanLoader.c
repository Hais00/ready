// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyDirectVulkanLoader.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

typedef struct ReadyDirectVulkanInstance {
    ReadyDirectVulkanBinding binding;
    struct ReadyDirectVulkanInstance *next;
} ReadyDirectVulkanInstance;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static ReadyDirectVulkanInstance *instances;
static bool installing;
static bool retired;
static unsigned int in_flight;
static struct {
    PFN_vkGetInstanceProcAddr loader_resolver;
    PFN_vkGetDeviceProcAddr device_resolver;
    PFN_vk_icdGetInstanceProcAddr icd_resolver;
    PFN_vkEnumerateInstanceExtensionProperties icd_extensions;
    ReadyDirectVulkanSelector selector;
    ReadyDirectVulkanPCIAddress pci_address;
    uint32_t api_version;
} loader;

static bool begin_loader_call(void)
{
    pthread_mutex_lock(&lock);
    const bool active = loader.loader_resolver != NULL;
    if (active) ++in_flight;
    pthread_mutex_unlock(&lock);
    return active;
}

static void end_loader_call(void)
{
    pthread_mutex_lock(&lock);
    --in_flight;
    pthread_mutex_unlock(&lock);
}

static VkPhysicalDevice find_physical_device(VkInstance instance)
{
    VkPhysicalDevice device = VK_NULL_HANDLE;
    pthread_mutex_lock(&lock);
    for (ReadyDirectVulkanInstance *entry = instances; entry != NULL; entry = entry->next) {
        if (entry->binding.instance == instance) {
            device = entry->binding.physical_device;
            break;
        }
    }
    pthread_mutex_unlock(&lock);
    return device;
}

static VKAPI_ATTR VkResult VKAPI_CALL create_instance(const VkInstanceCreateInfo *create_info,
                                                      const VkAllocationCallbacks *allocator, VkInstance *instance)
{
    if (instance == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *instance = VK_NULL_HANDLE;
    if (!begin_loader_call()) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    ReadyDirectVulkanInstance *entry = calloc(1, sizeof(*entry));
    if (entry == NULL) {
        end_loader_call();
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const VkResult result = ready_direct_vulkan_open_with_info(loader.loader_resolver, loader.icd_resolver,
        &loader.selector, create_info, allocator, &entry->binding);
    if (result != VK_SUCCESS) {
        free(entry);
        end_loader_call();
        return result;
    }

    pthread_mutex_lock(&lock);
    entry->next = instances;
    instances = entry;
    pthread_mutex_unlock(&lock);
    *instance = entry->binding.instance;
    end_loader_call();
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL destroy_instance(VkInstance instance, const VkAllocationCallbacks *allocator)
{
    (void)allocator; /* The binding retains the compatible creation callbacks. */
    ReadyDirectVulkanInstance *entry = NULL;
    pthread_mutex_lock(&lock);
    for (ReadyDirectVulkanInstance **link = &instances; *link != NULL; link = &(*link)->next) {
        if ((*link)->binding.instance == instance) {
            entry = *link;
            *link = entry->next;
            ++in_flight;
            break;
        }
    }
    pthread_mutex_unlock(&lock);
    if (entry != NULL) {
        ready_direct_vulkan_close(&entry->binding);
        free(entry);
        end_loader_call();
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL enumerate_instance_version(uint32_t *version)
{
    if (version == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    *version = 0;
    if (!begin_loader_call()) return VK_ERROR_INITIALIZATION_FAILED;
    *version = loader.api_version;
    end_loader_call();
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL enumerate_instance_extensions(const char *layer, uint32_t *count,
                                                                    VkExtensionProperties *properties)
{
    if (!begin_loader_call()) {
        if (count != NULL) *count = 0;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkResult result = VK_ERROR_LAYER_NOT_PRESENT;
    if (layer == NULL) result = loader.icd_extensions(NULL, count, properties);
    end_loader_call();
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL enumerate_instance_layers(uint32_t *count, VkLayerProperties *properties)
{
    (void)properties;
    if (count == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    *count = 0;
    if (!begin_loader_call()) return VK_ERROR_INITIALIZATION_FAILED;
    end_loader_call();
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL enumerate_physical_devices(VkInstance instance, uint32_t *count,
                                                                 VkPhysicalDevice *devices)
{
    const VkPhysicalDevice selected = find_physical_device(instance);
    if (selected == VK_NULL_HANDLE || count == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (devices != NULL) {
        if (*count == 0) {
            return VK_INCOMPLETE;
        }
        devices[0] = selected;
    }
    *count = 1;
    return VK_SUCCESS;
}

static VkResult enumerate_native_groups(VkInstance instance, uint32_t *count, VkPhysicalDeviceGroupProperties *groups)
{
    const VkPhysicalDevice selected = find_physical_device(instance);
    if (selected == VK_NULL_HANDLE || count == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkEnumeratePhysicalDeviceGroups enumerate = (PFN_vkEnumeratePhysicalDeviceGroups)loader.loader_resolver(
        instance, "vkEnumeratePhysicalDeviceGroups");
    if (enumerate == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint32_t available = 0;
    VkResult result = enumerate(instance, &available, NULL);
    if (result != VK_SUCCESS || available == 0) {
        return result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result;
    }
    const uint32_t capacity = available;
    VkPhysicalDeviceGroupProperties *native_groups = calloc(capacity, sizeof(*native_groups));
    if (native_groups == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    for (uint32_t index = 0; index < capacity; ++index) {
        native_groups[index].sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
    }
    result = enumerate(instance, &available, native_groups);
    if (result != VK_SUCCESS || available > capacity) {
        free(native_groups);
        return result == VK_SUCCESS ? VK_INCOMPLETE : result;
    }

    /* A multi-device group containing the selected card must not reveal
     * additional devices. Only publish an actual native singleton. */
    const VkPhysicalDeviceGroupProperties *matching_group = NULL;
    for (uint32_t index = 0; index < available; ++index) {
        const VkPhysicalDeviceGroupProperties *candidate = &native_groups[index];
        if (candidate->physicalDeviceCount == 1 && candidate->physicalDevices[0] == selected) {
            matching_group = candidate;
            break;
        }
    }
    if (matching_group == NULL) {
        result = VK_ERROR_INITIALIZATION_FAILED;
    } else if (groups != NULL && *count == 0) {
        result = VK_INCOMPLETE;
    } else {
        if (groups != NULL) {
            groups[0] = *matching_group;
        }
        *count = 1;
    }
    free(native_groups);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL enumerate_physical_groups(VkInstance instance, uint32_t *count,
                                                                VkPhysicalDeviceGroupProperties *groups)
{
    if (!begin_loader_call()) return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult result = enumerate_native_groups(instance, count, groups);
    end_loader_call();
    return result;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_device_proc_addr(VkDevice device, const char *name)
{
    if (device == VK_NULL_HANDLE || name == NULL || !begin_loader_call()) return NULL;
    const PFN_vkVoidFunction function = loader.device_resolver(device, name);
    end_loader_call();
    return function;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_instance_proc_addr(VkInstance instance, const char *name);

static PFN_vkVoidFunction resolve_instance(VkInstance instance, const char *name)
{
    if (instance != VK_NULL_HANDLE && find_physical_device(instance) == VK_NULL_HANDLE) {
        return NULL;
    }
    if (strcmp(name, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)get_instance_proc_addr;
    if (strcmp(name, "vkCreateInstance") == 0) return (PFN_vkVoidFunction)create_instance;
    if (strcmp(name, "vkEnumerateInstanceVersion") == 0) return (PFN_vkVoidFunction)enumerate_instance_version;
    if (strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0) return (PFN_vkVoidFunction)enumerate_instance_extensions;
    if (strcmp(name, "vkEnumerateInstanceLayerProperties") == 0) return (PFN_vkVoidFunction)enumerate_instance_layers;
    if (instance == VK_NULL_HANDLE) {
        return NULL;
    }
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)get_device_proc_addr;
    if (strcmp(name, "vkDestroyInstance") == 0) return (PFN_vkVoidFunction)destroy_instance;
    if (strcmp(name, "vkEnumeratePhysicalDevices") == 0) return (PFN_vkVoidFunction)enumerate_physical_devices;
    PFN_vkVoidFunction native = loader.loader_resolver(instance, name);
    if (native != NULL && (strcmp(name, "vkEnumeratePhysicalDeviceGroups") == 0 ||
                           strcmp(name, "vkEnumeratePhysicalDeviceGroupsKHR") == 0)) {
        return (PFN_vkVoidFunction)enumerate_physical_groups;
    }
    return native;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_instance_proc_addr(VkInstance instance, const char *name)
{
    if (name == NULL || !begin_loader_call()) return NULL;
    const PFN_vkVoidFunction function = resolve_instance(instance, name);
    end_loader_call();
    return function;
}

static VkResult check_versions(PFN_vkGetInstanceProcAddr loader_resolver, PFN_vk_icdGetInstanceProcAddr icd_resolver,
                                uint32_t *version)
{
    PFN_vk_icdNegotiateLoaderICDInterfaceVersion negotiate = (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)icd_resolver(
        VK_NULL_HANDLE, "vk_icdNegotiateLoaderICDInterfaceVersion");
    uint32_t interface_version = CURRENT_LOADER_ICD_INTERFACE_VERSION;
    if (negotiate == NULL || negotiate(&interface_version) != VK_SUCCESS ||
        interface_version < 7 || interface_version > CURRENT_LOADER_ICD_INTERFACE_VERSION) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    PFN_vkEnumerateInstanceVersion loader_version =
        (PFN_vkEnumerateInstanceVersion)loader_resolver(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    PFN_vkEnumerateInstanceVersion icd_version =
        (PFN_vkEnumerateInstanceVersion)icd_resolver(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    uint32_t native = 0;
    uint32_t provider = 0;
    if (loader_version == NULL || icd_version == NULL || loader_version(&native) != VK_SUCCESS ||
        icd_version(&provider) != VK_SUCCESS || VK_API_VERSION_VARIANT(native) != 0 ||
        VK_API_VERSION_VARIANT(provider) != 0 || native < VK_API_VERSION_1_3 || provider < VK_API_VERSION_1_3) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    *version = native < provider ? native : provider;
    return VK_SUCCESS;
}

VkResult ready_direct_vulkan_install_loader(PFN_vkGetInstanceProcAddr loader_resolver,
                                             PFN_vkGetDeviceProcAddr device_resolver,
                                             PFN_vk_icdGetInstanceProcAddr icd_resolver,
                                             const ReadyDirectVulkanSelector *selector,
                                             ReadyDirectVulkanLoaderFunctions *functions)
{
    if (loader_resolver == NULL || device_resolver == NULL || icd_resolver == NULL ||
        selector == NULL || functions == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!ready_direct_vulkan_vendor_supported(selector->vendor_id)) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    pthread_mutex_lock(&lock);
    if (loader.loader_resolver != NULL || installing || retired) {
        pthread_mutex_unlock(&lock);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    installing = true;
    pthread_mutex_unlock(&lock);

    uint32_t api_version = 0;
    VkResult result = check_versions(loader_resolver, icd_resolver, &api_version);
    PFN_vkEnumerateInstanceExtensionProperties icd_extensions = NULL;
    if (result == VK_SUCCESS) {
        icd_extensions = (PFN_vkEnumerateInstanceExtensionProperties)icd_resolver(
            VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
        if (icd_extensions == NULL) {
            result = VK_ERROR_INCOMPATIBLE_DRIVER;
        }
    }

    pthread_mutex_lock(&lock);
    if (result == VK_SUCCESS) {
        loader.loader_resolver = loader_resolver;
        loader.device_resolver = device_resolver;
        loader.icd_resolver = icd_resolver;
        loader.icd_extensions = icd_extensions;
        loader.api_version = api_version;
        loader.selector = *selector;
        if (selector->pci_address != NULL) {
            loader.pci_address = *selector->pci_address;
            loader.selector.pci_address = &loader.pci_address;
        }
        *functions = (ReadyDirectVulkanLoaderFunctions){get_instance_proc_addr, get_device_proc_addr};
    }
    installing = false;
    pthread_mutex_unlock(&lock);
    return result;
}

VkResult ready_direct_vulkan_retire_loader(void)
{
    pthread_mutex_lock(&lock);
    if (instances != NULL || installing || in_flight != 0) {
        pthread_mutex_unlock(&lock);
        return VK_NOT_READY;
    }
    if (loader.loader_resolver != NULL) {
        memset(&loader, 0, sizeof(loader));
        retired = true;
    }
    pthread_mutex_unlock(&lock);
    return VK_SUCCESS;
}
