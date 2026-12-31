/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Synthetic DRM connector, properties and atomic transactions only. */
#include "../src/ready_kms_output.c"
#include <assert.h>

enum { EDID = 101, COLOR, METADATA, BPC, NV_BPC, NV_FORMAT, FENCE, BLOB = 250, CURRENT_EDID = 300 };
static uint8_t bytes[256];
static bool nvidia, missing_color, limited, reject, replaced, dp, active;
static unsigned tests, commits, closes;
static bool color_test, d65, renumbered;
static uint64_t expected_color, expected_depth, expected_rgb, expected_metadata;

unsigned ready_lkl_drm_hotplug_generation(void) { return 0; }
void lkl_openpci_bridge_irq_counters(unsigned long counters[4]) { abort(); }
int ready_elf_duplicate_primary_drm(void) { abort(); }
void ready_elf_mark_primary_scanout(void) {}
int ready_display_library_drm_connector_id(const char *name, uint32_t *id) { abort(); }

static void seal(uint8_t *block)
{
    block[127] = 0;
    for (unsigned i = 0; i < 127; ++i) block[127] -= block[i];
}

static void panel(void)
{
    memset(bytes, 0, sizeof(bytes));
    memset(bytes + 1, 255, 6);
    bytes[18] = 1;
    bytes[19] = 4;
    bytes[20] = 0xb0;
    bytes[126] = 1;
    seal(bytes);
    uint8_t cta[] = {2, 3, 12, 0, 0xe3, 5, 0x80, 0, 0xe3, 6, 4, 1};
    memcpy(bytes + 128, cta, sizeof(cta));
    seal(bytes + 128);
}

static long atomic_test(struct drm_mode_atomic *io)
{
    const uint32_t *keys = (void *)io->props_ptr, *counts = (void *)io->count_props_ptr;
    const uint64_t *values = (void *)io->prop_values_ptr;
    const bool test = io->flags & DRM_MODE_ATOMIC_TEST_ONLY;
    uint64_t color = 0, meta = 0, depth = 0, rgb = 0;
    unsigned n = 0;
    bool found = false;
    for (unsigned i = 0; i < io->count_objs; ++i) n += counts[i];
    for (unsigned i = 0; i < n; ++i) {
        switch (keys[i]) {
        case COLOR: color = values[i]; break;
        case METADATA: found = true; meta = values[i]; break;
        case BPC: case NV_BPC: depth = values[i]; break;
        case NV_FORMAT: rgb = values[i]; break;
        case FENCE: assert(!test); *(int *)values[i] = 7; break;
        }
    }
    if (found && color_test) {
        assert(io->flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
        assert(meta == expected_metadata && color == expected_color && depth == expected_depth && rgb == expected_rgb);
    } else if (found) {
        assert(io->flags & DRM_MODE_ATOMIC_ALLOW_MODESET);
        assert(meta == 0 || meta == BLOB);
        assert(color == (meta ? 21 : 0));
        if (!dp) assert(depth == (meta ? (nvidia ? 22 : 10) : (nvidia ? 0 : 8)));
        if (nvidia && !dp) assert(rgb == (meta ? 23 : 0));
        if (!test) active = meta != 0;
    }
    if (test) { ++tests; return reject ? -EINVAL : 0; }
    ++commits;
    return 0;
}

long lkl_syscall(long number, long *args)
{
    if (number != __lkl__NR_ioctl) return 0;
    assert(args[0] == 9);
    void *data = (void *)args[2];
    switch ((unsigned long)args[1]) {
    case DRM_IOCTL_MODE_GETCONNECTOR: {
        struct drm_mode_get_connector *info = data;
        info->connection = 1;
        info->count_modes = 1;
        break;
    }
    case DRM_IOCTL_MODE_OBJ_GETPROPERTIES: {
        struct drm_mode_obj_get_properties *p = data;
        assert(p->obj_id == 1 && p->obj_type == DRM_MODE_OBJECT_CONNECTOR);
        const uint32_t ids[] = {EDID, COLOR, METADATA, nvidia ? NV_BPC : BPC, NV_FORMAT};
        const uint64_t values[] = {CURRENT_EDID + replaced + 2 * renumbered, 0, 0, nvidia ? 0 : 8, 0};
        p->count_props = dp ? 3 : nvidia ? 5 : 4;
        memcpy((void *)p->props_ptr, ids, sizeof(ids));
        memcpy((void *)p->prop_values_ptr, values, sizeof(values));
        break;
    }
    case DRM_IOCTL_MODE_GETPROPERTY: {
        struct drm_mode_get_property *p = data;
        const char *names[] = {"EDID", "Colorspace", "HDR_OUTPUT_METADATA", "max bpc",
                               "NV_CONNECTOR_OUTPUT_BPC", "NV_CONNECTOR_COLOR_FORMAT"};
        assert(p->prop_id >= EDID && p->prop_id <= NV_FORMAT);
        strcpy(p->name, names[p->prop_id - EDID]);
        if (p->values_ptr) {
            assert(p->prop_id == BPC);
            p->flags = DRM_MODE_PROP_RANGE;
            uint64_t limits[2] = {6, limited ? 8 : 12};
            memcpy((void *)p->values_ptr, limits, sizeof(limits));
            p->count_values = 2;
        } else if (p->enum_blob_ptr) {
            struct drm_mode_property_enum *e = (void *)p->enum_blob_ptr;
            p->flags = DRM_MODE_PROP_ENUM;
            p->count_enum_blobs = 1;
            if (p->prop_id == COLOR) {
                strcpy(e->name, missing_color ? "Default" : "BT2020_RGB"); e->value = 21;
                strcpy(e[1].name, d65 ? "DCI-P3_RGB_D65" : "DCI-P3_RGB_Theater"); e[1].value = 24;
                p->count_enum_blobs = 2;
            } else if (p->prop_id == NV_BPC) {
                strcpy(e->name, "10"); e->value = 22;
                strcpy(e[1].name, "8"); e[1].value = 25;
                strcpy(e[2].name, "12"); e[2].value = 26;
                p->count_enum_blobs = 3;
            }
            else { assert(p->prop_id == NV_FORMAT); strcpy(e->name, "RGB"); e->value = 23; }
        }
        break;
    }
    case DRM_IOCTL_MODE_GETPROPBLOB: {
        struct drm_mode_get_blob *b = data;
        assert(b->blob_id == CURRENT_EDID + replaced + 2 * renumbered);
        if (b->length == sizeof(bytes)) memcpy((void *)b->data, bytes, sizeof(bytes));
        else assert(!b->length && !b->data);
        if (replaced && b->length == sizeof(bytes)) ((uint8_t *)b->data)[15] ^= 1;
        b->length = sizeof(bytes);
        break;
    }
    case DRM_IOCTL_MODE_CREATEPROPBLOB: {
        struct drm_mode_create_blob *b = data;
        const struct hdr_output_metadata *meta = (void *)b->data;
        assert(b->length == 32 && !meta->metadata_type && meta->hdmi_metadata_type1.eotf == 2);
        assert(meta->hdmi_metadata_type1.display_primaries[0].x == 35400 && meta->hdmi_metadata_type1.max_cll == 1000);
        b->blob_id = BLOB;
        break;
    }
    case DRM_IOCTL_PRIME_FD_TO_HANDLE: ((struct drm_prime_handle *)data)->handle = 2; break;
    case DRM_IOCTL_MODE_ADDFB2: ((struct drm_mode_fb_cmd2 *)data)->fb_id = 17; break;
    case DRM_IOCTL_MODE_ATOMIC: return atomic_test(data);
    case DRM_IOCTL_MODE_CLOSEFB: ++closes; break;
    case DRM_IOCTL_GEM_CLOSE: break;
    default: abort();
    }
    return 0;
}

static ReadyDisplayColor request(unsigned depth, unsigned hdr, unsigned space)
{
    return (ReadyDisplayColor){READY_DISPLAY_COLOR_VERSION, sizeof(ReadyDisplayColor), depth, hdr, space, 0};
}

static void test_color(void)
{
    struct {
        struct drm_format_modifier_blob header;
        uint32_t formats[2];
        struct drm_format_modifier modifier;
    } modifiers = {
        .header = {.formats_offset = sizeof(struct drm_format_modifier_blob), .count_formats = 1,
                   .modifiers_offset = sizeof(struct drm_format_modifier_blob) + 8, .count_modifiers = 1},
        .formats = {READY_COLOR_XR30}, .modifier = {.formats = 1}
    };
    struct kms_output kms = {.fd = 9, .connector = 1, .crtc = 2, .plane = 3, .mode_blob = 33,
        .formats = &modifiers.header, .modeset = 1, .width = 1920, .height = 1080, .displayport = dp,
        .out_property = FENCE, .crtc_active = 4, .clock_khz = 148500};
    const ReadyKmsOutput output = {.context = &kms, .modifiers = kms_modifiers, .submit = kms_submit, .import_image = kms_import};
    ReadyKmsImage image = {.width = 1920, .height = 1080, .plane_count = 1, .format = READY_COLOR_XR30};
    uint32_t fb, key;
    int fence;
    bool deep;
    color_test = true;
    panel();
    bytes[20] = 0xc0; /* 12-bit input */
    seal(bytes);
    ReadyDisplayColor c = request(9, READY_HDR_OFF, READY_SPACE_AUTO);
    assert(ready_kms_color_v1(&output, &c, &deep, &key) == -EINVAL);
    c = request(0, READY_HDR_OFF, READY_SPACE_AUTO);
    assert(!ready_kms_color_v1(&output, &c, &deep, &key) && deep && c.hdr == READY_HDR_OFF && c.space == READY_SPACE_SRGB);
    assert(c.depth == (dp ? 0u : 12u) && c.flags == (dp ? 0u : nvidia ? READY_COLOR_EXPLICIT : READY_COLOR_MAX_BPC));
    expected_depth = dp ? 0 : nvidia ? 26 : 12;
    expected_color = expected_metadata = 0;
    expected_rgb = nvidia && !dp ? 23 : 0;
    assert(!ready_kms_import_color_v1(&output, &image, key, &fb));
    assert(!kms_submit(&kms, fb, -1, &fence));
    assert(!kms_close_framebuffer(&kms, fb));

    c = request(8, READY_HDR_AUTO, READY_SPACE_BT2020);
    assert(!ready_kms_color_v1(&output, &c, &deep, &key) && !deep && c.hdr == READY_HDR_OFF && c.space == READY_SPACE_BT2020);
    assert(c.depth == (dp ? 0u : 8u));
    expected_color = 21; expected_depth = dp ? 0 : nvidia ? 25 : 8;
    image.format = READY_COLOR_XR24;
    assert(!ready_kms_import_color_v1(&output, &image, key, &fb));
    assert(!kms_submit(&kms, fb, -1, &fence));
    assert(!kms_close_framebuffer(&kms, fb));
    expected_color = expected_rgb = 0;
    expected_depth = dp || nvidia ? 0 : 8;
    assert(!kms_submit(&kms, 18, -1, &fence)); /* SDR game restores all properties */

    c = request(8, READY_HDR_10, READY_SPACE_SRGB);
    assert(!ready_kms_color_v1(&output, &c, &deep, &key) && deep && c.hdr == READY_HDR_10 &&
           c.space == READY_SPACE_BT2020 && c.depth == (dp ? 0u : 10u) && (c.flags & READY_COLOR_FALLBACK));
    c = request(12, READY_HDR_AUTO, READY_SPACE_AUTO);
    assert(!ready_kms_color_v1(&output, &c, &deep, &key) && deep && c.hdr == READY_HDR_10 &&
           c.depth == (dp ? 0u : 12u) && c.space == READY_SPACE_BT2020);

    c = request(8, READY_HDR_OFF, READY_SPACE_P3);
    assert(!ready_kms_color_v1(&output, &c, &deep, &key) && c.space == READY_SPACE_BT2020 && (c.flags & READY_COLOR_FALLBACK));
    bytes[135] = 0x80; /* CTA P3 present, but not the D65 driver enum */
    seal(bytes + 128);
    kms.hdr = (struct kms_hdr){0};
    c = request(8, READY_HDR_OFF, READY_SPACE_P3);
    assert(!ready_kms_color_v1(&output, &c, &deep, &key) && c.space == READY_SPACE_BT2020);
    kms.hdr = (struct kms_hdr){0};
    d65 = true;
    c = request(8, READY_HDR_OFF, READY_SPACE_P3);
    assert(!ready_kms_color_v1(&output, &c, &deep, &key) && !deep && c.space == READY_SPACE_P3);
    d65 = false;

    kms.hdr = (struct kms_hdr){0};
    bytes[134] = 0; /* no BT.2020 RGB */
    bytes[138] = 0; /* no PQ */
    seal(bytes + 128);
    c = request(10, READY_HDR_10, READY_SPACE_BT2020);
    assert(!ready_kms_color_v1(&output, &c, &deep, &key) && deep && !c.hdr && c.space == READY_SPACE_SRGB &&
           (c.flags & READY_COLOR_FALLBACK));

    if (dp) {
        kms.hdr = (struct kms_hdr){0};
        bytes[20] = 0xa0; seal(bytes);
        c = request(12, READY_HDR_OFF, READY_SPACE_AUTO);
        assert(!ready_kms_color_v1(&output, &c, &deep, &key) && !deep && !c.depth && c.flags == READY_COLOR_FALLBACK);
    } else {
        /* CTA HDMI VSDB with both RGB deep color flags, 300 MHz TMDS.
         * At 220 MHz pixel clock only 10 bpc fits. At 260 MHz only 8. */
        const uint8_t hdmi[] = {0x67, 3, 12, 0, 0, 0, 0x30, 60};
        memcpy(bytes + 140, hdmi, sizeof hdmi);
        bytes[130] = 20;
        seal(bytes + 128);
        kms.hdr = (struct kms_hdr){0};
        kms.clock_khz = 220000;
        c = request(12, READY_HDR_OFF, READY_SPACE_AUTO);
        assert(!ready_kms_color_v1(&output, &c, &deep, &key) && deep && c.depth == 10 && (c.flags & READY_COLOR_FALLBACK));
        kms.clock_khz = 260000;
        c = request(12, READY_HDR_OFF, READY_SPACE_AUTO);
        assert(!ready_kms_color_v1(&output, &c, &deep, &key) && !deep && c.depth == 8);
        kms.hdr = (struct kms_hdr){0};
        bytes[146] = 0; /* no RGB deep color */
        seal(bytes + 128);
        kms.clock_khz = 148500;
        c = request(12, READY_HDR_OFF, READY_SPACE_AUTO);
        assert(!ready_kms_color_v1(&output, &c, &deep, &key) && !deep && c.depth == 8);
    }

    c = request(12, READY_HDR_10, READY_SPACE_BT2020);
    assert(ready_display_color_retry(&c) && c.depth == 10 && c.hdr == READY_HDR_10);
    assert(ready_display_color_retry(&c) && c.depth == 10 && !c.hdr && c.space == READY_SPACE_SRGB);
    assert(ready_display_color_retry(&c) && c.depth == 8 && !c.hdr);
    assert(!ready_display_color_retry(&c));
    c = request(0, READY_HDR_OFF, READY_SPACE_BT2020);
    assert(ready_display_color_retry(&c) && c.depth == 8 && c.space == READY_SPACE_SRGB);
    color_test = false;
}

static void test_output(uint32_t format)
{
    struct {
        struct drm_format_modifier_blob header;
        uint32_t formats[2];
        struct drm_format_modifier modifier;
    } modifiers = {
        .header = {.formats_offset = sizeof(struct drm_format_modifier_blob), .count_formats = 1,
                   .modifiers_offset = sizeof(struct drm_format_modifier_blob) + 8, .count_modifiers = 1},
        .formats = {format}, .modifier = {.formats = 1}
    };
    struct kms_output kms = {.fd = 9, .connector = 1, .crtc = 2, .plane = 3, .mode_blob = 33,
        .formats = &modifiers.header, .modeset = 1, .width = 1920, .height = 1080, .displayport = dp,
        .out_property = FENCE, .crtc_active = 4};
    const ReadyKmsOutput output = {.context = &kms, .modifiers = kms_modifiers, .submit = kms_submit};
    const ReadyKmsImage image = {.width = 1920, .height = 1080, .plane_count = 1, .format = format};
    uint32_t fb;
    int fence;
    tests = commits = closes = 0;
    panel();
    assert(kms_import(&kms, &image, &fb) == READY_KMS_UNSUPPORTED);
    missing_color = true;
    assert(ready_kms_hdr_v1(&output) == READY_KMS_UNSUPPORTED);
    missing_color = false;
    if (!nvidia) {
        limited = true;
        assert(ready_kms_hdr_v1(&output) == READY_KMS_UNSUPPORTED);
        limited = false;
    }
    if (dp) {
        bytes[20] = 0xa0;
        seal(bytes);
        assert(ready_kms_hdr_v1(&output) == READY_KMS_UNSUPPORTED);
        panel();
    }
    assert(!ready_kms_hdr_v1(&output));
    ReadyKmsImage wrong = image;
    wrong.format = format == READY_COLOR_XR30 ? READY_COLOR_AB30 : READY_COLOR_XR30;
    assert(kms_import(&kms, &wrong, &fb) == READY_KMS_UNSUPPORTED && !tests && !commits);
    reject = true;
    assert(kms_import(&kms, &image, &fb) == -EINVAL && !fb && closes == 1 && tests == 1 && !commits);
    reject = false;
    assert(!kms_import(&kms, &image, &fb) && fb == 17 && tests == 2 && !commits);
    renumbered = true;
    assert(hdr_edid_current(&kms));
    assert(!same_sink(&kms, 0) && !same_sink(&kms, 1ull << 32));
    renumbered = false;
    replaced = true;
    assert(kms_submit(&kms, 17, -1, &fence) == READY_KMS_UNSUPPORTED && !commits);
    replaced = false;
    assert(!kms_submit(&kms, 17, -1, &fence) && fence == 7 && active && commits == 1);
    replaced = true;
    assert(ready_kms_status_v1(&output, 1) == -ESTALE);
    replaced = false;
    assert(ready_kms_immediate_v1(&output, 18, -1) == READY_KMS_UNSUPPORTED);
    assert(!kms_submit(&kms, 18, -1, &fence) && !active && commits == 2);
    assert(!kms_submit(&kms, 17, -1, &fence) && active);
    assert(!kms_close_framebuffer(&kms, 17) && !color_buffer(&kms, 17));
    assert(!ready_kms_off_v1(&output) && !active);
}


static void test_formats(void)
{
    /* The NVIDIA DP fixture reports the BGR layouts only, and reports
     * seven modifiers for each. Ignore a format with no modifiers. */
    struct {
        struct drm_format_modifier_blob header;
        uint32_t formats[4];
        struct drm_format_modifier modifiers[7];
    } offer = {
        .header = {.formats_offset = sizeof(struct drm_format_modifier_blob), .count_formats = 4,
                   .modifiers_offset = sizeof(struct drm_format_modifier_blob) + 16, .count_modifiers = 7},
        .formats = {READY_COLOR_XR30, READY_COLOR_AR30, READY_COLOR_AB30, READY_COLOR_XB30}
    };
    struct kms_output kms = {.fd = 9, .connector = 1, .mode_blob = 33,
        .formats = &offer.header, .width = 1920, .height = 1080, .displayport = dp};
    const ReadyKmsOutput output = {.context = &kms, .modifiers = kms_modifiers, .submit = kms_submit};
    panel();
    assert(!ready_display_is_10bit(READY_COLOR_XR24));
    assert(!ready_display_red_low(READY_COLOR_XR24));
    assert(!ready_display_is_10bit(0x53334241u)); /* page transfer tag, never a DRM FourCC */
    assert(!ready_display_choose_10bit(&kms, kms_modifiers));
    for (unsigned i = 0; i < 7; ++i) {
        offer.modifiers[i].formats = 12;
        offer.modifiers[i].modifier = i;
    }
    assert(ready_display_choose_10bit(&kms, kms_modifiers) == READY_COLOR_XB30);
    assert(kms_modifiers(&kms, READY_COLOR_XB30, NULL, 0) == 7);
    assert(!ready_kms_hdr_v1(&output));
    offer.modifiers[0].formats |= 1;
    assert(ready_display_choose_10bit(&kms, kms_modifiers) == READY_COLOR_XR30);
    for (unsigned i = 0; i < 4; ++i) {
        assert(ready_display_is_10bit(offer.formats[i]));
        assert(ready_display_red_low(offer.formats[i]) == (i >= 2));
        test_output(offer.formats[i]);
    }
}

int main(void)
{
    bool depth;
    panel();
    assert(ready_hdr10_edid(bytes, sizeof(bytes), &depth) && depth);
    for (unsigned i = 0; i < sizeof(bytes); ++i) assert(!ready_hdr10_edid(bytes, i, &depth));
    bytes[127] ^= 1;
    assert(!ready_hdr10_edid(bytes, sizeof(bytes), &depth));
    for (unsigned i = 0; i < 4; ++i) {
        panel();
        if (!i) bytes[138] = 8; /* HLG only */
        if (i == 1) bytes[139] = 0; /* no static metadata */
        if (i == 2) bytes[134] = 64; /* YCC only */
        if (i == 3) bytes[130] = 11; /* truncated data block */
        seal(bytes + 128);
        assert(!ready_hdr10_edid(bytes, sizeof(bytes), &depth));
    }
    test_formats();
    test_color();
    nvidia = true;
    test_formats();
    test_color();
    dp = true;
    test_formats();
    test_color();
    puts("Passed color depth, gamut, TMDS budget, HDR10, AMD, NVIDIA HDMI/DP, atomic test, SDR game and shutdown");
}
