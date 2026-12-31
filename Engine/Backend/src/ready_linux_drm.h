/* SPDX-License-Identifier: MIT
 * DRM UAPI declarations from Linux 7.3.8, include/uapi/drm/drm.h and drm_mode.h.
 * Copyright 1999 Precision Insight, Inc., Cedar Park, Texas.
 * Copyright 2000 VA Linux Systems, Inc., Sunnyvale, California.
 * All rights reserved.
 * Copyright (c) 2007 Dave Airlie <airlied@linux.ie>
 * Copyright (c) 2007 Jakob Bornecrantz <wallbraker@gmail.com>
 * Copyright (c) 2008 Red Hat Inc.
 * Copyright (c) 2007-2008 Tungsten Graphics, Inc., Cedar Park, TX., USA
 * Copyright (c) 2007-2008 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */
#ifndef READY_LINUX_DRM_H
#define READY_LINUX_DRM_H

#include <stdint.h>

struct drm_mode_get_plane_res {
    uint64_t plane_id_ptr;
    uint32_t count_planes;
};

struct drm_mode_get_plane {
    uint32_t plane_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t possible_crtcs;
    uint32_t gamma_size;
    uint32_t count_format_types;
    uint64_t format_type_ptr;
};

struct drm_mode_obj_get_properties {
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint32_t count_props;
    uint32_t obj_id;
    uint32_t obj_type;
};

struct drm_mode_property_enum {
    uint64_t value;
    char name[32];
};

#define DRM_MODE_PROP_RANGE (1u << 1)
#define DRM_MODE_PROP_IMMUTABLE (1u << 2)
#define DRM_MODE_PROP_ENUM (1u << 3)

struct hdr_metadata_infoframe {
    uint8_t eotf, metadata_type;
    struct { uint16_t x, y; } display_primaries[3];
    struct { uint16_t x, y; } white_point;
    uint16_t max_display_mastering_luminance, min_display_mastering_luminance;
    uint16_t max_cll, max_fall;
};

struct hdr_output_metadata {
    uint32_t metadata_type;
    struct hdr_metadata_infoframe hdmi_metadata_type1;
};

struct drm_mode_get_property {
    uint64_t values_ptr;
    uint64_t enum_blob_ptr;
    uint32_t prop_id;
    uint32_t flags;
    char name[32];
    uint32_t count_values;
    uint32_t count_enum_blobs;
};

struct drm_mode_get_blob {
    uint32_t blob_id;
    uint32_t length;
    uint64_t data;
};

struct drm_format_modifier_blob {
    uint32_t version;
    uint32_t flags;
    uint32_t count_formats;
    uint32_t formats_offset;
    uint32_t count_modifiers;
    uint32_t modifiers_offset;
};

struct drm_format_modifier {
    uint64_t formats;
    uint32_t offset;
    uint32_t pad;
    uint64_t modifier;
};

struct drm_mode_fb_cmd2 {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    uint32_t flags;
    uint32_t handles[4];
    uint32_t pitches[4];
    uint32_t offsets[4];
    uint64_t modifier[4];
};

struct drm_prime_handle {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
};

struct drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};

struct drm_mode_atomic {
    uint32_t flags;
    uint32_t count_objs;
    uint64_t objs_ptr;
    uint64_t count_props_ptr;
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint64_t reserved;
    uint64_t user_data;
};

struct drm_mode_create_dumb {
    uint32_t height, width, bpp, flags, handle, pitch;
    uint64_t size;
};

struct drm_mode_map_dumb {
    uint32_t handle, pad;
    uint64_t offset;
};

struct drm_mode_destroy_dumb { uint32_t handle; };

struct drm_crtc_get_sequence {
    uint32_t crtc_id, active;
    uint64_t sequence;
    int64_t sequence_ns;
};

struct drm_mode_closefb {
    uint32_t fb_id;
    uint32_t pad;
};

struct drm_mode_modeinfo {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh;
    uint32_t flags;
    uint32_t type;
    char name[32];
};

struct drm_mode_card_res {
    uint64_t fb_id_ptr;
    uint64_t crtc_id_ptr;
    uint64_t connector_id_ptr;
    uint64_t encoder_id_ptr;
    uint32_t count_fbs;
    uint32_t count_crtcs;
    uint32_t count_connectors;
    uint32_t count_encoders;
    uint32_t min_width, max_width;
    uint32_t min_height, max_height;
};

struct drm_mode_get_encoder {
    uint32_t encoder_id;
    uint32_t encoder_type;
    uint32_t crtc_id;
    uint32_t possible_crtcs;
    uint32_t possible_clones;
};

struct drm_mode_get_connector {
    uint64_t encoders_ptr;
    uint64_t modes_ptr;
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint32_t count_modes;
    uint32_t count_props;
    uint32_t count_encoders;
    uint32_t encoder_id;
    uint32_t connector_id;
    uint32_t connector_type;
    uint32_t connector_type_id;
    uint32_t connection;
    uint32_t mm_width;
    uint32_t mm_height;
    uint32_t subpixel;
    uint32_t pad;
};

struct drm_mode_create_blob {
    uint64_t data;
    uint32_t length;
    uint32_t blob_id;
};

struct drm_mode_destroy_blob {
    uint32_t blob_id;
};

struct drm_get_cap {
    uint64_t capability;
    uint64_t value;
};
#define DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP 0x15u
#define DRM_MODE_PAGE_FLIP_ASYNC 0x02u

struct drm_set_client_cap {
    uint64_t capability;
    uint64_t value;
};
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES 2u
#define DRM_CLIENT_CAP_ATOMIC 3u

/* Linux arm64 ioctl encoding. Darwin's direction bits differ. */
#define READY_DRM_IOWR(number, type) (0xc0000000UL | (sizeof(type) << 16) | 0x6400UL | (number))
#define READY_DRM_IOW(number, type)  (0x40000000UL | (sizeof(type) << 16) | 0x6400UL | (number))
#define DRM_IOCTL_GEM_CLOSE READY_DRM_IOW(0x09, struct drm_gem_close)
#define DRM_IOCTL_GET_CAP READY_DRM_IOWR(0x0c, struct drm_get_cap)
#define DRM_IOCTL_SET_CLIENT_CAP READY_DRM_IOW(0x0d, struct drm_set_client_cap)
#define DRM_IOCTL_PRIME_FD_TO_HANDLE READY_DRM_IOWR(0x2e, struct drm_prime_handle)
#define DRM_IOCTL_CRTC_GET_SEQUENCE READY_DRM_IOWR(0x3b, struct drm_crtc_get_sequence)
#define DRM_IOCTL_MODE_CREATE_DUMB READY_DRM_IOWR(0xb2, struct drm_mode_create_dumb)
#define DRM_IOCTL_MODE_MAP_DUMB READY_DRM_IOWR(0xb3, struct drm_mode_map_dumb)
#define DRM_IOCTL_MODE_DESTROY_DUMB READY_DRM_IOWR(0xb4, struct drm_mode_destroy_dumb)
#define DRM_IOCTL_MODE_RMFB READY_DRM_IOWR(0xaf, uint32_t)
#define DRM_IOCTL_MODE_GETPROPERTY READY_DRM_IOWR(0xaa, struct drm_mode_get_property)
#define DRM_IOCTL_MODE_GETPROPBLOB READY_DRM_IOWR(0xac, struct drm_mode_get_blob)
#define DRM_IOCTL_MODE_GETPLANERESOURCES READY_DRM_IOWR(0xb5, struct drm_mode_get_plane_res)
#define DRM_IOCTL_MODE_GETPLANE READY_DRM_IOWR(0xb6, struct drm_mode_get_plane)
#define DRM_IOCTL_MODE_ADDFB2 READY_DRM_IOWR(0xb8, struct drm_mode_fb_cmd2)
#define DRM_IOCTL_MODE_OBJ_GETPROPERTIES READY_DRM_IOWR(0xb9, struct drm_mode_obj_get_properties)
#define DRM_IOCTL_MODE_ATOMIC READY_DRM_IOWR(0xbc, struct drm_mode_atomic)
#define DRM_IOCTL_MODE_CLOSEFB READY_DRM_IOWR(0xd0, struct drm_mode_closefb)
#define DRM_MODE_OBJECT_CONNECTOR 0xc0c0c0c0u
#define DRM_MODE_OBJECT_PLANE 0xeeeeeeeeu
#define DRM_MODE_OBJECT_CRTC 0xccccccccu
#define DRM_MODE_FB_MODIFIERS 2u
#define DRM_MODE_ATOMIC_NONBLOCK 0x0200u
#define DRM_MODE_ATOMIC_ALLOW_MODESET 0x0400u
#define DRM_IOCTL_MODE_GETRESOURCES READY_DRM_IOWR(0xa0, struct drm_mode_card_res)
#define DRM_IOCTL_MODE_GETENCODER READY_DRM_IOWR(0xa6, struct drm_mode_get_encoder)
#define DRM_IOCTL_MODE_GETCONNECTOR READY_DRM_IOWR(0xa7, struct drm_mode_get_connector)
#define DRM_IOCTL_MODE_CREATEPROPBLOB READY_DRM_IOWR(0xbd, struct drm_mode_create_blob)
#define DRM_IOCTL_MODE_DESTROYPROPBLOB READY_DRM_IOWR(0xbe, struct drm_mode_destroy_blob)
#define DRM_MODE_ATOMIC_TEST_ONLY 0x0100u

#endif
