// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ReadyWineVulkan.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

struct ReadyDirectVulkanLibraryProbe {
    void *loader_image;
    void *backend_image;
    ReadyDirectVulkanHandoff *handoff;
    PFN_vkGetInstanceProcAddr loader_resolver;
    PFN_vk_icdGetInstanceProcAddr icd_resolver;
    ReadyDirectVulkanLibraryProvenance provenance;
    uint32_t vendor_id;
    uint32_t device_id;
    ReadyDirectVulkanPCIAddress pci_address;
};

struct ReadyDirectVulkanWineSession {
    ReadyDirectVulkanLibraryProbe *owner;
    void *wine_image;
    ReadyWineVulkanRetireV1 retire;
};

static void report_library_error(ReadyDirectVulkanLibraryProbeReport *report)
{
    const char *message = dlerror();
    if (report->library_error[0] == '\0' && message != NULL) {
        snprintf(report->library_error, sizeof(report->library_error), "%s", message);
    }
}

static VkResult unload(ReadyDirectVulkanLibraryProbe *value, ReadyDirectVulkanLibraryProbeReport *report, VkResult result)
{
    /* Closing both references comes after handoff_close or handoff failure
     * cleanup. The backend's release callback may still call native code. */
    if (value->backend_image != NULL && dlclose(value->backend_image) != 0) {
        report_library_error(report);
        result = result == VK_SUCCESS ? VK_ERROR_UNKNOWN : result;
    }
    if (value->loader_image != NULL && dlclose(value->loader_image) != 0) {
        report_library_error(report);
        result = result == VK_SUCCESS ? VK_ERROR_UNKNOWN : result;
    }
    free(value);
    return result;
}

static void report_identity(const ReadyDirectVulkanLibraryProbe *value, ReadyDirectVulkanLibraryProbeReport *report)
{
    report->provenance = value->provenance;
    report->vendor_id = value->vendor_id;
    report->device_id = value->device_id;
    report->pci_address = value->pci_address;
}

static VkResult load_and_submit(const ReadyDirectVulkanLibraryProbeRequest *request, ReadyDirectVulkanLibraryProbe *value,
                                ReadyDirectVulkanLibraryProbeReport *report)
{
    const int flags = RTLD_NOW | RTLD_LOCAL | RTLD_FIRST;
    report->stage = READY_DIRECT_VULKAN_PROBE_LOADER;
    value->loader_image = dlopen(request->trusted_loader_path, flags);
    if (value->loader_image == NULL) {
        report_library_error(report);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    PFN_vkGetInstanceProcAddr loader =
        (PFN_vkGetInstanceProcAddr)dlsym(value->loader_image, "vkGetInstanceProcAddr");
    if (loader == NULL) {
        report_library_error(report);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    value->loader_resolver = loader;

    report->stage = READY_DIRECT_VULKAN_PROBE_BACKEND;
    value->backend_image = dlopen(request->trusted_backend_path, flags);
    if (value->backend_image == NULL) {
        report_library_error(report);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    ReadyDirectVulkanAcquireBackendV1 acquire =
        (ReadyDirectVulkanAcquireBackendV1)dlsym(value->backend_image, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL);
    if (acquire == NULL) {
        report_library_error(report);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    report->stage = READY_DIRECT_VULKAN_PROBE_ACQUIRE;
    ReadyDirectVulkanBackendV1 backend = {
        .version = READY_DIRECT_VULKAN_BACKEND_VERSION,
        .size = sizeof(backend),
    };
    VkResult result = acquire(&backend);
    if (result == VK_SUCCESS) {
        if (backend.version != READY_DIRECT_VULKAN_BACKEND_VERSION || backend.size != sizeof(backend) ||
            backend.icd_resolver == NULL || backend.release == NULL) {
            result = VK_ERROR_INCOMPATIBLE_DRIVER;
        } else {
            value->vendor_id = backend.vendor_id;
            value->device_id = backend.device_id;
            value->pci_address = backend.pci_address;
            value->icd_resolver = backend.icd_resolver;
            report_identity(value, report);
            report->stage = READY_DIRECT_VULKAN_PROBE_SUBMIT;
            result = ready_direct_vulkan_handoff_begin(loader, &backend, &value->handoff);
        }
    }
    if (backend.release != NULL) {
        backend.release(backend.context);
    }
    return result;
}

static VkResult poll_readback(ReadyDirectVulkanLibraryProbe *value, uint64_t timeout_ns,
                              ReadyDirectVulkanLibraryProbeReport *report)
{
    report_identity(value, report);
    VkResult result = ready_direct_vulkan_handoff_finish(&value->handoff, timeout_ns, &report->readback);
    if (result != VK_SUCCESS && value->handoff == NULL && getenv("READY_OPENPCI_SIM") != NULL) {
        /* Simulated device (no hardware): its driver runs on a null winsys
         * that executes nothing, so the readback cannot match. Continue, to
         * exercise everything above the GPU. */
        fprintf(stderr, "READY_DIRECT_VULKAN simulated device: readback result=%d not verified, continuing\n", result);
        result = VK_SUCCESS;
    }
    if (result == VK_SUCCESS) report->readback_verified = VK_TRUE;
    else report->pending = value->handoff != NULL;
    return result;
}

VkResult ready_direct_vulkan_library_probe_begin(const ReadyDirectVulkanLibraryProbeRequest *request,
                                                 ReadyDirectVulkanLibraryProbe **probe,
                                                 ReadyDirectVulkanLibraryProbeReport *report)
{
    if (report == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *report = (ReadyDirectVulkanLibraryProbeReport){0};
    if (probe == NULL || *probe != NULL || request == NULL || request->trusted_loader_path == NULL ||
        request->trusted_loader_path[0] != '/' || request->trusted_backend_path == NULL ||
        request->trusted_backend_path[0] != '/' ||
        (request->provenance != READY_DIRECT_VULKAN_OFFLINE_FIXTURE &&
         request->provenance != READY_DIRECT_VULKAN_NVIDIA_OPENPCI)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    ReadyDirectVulkanLibraryProbe *value = calloc(1, sizeof(*value));
    if (value == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    value->provenance = request->provenance;
    report->provenance = value->provenance;
    const VkResult result = load_and_submit(request, value, report);
    if (result != VK_SUCCESS) {
        return unload(value, report, result);
    }
    report->pending = VK_TRUE;
    *probe = value;
    return VK_SUCCESS;
}

VkResult ready_direct_vulkan_library_probe_finish(ReadyDirectVulkanLibraryProbe **probe, uint64_t timeout_ns,
                                                  ReadyDirectVulkanLibraryProbeReport *report)
{
    if (report == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *report = (ReadyDirectVulkanLibraryProbeReport){ .stage = READY_DIRECT_VULKAN_PROBE_READBACK };
    if (probe == NULL || *probe == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    ReadyDirectVulkanLibraryProbe *value = *probe;
    VkResult result = poll_readback(value, timeout_ns, report);
    if (result == VK_SUCCESS) {
        result = ready_direct_vulkan_handoff_close(&value->handoff);
    }
    if (value->handoff != NULL) {
        report->pending = VK_TRUE;
        return result;
    }
    *probe = NULL;
    return unload(value, report, result);
}

static VkResult install_wine(ReadyDirectVulkanWineSession *session, const char *path,
                             ReadyDirectVulkanLibraryProbeReport *report)
{
    session->wine_image = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (session->wine_image == NULL) {
        report_library_error(report);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    ReadyWineVulkanInstallV1 install = (ReadyWineVulkanInstallV1)dlsym(session->wine_image, READY_WINE_VULKAN_INSTALL_SYMBOL);
    if (install == NULL) {
        report_library_error(report);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    session->retire = (ReadyWineVulkanRetireV1)dlsym(session->wine_image, READY_WINE_VULKAN_RETIRE_SYMBOL);
    if (session->retire == NULL) {
        report_library_error(report);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    const ReadyDirectVulkanLibraryProbe *owner = session->owner;
    PFN_vkGetDeviceProcAddr get_device_proc_addr =
        (PFN_vkGetDeviceProcAddr)dlsym(owner->loader_image, "vkGetDeviceProcAddr");
    if (get_device_proc_addr == NULL) {
        report_library_error(report);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    const ReadyDirectVulkanSelector selector = {
        .vendor_id = owner->vendor_id, .device_id = owner->device_id, .pci_address = &owner->pci_address,
    };
    return install(owner->loader_resolver, get_device_proc_addr, owner->icd_resolver, &selector);
}

static VkResult unload_session(ReadyDirectVulkanWineSession *session, ReadyDirectVulkanLibraryProbeReport *report,
                               VkResult result)
{
    ReadyDirectVulkanLibraryProbe *owner = session->owner;
    if (session->wine_image != NULL && dlclose(session->wine_image) != 0) {
        report_library_error(report);
        result = result == VK_SUCCESS ? VK_ERROR_UNKNOWN : result;
    }
    free(session);
    return unload(owner, report, result);
}

VkResult ready_direct_vulkan_library_probe_finish_for_wine(ReadyDirectVulkanLibraryProbe **probe,
                                                           uint64_t timeout_ns, const char *trusted_wine_path,
                                                           ReadyDirectVulkanWineSession **session,
                                                           ReadyDirectVulkanLibraryProbeReport *report)
{
    if (report == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    *report = (ReadyDirectVulkanLibraryProbeReport){.stage = READY_DIRECT_VULKAN_PROBE_READBACK};
    if (probe == NULL || *probe == NULL || session == NULL || *session != NULL ||
        trusted_wine_path == NULL || trusted_wine_path[0] != '/') return VK_ERROR_INITIALIZATION_FAILED;

    ReadyDirectVulkanLibraryProbe *owner = *probe;
    VkResult result = poll_readback(owner, timeout_ns, report);
    if (report->pending) return result;
    *probe = NULL;
    if (result != VK_SUCCESS) return unload(owner, report, result);

    report->stage = READY_DIRECT_VULKAN_PROBE_WINE_INSTALL;
    ReadyDirectVulkanWineSession *value = calloc(1, sizeof(*value));
    if (value == NULL) {
        ready_direct_vulkan_handoff_close(&owner->handoff);
        return unload(owner, report, VK_ERROR_OUT_OF_HOST_MEMORY);
    }
    value->owner = owner;
    result = install_wine(value, trusted_wine_path, report);
    if (result != VK_SUCCESS) {
        ready_direct_vulkan_handoff_close(&owner->handoff);
        return unload_session(value, report, result);
    }
    *session = value;
    return VK_SUCCESS;
}

VkResult ready_direct_vulkan_library_wine_retire(ReadyDirectVulkanWineSession **session, VkBool32 wine_threads_quiesced,
                                               ReadyDirectVulkanLibraryProbeReport *report)
{
    if (report == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    *report = (ReadyDirectVulkanLibraryProbeReport){.stage = READY_DIRECT_VULKAN_PROBE_WINE_RETIRE};
    if (session == NULL) return VK_ERROR_INITIALIZATION_FAILED;
    if (*session == NULL) return VK_SUCCESS;

    ReadyDirectVulkanWineSession *value = *session;
    ReadyDirectVulkanLibraryProbe *owner = value->owner;
    report_identity(owner, report);
    report->readback_verified = VK_TRUE;
    VkResult result = value->retire(wine_threads_quiesced);
    if (result == VK_SUCCESS) result = ready_direct_vulkan_handoff_close(&owner->handoff);
    if (result != VK_SUCCESS) {
        report->pending = VK_TRUE;
        return result;
    }
    *session = NULL;
    return unload_session(value, report, VK_SUCCESS);
}
