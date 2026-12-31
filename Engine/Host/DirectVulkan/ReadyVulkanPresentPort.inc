// SPDX-License-Identifier: GPL-3.0-only
// The monitor of a card that another process owns (READY_VULKAN_PRESENT=display in a
// client of the shared owner). Part of ReadyVulkanPresent.m: the same telemetry,
// present ids, timing and latency records as its other swapchains, with the pictures
// in ReadyPortPresent.h. The times come from the owner's flips.

static ReadyPort *game_port;
static void game_port_open(void)
{
    ReadyOpenScanoutPort open = (ReadyOpenScanoutPort)dlsym(RTLD_DEFAULT, READY_SCANOUT_PORT_SYMBOL);
    Dl_info self;
    char path[PATH_MAX];
    if (!open && dladdr((const void *)game_port_open, &self) && strlcpy(path, self.dli_fname, sizeof(path)) < sizeof(path)) {
        /* The client driver of this app, loaded by the process already. */
        char *name = strrchr(path, '/');
        if (name && strlcpy(name + 1, "ReadyGPUClient.dylib", sizeof(path) - (size_t)(name + 1 - path)) < sizeof(path)) {
            void *client = dlopen(path, RTLD_LAZY | RTLD_NOLOAD);
            if (client) open = (ReadyOpenScanoutPort)dlsym(client, READY_SCANOUT_PORT_SYMBOL);
        }
    }
    game_port = ready_port_api_v1()->create(open);
    if (game_port) ready_port_api_v1()->hud(game_port, getenv("READY_DISPLAY_LIBRARY_LAYERS_MODEL"));
}

/* NULL unless another process owns the card. */
static ReadyPort *shared_monitor(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    const char *owner = getenv("READY_SHARED_OWNER");
    if (!owner || *owner != '/') return NULL;
    pthread_once(&once, game_port_open);
    return game_port;
}
static ReadyPort *port_mode(void) { return display_mode() ? shared_monitor() : NULL; }

int ready_vulkan_present_monitor(unsigned wait_ms, ReadyScanoutMode *mode, ReadyScanoutOutputs *outputs)
{
    ReadyPort *port = shared_monitor();
    return port ? ready_port_api_v1()->mode(port, wait_ms, mode, outputs) : 1;
}

/* The port's device extensions, where the driver has them and the game has not asked. */
static uint32_t port_extensions(const VkExtensionProperties *native, uint32_t native_count, const char **names, uint32_t kept)
{
    ReadyPort *port = port_mode();
    uint32_t count = 0;
    const char *const *wanted = port ? ready_port_api_v1()->extensions(port, &count) : NULL;
    for (uint32_t i = 0; i < count && i < PORT_EXTENSIONS; ++i) {
        bool present = !native || !listed(native, native_count, wanted[i]);
        for (uint32_t k = 0; k < kept; ++k) present |= !strcmp(names[k], wanted[i]);
        if (!present) names[kept++] = wanted[i];
    }
    return kept;
}

static void port_record(void *context, VkCommandBuffer commands, uint32_t i, bool after)
{
    ready_swapchain *s = context;
    if (!after) s->CmdResetQueryPool(commands, s->stream_queries, 2 * i, 2);
    s->CmdWriteTimestamp(commands, after ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         s->stream_queries, 2 * i + (after ? 1u : 0u));
}

static void port_drawn(void *context, uint32_t i, uint64_t presented, VkResult result)
{
    ready_swapchain *s = context;
    (void)presented;
    gputime_frame();
    if (result != VK_SUCCESS) {
        int expected = VK_SUCCESS;
        atomic_compare_exchange_strong(&s->sticky_error, &expected, result);
        return;
    }
    const uint64_t id = s->image_latency[i];
    if (id) {
        uint64_t game_end = 0, copy_end = 0;
        if (!s->stream_queries || !lat_encode_times(s, i, &game_end, &copy_end)) game_end = copy_end = now_ns();
        lat_gpu_done(s, id, game_end, copy_end);
        lat_shown(s, id, now_ns());
    }
    timing_stage(s, i, VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT | VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT);
    timing_wait_target(s, i);
}

static void port_ended(void *context, uint32_t i, uint64_t presented, uint64_t flip)
{
    ready_swapchain *s = context;
    struct latency_state *state = atomic_load(&s->lat);
    if (flip) {
        atomic_fetch_add(&stat_presented, 1);
        if (state && s->image_latency[i]) lat_on_screen(state, s->image_latency[i], flip);
        if (s->counters) ready_telemetry_kms_flip(s->counters, presented, flip);
    }
    timing_shown_at(s, i, flip != 0, flip);
    present_complete(s, s->image_present_id[i]);
}

static void port_queue_lock(void *context) { pthread_mutex_lock(&((device_record *)context)->queue_lock); }
static void port_queue_unlock(void *context) { pthread_mutex_unlock(&((device_record *)context)->queue_lock); }

/* The monitor can change while the game runs. Ready draws its layers for this size. */
static void port_facts(ready_swapchain *s)
{
    ReadyScanoutMode mode = {0};
    (void)ready_port_api_v1()->mode(game_port, 0, &mode, NULL);
    const uint32_t mhz = mode.refresh_millihz ? mode.refresh_millihz : 60000;
    if (s->refresh_ns && mode.width == s->native_extent.width && mode.height == s->native_extent.height &&
        s->refresh_ns == UINT64_C(1000000000000) / mhz) return;
    s->native_extent = (VkExtent2D){mode.width, mode.height};
    s->refresh_ns = UINT64_C(1000000000000) / mhz;
    stream_publish_display(s->counters, s->extent, s->native_extent, mhz);
}

/* Each picture of a FIFO swapchain has its refresh. Any other one is replaced by a newer
 * one, IMMEDIATE too: the plane changes with the refresh. */
/* The layer's mode (effective_mode) for the port: FIFO waits for the refresh, MAILBOX
 * shows the newest frame at the refresh, IMMEDIATE flips at once where KMS can. */
static VkPresentModeKHR port_present_mode(const ready_swapchain *s, VkPresentModeKHR mode)
{
    if (mode == VK_PRESENT_MODE_IMMEDIATE_KHR || mode == VK_PRESENT_MODE_MAILBOX_KHR) return mode;
    return present_mode_syncs(s, mode) ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_MAILBOX_KHR;
}

static VkResult create_port_swapchain(device_record *d, ready_surface *surface, const VkSwapchainCreateInfoKHR *info,
                                      VkSwapchainKHR *output)
{
    const ReadyPortAPI *api = ready_port_api_v1();
    ready_swapchain *s = calloc(1, sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->magic = SWAPCHAIN_MAGIC;
    s->counters = ready_telemetry_writer_open(getenv(READY_TELEMETRY_ENVIRONMENT));
    s->device = d;
    s->surface = surface;
    s->extent = info->imageExtent;
    s->format = info->imageFormat;
    s->policy = ready_presentation_policy();
    s->mode = effective_mode(s->policy, info->presentMode);
    for (uint32_t k = 0; k < MAX_IMAGES; ++k) s->image_timing[k] = -1;
    stream_timer_setup(s, d->queue_family);
    const ReadyPortDevice device = {d->instance, d->physical, d->device, next.next_instance, d->GetDeviceProcAddr,
                                    d->queue, d->queue_family, d, port_queue_lock, port_queue_unlock};
    const ReadyPortEvents events = {s, s->stream_queries ? port_record : NULL, port_drawn, port_ended};
    VkSwapchainCreateInfoKHR wanted = *info;
    wanted.presentMode = port_present_mode(s, s->mode);
    const VkResult result = api->swapchain(game_port, &device, &wanted, s->policy, &events, &s->port);
    if (result != VK_SUCCESS) { free_swapchain(s); return result; }
    const VkImage *images;
    s->count = api->images(s->port, &images);
    memcpy(s->images, images, s->count * sizeof(*images));
    s->created_ns = now_ns();
    port_facts(s);
    *output = (VkSwapchainKHR)(uintptr_t)s;
    return VK_SUCCESS;
}

static void free_port_swapchain(ready_swapchain *s)
{
    device_record *d = s->device;
    ready_port_api_v1()->release(s->port); /* no event comes after this */
    free(s->timings);
    free(s->google);
    if (s->stream_queries) s->DestroyQueryPool(d->device, s->stream_queries, NULL);
    if (s->frame_clock) {
        pthread_mutex_lock(&d->queue_lock);
        ready_gpu_frame_destroy(s->frame_clock);
        pthread_mutex_unlock(&d->queue_lock);
    }
    ready_telemetry_writer_close(s->counters);
    s->magic = 0;
    free(s);
}

static VkResult acquire_port(ready_swapchain *s, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t *index)
{
    const uint64_t started = now_ns();
    uint32_t i = 0;
    VkResult result = ready_port_api_v1()->acquire(s->port, timeout, &i);
    if (result != VK_SUCCESS) return result;
    result = signal_acquire(s->device, semaphore, fence);
    if (result != VK_SUCCESS) { ready_port_api_v1()->cancel(s->port, i); return result; }
    s->acquire_begin[i] = started;
    s->acquire_end[i] = now_ns();
    s->acquire_tid[i] = dtrace_tid();
    *index = i;
    return VK_SUCCESS;
}

static VkResult present_port(ready_swapchain *s, uint32_t i, uint32_t wait_count, const VkSemaphore *waits,
                             VkPresentModeKHR mode, uint64_t present_id)
{
    device_record *d = s->device;
    port_facts(s);
    s->image_present_id[i] = present_id;
    s->image_latency[i] = atomic_load(&s->lat) || latency_report_s() > 0 || low_latency_setting()
        ? lat_present(s, present_id, s->present_ns[i], i) : 0;
    const VkResult result = ready_port_api_v1()->present(s->port, i, port_present_mode(s, mode),
                                                        wait_count, waits, s->present_ns[i], s->image_latency[i] != 0);
    s->last_queue = d->queue;
    s->last_lock = &d->queue_lock;
    if (result != VK_SUCCESS) {
        timing_shown(s, i, false);
        present_complete(s, present_id);
    }
    return result;
}
