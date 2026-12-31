/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * H264Sps/H264Pps (h264_pcm.h) and the Vulkan Video Std structures, both ways.
 * Shared by the probe and the offline mock driver. */
#pragma once
#include <vulkan/vulkan.h>
#include "h264_pcm.h"

static inline StdVideoH264LevelIdc video_std_level(unsigned level_idc)
{
    static const uint8_t levels[] = {10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62};
    for (unsigned i = 0; i < sizeof(levels); ++i)
        if (levels[i] == level_idc) return (StdVideoH264LevelIdc)i;
    return level_idc == 9 ? STD_VIDEO_H264_LEVEL_IDC_1_1 : STD_VIDEO_H264_LEVEL_IDC_INVALID; /* 1b */
}

static inline unsigned video_level_number(StdVideoH264LevelIdc level)
{
    static const uint8_t levels[] = {10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62};
    return (unsigned)level < sizeof(levels) ? levels[level] : 0;
}

static inline void video_std_sps(const H264Sps *s, StdVideoH264SequenceParameterSet *out)
{
    *out = (StdVideoH264SequenceParameterSet){
        .flags = {
            .constraint_set0_flag = s->constraint_flags >> 7 & 1, .constraint_set1_flag = s->constraint_flags >> 6 & 1,
            .constraint_set2_flag = s->constraint_flags >> 5 & 1, .constraint_set3_flag = s->constraint_flags >> 4 & 1,
            .constraint_set4_flag = s->constraint_flags >> 3 & 1, .constraint_set5_flag = s->constraint_flags >> 2 & 1,
            .direct_8x8_inference_flag = s->direct_8x8_inference, .mb_adaptive_frame_field_flag = s->mb_adaptive_frame_field,
            .frame_mbs_only_flag = s->frame_mbs_only, .delta_pic_order_always_zero_flag = s->delta_pic_order_always_zero,
            .separate_colour_plane_flag = s->separate_colour_plane, .gaps_in_frame_num_value_allowed_flag = s->gaps_in_frame_num,
            .qpprime_y_zero_transform_bypass_flag = s->qpprime_y_zero_transform_bypass,
            .frame_cropping_flag = s->frame_cropping, .seq_scaling_matrix_present_flag = 0,
            .vui_parameters_present_flag = 0, /* the VUI changes nothing in decoding */
        },
        .profile_idc = (StdVideoH264ProfileIdc)s->profile_idc,
        .level_idc = video_std_level(s->level_idc),
        .chroma_format_idc = (StdVideoH264ChromaFormatIdc)s->chroma_format_idc,
        .seq_parameter_set_id = s->sps_id,
        .bit_depth_luma_minus8 = s->bit_depth_luma_minus8,
        .bit_depth_chroma_minus8 = s->bit_depth_chroma_minus8,
        .log2_max_frame_num_minus4 = s->log2_max_frame_num_minus4,
        .pic_order_cnt_type = (StdVideoH264PocType)s->poc_type,
        .log2_max_pic_order_cnt_lsb_minus4 = s->log2_max_poc_lsb_minus4,
        .max_num_ref_frames = s->max_num_ref_frames,
        .pic_width_in_mbs_minus1 = s->width_mbs - 1,
        .pic_height_in_map_units_minus1 = s->height_map_units - 1,
        .frame_crop_left_offset = s->crop_left, .frame_crop_right_offset = s->crop_right,
        .frame_crop_top_offset = s->crop_top, .frame_crop_bottom_offset = s->crop_bottom,
    };
}

static inline void video_std_pps(const H264Pps *p, StdVideoH264PictureParameterSet *out)
{
    *out = (StdVideoH264PictureParameterSet){
        .flags = {
            .transform_8x8_mode_flag = p->transform_8x8_mode, .redundant_pic_cnt_present_flag = p->redundant_pic_cnt,
            .constrained_intra_pred_flag = p->constrained_intra_pred,
            .deblocking_filter_control_present_flag = p->deblocking_filter_control, .weighted_pred_flag = p->weighted_pred,
            .bottom_field_pic_order_in_frame_present_flag = p->bottom_field_pic_order,
            .entropy_coding_mode_flag = p->entropy_coding_mode, .pic_scaling_matrix_present_flag = 0,
        },
        .seq_parameter_set_id = p->sps_id,
        .pic_parameter_set_id = p->pps_id,
        .num_ref_idx_l0_default_active_minus1 = p->num_ref_idx_l0_default_minus1,
        .num_ref_idx_l1_default_active_minus1 = p->num_ref_idx_l1_default_minus1,
        .weighted_bipred_idc = (StdVideoH264WeightedBipredIdc)p->weighted_bipred_idc,
        .pic_init_qp_minus26 = p->pic_init_qp_minus26,
        .pic_init_qs_minus26 = p->pic_init_qs_minus26,
        .chroma_qp_index_offset = p->chroma_qp_index_offset,
        .second_chroma_qp_index_offset = p->second_chroma_qp_index_offset,
    };
}

static inline void video_from_std_sps(const StdVideoH264SequenceParameterSet *in, H264Sps *s)
{
    *s = (H264Sps){
        .profile_idc = (uint8_t)in->profile_idc, .level_idc = (uint8_t)video_level_number(in->level_idc),
        .constraint_flags = (uint8_t)(in->flags.constraint_set0_flag << 7 | in->flags.constraint_set1_flag << 6 |
                                      in->flags.constraint_set2_flag << 5 | in->flags.constraint_set3_flag << 4 |
                                      in->flags.constraint_set4_flag << 3 | in->flags.constraint_set5_flag << 2),
        .sps_id = in->seq_parameter_set_id, .chroma_format_idc = (uint8_t)in->chroma_format_idc,
        .bit_depth_luma_minus8 = in->bit_depth_luma_minus8, .bit_depth_chroma_minus8 = in->bit_depth_chroma_minus8,
        .separate_colour_plane = in->flags.separate_colour_plane_flag,
        .qpprime_y_zero_transform_bypass = in->flags.qpprime_y_zero_transform_bypass_flag,
        .log2_max_frame_num_minus4 = in->log2_max_frame_num_minus4, .poc_type = (uint8_t)in->pic_order_cnt_type,
        .log2_max_poc_lsb_minus4 = in->log2_max_pic_order_cnt_lsb_minus4, .max_num_ref_frames = in->max_num_ref_frames,
        .delta_pic_order_always_zero = in->flags.delta_pic_order_always_zero_flag,
        .gaps_in_frame_num = in->flags.gaps_in_frame_num_value_allowed_flag, .frame_mbs_only = in->flags.frame_mbs_only_flag,
        .mb_adaptive_frame_field = in->flags.mb_adaptive_frame_field_flag,
        .direct_8x8_inference = in->flags.direct_8x8_inference_flag,
        .width_mbs = in->pic_width_in_mbs_minus1 + 1, .height_map_units = in->pic_height_in_map_units_minus1 + 1,
        .frame_cropping = in->flags.frame_cropping_flag, .crop_left = in->frame_crop_left_offset,
        .crop_right = in->frame_crop_right_offset, .crop_top = in->frame_crop_top_offset,
        .crop_bottom = in->frame_crop_bottom_offset,
    };
}

static inline void video_from_std_pps(const StdVideoH264PictureParameterSet *in, H264Pps *p)
{
    *p = (H264Pps){
        .pps_id = in->pic_parameter_set_id, .sps_id = in->seq_parameter_set_id,
        .entropy_coding_mode = in->flags.entropy_coding_mode_flag,
        .bottom_field_pic_order = in->flags.bottom_field_pic_order_in_frame_present_flag,
        .weighted_pred = in->flags.weighted_pred_flag, .deblocking_filter_control = in->flags.deblocking_filter_control_present_flag,
        .constrained_intra_pred = in->flags.constrained_intra_pred_flag, .redundant_pic_cnt = in->flags.redundant_pic_cnt_present_flag,
        .transform_8x8_mode = in->flags.transform_8x8_mode_flag,
        .num_ref_idx_l0_default_minus1 = in->num_ref_idx_l0_default_active_minus1,
        .num_ref_idx_l1_default_minus1 = in->num_ref_idx_l1_default_active_minus1,
        .weighted_bipred_idc = (uint8_t)in->weighted_bipred_idc, .pic_init_qp_minus26 = in->pic_init_qp_minus26,
        .pic_init_qs_minus26 = in->pic_init_qs_minus26, .chroma_qp_index_offset = in->chroma_qp_index_offset,
        .second_chroma_qp_index_offset = in->second_chroma_qp_index_offset,
    };
}
