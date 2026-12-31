// SPDX-License-Identifier: GPL-3.0-only
// Annex B access units for the progressive, short-term, no-reorder path.
// The same Ready H.264 parser and Vulkan parameter conversion are used by
// the device probe. Only the card processes slice data.
#include "ReadyAVC.h"
#include <string.h>
#include "../../Backend/tests/video/video_std.h"

static bool supported(const H264Sps *s, uint32_t width, uint32_t height)
{
    return (s->profile_idc == 66 || s->profile_idc == 77 || s->profile_idc == 100) &&
        video_std_level(s->level_idc) != STD_VIDEO_H264_LEVEL_IDC_INVALID && s->frame_mbs_only && !s->gaps_in_frame_num &&
        !s->bit_depth_luma_minus8 && !s->bit_depth_chroma_minus8 && s->chroma_format_idc == 1 && !s->full_range &&
        !s->crop_left && !s->crop_top && s->crop_right < 8 && s->crop_bottom < 8 &&
        s->width_mbs * 16 == width + s->crop_right * 2 && s->height_map_units * 16 == height + s->crop_bottom * 2 &&
        s->max_num_ref_frames && s->max_num_ref_frames <= 8;
}

bool ready_web_avc(ReadyAVCStream *state, const uint8_t *input, size_t length, uint32_t width, uint32_t height, ReadyAVCAccess *out)
{
    H264Nal units[96];
    const size_t count = h264_split(input, length, units, 96);
    if (!count || count >= 96 || units[0].offset) return false;
    *out = (ReadyAVCAccess){0};
    H264SliceHeader head = {0};
    const H264Nal *sequence = NULL, *parameters = NULL;
    const char *why = NULL;
    uint32_t previousMB = 0;
    for (size_t i = 0; i < count; ++i) {
        const H264Nal *n = units + i;
        if (input[n->start] & 128) return false;
        if (n->type == 6 || n->type == 9 || n->type == 12) continue; // SEI, delimiter and filler
        if (n->size < 2) return false;
        // AVCC conversion prepends the format's SPS/PPS. TS remuxers
        // can also carry them in-band. Accept only identical duplicates
        // before any slice, including when an AUD separates the sets.
        const H264Nal *prior = n->type == 7 ? sequence : n->type == 8 ? parameters : NULL;
        if (prior) {
            if (out->slices || n->size != prior->size || memcmp(input + n->start, input + prior->start, n->size)) return false;
            continue;
        }
        uint8_t rbsp[4096];
        size_t bytes = n->size - 1;
        if (bytes > sizeof(rbsp) && (n->type == 7 || n->type == 8)) return false;
        bytes = h264_unescape(rbsp, input + n->start + 1, bytes < sizeof(rbsp) ? bytes : sizeof(rbsp));
        if (n->type == 7) {
            if (out->slices || !h264_parse_sps(rbsp, bytes, &state->sps, &why) ||
                !supported(&state->sps, width, height)) return false;
            sequence = n;
            continue;
        }
        if (n->type == 8) {
            if (out->slices || !h264_parse_pps(rbsp, bytes, &state->pps, &why)) return false;
            parameters = n;
            continue;
        }
        if ((n->type != 1 && n->type != 5) || !n->ref_idc || out->slices == 64 ||
            !!sequence != !!parameters || (!sequence && !state->pictures) ||
            state->sps.sps_id != state->pps.sps_id || state->pps.redundant_pic_cnt) return false;
        H264Reader reader;
        h264r_init(&reader, rbsp, bytes);
        H264SliceHeader slice = {.nal_type = n->type, .ref_idc = n->ref_idc};
        /* Weighted prediction can name the same short-term reference
         * several times in a modified list. It still occupies one DPB slot. */
        if (!h264_parse_slice_header(&reader, &state->sps, &state->pps, &slice, &why) ||
            slice.long_term_reference || slice.adaptive_marking || slice.delta_poc_bottom || slice.idr_pic_id > UINT16_MAX ||
            slice.first_mb >= state->sps.width_mbs * state->sps.height_map_units ||
            (n->type == 5 ? (h264_slice_kind(&slice) != 2 || slice.frame_num) :
                            (h264_slice_kind(&slice) != 0 || sequence || slice.num_ref_idx_l0_minus1 > 31 ||
                             (!slice.list_mod_l0 && slice.num_ref_idx_l0_minus1 >= state->sps.max_num_ref_frames))))
            return false;
        if (!out->slices) {
            if (slice.first_mb) return false;
            head = slice;
            out->start = n->offset;
        } else if (head.nal_type != n->type || head.frame_num != slice.frame_num || head.poc_lsb != slice.poc_lsb ||
                   head.idr_pic_id != slice.idr_pic_id || slice.first_mb <= previousMB) return false;
        previousMB = slice.first_mb;
        out->offsets[out->slices++] = (uint32_t)(n->offset - out->start);
        out->length = n->start + n->size - out->start;
    }
    if (!out->slices) return false;
    const bool key = h264_slice_is_idr(&head);
    if (key) state->pictures = 0;
    else if (!state->pictures || state->pictures >= 32768 ||
             head.frame_num != (state->previous + 1) % (1u << (state->sps.log2_max_frame_num_minus4 + 4))) return false;
    const int32_t poc = h264_poc(&state->order, &state->sps, &head);
    if (!key && poc <= state->poc) return false;

    video_std_sps(&state->sps, &out->sequence);
    video_std_pps(&state->pps, &out->parameters);
    out->picture = (StdVideoDecodeH264PictureInfo){
        .flags = {.is_intra = key, .IdrPicFlag = key, .is_reference = 1},
        .seq_parameter_set_id = state->sps.sps_id, .pic_parameter_set_id = state->pps.pps_id,
        .frame_num = (uint16_t)head.frame_num, .idr_pic_id = (uint16_t)head.idr_pic_id, .PicOrderCnt = {poc, poc}};

    // The full sliding window belongs in the decode scope. The next picture
    // replaces the oldest only after the hardware has consumed it.
    const unsigned limit = state->sps.max_num_ref_frames;
    out->count = state->pictures < limit ? state->pictures : limit;
    for (unsigned i = 0; i < out->count; ++i)
        out->references[i] = (uint8_t)((state->pictures - out->count + i) % limit);
    out->refresh = (uint8_t)(1u << (state->pictures % limit));
    state->previous = head.frame_num;
    state->poc = poc;
    ++state->pictures;
    return true;
}
