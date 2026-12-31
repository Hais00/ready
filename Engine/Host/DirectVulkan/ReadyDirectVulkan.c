#include <stdio.h>
// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyDirectVulkan.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static bool supports_vulkan_1_3(uint32_t api_version)
{
    return VK_API_VERSION_VARIANT(api_version) == 0 && api_version >= VK_API_VERSION_1_3;
}

static VkResult match_pci_address(VkPhysicalDevice device,
                                  PFN_vkEnumerateDeviceExtensionProperties enumerate_extensions,
                                  PFN_vkGetPhysicalDeviceProperties2 get_properties,
                                  const ReadyDirectVulkanPCIAddress *expected, bool *matches)
{
    *matches = false;
    uint32_t count = 0;
    VkResult result = enumerate_extensions(device, NULL, &count, NULL);
    if (result != VK_SUCCESS || count == 0) {
        return result;
    }

    const uint32_t capacity = count;
    VkExtensionProperties *extensions = calloc(capacity, sizeof(*extensions));
    if (extensions == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    result = enumerate_extensions(device, NULL, &count, extensions);
    if (result != VK_SUCCESS || count > capacity) {
        free(extensions);
        return result == VK_SUCCESS ? VK_INCOMPLETE : result;
    }
    bool supports_pci_address = false;
    for (uint32_t index = 0; index < count; ++index) {
        if (strncmp(extensions[index].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME,
                    sizeof(extensions[index].extensionName)) == 0) {
            supports_pci_address = true;
            break;
        }
    }
    free(extensions);
    if (!supports_pci_address) {
        return VK_SUCCESS;
    }

    VkPhysicalDevicePCIBusInfoPropertiesEXT address = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT,
        .pciDomain = UINT32_MAX,
        .pciBus = UINT32_MAX,
        .pciDevice = UINT32_MAX,
        .pciFunction = UINT32_MAX,
    };
    VkPhysicalDeviceProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &address,
    };
    get_properties(device, &properties);
    *matches = address.pciDomain == expected->domain && address.pciBus == expected->bus &&
               address.pciDevice == expected->device && address.pciFunction == expected->function;
    return VK_SUCCESS;
}

static VkResult select_device(const ReadyDirectVulkanBinding *binding,
                              const ReadyDirectVulkanSelector *selector,
                              VkPhysicalDevice *physical_device)
{
    const PFN_vkGetInstanceProcAddr resolve = binding->get_instance_proc_addr;
    const VkInstance instance = binding->instance;
    PFN_vkEnumeratePhysicalDevices enumerate_devices =
        (PFN_vkEnumeratePhysicalDevices)resolve(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties2 get_properties =
        (PFN_vkGetPhysicalDeviceProperties2)resolve(instance, "vkGetPhysicalDeviceProperties2");
    PFN_vkEnumerateDeviceExtensionProperties enumerate_extensions = NULL;
    if (selector->pci_address != NULL) {
        enumerate_extensions = (PFN_vkEnumerateDeviceExtensionProperties)resolve(
            instance, "vkEnumerateDeviceExtensionProperties");
    }
    if (enumerate_devices == NULL || get_properties == NULL ||
        (selector->pci_address != NULL && enumerate_extensions == NULL)) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    uint32_t count = 0;
    VkResult result = enumerate_devices(instance, &count, NULL);
    if (result != VK_SUCCESS) {
        return result;
    }
    if (count == 0) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    const uint32_t capacity = count;
    VkPhysicalDevice *devices = calloc(capacity, sizeof(*devices));
    if (devices == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    result = enumerate_devices(instance, &count, devices);
    if (result != VK_SUCCESS || count > capacity) {
        free(devices);
        return result == VK_SUCCESS ? VK_INCOMPLETE : result;
    }

    VkPhysicalDevice selected = VK_NULL_HANDLE;
    uint32_t selected_version = 0;
    for (uint32_t index = 0; index < count; ++index) {
        const VkPhysicalDevice device = devices[index];
        if (device == VK_NULL_HANDLE) {
            result = VK_ERROR_INITIALIZATION_FAILED;
            break;
        }
        VkPhysicalDeviceDriverProperties driver = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
        VkPhysicalDeviceProperties2 properties = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &driver,
        };
        get_properties(device, &properties);
        fprintf(stderr, "READY_DIRECT_VULKAN device[%u]=%04x:%04x driver=%u type=%u api=%u.%u.%u want=%04x:%04x\n",
                index, properties.properties.vendorID, properties.properties.deviceID, driver.driverID,
                properties.properties.deviceType, VK_API_VERSION_MAJOR(properties.properties.apiVersion),
                VK_API_VERSION_MINOR(properties.properties.apiVersion), VK_API_VERSION_PATCH(properties.properties.apiVersion),
                selector->vendor_id, selector->device_id);
        if (properties.properties.vendorID != selector->vendor_id ||
            (selector->vendor_id != READY_DIRECT_VULKAN_APPLE_VENDOR &&
             properties.properties.deviceID != selector->device_id) ||
            driver.driverID != ready_direct_vulkan_driver(selector->vendor_id) ||
            properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ||
            properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) {
            continue;
        }
        if (selector->pci_address != NULL) {
            bool matches;
            result = match_pci_address(device, enumerate_extensions, get_properties, selector->pci_address, &matches);
            if (result != VK_SUCCESS) {
                break;
            }
            fprintf(stderr, "READY_DIRECT_VULKAN device[%u] pci_match=%d\n", index, matches);
            if (!matches) {
                continue;
            }
        }
        if (selected != VK_NULL_HANDLE) {
            result = VK_ERROR_INITIALIZATION_FAILED;
            break;
        }
        selected = device;
        selected_version = properties.properties.apiVersion;
    }
    free(devices);
    if (result != VK_SUCCESS) {
        return result;
    }
    if (selected == VK_NULL_HANDLE) {
        fprintf(stderr, "READY_DIRECT_VULKAN no device matched (%u enumerated)\n", count);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if (!supports_vulkan_1_3(selected_version)) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    *physical_device = selected;
    return VK_SUCCESS;
}

VkResult ready_direct_vulkan_open(PFN_vkGetInstanceProcAddr loader_resolver,
                                  PFN_vk_icdGetInstanceProcAddr icd_resolver,
                                  const ReadyDirectVulkanSelector *selector,
                                  ReadyDirectVulkanBinding *binding)
{
    const VkInstanceCreateInfo create_info = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    return ready_direct_vulkan_open_with_info(loader_resolver, icd_resolver, selector, &create_info, NULL, binding);
}

VkResult ready_direct_vulkan_open_with_info(PFN_vkGetInstanceProcAddr loader_resolver,
                                            PFN_vk_icdGetInstanceProcAddr icd_resolver,
                                            const ReadyDirectVulkanSelector *selector,
                                            const VkInstanceCreateInfo *create_info,
                                            const VkAllocationCallbacks *allocator,
                                            ReadyDirectVulkanBinding *binding)
{
    if (loader_resolver == NULL || icd_resolver == NULL || selector == NULL ||
        binding == NULL || binding->instance != VK_NULL_HANDLE || create_info == NULL ||
        create_info->sType != VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO ||
        (create_info->enabledExtensionCount != 0 && create_info->ppEnabledExtensionNames == NULL)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!ready_direct_vulkan_driver(selector->vendor_id)) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    const ReadyDirectVulkanPCIAddress *address = selector->pci_address;
    if (address != NULL && (address->bus > 255 || address->device > 31 || address->function > 7 ||
                            address->domain == UINT32_MAX)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (const VkBaseInStructure *next = create_info->pNext; next != NULL; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_LIST_LUNARG) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }

    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)loader_resolver(VK_NULL_HANDLE, "vkCreateInstance");
    PFN_vkEnumerateInstanceVersion enumerate_version =
        (PFN_vkEnumerateInstanceVersion)loader_resolver(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    if (create_instance == NULL || enumerate_version == NULL) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    uint32_t loader_version = 0;
    VkResult result = enumerate_version(&loader_version);
    if (result != VK_SUCCESS) {
        return result;
    }
    if (!supports_vulkan_1_3(loader_version) ||
        icd_resolver(VK_NULL_HANDLE, "vk_icdNegotiateLoaderICDInterfaceVersion") == NULL) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    /* The loader negotiates interface 7 or later with the supplied ICD.
     * Global extension enumeration can discover system ICDs; requesting
     * the extension at creation lets its absence fail without a fallback. */
    const VkDirectDriverLoadingInfoLUNARG driver = {
        .sType = VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_INFO_LUNARG,
        .pfnGetInstanceProcAddr = icd_resolver,
    };
    const VkDirectDriverLoadingListLUNARG drivers = {
        .sType = VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_LIST_LUNARG,
        .pNext = create_info->pNext,
        .mode = VK_DIRECT_DRIVER_LOADING_MODE_EXCLUSIVE_LUNARG,
        .driverCount = 1,
        .pDrivers = &driver,
    };
    VkApplicationInfo application = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Ready In Process",
        .apiVersion = VK_API_VERSION_1_3,
    };
    if (create_info->pApplicationInfo != NULL) {
        application = *create_info->pApplicationInfo;
        if (VK_API_VERSION_VARIANT(application.apiVersion) != 0) {
            return VK_ERROR_INCOMPATIBLE_DRIVER;
        }
        if (!supports_vulkan_1_3(application.apiVersion)) {
            application.apiVersion = VK_API_VERSION_1_3;
        }
    }
    VkInstanceCreateInfo exclusive_info = *create_info;
    exclusive_info.pNext = &drivers;
    exclusive_info.pApplicationInfo = &application;
    bool has_direct_extension = false;
    for (uint32_t index = 0; index < create_info->enabledExtensionCount; ++index) {
        const char *name = create_info->ppEnabledExtensionNames[index];
        if (name == NULL) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (strcmp(name, VK_LUNARG_DIRECT_DRIVER_LOADING_EXTENSION_NAME) == 0) {
            has_direct_extension = true;
        }
    }
    const char **extensions = NULL;
    if (!has_direct_extension) {
        const uint32_t count = create_info->enabledExtensionCount;
        if (count == UINT32_MAX || (extensions = calloc((size_t)count + 1, sizeof(*extensions))) == NULL) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        for (uint32_t index = 0; index < count; ++index) {
            extensions[index] = create_info->ppEnabledExtensionNames[index];
        }
        extensions[count] = VK_LUNARG_DIRECT_DRIVER_LOADING_EXTENSION_NAME;
        exclusive_info.enabledExtensionCount = count + 1;
        exclusive_info.ppEnabledExtensionNames = extensions;
    }
    ReadyDirectVulkanBinding candidate = { .get_instance_proc_addr = loader_resolver };
    if (allocator != NULL) {
        candidate.allocator = *allocator;
        candidate.has_allocator = VK_TRUE;
    }
    result = create_instance(&exclusive_info, allocator, &candidate.instance);
    free(extensions);
    if (result != VK_SUCCESS) {
        return result;
    }
    if (candidate.instance == VK_NULL_HANDLE) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    candidate.destroy_instance = (PFN_vkDestroyInstance)loader_resolver(candidate.instance, "vkDestroyInstance");
    if (candidate.destroy_instance == NULL) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    result = select_device(&candidate, selector, &candidate.physical_device);
    if (result != VK_SUCCESS) {
        ready_direct_vulkan_close(&candidate);
        return result;
    }
    *binding = candidate;
    return VK_SUCCESS;
}

void ready_direct_vulkan_close(ReadyDirectVulkanBinding *binding)
{
    if (binding != NULL) {
        if (binding->instance != VK_NULL_HANDLE && binding->destroy_instance != NULL) {
            binding->destroy_instance(binding->instance, binding->has_allocator ? &binding->allocator : NULL);
        }
        *binding = (ReadyDirectVulkanBinding){0};
    }
}
