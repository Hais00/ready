// SPDX-License-Identifier: GPL-3.0-only
// Prints the values and the layout of what the recorder takes from VA-API. Built twice, with
// RecorderVa.h and (READY_VA_HEADERS) with libva's own headers: the lines must be the same.
#include <stddef.h>
#include <stdio.h>
#ifdef READY_VA_HEADERS
#include <va/va.h>
#include <va/va_drmcommon.h>
#else
#include "RecorderVa.h"
#endif
#define V(name) printf(#name " %#llx\n", (unsigned long long)(name));
#define S(type) printf(#type " %zu\n", sizeof(type));
#define O(type, field) printf(#type "." #field " %zu %zu\n", offsetof(type, field), sizeof(((type *)0)->field));
#define B(type, flags, field) { type t{}; t.flags.bits.field = ~0u; printf(#type "." #field " %#x\n", t.flags.value); }
int main()
{
    V(VA_STATUS_SUCCESS) V(VA_PADDING_LOW) V(VA_INVALID_ID) V(VA_ATTRIB_NOT_SUPPORTED) V(VAProfileH264Main) V(VAProfileH264High)
    V(VAEntrypointEncSlice) V(VAConfigAttribRTFormat) V(VAConfigAttribRateControl) V(VAConfigAttribEncPackedHeaders)
    V(VAConfigAttribMaxPictureWidth) V(VAConfigAttribMaxPictureHeight) V(VA_RT_FORMAT_YUV420) V(VA_RC_CBR) V(VA_RC_VBR) V(VA_RC_CQP)
    V(VA_ENC_PACKED_HEADER_SEQUENCE) V(VA_ENC_PACKED_HEADER_PICTURE) V(VA_ENC_PACKED_HEADER_SLICE) V(VAGenericValueTypeInteger)
    V(VAGenericValueTypePointer) V(VASurfaceAttribMinWidth) V(VASurfaceAttribMinHeight) V(VASurfaceAttribMemoryType)
    V(VASurfaceAttribExternalBufferDescriptor) V(VASurfaceAttribAlignmentSize) V(VA_SURFACE_ATTRIB_SETTABLE)
    V(VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) V(VA_FOURCC_NV12) V(VA_PROGRESSIVE) V(VAEncCodedBufferType) V(VAEncSequenceParameterBufferType)
    V(VAEncPictureParameterBufferType) V(VAEncSliceParameterBufferType) V(VAEncPackedHeaderParameterBufferType)
    V(VAEncPackedHeaderDataBufferType) V(VAEncMiscParameterBufferType) V(VAEncPackedHeaderSequence) V(VAEncPackedHeaderPicture)
    V(VAEncPackedHeaderSlice) V(VAEncMiscParameterTypeFrameRate) V(VAEncMiscParameterTypeRateControl) V(VAEncMiscParameterTypeQualityLevel)
    V(VA_PICTURE_H264_INVALID) V(VA_PICTURE_H264_SHORT_TERM_REFERENCE) V(VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK)
    V(VA_CODED_BUF_STATUS_BAD_BITSTREAM)
    S(VAConfigAttrib) O(VAConfigAttrib, value) S(VASurfaceAttrib) O(VASurfaceAttrib, flags) O(VASurfaceAttrib, value.type)
    O(VASurfaceAttrib, value.value) S(VADRMPRIMESurfaceDescriptor) O(VADRMPRIMESurfaceDescriptor, num_objects)
    O(VADRMPRIMESurfaceDescriptor, objects[1].fd) O(VADRMPRIMESurfaceDescriptor, objects[1].size)
    O(VADRMPRIMESurfaceDescriptor, objects[1].drm_format_modifier) O(VADRMPRIMESurfaceDescriptor, num_layers)
    O(VADRMPRIMESurfaceDescriptor, layers[1].drm_format) O(VADRMPRIMESurfaceDescriptor, layers[1].num_planes)
    O(VADRMPRIMESurfaceDescriptor, layers[1].object_index) O(VADRMPRIMESurfaceDescriptor, layers[1].offset)
    O(VADRMPRIMESurfaceDescriptor, layers[1].pitch) S(VAEncPackedHeaderParameterBuffer) O(VAEncPackedHeaderParameterBuffer, bit_length)
    O(VAEncPackedHeaderParameterBuffer, has_emulation_bytes) S(VAEncMiscParameterRateControl) O(VAEncMiscParameterRateControl, target_percentage)
    O(VAEncMiscParameterRateControl, window_size) O(VAEncMiscParameterRateControl, min_qp) O(VAEncMiscParameterRateControl, rc_flags)
    O(VAEncMiscParameterRateControl, max_qp) B(VAEncMiscParameterRateControl, rc_flags, disable_frame_skip)
    B(VAEncMiscParameterRateControl, rc_flags, disable_bit_stuffing) S(VAEncMiscParameterFrameRate) O(VAEncMiscParameterFrameRate, framerate)
    S(VAEncMiscParameterBufferQualityLevel) O(VAEncMiscParameterBufferQualityLevel, quality_level)
    S(VAPictureH264) O(VAPictureH264, frame_idx) O(VAPictureH264, flags) O(VAPictureH264, TopFieldOrderCnt) O(VAPictureH264, BottomFieldOrderCnt)
#define Q(field) O(VAEncSequenceParameterBufferH264, field)
    S(VAEncSequenceParameterBufferH264) Q(level_idc) Q(intra_period) Q(intra_idr_period) Q(ip_period) Q(bits_per_second) Q(max_num_ref_frames)
    Q(picture_width_in_mbs) Q(picture_height_in_mbs) Q(seq_fields) Q(frame_cropping_flag) Q(frame_crop_right_offset) Q(frame_crop_bottom_offset)
    Q(vui_parameters_present_flag) Q(vui_fields) Q(num_units_in_tick) Q(time_scale)
#define F(field) B(VAEncSequenceParameterBufferH264, seq_fields, field)
    F(chroma_format_idc) F(frame_mbs_only_flag) F(direct_8x8_inference_flag) F(log2_max_frame_num_minus4) F(pic_order_cnt_type)
    F(log2_max_pic_order_cnt_lsb_minus4)
#define P(field) O(VAEncPictureParameterBufferH264, field)
    S(VAEncPictureParameterBufferH264) P(CurrPic) P(ReferenceFrames) P(coded_buf) P(frame_num) P(pic_init_qp) P(pic_fields)
#define G(field) B(VAEncPictureParameterBufferH264, pic_fields, field)
    G(idr_pic_flag) G(reference_pic_flag) G(entropy_coding_mode_flag) G(transform_8x8_mode_flag) G(deblocking_filter_control_present_flag)
#define L(field) O(VAEncSliceParameterBufferH264, field)
    S(VAEncSliceParameterBufferH264) L(num_macroblocks) L(macroblock_info) L(slice_type) L(idr_pic_id) L(pic_order_cnt_lsb) L(RefPicList0)
    L(RefPicList1) L(cabac_init_idc) L(slice_qp_delta) L(disable_deblocking_filter_idc) L(slice_beta_offset_div2)
    S(VACodedBufferSegment) O(VACodedBufferSegment, size) O(VACodedBufferSegment, status) O(VACodedBufferSegment, buf) O(VACodedBufferSegment, next)
}
