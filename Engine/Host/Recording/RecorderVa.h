// SPDX-License-Identifier: MIT
// The part of VA-API 1.24 that the recorder uses: the declarations of libva 2.24.1's va/va.h,
// va/va_enc_h264.h and va/va_drmcommon.h, without the rest of them (17,000 lines). The names and
// the layout are libva's; tests/va_layout.cpp compares them with its headers.
//
// Copyright (c) 2007-2017 Intel Corporation. All Rights Reserved.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software
// and associated documentation files (the "Software"), to deal in the Software without
// restriction, including without limitation the rights to use, copy, modify, merge, publish,
// distribute, sub license, and/or sell copies of the Software, and to permit persons to whom the
// Software is furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice (including the next paragraph) shall be
// included in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
// BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
// NON-INFRINGEMENT. IN NO EVENT SHALL INTEL AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES
// OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR
// IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
#pragma once
#include <stdint.h>

typedef void *VADisplay;
typedef int VAStatus;
typedef unsigned int VAConfigID, VAContextID, VASurfaceID, VABufferID;
enum { VA_STATUS_SUCCESS = 0, VA_PADDING_LOW = 4 };
#define VA_INVALID_ID 0xffffffffu
#define VA_ATTRIB_NOT_SUPPORTED 0x80000000u
enum VAProfile { VAProfileH264Main = 6, VAProfileH264High = 7 };
enum VAEntrypoint { VAEntrypointEncSlice = 6 };
enum VAConfigAttribType {
    VAConfigAttribRTFormat = 0, VAConfigAttribRateControl = 5, VAConfigAttribEncPackedHeaders = 10,
    VAConfigAttribMaxPictureWidth = 18, VAConfigAttribMaxPictureHeight = 19,
};
struct VAConfigAttrib { VAConfigAttribType type; uint32_t value; };
enum { VA_RT_FORMAT_YUV420 = 1, VA_RC_CBR = 2, VA_RC_VBR = 4, VA_RC_CQP = 16 };
enum { VA_ENC_PACKED_HEADER_SEQUENCE = 1, VA_ENC_PACKED_HEADER_PICTURE = 2, VA_ENC_PACKED_HEADER_SLICE = 4 };

enum VAGenericValueType { VAGenericValueTypeInteger = 1, VAGenericValueTypePointer = 3 };
struct VAGenericValue { VAGenericValueType type; union { int32_t i; float f; void *p; void (*fn)(void); } value; };
enum VASurfaceAttribType {
    VASurfaceAttribMinWidth = 2, VASurfaceAttribMinHeight = 4, VASurfaceAttribMemoryType = 6,
    VASurfaceAttribExternalBufferDescriptor = 7, VASurfaceAttribAlignmentSize = 10,
};
enum { VA_SURFACE_ATTRIB_SETTABLE = 2, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 = 0x40000000 };
struct VASurfaceAttrib { VASurfaceAttribType type; uint32_t flags; VAGenericValue value; };
enum : uint32_t { VA_FOURCC_NV12 = 0x3231564e };
struct VADRMPRIMESurfaceDescriptor {
    uint32_t fourcc, width, height, num_objects;
    struct { int fd; uint32_t size; uint64_t drm_format_modifier; } objects[4];
    uint32_t num_layers;
    struct { uint32_t drm_format, num_planes, object_index[4], offset[4], pitch[4]; } layers[4];
};
enum { VA_PROGRESSIVE = 1 };

enum VABufferType {
    VAEncCodedBufferType = 21, VAEncSequenceParameterBufferType = 22, VAEncPictureParameterBufferType = 23,
    VAEncSliceParameterBufferType = 24, VAEncPackedHeaderParameterBufferType = 25, VAEncPackedHeaderDataBufferType = 26,
    VAEncMiscParameterBufferType = 27,
};
enum { VAEncPackedHeaderSequence = 1, VAEncPackedHeaderPicture = 2, VAEncPackedHeaderSlice = 3 };
struct VAEncPackedHeaderParameterBuffer {
    uint32_t type, bit_length;
    uint8_t has_emulation_bytes;
    uint32_t va_reserved[VA_PADDING_LOW];
};
enum VAEncMiscParameterType {
    VAEncMiscParameterTypeFrameRate = 0, VAEncMiscParameterTypeRateControl = 1, VAEncMiscParameterTypeQualityLevel = 6,
};
struct VAEncMiscParameterRateControl {
    uint32_t bits_per_second, target_percentage, window_size, initial_qp, min_qp, basic_unit_size;
    union {
        struct {
            uint32_t reset : 1, disable_frame_skip : 1, disable_bit_stuffing : 1, mb_rate_control : 4, temporal_id : 8, cfs_I_frames : 1,
                enable_parallel_brc : 1, enable_dynamic_scaling : 1, frame_tolerance_mode : 2, reserved : 12;
        } bits;
        uint32_t value;
    } rc_flags;
    uint32_t ICQ_quality_factor, max_qp, quality_factor, target_frame_size, va_reserved[VA_PADDING_LOW];
};
struct VAEncMiscParameterFrameRate {
    uint32_t framerate;
    union { struct { uint32_t temporal_id : 8, reserved : 24; } bits; uint32_t value; } framerate_flags;
    uint32_t va_reserved[VA_PADDING_LOW];
};
struct VAEncMiscParameterBufferQualityLevel { uint32_t quality_level, va_reserved[VA_PADDING_LOW]; };

struct VAPictureH264 {
    VASurfaceID picture_id;
    uint32_t frame_idx, flags;
    int32_t TopFieldOrderCnt, BottomFieldOrderCnt;
    uint32_t va_reserved[VA_PADDING_LOW];
};
enum { VA_PICTURE_H264_INVALID = 1, VA_PICTURE_H264_SHORT_TERM_REFERENCE = 8 };
struct VAEncSequenceParameterBufferH264 {
    uint8_t seq_parameter_set_id, level_idc;
    uint32_t intra_period, intra_idr_period, ip_period, bits_per_second, max_num_ref_frames;
    uint16_t picture_width_in_mbs, picture_height_in_mbs;
    union {
        struct {
            uint32_t chroma_format_idc : 2, frame_mbs_only_flag : 1, mb_adaptive_frame_field_flag : 1, seq_scaling_matrix_present_flag : 1,
                direct_8x8_inference_flag : 1, log2_max_frame_num_minus4 : 4, pic_order_cnt_type : 2, log2_max_pic_order_cnt_lsb_minus4 : 4,
                delta_pic_order_always_zero_flag : 1;
        } bits;
        uint32_t value;
    } seq_fields;
    uint8_t bit_depth_luma_minus8, bit_depth_chroma_minus8, num_ref_frames_in_pic_order_cnt_cycle;
    int32_t offset_for_non_ref_pic, offset_for_top_to_bottom_field, offset_for_ref_frame[256];
    uint8_t frame_cropping_flag;
    uint32_t frame_crop_left_offset, frame_crop_right_offset, frame_crop_top_offset, frame_crop_bottom_offset;
    uint8_t vui_parameters_present_flag;
    union {
        struct {
            uint32_t aspect_ratio_info_present_flag : 1, timing_info_present_flag : 1, bitstream_restriction_flag : 1,
                log2_max_mv_length_horizontal : 5, log2_max_mv_length_vertical : 5, fixed_frame_rate_flag : 1, low_delay_hrd_flag : 1,
                motion_vectors_over_pic_boundaries_flag : 1, reserved : 16;
        } bits;
        uint32_t value;
    } vui_fields;
    uint8_t aspect_ratio_idc;
    uint32_t sar_width, sar_height, num_units_in_tick, time_scale, va_reserved[VA_PADDING_LOW];
};
struct VAEncPictureParameterBufferH264 {
    VAPictureH264 CurrPic, ReferenceFrames[16];
    VABufferID coded_buf;
    uint8_t pic_parameter_set_id, seq_parameter_set_id, last_picture;
    uint16_t frame_num;
    uint8_t pic_init_qp, num_ref_idx_l0_active_minus1, num_ref_idx_l1_active_minus1;
    int8_t chroma_qp_index_offset, second_chroma_qp_index_offset;
    union {
        struct {
            uint32_t idr_pic_flag : 1, reference_pic_flag : 2, entropy_coding_mode_flag : 1, weighted_pred_flag : 1, weighted_bipred_idc : 2,
                constrained_intra_pred_flag : 1, transform_8x8_mode_flag : 1, deblocking_filter_control_present_flag : 1,
                redundant_pic_cnt_present_flag : 1, pic_order_present_flag : 1, pic_scaling_matrix_present_flag : 1;
        } bits;
        uint32_t value;
    } pic_fields;
    uint32_t va_reserved[VA_PADDING_LOW];
};
struct VAEncSliceParameterBufferH264 {
    uint32_t macroblock_address, num_macroblocks;
    VABufferID macroblock_info;
    uint8_t slice_type, pic_parameter_set_id;
    uint16_t idr_pic_id, pic_order_cnt_lsb;
    int32_t delta_pic_order_cnt_bottom, delta_pic_order_cnt[2];
    uint8_t direct_spatial_mv_pred_flag, num_ref_idx_active_override_flag, num_ref_idx_l0_active_minus1, num_ref_idx_l1_active_minus1;
    VAPictureH264 RefPicList0[32], RefPicList1[32];
    uint8_t luma_log2_weight_denom, chroma_log2_weight_denom, luma_weight_l0_flag;
    signed short luma_weight_l0[32], luma_offset_l0[32];
    uint8_t chroma_weight_l0_flag;
    signed short chroma_weight_l0[32][2], chroma_offset_l0[32][2];
    uint8_t luma_weight_l1_flag;
    signed short luma_weight_l1[32], luma_offset_l1[32];
    uint8_t chroma_weight_l1_flag;
    signed short chroma_weight_l1[32][2], chroma_offset_l1[32][2];
    uint8_t cabac_init_idc;
    int8_t slice_qp_delta;
    uint8_t disable_deblocking_filter_idc;
    int8_t slice_alpha_c0_offset_div2, slice_beta_offset_div2;
    uint32_t va_reserved[VA_PADDING_LOW];
};
struct VACodedBufferSegment {
    uint32_t size, bit_offset, status, reserved;
    void *buf, *next;
    uint32_t va_reserved[VA_PADDING_LOW];
};
enum { VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK = 0x200, VA_CODED_BUF_STATUS_BAD_BITSTREAM = 0x8000 };

// X(result, name, arguments): the functions, found by name.
#define READY_VA_FUNCTIONS(X) \
    X(VAStatus, vaInitialize, (VADisplay, int *major, int *minor)) \
    X(VAStatus, vaTerminate, (VADisplay)) \
    X(const char *, vaErrorStr, (VAStatus)) \
    X(const char *, vaQueryVendorString, (VADisplay)) \
    X(VAStatus, vaGetConfigAttributes, (VADisplay, VAProfile, VAEntrypoint, VAConfigAttrib *, int count)) \
    X(VAStatus, vaCreateConfig, (VADisplay, VAProfile, VAEntrypoint, VAConfigAttrib *, int count, VAConfigID *)) \
    X(VAStatus, vaDestroyConfig, (VADisplay, VAConfigID)) \
    X(VAStatus, vaQuerySurfaceAttributes, (VADisplay, VAConfigID, VASurfaceAttrib *, unsigned int *count)) \
    X(VAStatus, vaCreateSurfaces, (VADisplay, unsigned int format, unsigned int width, unsigned int height, VASurfaceID *, unsigned int count, \
                                   VASurfaceAttrib *, unsigned int attributes)) \
    X(VAStatus, vaDestroySurfaces, (VADisplay, VASurfaceID *, int count)) \
    X(VAStatus, vaCreateContext, (VADisplay, VAConfigID, int width, int height, int flag, VASurfaceID *, int count, VAContextID *)) \
    X(VAStatus, vaDestroyContext, (VADisplay, VAContextID)) \
    X(VAStatus, vaCreateBuffer, (VADisplay, VAContextID, VABufferType, unsigned int size, unsigned int count, void *data, VABufferID *)) \
    X(VAStatus, vaDestroyBuffer, (VADisplay, VABufferID)) \
    X(VAStatus, vaMapBuffer, (VADisplay, VABufferID, void **)) \
    X(VAStatus, vaUnmapBuffer, (VADisplay, VABufferID)) \
    X(VAStatus, vaBeginPicture, (VADisplay, VAContextID, VASurfaceID)) \
    X(VAStatus, vaRenderPicture, (VADisplay, VAContextID, VABufferID *, int count)) \
    X(VAStatus, vaEndPicture, (VADisplay, VAContextID)) \
    X(VAStatus, vaSyncSurface, (VADisplay, VASurfaceID))
