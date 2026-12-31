// SPDX-License-Identifier: GPL-3.0-only
// H.265 clauses 7.3.2 and 7.3.6. Parse the fields needed by Vulkan Video.
// A stream outside the supported subset ends the helper before submission.
#include "ReadyHEVC.h"
#include <algorithm>
#include <cstring>
extern "C" {
#include "../../Backend/tests/video/h264_pcm.h"
}

namespace web_video {
namespace {
struct Reader {
    H264Reader r;
    Reader(const uint8_t *data, size_t count) { h264r_init(&r, data, count); }
    uint32_t bits(unsigned n) { return h264r_u(&r, n); }
    bool bit() { return bits(1); }
    uint32_t number() { return h264r_ue(&r); }
    uint8_t small(unsigned max)
    {
        const auto v = number();
        if (v > max) { r.error = true; return 0; }
        return uint8_t(v);
    }
    int8_t delta(int low, int high)
    {
        const auto v = h264r_se(&r);
        if (v < low || v > high) { r.error = true; return 0; }
        return int8_t(v);
    }
    bool done() const { return !r.error && r.pos == r.end; }
};

bool profile(Reader &in, StdVideoH265ProfileTierLevel &tier)
{
    if (in.bits(2)) return false;
    tier.flags.general_tier_flag = in.bit();
    if (in.bits(5) != 2) return false;
    tier.general_profile_idc = STD_VIDEO_H265_PROFILE_IDC_MAIN_10;
    in.bits(32); // compatibility flags
    tier.flags.general_progressive_source_flag = in.bit();
    tier.flags.general_interlaced_source_flag = in.bit();
    tier.flags.general_non_packed_constraint_flag = in.bit();
    tier.flags.general_frame_only_constraint_flag = in.bit();
    if (tier.flags.general_interlaced_source_flag || !tier.flags.general_progressive_source_flag) return false;
    in.bits(32);
    in.bits(12);
    constexpr unsigned levels[]{30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186};
    const auto *level = std::find(std::begin(levels), std::end(levels), in.bits(8));
    if (level == std::end(levels)) return false;
    tier.general_level_idc = StdVideoH265LevelIdc(level - levels);
    return !in.r.error;
}

bool ordering(Reader &in, StdVideoH265DecPicBufMgr &dpb)
{
    dpb.max_dec_pic_buffering_minus1[0] = in.small(8);
    if (!dpb.max_dec_pic_buffering_minus1[0] || in.number()) return false;
    dpb.max_latency_increase_plus1[0] = in.number();
    return !in.r.error;
}

bool video(Reader &in, StdVideoH265VideoParameterSet &v, StdVideoH265ProfileTierLevel &tier, StdVideoH265DecPicBufMgr &dpb)
{
    v = {};
    v.pProfileTierLevel = &tier;
    v.pDecPicBufMgr = &dpb;
    v.vps_video_parameter_set_id = in.bits(4);
    if (in.bits(2) != 3 || in.bits(6) || in.bits(3)) return false;
    v.flags.vps_temporal_id_nesting_flag = in.bit();
    if (!v.flags.vps_temporal_id_nesting_flag || in.bits(16) != 65535 || !profile(in, tier)) return false;
    v.flags.vps_sub_layer_ordering_info_present_flag = in.bit();
    // Reject additional layers, timing models and VPS extensions.
    return ordering(in, dpb) && !in.bits(6) && !in.number() && !in.bit() && !in.bit() && in.done();
}

bool display(Reader &in, StdVideoH265SequenceParameterSetVui &vui)
{
    vui = {};
    auto &flags = vui.flags;
    flags.aspect_ratio_info_present_flag = in.bit();
    if (flags.aspect_ratio_info_present_flag) {
        const auto aspect = in.bits(8);
        if (aspect > 16 && aspect != 255) return false;
        vui.aspect_ratio_idc = StdVideoH265AspectRatioIdc(aspect);
        if (aspect == 255) { vui.sar_width = in.bits(16); vui.sar_height = in.bits(16); }
    }
    flags.overscan_info_present_flag = in.bit();
    if (flags.overscan_info_present_flag) flags.overscan_appropriate_flag = in.bit();
    flags.video_signal_type_present_flag = in.bit();
    if (flags.video_signal_type_present_flag) {
        vui.video_format = in.bits(3);
        if (in.bit()) return false; // full range
        flags.colour_description_present_flag = in.bit();
        if (flags.colour_description_present_flag) {
            vui.colour_primaries = in.bits(8);
            vui.transfer_characteristics = in.bits(8);
            vui.matrix_coeffs = in.bits(8);
        }
    }
    flags.chroma_loc_info_present_flag = in.bit();
    if (flags.chroma_loc_info_present_flag) {
        vui.chroma_sample_loc_type_top_field = in.small(5);
        vui.chroma_sample_loc_type_bottom_field = in.small(5);
    }
    flags.neutral_chroma_indication_flag = in.bit();
    if (in.bit() || in.bit() || in.bit()) return false; // fields or another display window
    flags.vui_timing_info_present_flag = in.bit();
    if (flags.vui_timing_info_present_flag) {
        vui.vui_num_units_in_tick = in.bits(32);
        vui.vui_time_scale = in.bits(32);
        flags.vui_poc_proportional_to_timing_flag = in.bit();
        if (flags.vui_poc_proportional_to_timing_flag) vui.vui_num_ticks_poc_diff_one_minus1 = in.number();
        if (!vui.vui_num_units_in_tick || !vui.vui_time_scale || in.bit()) return false; // HRD
    }
    return !in.bit() && !in.r.error; // no additional bitstream restrictions
}

bool sequence(Reader &in, StdVideoH265SequenceParameterSet &s, StdVideoH265ProfileTierLevel &tier,
              StdVideoH265DecPicBufMgr &dpb, StdVideoH265SequenceParameterSetVui &vui)
{
    s = {};
    s.pProfileTierLevel = &tier;
    s.pDecPicBufMgr = &dpb;
    s.sps_video_parameter_set_id = in.bits(4);
    if (in.bits(3) || !in.bit() || !profile(in, tier)) return false;
    s.flags.sps_temporal_id_nesting_flag = 1;
    s.sps_seq_parameter_set_id = in.small(15);
    if (in.number() != 1) return false;
    s.chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420;
    s.pic_width_in_luma_samples = in.number();
    s.pic_height_in_luma_samples = in.number();
    s.flags.conformance_window_flag = in.bit();
    if (s.flags.conformance_window_flag) {
        if (in.number()) return false;
        s.conf_win_right_offset = in.small(31);
        if (in.number()) return false;
        s.conf_win_bottom_offset = in.small(31);
    }
    if (in.number() != 2 || in.number() != 2) return false;
    s.bit_depth_luma_minus8 = s.bit_depth_chroma_minus8 = 2;
    s.log2_max_pic_order_cnt_lsb_minus4 = in.small(12);
    s.flags.sps_sub_layer_ordering_info_present_flag = in.bit();
    if (!ordering(in, dpb)) return false;
    s.log2_min_luma_coding_block_size_minus3 = in.small(3);
    s.log2_diff_max_min_luma_coding_block_size = in.small(3);
    s.log2_min_luma_transform_block_size_minus2 = in.small(3);
    s.log2_diff_max_min_luma_transform_block_size = in.small(3);
    const unsigned minCB = s.log2_min_luma_coding_block_size_minus3 + 3;
    const unsigned maxCB = minCB + s.log2_diff_max_min_luma_coding_block_size;
    const unsigned minTB = s.log2_min_luma_transform_block_size_minus2 + 2;
    const unsigned maxTB = minTB + s.log2_diff_max_min_luma_transform_block_size;
    if (maxCB < 4 || maxCB > 6 || minTB >= minCB || maxTB > std::min(maxCB, 5u) ||
        (s.pic_width_in_luma_samples | s.pic_height_in_luma_samples) % (1u << minCB)) return false;
    s.max_transform_hierarchy_depth_inter = in.small(maxCB - minTB);
    s.max_transform_hierarchy_depth_intra = in.small(maxCB - minTB);
    if (in.bit()) return false; // scaling lists
    s.flags.amp_enabled_flag = in.bit();
    s.flags.sample_adaptive_offset_enabled_flag = in.bit();
    if (in.bit() || in.number() || in.bit()) return false; // PCM, SPS RPS, long-term references
    s.flags.sps_temporal_mvp_enabled_flag = in.bit();
    s.flags.strong_intra_smoothing_enabled_flag = in.bit();
    s.flags.vui_parameters_present_flag = in.bit();
    if (s.flags.vui_parameters_present_flag) {
        if (!display(in, vui)) return false;
        s.pSequenceParameterSetVui = &vui;
    }
    return !in.bit() && in.done();
}

bool parameters(Reader &in, StdVideoH265PictureParameterSet &p, const StdVideoH265SequenceParameterSet &s)
{
    p = {};
    p.pps_pic_parameter_set_id = in.small(63);
    p.pps_seq_parameter_set_id = in.small(15);
    p.sps_video_parameter_set_id = s.sps_video_parameter_set_id;
    if (p.pps_seq_parameter_set_id != s.sps_seq_parameter_set_id || in.bit() || in.bit() || in.bits(3)) return false;
    auto &flags = p.flags;
    flags.sign_data_hiding_enabled_flag = in.bit();
    flags.cabac_init_present_flag = in.bit();
    p.num_ref_idx_l0_default_active_minus1 = in.small(7);
    p.num_ref_idx_l1_default_active_minus1 = in.small(7);
    p.init_qp_minus26 = in.delta(-38, 25);
    flags.constrained_intra_pred_flag = in.bit();
    flags.transform_skip_enabled_flag = in.bit();
    flags.cu_qp_delta_enabled_flag = in.bit();
    if (flags.cu_qp_delta_enabled_flag) p.diff_cu_qp_delta_depth = in.small(s.log2_diff_max_min_luma_coding_block_size);
    p.pps_cb_qp_offset = in.delta(-12, 12);
    p.pps_cr_qp_offset = in.delta(-12, 12);
    flags.pps_slice_chroma_qp_offsets_present_flag = in.bit();
    flags.weighted_pred_flag = in.bit();
    flags.weighted_bipred_flag = in.bit();
    flags.transquant_bypass_enabled_flag = in.bit();
    if (in.bit()) return false; // tiles
    flags.entropy_coding_sync_enabled_flag = in.bit();
    flags.pps_loop_filter_across_slices_enabled_flag = in.bit();
    flags.deblocking_filter_control_present_flag = in.bit();
    if (flags.deblocking_filter_control_present_flag) {
        flags.deblocking_filter_override_enabled_flag = in.bit();
        flags.pps_deblocking_filter_disabled_flag = in.bit();
        if (!flags.pps_deblocking_filter_disabled_flag) {
            p.pps_beta_offset_div2 = in.delta(-6, 6);
            p.pps_tc_offset_div2 = in.delta(-6, 6);
        }
    }
    if (in.bit() || in.bit()) return false; // scaling lists, list modification
    p.log2_parallel_merge_level_minus2 = in.small(4);
    return !in.bit() && !in.bit() && in.done();
}
}

bool HEVCStream::parse(ready_video::Bytes data, unsigned width, unsigned height, ready_video::HEVCFrame &out)
{
    H264Nal units[96]; // Annex B start codes are shared by AVC and HEVC.
    const size_t count = h264_split(data.data(), data.size(), units, std::size(units));
    if (!count || count >= std::size(units) || units[0].offset) return false;
    const H264Nal *sets[3]{}, *slice = nullptr;
    for (size_t i = 0; i < count; ++i) {
        const auto &n = units[i];
        if (n.size < 3 || (data[n.start] & 129) || data[n.start + 1] != 1) return false;
        const unsigned type = data[n.start] >> 1;
        if (type >= 32 && type <= 34) {
            if (slice || n.size > 4096) return false;
            auto &seen = sets[type - 32];
            if (seen && (n.size != seen->size || std::memcmp(data.data() + n.start, data.data() + seen->start, n.size))) return false;
            seen = &n;
        } else if (type == 19 || type == 20 || type == 1) {
            if (slice) return false; // one VCL NAL per access unit
            slice = &n;
        } else if (type != 35 && type != 38 && type != 39 && type != 40) return false;
    }
    if (!slice) return false;
    const bool key = (data[slice->start] >> 1) != 1;
    uint8_t scratch[4096];
    auto reader = [&](const H264Nal &n) {
        const auto length = h264_unescape(scratch, data.data() + n.start + 2, std::min(n.size - 2, sizeof(scratch)));
        return Reader(scratch, length);
    };
    if (sets[0] || sets[1] || sets[2]) {
        if (!key || !sets[0] || !sets[1] || !sets[2]) return false;
        auto v = reader(*sets[0]);
        if (!video(v, vps, videoTier, videoDPB)) return false;
        auto s = reader(*sets[1]);
        if (!sequence(s, sps, sequenceTier, sequenceDPB, vui) || vps.vps_video_parameter_set_id != sps.sps_video_parameter_set_id ||
            sps.pic_width_in_luma_samples != width + 2 * sps.conf_win_right_offset ||
            sps.pic_height_in_luma_samples != height + 2 * sps.conf_win_bottom_offset ||
            sequenceDPB.max_dec_pic_buffering_minus1[0] > videoDPB.max_dec_pic_buffering_minus1[0]) return false;
        auto p = reader(*sets[2]);
        if (!parameters(p, pps, sps)) return false;
    } else if (previous < 0) return false;

    auto in = reader(*slice);
    if (!in.bit()) return false;
    if (key) in.bit(); // no_output_of_prior_pics_flag
    if (in.number() != pps.pps_pic_parameter_set_id || in.number() != (key ? 2u : 1u)) return false;
    out = {};
    out.video = &vps;
    out.sequence = &sps;
    out.parameters = &pps;
    out.data = data.subspan(slice->offset, slice->start + slice->size - slice->offset);
    out.width = sps.pic_width_in_luma_samples;
    out.height = sps.pic_height_in_luma_samples;
    out.depth = 10;
    out.intra = out.key = key;
    auto &pic = out.picture;
    pic.flags.IsReference = 1;
    pic.flags.IdrPicFlag = pic.flags.IrapPicFlag = key;
    pic.sps_video_parameter_set_id = sps.sps_video_parameter_set_id;
    pic.pps_seq_parameter_set_id = sps.sps_seq_parameter_set_id;
    pic.pps_pic_parameter_set_id = pps.pps_pic_parameter_set_id;
    std::fill_n(pic.RefPicSetStCurrBefore, 8, 0xff);
    std::fill_n(pic.RefPicSetStCurrAfter, 8, 0xff);
    std::fill_n(pic.RefPicSetLtCurr, 8, 0xff);

    const unsigned capacity = sequenceDPB.max_dec_pic_buffering_minus1[0];
    if (!key) {
        // Accept only consecutive display order. Negative short-term
        // references name the immediately preceding pictures, newest first.
        if (previous < 0 || previous == INT32_MAX) return false;
        pic.PicOrderCntVal = previous + 1;
        const unsigned bits = sps.log2_max_pic_order_cnt_lsb_minus4 + 4u;
        if (in.bits(bits) != (uint32_t(pic.PicOrderCntVal) & ((1u << bits) - 1)) || in.bit()) return false;
        const auto from = in.r.pos;
        out.count = in.small(capacity);
        if (!out.count || out.count > retained || in.number()) return false;
        for (unsigned i = 0; i < out.count; ++i) {
            if (in.number() || !in.bit()) return false;
            out.references[i] = uint8_t((previous - int(i)) % int(capacity));
        }
        pic.NumBitsForSTRefPicSetInSlice = uint16_t(in.r.pos - from);
        if (sps.flags.sps_temporal_mvp_enabled_flag) in.bit();
    }
    if (sps.flags.sample_adaptive_offset_enabled_flag) in.bits(2);
    if (!key) {
        const unsigned available = in.bit() ? in.small(7) : pps.num_ref_idx_l0_default_active_minus1;
        if (available >= out.count) return false;
    }
    if (in.r.error || in.r.pos >= in.r.end) return false;
    previous = pic.PicOrderCntVal;
    retained = std::min(capacity, unsigned(out.count) + 1);
    out.refresh = uint8_t(1u << (unsigned(previous) % capacity));
    return true;
}
}
