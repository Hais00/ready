// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
#include "ReadyKmsOutput.h"
#include "ready_linux_drm.h"
#include "ready_hdr10.h"
#define READY_DISPLAY_COLOR_NO_PORT
#include "ReadyDisplayColor.h"
#include "ready_kms_pattern.h"
#include "ready_host_format.h"
#include "ready_display_state.h"
#include "lkl_openpci_bridge.h"
#include <lkl/linux/mman.h>
#include <unistd.h>
#include <time.h>
#include <poll.h>

#include <errno.h>
#include <lkl.h>
#include <lkl/asm-generic/poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(struct hdr_output_metadata) == 32 && sizeof(struct drm_mode_property_enum) == 40, "Linux DRM UAPI");
enum { HDR_BUFFERS = 64 };
struct kms_hdr {
    uint32_t metadata, color, depth, format, blob;
    uint32_t edid_bytes;
    uint8_t identification[4096];
    uint64_t edid, original_color, original_depth, original_format, bt2020, p3, srgb, rgb;
    uint64_t levels[13]; /* property values indexed by requested channel bits */
    unsigned depth_flag;
    struct ready_sink_color sink;
    uint32_t pending, active;
    uint32_t framebuffers[HDR_BUFFERS], keys[HDR_BUFFERS];
};

struct kms_output {
    struct kms_hdr hdr;
    _Atomic uint32_t presented_hdr_edid; /* read by the hotplug monitor */
    bool displayport, hdmi;
    uint32_t clock_khz;
    int fd;
    uint32_t crtc, plane;
    uint32_t fb_property, in_property, out_property;
    struct drm_format_modifier_blob *formats;
    /* Set when Ready itself sets the mode: the first submit carries it. */
    int modeset;
    uint32_t connector, mode_blob, width, height;
    uint32_t connector_crtc, link_status, crtc_mode, crtc_active, crtc_vrr, plane_crtc;
    uint32_t src[4], dst[4];
    bool scrambled; /* the mode needs HDMI's scrambling */
};

int ready_elf_duplicate_primary_drm(void);
void ready_elf_mark_primary_scanout(void);
int ready_display_library_kms_open_mode_v1(const char *connector, uint32_t width, uint32_t height,
                                           uint32_t refresh_millihz, ReadyKmsOutput *output);
int ready_display_library_drm_connector_id(const char *connector, uint32_t *id);

/* Atomic properties (CRTC_ID, MODE_ID, ACTIVE...) are visible only to atomic clients. */
static void enable_atomic(int fd)
{
    struct drm_set_client_cap universal = {DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1};
    struct drm_set_client_cap atomic = {DRM_CLIENT_CAP_ATOMIC, 1};
    (void)lkl_sys_ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, (uintptr_t)&universal);
    (void)lkl_sys_ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, (uintptr_t)&atomic);
}

static int find_property(int fd, uint32_t object, uint32_t type, const char *name,
                         uint32_t *id, uint64_t *value)
{
    uint32_t ids[64];
    uint64_t values[64];
    struct drm_mode_obj_get_properties properties = {
        .obj_id = object, .obj_type = type, .count_props = 64,
        .props_ptr = (uintptr_t)ids, .prop_values_ptr = (uintptr_t)values,
    };
    const long result = lkl_sys_ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, (uintptr_t)&properties);
    if (result < 0) return (int)result;
    if (properties.count_props > 64) return -EOVERFLOW;
    for (uint32_t i = 0; i < properties.count_props; ++i) {
        struct drm_mode_get_property property = {.prop_id = ids[i]};
        if (lkl_sys_ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, (uintptr_t)&property) == 0 &&
            !strncmp(name, property.name, sizeof(property.name))) {
            if (id) *id = ids[i];
            if (value) *value = values[i];
            return 0;
        }
    }
    return -ENOENT;
}

static struct drm_format_modifier_blob *read_formats(int fd, uint32_t plane)
{
    uint64_t id;
    if (find_property(fd, plane, DRM_MODE_OBJECT_PLANE, "IN_FORMATS", NULL, &id) || !id || id > UINT32_MAX)
        return NULL;
    struct drm_mode_get_blob request = {.blob_id = (uint32_t)id};
    if (lkl_sys_ioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, (uintptr_t)&request) < 0 ||
        request.length < sizeof(struct drm_format_modifier_blob)) return NULL;
    const uint32_t length = request.length;
    struct drm_format_modifier_blob *blob = malloc(length);
    if (!blob) return NULL;
    request.data = (uintptr_t)blob;
    if (lkl_sys_ioctl(fd, DRM_IOCTL_MODE_GETPROPBLOB, (uintptr_t)&request) < 0 || request.length != length ||
        blob->version != 1 || blob->formats_offset > length || blob->modifiers_offset > length ||
        blob->formats_offset % _Alignof(uint32_t) || blob->modifiers_offset % _Alignof(struct drm_format_modifier) ||
        blob->count_formats > (length - blob->formats_offset) / sizeof(uint32_t) ||
        blob->count_modifiers > (length - blob->modifiers_offset) / sizeof(struct drm_format_modifier)) {
        free(blob);
        return NULL;
    }
    return blob;
}

static size_t kms_modifiers(void *context, uint32_t format, uint64_t *out, size_t capacity)
{
    const struct kms_output *kms = context;
    const struct drm_format_modifier_blob *blob = kms->formats;
    const uint32_t *formats = (const void *)((const char *)blob + blob->formats_offset);
    const struct drm_format_modifier *mods = (const void *)((const char *)blob + blob->modifiers_offset);
    uint32_t index = 0;
    while (index < blob->count_formats && formats[index] != format) ++index;
    if (index == blob->count_formats) return 0;
    size_t count = 0;
    for (uint32_t i = 0; i < blob->count_modifiers; ++i) {
        if (index < mods[i].offset || index - mods[i].offset >= 64) continue;
        if (!(mods[i].formats & (UINT64_C(1) << (index - mods[i].offset)))) continue;
        if (out && count < capacity) out[count] = mods[i].modifier;
        ++count;
    }
    return count;
}

/* Fields are connector-local. Query enum names rather than assuming that a
 * numeric value has the same meaning on the next connector or driver. */
static bool hdr_enum(int fd, uint32_t property, const char *name, uint64_t *value)
{
    struct drm_mode_property_enum entries[64];
    struct drm_mode_get_property p = {.prop_id = property, .enum_blob_ptr = (uintptr_t)entries, .count_enum_blobs = 64};
    if (lkl_sys_ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, (uintptr_t)&p) || !(p.flags & DRM_MODE_PROP_ENUM) ||
        (p.flags & DRM_MODE_PROP_IMMUTABLE) || p.count_enum_blobs > 64) return false;
    for (uint32_t i = 0; i < p.count_enum_blobs; ++i) {
        if (!strncmp(entries[i].name, name, sizeof(entries[i].name))) {
            *value = entries[i].value;
            return true;
        }
    }
    return false;
}

static int hdr_property(struct kms_output *kms, const char *name, uint32_t *id, uint64_t *value)
{
    return find_property(kms->fd, kms->connector, DRM_MODE_OBJECT_CONNECTOR, name, id, value);
}

/* A link notification can give an unchanged monitor a new DRM blob
 * number. Preserve the active mode only for the exact same EDID bytes.
 * Missing, resized or unreadable blobs still invalidate the color plan. */
static bool same_sink(const struct kms_output *kms, uint64_t id)
{
    const struct kms_hdr *plan = &kms->hdr;
    if (!id || id > UINT32_MAX || !plan->edid_bytes) return false;
    if (id == plan->edid) return true;
    uint8_t data[sizeof(plan->identification)];
    struct drm_mode_get_blob read = {.blob_id = (uint32_t)id, .length = plan->edid_bytes, .data = (uintptr_t)data};
    return !lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_GETPROPBLOB, (uintptr_t)&read) &&
        read.length == plan->edid_bytes && !memcmp(data, plan->identification, read.length);
}

static bool hdr_edid_current(struct kms_output *kms)
{
    uint64_t id = 0;
    return !hdr_property(kms, "EDID", NULL, &id) && same_sink(kms, id);
}

/* Properties and EDID belong to one connector. The saved SDR values survive
 * all library retries, and games never inherit a library color request. */
static int color_capabilities(struct kms_output *kms, struct kms_hdr *plan)
{
    uint64_t current = 0;
    if (hdr_property(kms, "EDID", NULL, &plan->edid) || !plan->edid || plan->edid > UINT32_MAX)
        return READY_KMS_UNSUPPORTED;
    uint8_t *edid = plan->identification;
    struct drm_mode_get_blob read = {.blob_id = (uint32_t)plan->edid};
    if (lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_GETPROPBLOB, (uintptr_t)&read) ||
        read.length < 128 || read.length > sizeof(plan->identification)) return READY_KMS_UNSUPPORTED;
    const uint32_t length = read.length;
    read.data = (uintptr_t)edid;
    if (lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_GETPROPBLOB, (uintptr_t)&read) || read.length != length ||
        !ready_color_edid(edid, length, &plan->sink)) return READY_KMS_UNSUPPORTED;
    plan->edid_bytes = length;
    int rc = hdr_property(kms, "HDR_OUTPUT_METADATA", &plan->metadata, &current);
    if ((rc && rc != -ENOENT) || current) return READY_KMS_UNSUPPORTED;
    rc = hdr_property(kms, "Colorspace", &plan->color, &plan->original_color);
    if (rc && rc != -ENOENT) return READY_KMS_UNSUPPORTED;
    if (!rc) {
        if (plan->original_color && !hdr_enum(kms->fd, plan->color, "Default", &plan->srgb)) return READY_KMS_UNSUPPORTED;
        if (plan->sink.bt2020) hdr_enum(kms->fd, plan->color, "BT2020_RGB", &plan->bt2020);
        if (plan->sink.p3) hdr_enum(kms->fd, plan->color, "DCI-P3_RGB_D65", &plan->p3);
    }
    rc = hdr_property(kms, "max bpc", &plan->depth, &plan->original_depth);
    if (!rc) {
        uint64_t range[2] = {0};
        struct drm_mode_get_property p = {.prop_id = plan->depth, .values_ptr = (uintptr_t)range, .count_values = 2};
        if (lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_GETPROPERTY, (uintptr_t)&p) || !(p.flags & DRM_MODE_PROP_RANGE) ||
            (p.flags & DRM_MODE_PROP_IMMUTABLE) || p.count_values != 2) return READY_KMS_UNSUPPORTED;
        plan->depth_flag = READY_COLOR_MAX_BPC;
        rc = hdr_property(kms, "color format", &plan->format, &plan->original_format);
        if (!rc) {
            if (!hdr_enum(kms->fd, plan->format, "RGB", &plan->rgb)) return READY_KMS_UNSUPPORTED;
        } else if (rc != -ENOENT) return READY_KMS_UNSUPPORTED;
        for (unsigned bits = 8; bits <= 12; bits += 2)
            if (range[0] <= bits && bits <= range[1]) plan->levels[bits] = bits;
    } else if (rc == -ENOENT) {
        rc = hdr_property(kms, "NV_CONNECTOR_OUTPUT_BPC", &plan->depth, &plan->original_depth);
        if (!rc) {
            if (hdr_property(kms, "NV_CONNECTOR_COLOR_FORMAT", &plan->format, &plan->original_format) ||
                !hdr_enum(kms->fd, plan->format, "RGB", &plan->rgb)) return READY_KMS_UNSUPPORTED;
            plan->depth_flag = READY_COLOR_EXPLICIT;
            hdr_enum(kms->fd, plan->depth, "8", &plan->levels[8]);
            hdr_enum(kms->fd, plan->depth, "10", &plan->levels[10]);
            hdr_enum(kms->fd, plan->depth, "12", &plan->levels[12]);
        } else if (rc != -ENOENT) return READY_KMS_UNSUPPORTED;
    } else return READY_KMS_UNSUPPORTED;
    return 0;
}

static int hdr_blob(struct kms_output *kms)
{
    if (kms->hdr.blob) return 0;
    /* ST 2084, BT.2020 RGB / D65. Chromaticities use 0.00002 units, peak
     * and MaxCLL use cd/m2 and black uses 0.0001 cd/m2. MaxFALL unknown. */
    const struct hdr_output_metadata metadata = {
        .hdmi_metadata_type1 = {.eotf = 2, .display_primaries = {{35400, 14600}, {8500, 39850}, {6550, 2300}},
            .white_point = {15635, 16450}, .max_display_mastering_luminance = 1000,
            .min_display_mastering_luminance = 1, .max_cll = 1000}};
    struct drm_mode_create_blob blob = {.data = (uintptr_t)&metadata, .length = sizeof(metadata)};
    int rc = (int)lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_CREATEPROPBLOB, (uintptr_t)&blob);
    if (rc || !blob.blob_id) return rc ? rc : READY_KMS_UNSUPPORTED;
    kms->hdr.blob = blob.blob_id;
    return 0;
}

/* DP without a writable depth control never receives a fabricated depth.
 * For HDMI use only the RGB deep-color bits and the sink's TMDS budget.
 * FRL and DP bandwidth depend on link training: leave the final decision
 * to TEST_ONLY on the complete mode and the driver's real atomic commit. */
static bool color_depth(const struct kms_output *kms, unsigned bits)
{
    const struct kms_hdr *p = &kms->hdr;
    if (p->depth && !p->levels[bits]) return false;
    if (bits == 8) return true;
    if (kms->displayport) return p->sink.depth >= bits;
    if (!p->depth || (kms->hdmi && !p->sink.hdmi)) return false;
    if (p->sink.hdmi) {
        if (!(bits == 12 ? p->sink.dc36 : p->sink.dc30)) return false;
        if (!p->sink.frl && p->sink.tmds_khz && (uint64_t)kms->clock_khz * bits > 8ull * p->sink.tmds_khz)
            return false;
        return true;
    }
    return p->sink.depth >= bits;
}

/* A key is generated by the owner after negotiation, never supplied by a
 * client. Each framebuffer keeps its key until CLOSEFB, including when
 * an old library lease is being replaced by a new one. Zero is legacy SDR. */
enum { COLOR_HDR = 1 << 8, COLOR_DEEP = 1 << 9 };

static const char *packed_name(uint32_t fourcc)
{
    switch (fourcc) {
    case READY_COLOR_XR24: return "XR24";
    case READY_COLOR_XR30: return "XR30";
    case READY_COLOR_XB30: return "XB30";
    case READY_COLOR_AR30: return "AR30";
    case READY_COLOR_AB30: return "AB30";
    default: return "none";
    }
}

static int select_color(const ReadyKmsOutput *output, ReadyDisplayColor *color, bool *deep, uint32_t *key, bool legacy)
{
    if (!output || output->modifiers != kms_modifiers || !output->context ||
        !ready_display_color_valid(color)) return -EINVAL;
    struct kms_output *kms = output->context;
    if (!kms->mode_blob) return READY_KMS_UNSUPPORTED;
    const uint32_t packed = ready_display_choose_10bit(kms, kms_modifiers);
    struct kms_hdr *p = &kms->hdr;
    if (!p->edid) {
        struct kms_hdr plan = {0};
        int rc = color_capabilities(kms, &plan);
        if (rc) return rc;
        *p = plan;
        fprintf(stderr, "READY_KMS_SINK dp=%d edid_bpc=%u pq=%d bt2020=%d p3=%d metadata=%d bt2020_rgb=%d p3_d65=%d depth_control=%d packed=%s layouts=%zu\n",
                kms->displayport, p->sink.depth, p->sink.pq, p->sink.bt2020, p->sink.p3, !!p->metadata,
                !!p->bt2020, !!p->p3, !!p->depth, packed_name(packed), packed ? kms_modifiers(kms, packed, NULL, 0) : 0);
    }
    if (!hdr_edid_current(kms)) return -ESTALE;
    const bool manual = color->hdr == READY_HDR_10;
    const bool auto_hdr = color->hdr == READY_HDR_AUTO && color->depth != 8 &&
                          (color->space == READY_SPACE_AUTO || color->space == READY_SPACE_BT2020);
    const bool pq = (manual || auto_hdr) && p->metadata && p->bt2020 && p->sink.pq;
    unsigned bits = color->depth ? color->depth : 12;
    if (manual && pq && bits == 8) bits = 10;
    if (!packed) bits = 8;
    while (bits > 8 && !color_depth(kms, bits)) bits -= 2;
    const bool hdr = pq && bits >= 10 && !hdr_blob(kms);
    if (legacy && !hdr) {
        if (!p->active && !p->pending && !p->blob) *p = (struct kms_hdr){0};
        return READY_KMS_UNSUPPORTED;
    }
    if (!hdr && color->depth == 8) bits = 8;
    unsigned space = READY_SPACE_SRGB;
    if (hdr) space = READY_SPACE_BT2020;
    else if (color->space == READY_SPACE_P3 && p->p3) space = READY_SPACE_P3;
    else if (color->space >= READY_SPACE_P3 && p->bt2020) space = READY_SPACE_BT2020;
    const unsigned depth = p->depth && color_depth(kms, bits) ? bits : 0;
    unsigned flags = depth ? p->depth_flag : 0;
    if ((color->depth && color->depth != depth) || (manual && !hdr) ||
        (color->space && color->space != space)) flags |= READY_COLOR_FALLBACK;
    *deep = bits >= 10;
    *key = depth | (space << 4) | (hdr ? COLOR_HDR : 0) | (*deep ? COLOR_DEEP : 0);
    p->pending = *key;
    color->flags = flags;
    color->depth = depth;
    color->space = space;
    color->hdr = hdr ? READY_HDR_10 : READY_HDR_OFF;
    fprintf(stderr, "READY_KMS_COLOR request_bpc=%u flags=%u scanout=%s space=%u transfer=%s\n",
            depth, flags, *deep ? packed_name(packed) : "XR24", space, hdr ? "PQ" : space == READY_SPACE_BT2020 ? "BT2020" : "sRGB");
    return 0;
}

int ready_kms_color_v1(const ReadyKmsOutput *, ReadyDisplayColor *, bool *, uint32_t *);
int ready_kms_color_v1(const ReadyKmsOutput *output, ReadyDisplayColor *color, bool *deep, uint32_t *key)
{
    return select_color(output, color, deep, key, false);
}

int ready_kms_hdr_v1(const ReadyKmsOutput *output);
int ready_kms_hdr_v1(const ReadyKmsOutput *output)
{
    ReadyDisplayColor color = {READY_DISPLAY_COLOR_VERSION, sizeof(color), 10, READY_HDR_10, READY_SPACE_BT2020, 0};
    uint32_t key;
    bool deep;
    return select_color(output, &color, &deep, &key, true);
}

static uint32_t color_buffer(const struct kms_output *kms, uint32_t framebuffer)
{
    if (kms->hdr.edid && framebuffer)
        for (unsigned i = 0; i < HDR_BUFFERS; ++i)
            if (kms->hdr.framebuffers[i] == framebuffer) return kms->hdr.keys[i];
    return 0;
}

static unsigned color_properties(const struct kms_hdr *p, uint32_t key, uint32_t *keys, uint64_t *values)
{
    const unsigned space = (key >> 4) & 15, depth = key & 15;
    unsigned n = 0;
    if (p->metadata) { keys[n] = p->metadata; values[n++] = key & COLOR_HDR ? p->blob : 0; }
    if (p->color) {
        keys[n] = p->color;
        values[n++] = !key ? p->original_color : space == READY_SPACE_BT2020 ? p->bt2020 :
                      space == READY_SPACE_P3 ? p->p3 : p->srgb;
    }
    if (p->depth) { keys[n] = p->depth; values[n++] = depth ? p->levels[depth] : p->original_depth; }
    if (p->format) { keys[n] = p->format; values[n++] = key ? p->rgb : p->original_format; }
    return n;
}

static int kms_modeset(struct kms_output *, uint32_t, int, int *, uint32_t);
static int kms_close_framebuffer(void *, uint32_t);

static int import_color(struct kms_output *kms, const ReadyKmsImage *image, uint32_t key, uint32_t *framebuffer)
{
    if (key && (key != kms->hdr.pending || image->plane_count != 1 || image->width != kms->width ||
        image->height != kms->height || !hdr_edid_current(kms))) return READY_KMS_UNSUPPORTED;
    if (ready_display_is_10bit(image->format) != !!(key & COLOR_DEEP)) return READY_KMS_UNSUPPORTED;
    if (key && image->format != ((key & COLOR_DEEP) ? ready_display_choose_10bit(kms, kms_modifiers) : READY_COLOR_XR24))
        return READY_KMS_UNSUPPORTED;
    if (image->plane_count < 1 || image->plane_count > READY_KMS_MAX_PLANES) return -EINVAL;
    struct drm_mode_fb_cmd2 fb = {
        .width = image->width, .height = image->height, .pixel_format = image->format,
        .flags = DRM_MODE_FB_MODIFIERS,
    };
    *framebuffer = 0;
    long result = 0;
    for (uint32_t i = 0; i < image->plane_count; ++i) {
        struct drm_prime_handle prime = {.fd = image->fd[i]};
        result = lkl_sys_ioctl(kms->fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, (uintptr_t)&prime);
        if (result < 0) break;
        fb.handles[i] = prime.handle;
        fb.pitches[i] = image->pitch[i];
        fb.offsets[i] = image->offset[i];
        fb.modifier[i] = image->modifier;
    }
    if (!result) result = lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_ADDFB2, (uintptr_t)&fb);
    if (!result) *framebuffer = fb.fb_id;
    for (uint32_t i = 0; i < image->plane_count; ++i) {
        if (!fb.handles[i]) continue;
        uint32_t prior = 0;
        while (prior < i && fb.handles[prior] != fb.handles[i]) ++prior;
        if (prior == i) {
            struct drm_gem_close gem = {.handle = fb.handles[i]};
            (void)lkl_sys_ioctl(kms->fd, DRM_IOCTL_GEM_CLOSE, (uintptr_t)&gem);
        }
    }
    if (!result && key) {
        unsigned i = 0;
        while (i < HDR_BUFFERS && kms->hdr.framebuffers[i]) ++i;
        if (i == HDR_BUFFERS) result = -ENOSPC;
        else {
            kms->hdr.framebuffers[i] = fb.fb_id;
            kms->hdr.keys[i] = key;
            result = kms_modeset(kms, fb.fb_id, -1, NULL, DRM_MODE_ATOMIC_TEST_ONLY);
        }
        if (result) {
            (void)kms_close_framebuffer(kms, fb.fb_id);
            *framebuffer = 0;
        }
        fprintf(stderr, "READY_KMS_COLOR test=%s status=%ld\n", packed_name(image->format), result);
    }
    return (int)result;
}

static int kms_import(void *context, const ReadyKmsImage *image, uint32_t *framebuffer)
{
    struct kms_output *kms = context;
    return import_color(kms, image, ready_display_is_10bit(image->format) ? kms->hdr.pending : 0, framebuffer);
}

int ready_kms_import_color_v1(const ReadyKmsOutput *, const ReadyKmsImage *, uint32_t, uint32_t *);
int ready_kms_import_color_v1(const ReadyKmsOutput *output, const ReadyKmsImage *image, uint32_t key, uint32_t *framebuffer)
{
    if (!output || output->import_image != kms_import || !output->context || !key) return -EINVAL;
    return import_color(output->context, image, key, framebuffer);
}

static int kms_close_framebuffer(void *context, uint32_t framebuffer)
{
    struct kms_output *kms = context;
    if (kms->hdr.edid) {
        for (unsigned i = 0; i < HDR_BUFFERS; ++i)
            if (kms->hdr.framebuffers[i] == framebuffer) kms->hdr.framebuffers[i] = 0;
    }
    /* CLOSEFB leaves a currently scanned-out buffer on its plane up to the
     * next flip. This lets Qt replace the final game frame at its own present. */
    struct drm_mode_closefb close_fb = {.fb_id = framebuffer};
    return (int)lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_CLOSEFB, (uintptr_t)&close_fb);
}

static int kms_modeset(struct kms_output *kms, uint32_t framebuffer, int render_fence, int *flip_fence, uint32_t flags)
{
    uint32_t objects[3] = {kms->connector, kms->crtc, kms->plane};
    uint32_t counts[3] = {1, 0, 0};
    uint32_t properties[24];
    uint64_t values[24];
    uint32_t n = 0;
    properties[n] = kms->connector_crtc; values[n++] = kms->crtc;
    /* DRM requires userspace to reset BAD link-status during the atomic
     * modeset. Setting GOOD requests retraining, it does not prove sync. */
    if (kms->link_status) {
        properties[n] = kms->link_status; values[n++] = 0;
        ++counts[0];
    }
    const uint32_t key = color_buffer(kms, framebuffer);
    if (key || kms->hdr.active) {
        if (key && !hdr_edid_current(kms)) return READY_KMS_UNSUPPORTED;
        n += color_properties(&kms->hdr, key, properties + n, values + n);
        counts[0] = n;
    }
    properties[n] = kms->crtc_mode; values[n++] = kms->mode_blob;
    properties[n] = kms->crtc_active; values[n++] = 1;
    /* Fixed refresh: Ready keeps the monitor's timing (no VRR/LFC keeper). */
    if (kms->crtc_vrr) { properties[n] = kms->crtc_vrr; values[n++] = 0; }
    if (flip_fence) { properties[n] = kms->out_property; values[n++] = (uintptr_t)flip_fence; }
    counts[1] = n - counts[0];
    const uint32_t plane_start = n;
    properties[n] = kms->fb_property; values[n++] = framebuffer;
    properties[n] = kms->plane_crtc; values[n++] = kms->crtc;
    for (int i = 0; i < 4; ++i) { properties[n] = kms->src[i]; values[n++] = i < 2 ? 0 : (uint64_t)(i == 2 ? kms->width : kms->height) << 16; }
    for (int i = 0; i < 4; ++i) { properties[n] = kms->dst[i]; values[n++] = i < 2 ? 0 : (i == 2 ? kms->width : kms->height); }
    properties[n] = kms->in_property; values[n++] = (uint64_t)(int64_t)render_fence;
    counts[2] = n - plane_start;
    struct drm_mode_atomic commit = {
        .flags = flags | DRM_MODE_ATOMIC_ALLOW_MODESET, .count_objs = 3,
        .objs_ptr = (uintptr_t)objects, .count_props_ptr = (uintptr_t)counts,
        .props_ptr = (uintptr_t)properties, .prop_values_ptr = (uintptr_t)values,
    };
    if (flip_fence) *flip_fence = -1;
    const long result = lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_ATOMIC, (uintptr_t)&commit);
    if (!result && !(flags & DRM_MODE_ATOMIC_TEST_ONLY)) {
        if (kms->hdr.active != key)
            fprintf(stderr, "READY_KMS_COLOR committed=%u hdr=%d requested_bpc=%u\n", key, !!(key & COLOR_HDR), key & 15);
        kms->hdr.active = key;
        kms->presented_hdr_edid = key ? (uint32_t)kms->hdr.edid : 0;
        kms->modeset = 0;
    }
    return result ? (int)result : (!flip_fence || *flip_fence >= 0 ? 0 : -EIO);
}

static int kms_submit(void *context, uint32_t framebuffer, int render_fence, int *flip_fence)
{
    struct kms_output *kms = context;
    ready_elf_mark_primary_scanout();
    if (kms->modeset || kms->hdr.active != color_buffer(kms, framebuffer)) {
        const int checked = kms_modeset(kms, framebuffer, -1, NULL, DRM_MODE_ATOMIC_TEST_ONLY);
        if (checked) return checked;
        return kms_modeset(kms, framebuffer, render_fence, flip_fence, DRM_MODE_ATOMIC_NONBLOCK);
    }
    const uint32_t objects[] = {kms->plane, kms->crtc};
    const uint32_t counts[] = {2, 1};
    const uint32_t properties[] = {kms->fb_property, kms->in_property, kms->out_property};
    const uint64_t values[] = {framebuffer, (uint64_t)(int64_t)render_fence, (uintptr_t)flip_fence};
    struct drm_mode_atomic commit = {
        .flags = DRM_MODE_ATOMIC_NONBLOCK, .count_objs = 2, .objs_ptr = (uintptr_t)objects,
        .count_props_ptr = (uintptr_t)counts, .props_ptr = (uintptr_t)properties,
        .prop_values_ptr = (uintptr_t)values,
    };
    *flip_fence = -1;
    const long result = lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_ATOMIC, (uintptr_t)&commit);
    return result ? (int)result : (*flip_fence >= 0 ? 0 : -EIO);
}

/* Linux 7.3.8 drm_atomic_uapi.c only allows no-op CRTC properties on
 * async flips. Use ACTIVE unchanged to include the CRTC in set_async_flip().
 * A blocking atomic commit provides completion without changing OUT_FENCE_PTR.
 * ASYNC asks for immediate scanout, independently of NONBLOCK. */
__attribute__((visibility("default"))) int ready_kms_immediate_v1(
    const ReadyKmsOutput *output, uint32_t framebuffer, int render_fence)
{
    if (!output || output->submit != kms_submit || !output->context) return -EINVAL;
    struct kms_output *kms = output->context;
    if (!framebuffer) {
        struct drm_get_cap cap = {.capability = DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP};
        if (lkl_sys_ioctl(kms->fd, DRM_IOCTL_GET_CAP, (uintptr_t)&cap) || !cap.value)
            return READY_KMS_UNSUPPORTED;
        if (!kms->crtc_active && find_property(kms->fd, kms->crtc, DRM_MODE_OBJECT_CRTC,
                                              "ACTIVE", &kms->crtc_active, NULL))
            return READY_KMS_UNSUPPORTED;
        return 0;
    }
    if (!kms->crtc_active || kms->modeset || kms->hdr.active != color_buffer(kms, framebuffer))
        return READY_KMS_UNSUPPORTED;
    const uint32_t objects[] = {kms->plane, kms->crtc};
    const uint32_t counts[] = {2, 1};
    const uint32_t properties[] = {kms->fb_property, kms->in_property, kms->crtc_active};
    const uint64_t values[] = {framebuffer, (uint64_t)(int64_t)render_fence, 1};
    struct drm_mode_atomic commit = {
        .flags = DRM_MODE_PAGE_FLIP_ASYNC, .count_objs = 2, .objs_ptr = (uintptr_t)objects,
        .count_props_ptr = (uintptr_t)counts, .props_ptr = (uintptr_t)properties,
        .prop_values_ptr = (uintptr_t)values,
    };
    const long result = lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_ATOMIC, (uintptr_t)&commit);
    if (result == -EINVAL || result == -EOPNOTSUPP || result == -ENOSYS) return READY_KMS_UNSUPPORTED;
    return (int)result;
}

static int kms_wait_fence(int fence, uint64_t timeout_ns)
{
    struct lkl_pollfd p = {.fd = fence, .events = LKL_POLLIN};
    struct __lkl__kernel_timespec timeout = {.tv_sec = (int64_t)(timeout_ns / UINT64_C(1000000000)),
        .tv_nsec = (int64_t)(timeout_ns % UINT64_C(1000000000))};
    const long result = lkl_sys_ppoll(&p, 1, timeout_ns == UINT64_MAX ? NULL : &timeout, NULL, 0);
    return result <= 0 ? (int)result : ((p.revents & LKL_POLLIN) ? 1 : -EIO);
}

static void kms_close_fd(int fd)
{
    if (fd >= 0) (void)lkl_sys_close((unsigned)fd);
}

static void kms_close(void *context)
{
    struct kms_output *kms = context;
    if (kms->hdr.blob) {
        struct drm_mode_destroy_blob blob = {.blob_id = kms->hdr.blob};
        (void)lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, (uintptr_t)&blob);
    }
    if (kms->mode_blob) {
        struct drm_mode_destroy_blob blob = {.blob_id = kms->mode_blob};
        (void)lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_DESTROYPROPBLOB, (uintptr_t)&blob);
    }
    kms_close_fd(kms->fd);
    free(kms->formats);
    free(kms);
}

/* A nonzero count reads the current KMS list without forcing HPD/EDID
 * detection. Probe once if it is empty. Never consume a short array after
 * hotplug changes the count between GETCONNECTOR calls. */
static int connector_modes(int fd, uint32_t id, struct drm_mode_modeinfo modes[256],
                           uint32_t encoders[16], struct drm_mode_get_connector *info)
{
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (attempt) {
            *info = (struct drm_mode_get_connector){.connector_id = id};
            if (lkl_sys_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, (uintptr_t)info) < 0) return -EIO;
        }
        *info = (struct drm_mode_get_connector){.connector_id = id, .count_modes = 256,
            .modes_ptr = (uintptr_t)modes, .count_encoders = 16, .encoders_ptr = (uintptr_t)encoders};
        if (lkl_sys_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, (uintptr_t)info) < 0) return -EIO;
        if (info->count_modes > 256 || info->count_encoders > 16) return -EOVERFLOW;
        if (info->connection == 1 && info->count_modes) return 0;
    }
    return -ENODEV;
}

static int progressive_mode(const struct drm_mode_modeinfo *m)
{
    /* Exclude interlaced, doublescan and stereo timings. */
    return m->htotal && m->vtotal && m->clock && m->vscan <= 1 &&
           !(m->flags & ((1u << 4) | (1u << 5) | (31u << 14)));
}

static uint32_t mode_refresh(const struct drm_mode_modeinfo *m)
{
    const uint64_t pixels = (uint64_t)m->htotal * m->vtotal;
    return (uint32_t)(((uint64_t)m->clock * 1000000u + pixels / 2) / pixels);
}

/* The resident KMS presenter needs no VkDisplayKHR. Return the actual
 * width, height and mHz triples accepted by the very same DRM connector. */
int ready_display_library_kms_modes_v1(const char *connector, uint32_t (*out)[3], unsigned capacity);
__attribute__((visibility("default"))) int ready_display_library_kms_modes_v1(
    const char *connector, uint32_t (*out)[3], unsigned capacity)
{
    uint32_t id;
    if (!out || !capacity || ready_display_library_drm_connector_id(connector, &id) < 0) return -EINVAL;
    int fd = ready_elf_duplicate_primary_drm();
    if (fd < 0) return fd;
    enable_atomic(fd);
    struct drm_mode_modeinfo modes[256];
    uint32_t encoders[16];
    struct drm_mode_get_connector info;
    int rc = connector_modes(fd, id, modes, encoders, &info);
    lkl_sys_close(fd);
    if (rc) return rc;
    unsigned count = 0;
    for (unsigned i = 0; i < info.count_modes && count < capacity; ++i) {
        if (!progressive_mode(&modes[i])) continue;
        out[count][0] = modes[i].hdisplay;
        out[count][1] = modes[i].vdisplay;
        out[count++][2] = mode_refresh(&modes[i]);
    }
    return (int)count;
}

static int atomic_commit(const struct kms_output *kms, uint32_t flags, uint32_t count, const uint32_t *objects,
                         const uint32_t *counts, const uint32_t *properties, const uint64_t *values)
{
    struct drm_mode_atomic commit = {
        .flags = flags, .count_objs = count, .objs_ptr = (uintptr_t)objects, .count_props_ptr = (uintptr_t)counts,
        .props_ptr = (uintptr_t)properties, .prop_values_ptr = (uintptr_t)values,
    };
    return (int)lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_ATOMIC, (uintptr_t)&commit);
}

/* Turn off an output of ready_display_library_kms_open_mode_v1. The picture goes
 * first, while the CRTC runs: nvidia-drm waits for that flip's event, which never
 * comes from a head that is already off, and then blocks for three seconds. */
int ready_kms_off_v1(const ReadyKmsOutput *output);
__attribute__((visibility("default"))) int ready_kms_off_v1(const ReadyKmsOutput *output)
{
    if (!output || output->submit != kms_submit || !output->context) return -EINVAL;
    struct kms_output *kms = output->context;
    if (kms->modeset || !kms->crtc_active) return 0; /* nothing was shown */
    int fence = -1;
    const uint32_t picture[] = {kms->plane, kms->crtc}, picture_counts[] = {2, 1};
    const uint32_t picture_properties[] = {kms->fb_property, kms->plane_crtc, kms->out_property};
    const uint64_t picture_values[] = {0, 0, (uintptr_t)&fence};
    int rc = -EBUSY;
    for (unsigned i = 0; rc == -EBUSY && i < 100; ++i) {
        rc = atomic_commit(kms, DRM_MODE_ATOMIC_NONBLOCK, 2, picture, picture_counts, picture_properties, picture_values);
        if (rc == -EBUSY) usleep(1000); /* the last flip is under way */
    }
    const int gone = !rc && fence >= 0 ? kms_wait_fence(fence, 200000000) : rc;
    kms_close_fd(fence);
    const uint32_t head[] = {kms->connector, kms->crtc};
    uint32_t head_counts[] = {1, 2}, head_properties[7] = {kms->connector_crtc};
    uint64_t head_values[7] = {0};
    if (kms->hdr.active)
        head_counts[0] += color_properties(&kms->hdr, 0, head_properties + 1, head_values + 1);
    head_properties[head_counts[0]] = kms->crtc_mode;
    head_properties[head_counts[0] + 1] = kms->crtc_active;
    rc = atomic_commit(kms, DRM_MODE_ATOMIC_ALLOW_MODESET, 2, head, head_counts, head_properties, head_values);
    if (!rc) { kms->modeset = 1; kms->hdr.active = 0; kms->presented_hdr_edid = 0; }
    fprintf(stderr, "READY_KMS_OUTPUT off picture=%d status=%d\n", gone, rc);
    return rc;
}

/* Ready drives the output itself: the connector's CRTC and primary plane, the
 * requested mode (exact refresh in mHz from the mode timings) and fixed refresh.
 * The mode is applied with the first frame. An output whose CRTC is already
 * active in DRM keeps it and its plane. */
__attribute__((visibility("default"))) int ready_display_library_kms_open_mode_v1(const char *connector, uint32_t width,
    uint32_t height, uint32_t refresh_millihz, ReadyKmsOutput *output)
{
    if (!output || output->version != READY_KMS_OUTPUT_VERSION || output->size != sizeof(*output) || !width || !height)
        return -EINVAL;
    uint32_t connector_id;
    const int connector_result = ready_display_library_drm_connector_id(connector, &connector_id);
    if (connector_result < 0) return connector_result;
    int step = 0;
    struct kms_output *kms = calloc(1, sizeof(*kms));
    if (!kms) return -ENOMEM;
    kms->fd = ready_elf_duplicate_primary_drm();
    if (kms->fd < 0) { const int result = kms->fd; kms_close(kms); return result; }
    enable_atomic(kms->fd);
    kms->connector = connector_id;
    struct drm_mode_modeinfo modes[256];
    uint32_t encoders[16];
    struct drm_mode_get_connector info;
    if (connector_modes(kms->fd, connector_id, modes, encoders, &info)) { step = 1; goto unavailable; }
    kms->displayport = info.connector_type == 10; /* DRM_MODE_CONNECTOR_DisplayPort */
    kms->hdmi = info.connector_type == 11 || info.connector_type == 12; /* HDMI A or B */
    int chosen = -1;
    uint64_t best = UINT64_MAX;
    for (uint32_t i = 0; i < info.count_modes; ++i) {
        const struct drm_mode_modeinfo *m = &modes[i];
        if (!progressive_mode(m) || m->hdisplay != width || m->vdisplay != height || !m->htotal || !m->vtotal) continue;
        const uint64_t millihz = mode_refresh(m);
        const uint64_t distance = refresh_millihz ? (millihz > refresh_millihz ? millihz - refresh_millihz : refresh_millihz - millihz) : 0;
        if (distance < best) { best = distance; chosen = (int)i; }
    }
    if (chosen < 0 || (refresh_millihz && best > 500)) { step = 3; goto unavailable; }
    kms->clock_khz = modes[chosen].clock;
    fprintf(stderr, "READY_KMS_OUTPUT mode=%ux%u clock_khz=%u totals=%ux%u\n",
            width, height, modes[chosen].clock, modes[chosen].htotal, modes[chosen].vtotal);
    struct drm_mode_create_blob blob = {.data = (uintptr_t)&modes[chosen], .length = sizeof(modes[chosen])};
    if (lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_CREATEPROPBLOB, (uintptr_t)&blob) < 0) { step = 4; goto unavailable; }
    kms->mode_blob = blob.blob_id;
    kms->scrambled = info.connector_type == 11 && modes[chosen].clock > 340000;
    kms->width = width;
    kms->height = height;
    /* The CRTC: the one already driving this connector, else the first an encoder can use. */
    uint32_t crtcs[32];
    struct drm_mode_card_res resources = {.crtc_id_ptr = (uintptr_t)crtcs, .count_crtcs = 32};
    if (lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_GETRESOURCES, (uintptr_t)&resources) < 0 || resources.count_crtcs > 32)
        { step = 5; goto unavailable; }
    uint64_t current = 0;
    if (find_property(kms->fd, connector_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", &kms->connector_crtc, &current))
        { step = 6; goto unavailable; }
    uint64_t link_status = 0;
    if (!find_property(kms->fd, connector_id, DRM_MODE_OBJECT_CONNECTOR, "link-status", &kms->link_status, &link_status))
        fprintf(stderr, "READY_KMS_OUTPUT connector=%s link_status=%llu\n", connector, (unsigned long long)link_status);
    int crtc_index = -1;
    for (uint32_t i = 0; i < resources.count_crtcs; ++i) if (current && crtcs[i] == current) crtc_index = (int)i;
    for (uint32_t e = 0; crtc_index < 0 && e < info.count_encoders && e < 16; ++e) {
        struct drm_mode_get_encoder encoder = {.encoder_id = encoders[e]};
        if (lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_GETENCODER, (uintptr_t)&encoder) < 0) continue;
        for (uint32_t i = 0; i < resources.count_crtcs; ++i)
            if (encoder.possible_crtcs & (1u << i)) { crtc_index = (int)i; break; }
    }
    if (crtc_index < 0) { step = 7; goto unavailable; }
    kms->crtc = crtcs[crtc_index];
    /* Its primary plane. */
    uint32_t planes[64];
    struct drm_mode_get_plane_res list = {.plane_id_ptr = (uintptr_t)planes, .count_planes = 64};
    if (lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, (uintptr_t)&list) < 0 || list.count_planes > 64)
        { step = 8; goto unavailable; }
    for (uint32_t i = 0; i < list.count_planes && !kms->plane; ++i) {
        struct drm_mode_get_plane plane = {.plane_id = planes[i]};
        uint64_t type;
        if (lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_GETPLANE, (uintptr_t)&plane) < 0 ||
            !(plane.possible_crtcs & (1u << crtc_index))) continue;
        if (!find_property(kms->fd, plane.plane_id, DRM_MODE_OBJECT_PLANE, "type", NULL, &type) && type == 1)
            kms->plane = plane.plane_id;
    }
    static const char *const src_names[4] = {"SRC_X", "SRC_Y", "SRC_W", "SRC_H"};
    static const char *const dst_names[4] = {"CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"};
    if (!kms->plane ||
        find_property(kms->fd, kms->plane, DRM_MODE_OBJECT_PLANE, "FB_ID", &kms->fb_property, NULL) ||
        find_property(kms->fd, kms->plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", &kms->plane_crtc, NULL) ||
        find_property(kms->fd, kms->plane, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD", &kms->in_property, NULL) ||
        find_property(kms->fd, kms->crtc, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR", &kms->out_property, NULL) ||
        find_property(kms->fd, kms->crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", &kms->crtc_mode, NULL) ||
        find_property(kms->fd, kms->crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", &kms->crtc_active, NULL)) { step = 9; goto unavailable; }
    for (int i = 0; i < 4; ++i)
        if (find_property(kms->fd, kms->plane, DRM_MODE_OBJECT_PLANE, src_names[i], &kms->src[i], NULL) ||
            find_property(kms->fd, kms->plane, DRM_MODE_OBJECT_PLANE, dst_names[i], &kms->dst[i], NULL)) { step = 10; goto unavailable; }
    if (find_property(kms->fd, kms->crtc, DRM_MODE_OBJECT_CRTC, "VRR_ENABLED", &kms->crtc_vrr, NULL)) kms->crtc_vrr = 0;
    kms->formats = read_formats(kms->fd, kms->plane);
    if (!kms->formats) { step = 11; goto unavailable; }
    kms->modeset = 1;
    *output = (ReadyKmsOutput){
        .version = READY_KMS_OUTPUT_VERSION, .size = sizeof(*output), .context = kms,
        .width = width, .height = height, .modifiers = kms_modifiers,
        .import_image = kms_import, .close_framebuffer = kms_close_framebuffer, .submit = kms_submit,
        .wait_fence = kms_wait_fence, .close_fd = kms_close_fd, .close = kms_close,
    };
    return 0;
unavailable:
    fprintf(stderr, "READY_KMS_OUTPUT mode open failed step=%d connector=%s mode=%ux%u@%u fd=%d\n",
            step, connector, width, height, refresh_millihz, kms->fd);
    kms_close(kms);
    return -ENODEV;
}

/* The host reads this atomic counter without entering the LKL scheduler.
 * The Linux callback never waits for the host, opens a DRM file or probes. */
extern unsigned ready_lkl_drm_hotplug_generation(void) __attribute__((weak_import));

static int force_connector(int fd, uint32_t id)
{
    struct drm_mode_get_connector info = {.connector_id = id};
    long rc = lkl_sys_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, (uintptr_t)&info);
    if (rc) return (int)rc;
    fprintf(stderr, "READY_KMS connector=%u connection=%u modes=%u\n", id, info.connection, info.count_modes);
    return info.connection == 1 && info.count_modes ? 0 : -ENODEV;
}

static int pattern_commit(struct kms_output *kms, uint32_t fb)
{
    int result = kms_modeset(kms, fb, -1, NULL, DRM_MODE_ATOMIC_TEST_ONLY);
    fprintf(stderr, "READY_MODETEST TEST_ONLY=%d crtc=%u plane=%u fb=%u\n",
            result, kms->crtc, kms->plane, fb);
    if (result) return result;
    ready_elf_mark_primary_scanout();
    result = kms_modeset(kms, fb, -1, NULL, 0);
    fprintf(stderr, "READY_MODETEST commit=%d\n", result);
    return result;
}

/* One GPU per kernel. Zero is also a valid initial event generation. */
__attribute__((visibility("default"))) int ready_kms_generation_v1(unsigned *epoch)
{
    if (!epoch || !ready_lkl_drm_hotplug_generation) return -ENOSYS;
    *epoch = ready_lkl_drm_hotplug_generation();
    return 0;
}

/* The outputs that carry a monitor, with the kernel's own names (drm_connector.c):
 * sysfs, ready_display_state.c and the settings know them by these. DVI sends the
 * same signal as HDMI. Any other output keeps no name and is not offered. */
static void name_connector(ready_display_state *state, uint32_t type, uint32_t number)
{
    static const struct { uint32_t type; int kind; const char *name; } outputs[] = {
        {2, READY_DISPLAY_KIND_HDMI, "DVI-I"}, {3, READY_DISPLAY_KIND_HDMI, "DVI-D"},
        {10, READY_DISPLAY_KIND_DISPLAYPORT, "DP"}, {11, READY_DISPLAY_KIND_HDMI, "HDMI-A"},
    };
    for (unsigned i = 0; i < sizeof(outputs) / sizeof(outputs[0]); ++i) {
        if (outputs[i].type != type) continue;
        state->kind = outputs[i].kind;
        ready_host_snprintf(state->name, sizeof(state->name), "%s-%u", outputs[i].name, number);
    }
}

/* Probe only at startup and after hotplug. Supplying a mode slot makes
 * GETCONNECTOR a cached read, even when the caller owns DRM master.
 * DisplayPort outputs come first: without a choice in the settings the first is
 * used, and a second monitor on HDMI does not take the place of a connected DP. */
static int drm_connectors(int fd, ready_display_state *out, unsigned capacity, int refresh)
{
    uint32_t ids[64];
    struct drm_mode_card_res res = {.connector_id_ptr = (uintptr_t)ids, .count_connectors = 64};
    long rc = lkl_sys_ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, (uintptr_t)&res);
    if (rc) return (int)rc;
    if (res.count_connectors > 64) return -EOVERFLOW;
    unsigned count = 0, ports = 0;
    for (unsigned i = 0; i < res.count_connectors; ++i) {
        struct drm_mode_modeinfo slot;
        struct drm_mode_get_connector info = {.connector_id = ids[i], .count_modes = refresh ? 0 : 1,
                                             .modes_ptr = refresh ? 0 : (uintptr_t)&slot};
        rc = lkl_sys_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, (uintptr_t)&info);
        if (rc == -ENOENT) continue;
        if (rc) return (int)rc;
        if (info.connection != 1 || !info.count_modes) continue;
        if (count == capacity) return -EOVERFLOW;
        ready_display_state state = {.id = ids[i], .connected = 1, .awake = -1, .signal = -1,
            .locked = -1, .input = -1, .power_mode = -1, .frl = -1};
        name_connector(&state, info.connector_type, info.connector_type_id);
        ready_host_snprintf(state.detail, sizeof(state.detail), "drm connector=%u modes=%u", ids[i], info.count_modes);
        if (refresh) fprintf(stderr, "READY_KMS detected=%s %s\n", state.name, state.detail);
        const unsigned at = state.kind == READY_DISPLAY_KIND_DISPLAYPORT ? ports++ : count;
        memmove(out + at + 1, out + at, (count++ - at) * sizeof(*out));
        out[at] = state;
    }
    return (int)count;
}

__attribute__((visibility("default"))) int ready_kms_connectors_v1(ready_display_state *out, unsigned capacity, int refresh)
{
    if (!out || !capacity) return -EINVAL;
    int fd = ready_elf_duplicate_primary_drm();
    if (fd < 0) return fd;
    enable_atomic(fd);
    int rc = drm_connectors(fd, out, capacity, refresh);
    lkl_sys_close(fd);
    return rc;
}

/* The picture's width and height in millimeters, from the monitor's EDID.
 * Zero where the monitor declares none. */
int ready_display_library_kms_size_v1(const char *connector, uint32_t (*millimeters)[2]);
__attribute__((visibility("default"))) int ready_display_library_kms_size_v1(const char *connector, uint32_t (*millimeters)[2])
{
    uint32_t id;
    if (!millimeters || ready_display_library_drm_connector_id(connector, &id) < 0) return -EINVAL;
    const int fd = ready_elf_duplicate_primary_drm();
    if (fd < 0) return fd;
    struct drm_mode_modeinfo slot;
    struct drm_mode_get_connector info = {.connector_id = id, .count_modes = 1, .modes_ptr = (uintptr_t)&slot};
    const long rc = lkl_sys_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, (uintptr_t)&info);
    lkl_sys_close(fd);
    if (rc) return (int)rc;
    if (info.connection != 1) return -ENODEV;
    (*millimeters)[0] = info.mm_width;
    (*millimeters)[1] = info.mm_height;
    return 0;
}

/* 0 disconnected, 1 connected but not driving this CRTC, 2 active.
 * Never manufacture AUX lane status from a successful KMS commit. */
__attribute__((visibility("default"))) int ready_kms_status_v1(const ReadyKmsOutput *output, int refresh)
{
    if (!output || output->submit != kms_submit || !output->context) return -EINVAL;
    const struct kms_output *kms = output->context;
    struct drm_mode_modeinfo slot;
    struct drm_mode_get_connector info = {.connector_id = kms->connector, .count_modes = refresh ? 0 : 1,
                                          .modes_ptr = refresh ? 0 : (uintptr_t)&slot};
    long rc = lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_GETCONNECTOR, (uintptr_t)&info);
    if (rc) return (int)rc;
    if (info.connection != 1 || !info.count_modes) return 0;
    /* A receiver swap may have coalesced into a single connected event.
     * Retire the old format even if the connector and timing look identical. */
    const uint32_t prior = kms->presented_hdr_edid;
    if (refresh && prior) {
        uint64_t now = 0;
        if (find_property(kms->fd, kms->connector, DRM_MODE_OBJECT_CONNECTOR, "EDID", NULL, &now) ||
            (now != prior && !same_sink(kms, now))) return -ESTALE;
    }
    uint64_t active = 0, crtc = 0, bad = 0;
    if (find_property(kms->fd, kms->connector, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL, &crtc) ||
        find_property(kms->fd, kms->crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL, &active) ||
        (kms->link_status && find_property(kms->fd, kms->connector, DRM_MODE_OBJECT_CONNECTOR, "link-status", NULL, &bad)))
        return -EIO;
    return crtc == kms->crtc && active && !bad ? 2 : 1;
}

/* Above 340 MHz an HDMI monitor shows the picture only after the commit told its
 * receiver to unscramble it. A receiver that restarts forgets that, and no KMS
 * property says so: ready_linux_gpu_display_states_v1() asks the receiver. */
int ready_kms_scrambled_v1(const ReadyKmsOutput *output);
__attribute__((visibility("default"))) int ready_kms_scrambled_v1(const ReadyKmsOutput *output)
{
    return output && output->submit == kms_submit && output->context && ((const struct kms_output *)output->context)->scrambled;
}

/* Static 1080p scanout. The same DRM file owns all objects. */
int ready_kms_run_pattern(const char *connector, unsigned seconds);
int ready_kms_run_pattern(const char *connector, unsigned seconds)
{
    if (!ready_lkl_drm_hotplug_generation) {
        fprintf(stderr, "READY_MODETEST rebuild LKL with DRM hotplug support\n");
        return -ENOSYS;
    }
    char selected[32];
    uint32_t id = 0;
    int rc;
    const int fd = ready_elf_duplicate_primary_drm();
    if (fd < 0) return fd;
    enable_atomic(fd);
    unsigned epoch = ready_lkl_drm_hotplug_generation();
    if (!strcmp(connector, "auto")) {
        ready_display_state states[16];
        int n = drm_connectors(fd, states, 16, 1);
        rc = n < 0 ? n : -ENODEV;
        for (int i = 0; i < n; ++i) {
            if (states[i].kind != READY_DISPLAY_KIND_DISPLAYPORT) continue;
            if (id) { rc = -EINVAL; break; }
            id = states[i].id;
            ready_host_snprintf(selected, sizeof(selected), "%s", states[i].name);
            connector = selected;
            rc = 0;
        }
    } else {
        rc = ready_display_library_drm_connector_id(connector, &id);
        if (!rc) rc = force_connector(fd, id);
    }
    lkl_sys_close(fd);
    if (rc) return rc;
    ReadyKmsOutput out = {.version = READY_KMS_OUTPUT_VERSION, .size = sizeof(out)};
    rc = ready_display_library_kms_open_mode_v1(connector, 1920, 1080, 59940, &out);
    if (rc) return rc;
    struct kms_output *kms = out.context;
    struct drm_mode_create_dumb create = {.width = 1920, .height = 1080, .bpp = 32};
    struct drm_mode_fb_cmd2 fb = {.width = 1920, .height = 1080, .pixel_format = 0x34325258}; /* XRGB8888 */
    struct drm_mode_map_dumb map = {0};
    const char *step = "create-dumb";
    rc = (int)lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_CREATE_DUMB, (uintptr_t)&create);
    if (rc) goto done;
    fprintf(stderr, "READY_MODETEST dumb pitch=%u bytes=%llu\n", create.pitch, (unsigned long long)create.size);
    map.handle = create.handle;
    step = "map-dumb";
    rc = (int)lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_MAP_DUMB, (uintptr_t)&map);
    if (rc) goto done;
    if (!create.size || create.size > (128u << 20) || map.offset % LKL_USER_PAGE_SIZE) { rc = -EINVAL; goto done; }
    step = "mmap";
    long address = lkl_sys_mmap_pgoff(0, create.size, LKL_PROT_READ | LKL_PROT_WRITE,
        LKL_MAP_SHARED | LKL_MAP_POPULATE, kms->fd, map.offset / LKL_USER_PAGE_SIZE);
    if (address < 0 && address >= -4095) { rc = (int)address; goto done; }
    step = "fill";
    rc = ready_kms_pattern((volatile uint32_t *)address, create.size, create.pitch);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (lkl_sys_munmap(address, create.size) < 0 || rc) { rc = -EINVAL; goto done; }
    step = "addfb2";
    fb.handles[0] = create.handle;
    fb.pitches[0] = create.pitch;
    rc = (int)lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_ADDFB2, (uintptr_t)&fb);
    if (rc) goto done;
    step = "modeset";
    rc = pattern_commit(kms, fb.fb_id);
    if (rc) goto done;
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t last = 0, deadline = 0, previous = 0;
    int connected = 1, sequence_supported = 1;
    step = "observe";
    while (1) {
        const uint64_t ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1000000;
        if (ms >= seconds * 1000ULL) break;
        unsigned next = ready_lkl_drm_hotplug_generation();
        if (epoch != next) {
            epoch = next;
            deadline = ms + 750;
            fprintf(stderr, "READY_MODETEST hotplug=%u ms=%llu\n", next, (unsigned long long)ms);
        }
        if (deadline && ms >= deadline) {
            deadline = 0;
            int state = force_connector(kms->fd, id);
            if (state && state != -ENODEV) { rc = state; break; }
            connected = !state;
            if (connected) {
                rc = pattern_commit(kms, fb.fb_id);
                if (rc) break;
            }
        }
        if (ms - last >= 2000) {
            unsigned long irq[4];
            lkl_openpci_bridge_irq_counters(irq);
            fprintf(stderr, "READY_MODETEST ms=%llu connected=%d hotplug=%u irq=%lu delivered=%lu\n",
                    (unsigned long long)ms, connected, epoch, irq[0], irq[1]);
            if (!deadline && connected && sequence_supported) {
                struct drm_crtc_get_sequence seq = {.crtc_id = kms->crtc};
                long status = lkl_sys_ioctl(kms->fd, DRM_IOCTL_CRTC_GET_SEQUENCE, (uintptr_t)&seq);
                if (status) {
                    sequence_supported = 0;
                    fprintf(stderr, "READY_MODETEST vblank unavailable status=%ld\n", status);
                } else {
                    fprintf(stderr, "READY_MODETEST active=%u sequence=%llu delta=%llu\n", seq.active,
                            (unsigned long long)seq.sequence, (unsigned long long)(seq.sequence - previous));
                    previous = seq.sequence;
                }
            }
            last = ms;
        }
        struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
        if (poll(&input, 1, 0) > 0 && (input.revents & POLLIN)) {
            char key;
            if (read(STDIN_FILENO, &key, 1) == 1 && key == 'q') break;
        }
        usleep(100000);
    }
done:
    if (rc) fprintf(stderr, "READY_MODETEST failed step=%s error=%d\n", step, rc);
    if (fb.fb_id) (void)lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_RMFB, (uintptr_t)&fb.fb_id);
    if (create.handle) {
        struct drm_mode_destroy_dumb destroy = {.handle = create.handle};
        (void)lkl_sys_ioctl(kms->fd, DRM_IOCTL_MODE_DESTROY_DUMB, (uintptr_t)&destroy);
    }
    kms_close(kms);
    return rc;
}
