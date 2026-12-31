/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * See h264_pcm.h. Section numbers are those of ITU-T H.264. */
#include "h264_pcm.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

void h264w_init(H264Writer *w, uint8_t *buffer, size_t cap)
{
    *w = (H264Writer){.data = buffer, .cap = cap};
    memset(buffer, 0, cap);
}

static void put_bit(H264Writer *w, unsigned bit)
{
    if (w->bits / 8 >= w->cap) { w->overflow = true; return; }
    if (bit) w->data[w->bits / 8] |= (uint8_t)(0x80u >> (w->bits % 8));
    ++w->bits;
}

void h264w_u(H264Writer *w, uint32_t value, unsigned bits)
{
    while (bits--) put_bit(w, value >> bits & 1);
}

void h264w_ue(H264Writer *w, uint32_t value)
{
    const uint64_t code = (uint64_t)value + 1;
    unsigned length = 0;
    while (code >> (length + 1)) ++length;
    h264w_u(w, 0, length);
    for (int bit = (int)length; bit >= 0; --bit) put_bit(w, (unsigned)(code >> bit & 1));
}

void h264w_se(H264Writer *w, int32_t value)
{
    h264w_ue(w, value > 0 ? 2u * (uint32_t)value - 1 : 2u * (uint32_t)(-(int64_t)value));
}

void h264w_align_zero(H264Writer *w)
{
    while (w->bits % 8) put_bit(w, 0);
}

void h264w_trailing(H264Writer *w)
{
    put_bit(w, 1);
    h264w_align_zero(w);
}

size_t h264w_bytes(const H264Writer *w) { return (w->bits + 7) / 8; }

void h264r_init(H264Reader *r, const uint8_t *rbsp, size_t size)
{
    *r = (H264Reader){.data = rbsp, .size = size * 8};
    size_t end = size * 8;
    while (end && !(rbsp[(end - 1) / 8] & (0x80u >> ((end - 1) % 8)))) --end;
    r->end = end ? end - 1 : 0; /* the stop bit */
    if (!end) r->error = true;
}

static unsigned get_bit(H264Reader *r)
{
    if (r->pos >= r->size) { r->error = true; return 0; }
    const unsigned bit = r->data[r->pos / 8] >> (7 - r->pos % 8) & 1;
    ++r->pos;
    return bit;
}

uint32_t h264r_u(H264Reader *r, unsigned bits)
{
    uint32_t value = 0;
    while (bits--) value = value << 1 | get_bit(r);
    return value;
}

uint32_t h264r_ue(H264Reader *r)
{
    unsigned zeros = 0;
    while (!get_bit(r)) {
        if (r->error || ++zeros > 31) { r->error = true; return 0; }
    }
    return (uint32_t)((1ull << zeros) - 1 + h264r_u(r, zeros));
}

int32_t h264r_se(H264Reader *r)
{
    const uint32_t code = h264r_ue(r);
    return code & 1 ? (int32_t)((code + 1) / 2) : -(int32_t)(code / 2);
}

bool h264r_more_rbsp_data(const H264Reader *r) { return r->pos < r->end; }

size_t h264_nal_wrap(uint8_t *out, size_t cap, unsigned ref_idc, unsigned type, const uint8_t *rbsp, size_t size)
{
    if (cap < 5) return 0;
    size_t n = 0;
    out[n++] = 0; out[n++] = 0; out[n++] = 0; out[n++] = 1;
    out[n++] = (uint8_t)((ref_idc & 3) << 5 | (type & 31));
    unsigned zeros = 0;
    for (size_t i = 0; i < size; ++i) {
        if (n + 2 > cap) return 0;
        if (zeros >= 2 && rbsp[i] <= 3) { out[n++] = 3; zeros = 0; } /* 7.4.1 */
        out[n++] = rbsp[i];
        zeros = rbsp[i] ? 0 : zeros + 1;
    }
    return n;
}

size_t h264_unescape(uint8_t *out, const uint8_t *in, size_t size)
{
    size_t n = 0;
    unsigned zeros = 0;
    for (size_t i = 0; i < size; ++i) {
        if (zeros >= 2 && in[i] == 3) { zeros = 0; continue; }
        out[n++] = in[i];
        zeros = in[i] ? 0 : zeros + 1;
    }
    return n;
}

size_t h264_split(const uint8_t *data, size_t size, H264Nal *nals, size_t max)
{
    size_t count = 0, i = 0;
    while (i + 3 <= size) {
        if (!(data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)) { ++i; continue; }
        const size_t offset = i && data[i - 1] == 0 ? i - 1 : i, start = i + 3;
        size_t next = start;
        while (next + 3 <= size && !(data[next] == 0 && data[next + 1] == 0 && data[next + 2] == 1)) ++next;
        if (next + 3 > size) next = size;
        size_t end = next;
        while (end > start && data[end - 1] == 0) --end;
        if (count < max && end > start) {
            nals[count] = (H264Nal){.offset = offset, .start = start, .size = end - start,
                                    .type = data[start] & 31u, .ref_idc = data[start] >> 5 & 3u};
        }
        if (end > start) ++count;
        i = next;
    }
    return count < max ? count : max;
}

static bool high_profile(unsigned idc)
{
    static const uint8_t list[] = {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135};
    for (size_t i = 0; i < sizeof(list); ++i) if (list[i] == idc) return true;
    return false;
}

size_t h264_write_sps(const H264Sps *s, uint8_t *rbsp, size_t cap)
{
    H264Writer w;
    h264w_init(&w, rbsp, cap);
    h264w_u(&w, s->profile_idc, 8);
    h264w_u(&w, s->constraint_flags, 8);
    h264w_u(&w, s->level_idc, 8);
    h264w_ue(&w, s->sps_id);
    if (high_profile(s->profile_idc)) {
        h264w_ue(&w, s->chroma_format_idc);
        if (s->chroma_format_idc == 3) h264w_u(&w, s->separate_colour_plane, 1);
        h264w_ue(&w, s->bit_depth_luma_minus8);
        h264w_ue(&w, s->bit_depth_chroma_minus8);
        h264w_u(&w, s->qpprime_y_zero_transform_bypass, 1);
        h264w_u(&w, 0, 1); /* no scaling matrix */
    }
    h264w_ue(&w, s->log2_max_frame_num_minus4);
    h264w_ue(&w, s->poc_type);
    if (s->poc_type == 0) h264w_ue(&w, s->log2_max_poc_lsb_minus4);
    if (s->poc_type == 1) return 0; /* not written here */
    h264w_ue(&w, s->max_num_ref_frames);
    h264w_u(&w, s->gaps_in_frame_num, 1);
    h264w_ue(&w, s->width_mbs - 1);
    h264w_ue(&w, s->height_map_units - 1);
    h264w_u(&w, s->frame_mbs_only, 1);
    if (!s->frame_mbs_only) h264w_u(&w, s->mb_adaptive_frame_field, 1);
    h264w_u(&w, s->direct_8x8_inference, 1);
    h264w_u(&w, s->frame_cropping, 1);
    if (s->frame_cropping) {
        h264w_ue(&w, s->crop_left);
        h264w_ue(&w, s->crop_right);
        h264w_ue(&w, s->crop_top);
        h264w_ue(&w, s->crop_bottom);
    }
    h264w_u(&w, 0, 1); /* no VUI */
    h264w_trailing(&w);
    return w.overflow ? 0 : h264w_bytes(&w);
}

size_t h264_write_pps(const H264Pps *p, uint8_t *rbsp, size_t cap)
{
    H264Writer w;
    h264w_init(&w, rbsp, cap);
    h264w_ue(&w, p->pps_id);
    h264w_ue(&w, p->sps_id);
    h264w_u(&w, p->entropy_coding_mode, 1);
    h264w_u(&w, p->bottom_field_pic_order, 1);
    h264w_ue(&w, 0); /* one slice group */
    h264w_ue(&w, p->num_ref_idx_l0_default_minus1);
    h264w_ue(&w, p->num_ref_idx_l1_default_minus1);
    h264w_u(&w, p->weighted_pred, 1);
    h264w_u(&w, p->weighted_bipred_idc, 2);
    h264w_se(&w, p->pic_init_qp_minus26);
    h264w_se(&w, p->pic_init_qs_minus26);
    h264w_se(&w, p->chroma_qp_index_offset);
    h264w_u(&w, p->deblocking_filter_control, 1);
    h264w_u(&w, p->constrained_intra_pred, 1);
    h264w_u(&w, p->redundant_pic_cnt, 1);
    if (p->transform_8x8_mode || p->second_chroma_qp_index_offset != p->chroma_qp_index_offset) {
        h264w_u(&w, p->transform_8x8_mode, 1);
        h264w_u(&w, 0, 1); /* no scaling matrix */
        h264w_se(&w, p->second_chroma_qp_index_offset);
    }
    h264w_trailing(&w);
    return w.overflow ? 0 : h264w_bytes(&w);
}

#define FAIL(text) do { if (why) *why = (text); return false; } while (0)

static void skip_hrd(H264Reader *r)
{
    const uint32_t count = h264r_ue(r) + 1;
    h264r_u(r, 8);
    for (uint32_t i = 0; i < count && i < 32 && !r->error; ++i) { h264r_ue(r); h264r_ue(r); h264r_u(r, 1); }
    h264r_u(r, 20);
}

bool h264_parse_sps(const uint8_t *rbsp, size_t size, H264Sps *s, const char **why)
{
    H264Reader r;
    h264r_init(&r, rbsp, size);
    *s = (H264Sps){0};
    s->profile_idc = (uint8_t)h264r_u(&r, 8);
    s->constraint_flags = (uint8_t)h264r_u(&r, 8);
    s->level_idc = (uint8_t)h264r_u(&r, 8);
    const uint32_t id = h264r_ue(&r);
    if (id > 31) FAIL("sps_id");
    s->sps_id = (uint8_t)id;
    s->chroma_format_idc = 1;
    if (high_profile(s->profile_idc)) {
        const uint32_t chroma = h264r_ue(&r);
        if (chroma > 3) FAIL("chroma_format_idc");
        s->chroma_format_idc = (uint8_t)chroma;
        if (chroma == 3) s->separate_colour_plane = h264r_u(&r, 1);
        const uint32_t luma = h264r_ue(&r), chroma_depth = h264r_ue(&r);
        if (luma > 6 || chroma_depth > 6) FAIL("bit depth");
        s->bit_depth_luma_minus8 = (uint8_t)luma;
        s->bit_depth_chroma_minus8 = (uint8_t)chroma_depth;
        s->qpprime_y_zero_transform_bypass = h264r_u(&r, 1);
        s->scaling_matrix = h264r_u(&r, 1);
        if (s->scaling_matrix) FAIL("sps scaling matrix");
    }
    const uint32_t frame_num = h264r_ue(&r);
    if (frame_num > 12) FAIL("log2_max_frame_num");
    s->log2_max_frame_num_minus4 = (uint8_t)frame_num;
    const uint32_t poc = h264r_ue(&r);
    if (poc > 2) FAIL("pic_order_cnt_type");
    s->poc_type = (uint8_t)poc;
    if (poc == 0) {
        const uint32_t lsb = h264r_ue(&r);
        if (lsb > 12) FAIL("log2_max_pic_order_cnt_lsb");
        s->log2_max_poc_lsb_minus4 = (uint8_t)lsb;
    } else if (poc == 1) {
        FAIL("pic_order_cnt_type 1");
    }
    const uint32_t refs = h264r_ue(&r);
    if (refs > 16) FAIL("max_num_ref_frames");
    s->max_num_ref_frames = (uint8_t)refs;
    s->gaps_in_frame_num = h264r_u(&r, 1);
    s->width_mbs = h264r_ue(&r) + 1;
    s->height_map_units = h264r_ue(&r) + 1;
    s->frame_mbs_only = h264r_u(&r, 1);
    if (!s->frame_mbs_only) s->mb_adaptive_frame_field = h264r_u(&r, 1);
    s->direct_8x8_inference = h264r_u(&r, 1);
    s->frame_cropping = h264r_u(&r, 1);
    if (s->frame_cropping) {
        s->crop_left = h264r_ue(&r);
        s->crop_right = h264r_ue(&r);
        s->crop_top = h264r_ue(&r);
        s->crop_bottom = h264r_ue(&r);
    }
    s->vui = h264r_u(&r, 1);
    if (s->vui) { /* keep the range for callers that require video-range output */
        if (h264r_u(&r, 1) && h264r_u(&r, 8) == 255) h264r_u(&r, 32);
        if (h264r_u(&r, 1)) h264r_u(&r, 1);
        if (h264r_u(&r, 1)) {
            h264r_u(&r, 3);
            s->full_range = h264r_u(&r, 1);
            if (h264r_u(&r, 1)) h264r_u(&r, 24);
        }
        if (h264r_u(&r, 1)) { h264r_ue(&r); h264r_ue(&r); }
        if (h264r_u(&r, 1)) { h264r_u(&r, 32); h264r_u(&r, 32); h264r_u(&r, 1); }
        const bool nal = h264r_u(&r, 1);
        if (nal) skip_hrd(&r);
        const bool vcl = h264r_u(&r, 1);
        if (vcl) skip_hrd(&r);
        if (nal || vcl) h264r_u(&r, 1);
        h264r_u(&r, 1);
        if (h264r_u(&r, 1)) { h264r_u(&r, 1); for (int i = 0; i < 6; ++i) h264r_ue(&r); }
    }
    if (r.error) FAIL("sps truncated");
    if (s->width_mbs > 512 || s->height_map_units > 512) FAIL("sps size");
    return true;
}

bool h264_parse_pps(const uint8_t *rbsp, size_t size, H264Pps *p, const char **why)
{
    H264Reader r;
    h264r_init(&r, rbsp, size);
    *p = (H264Pps){0};
    const uint32_t id = h264r_ue(&r), sps = h264r_ue(&r);
    if (id > 255 || sps > 31) FAIL("pps ids");
    p->pps_id = (uint8_t)id;
    p->sps_id = (uint8_t)sps;
    p->entropy_coding_mode = h264r_u(&r, 1);
    p->bottom_field_pic_order = h264r_u(&r, 1);
    if (h264r_ue(&r)) FAIL("slice groups");
    const uint32_t l0 = h264r_ue(&r), l1 = h264r_ue(&r);
    if (l0 > 31 || l1 > 31) FAIL("num_ref_idx_default");
    p->num_ref_idx_l0_default_minus1 = (uint8_t)l0;
    p->num_ref_idx_l1_default_minus1 = (uint8_t)l1;
    p->weighted_pred = h264r_u(&r, 1);
    p->weighted_bipred_idc = (uint8_t)h264r_u(&r, 2);
    p->pic_init_qp_minus26 = (int8_t)h264r_se(&r);
    p->pic_init_qs_minus26 = (int8_t)h264r_se(&r);
    p->chroma_qp_index_offset = (int8_t)h264r_se(&r);
    p->deblocking_filter_control = h264r_u(&r, 1);
    p->constrained_intra_pred = h264r_u(&r, 1);
    p->redundant_pic_cnt = h264r_u(&r, 1);
    p->second_chroma_qp_index_offset = p->chroma_qp_index_offset;
    if (h264r_more_rbsp_data(&r)) {
        p->transform_8x8_mode = h264r_u(&r, 1);
        p->scaling_matrix = h264r_u(&r, 1);
        if (p->scaling_matrix) FAIL("pps scaling matrix");
        p->second_chroma_qp_index_offset = (int8_t)h264r_se(&r);
    }
    if (r.error) FAIL("pps truncated");
    return true;
}

bool h264_slice_is_idr(const H264SliceHeader *h) { return h->nal_type == 5; }

void h264_write_slice_header(H264Writer *w, const H264Sps *s, const H264Pps *p, const H264SliceHeader *h)
{
    const unsigned kind = h264_slice_kind(h);
    h264w_ue(w, h->first_mb);
    h264w_ue(w, h->slice_type);
    h264w_ue(w, h->pps_id);
    h264w_u(w, h->frame_num, s->log2_max_frame_num_minus4 + 4u);
    if (h264_slice_is_idr(h)) h264w_ue(w, h->idr_pic_id);
    if (s->poc_type == 0) {
        h264w_u(w, h->poc_lsb, s->log2_max_poc_lsb_minus4 + 4u);
        if (p->bottom_field_pic_order) h264w_se(w, h->delta_poc_bottom);
    }
    if (p->redundant_pic_cnt) h264w_ue(w, 0);
    if (kind == 0) {
        h264w_u(w, h->num_ref_idx_override, 1);
        if (h->num_ref_idx_override) h264w_ue(w, h->num_ref_idx_l0_minus1);
        h264w_u(w, 0, 1); /* ref_pic_list_modification_flag_l0 */
    }
    if (h->ref_idc) {
        if (h264_slice_is_idr(h)) {
            h264w_u(w, h->no_output_of_prior_pics, 1);
            h264w_u(w, h->long_term_reference, 1);
        } else {
            h264w_u(w, 0, 1); /* sliding window */
        }
    }
    if (p->entropy_coding_mode && kind != 2) h264w_ue(w, h->cabac_init_idc);
    h264w_se(w, h->slice_qp_delta);
    if (p->deblocking_filter_control) {
        h264w_ue(w, h->disable_deblocking);
        if (h->disable_deblocking != 1) {
            h264w_se(w, h->alpha_div2);
            h264w_se(w, h->beta_div2);
        }
    }
}

static bool modifications(H264Reader *r, bool *present)
{
    *present = h264r_u(r, 1);
    if (!*present) return true;
    for (unsigned n = 0; n < 33 && !r->error; ++n) {
        const uint32_t idc = h264r_ue(r);
        if (idc == 3) return true;
        if (idc > 5) return false;
        h264r_ue(r);
    }
    return false;
}

bool h264_parse_slice_header(H264Reader *r, const H264Sps *s, const H264Pps *p, H264SliceHeader *h, const char **why)
{
    const unsigned nal_type = h->nal_type, ref_idc = h->ref_idc;
    *h = (H264SliceHeader){.nal_type = nal_type, .ref_idc = ref_idc};
    h->first_mb = h264r_ue(r);
    h->slice_type = h264r_ue(r);
    if (h->slice_type > 9) FAIL("slice_type");
    const unsigned kind = h264_slice_kind(h);
    if (kind > 2) FAIL("SP/SI slice");
    h->pps_id = h264r_ue(r);
    if (h->pps_id != p->pps_id) FAIL("pps_id");
    if (s->separate_colour_plane) h264r_u(r, 2);
    h->frame_num = h264r_u(r, s->log2_max_frame_num_minus4 + 4u);
    if (!s->frame_mbs_only) {
        h->field_pic = h264r_u(r, 1);
        if (h->field_pic) FAIL("field picture");
    }
    if (h264_slice_is_idr(h)) h->idr_pic_id = h264r_ue(r);
    if (s->poc_type == 0) {
        h->poc_lsb = h264r_u(r, s->log2_max_poc_lsb_minus4 + 4u);
        if (p->bottom_field_pic_order) h->delta_poc_bottom = h264r_se(r);
    }
    if (p->redundant_pic_cnt && h264r_ue(r)) FAIL("redundant picture");
    if (kind == 1) h264r_u(r, 1); /* direct_spatial_mv_pred_flag */
    h->num_ref_idx_l0_minus1 = p->num_ref_idx_l0_default_minus1;
    h->num_ref_idx_l1_minus1 = p->num_ref_idx_l1_default_minus1;
    if (kind != 2) {
        h->num_ref_idx_override = h264r_u(r, 1);
        if (h->num_ref_idx_override) {
            h->num_ref_idx_l0_minus1 = h264r_ue(r);
            if (kind == 1) h->num_ref_idx_l1_minus1 = h264r_ue(r);
        }
        if (!modifications(r, &h->list_mod_l0)) FAIL("ref_pic_list_modification");
        if (kind == 1 && !modifications(r, &h->list_mod_l1)) FAIL("ref_pic_list_modification");
    }
    if (p->weighted_bipred_idc == 1 && kind == 1) FAIL("bidirectional weighting");
    if (p->weighted_pred && kind == 0) {
        /* 7.3.3.2. The decoder uses the weights in the bitstream. Read
         * past the list to reach reference picture marking. */
        const bool chroma = !s->separate_colour_plane && s->chroma_format_idc;
        if (h->num_ref_idx_l0_minus1 > 31 || h264r_ue(r) > 7 || (chroma && h264r_ue(r) > 7)) FAIL("pred_weight_table");
        for (uint32_t i = 0; i <= h->num_ref_idx_l0_minus1; ++i) {
            if (h264r_u(r, 1)) { h264r_se(r); h264r_se(r); }
            if (chroma && h264r_u(r, 1)) {
                for (int j = 0; j < 2; ++j) { h264r_se(r); h264r_se(r); }
            }
        }
    }
    if (ref_idc) {
        if (h264_slice_is_idr(h)) {
            h->no_output_of_prior_pics = h264r_u(r, 1);
            h->long_term_reference = h264r_u(r, 1);
        } else {
            h->adaptive_marking = h264r_u(r, 1);
            for (unsigned n = 0; h->adaptive_marking && n < 66; ++n) {
                const uint32_t op = h264r_ue(r);
                if (!op || r->error) break;
                if (op > 6) FAIL("memory_management_control_operation");
                ++h->mmco_count;
                if (op == 1 || op == 3) h264r_ue(r);
                if (op == 2) h264r_ue(r);
                if (op == 3 || op == 6) h264r_ue(r);
                if (op == 4) h264r_ue(r);
            }
        }
    }
    if (p->entropy_coding_mode && kind != 2) h->cabac_init_idc = h264r_ue(r);
    h->slice_qp_delta = h264r_se(r);
    if (p->deblocking_filter_control) {
        h->disable_deblocking = h264r_ue(r);
        if (h->disable_deblocking > 2) FAIL("disable_deblocking_filter_idc");
        if (h->disable_deblocking != 1) {
            h->alpha_div2 = h264r_se(r);
            h->beta_div2 = h264r_se(r);
        }
    }
    if (r->error) FAIL("slice header truncated");
    return true;
}

int32_t h264_poc(H264PocState *state, const H264Sps *s, const H264SliceHeader *h)
{
    const bool idr = h264_slice_is_idr(h);
    if (s->poc_type == 0) {
        const int32_t max = 1 << (s->log2_max_poc_lsb_minus4 + 4), lsb = (int32_t)h->poc_lsb;
        if (idr) state->prev_msb = state->prev_lsb = 0;
        int32_t msb = state->prev_msb;
        if (lsb < state->prev_lsb && state->prev_lsb - lsb >= max / 2) msb += max;
        else if (lsb > state->prev_lsb && lsb - state->prev_lsb > max / 2) msb -= max;
        if (h->ref_idc) { state->prev_msb = msb; state->prev_lsb = lsb; }
        return msb + lsb;
    }
    /* Type 2 (8.2.1.3). */
    const uint32_t max = 1u << (s->log2_max_frame_num_minus4 + 4);
    uint32_t offset = 0;
    if (!idr) offset = state->frame_num_offset + (state->prev_frame_num > h->frame_num ? max : 0);
    state->prev_frame_num = h->frame_num;
    state->frame_num_offset = offset;
    if (idr) return 0;
    const int32_t absolute = (int32_t)(offset + h->frame_num);
    return h->ref_idc ? 2 * absolute : 2 * absolute - 1;
}

static void put_mb(H264Writer *w, const uint8_t *picture, unsigned width, unsigned height, unsigned mbx, unsigned mby)
{
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x) h264w_u(w, picture[(mby * 16 + y) * width + mbx * 16 + x], 8);
    const uint8_t *chroma = picture + (size_t)width * height;
    for (unsigned c = 0; c < 2; ++c)
        for (unsigned y = 0; y < 8; ++y)
            for (unsigned x = 0; x < 8; ++x) h264w_u(w, chroma[(mby * 8 + y) * width + (mbx * 8 + x) * 2 + c], 8);
}

size_t h264_pcm_slice(uint8_t *out, size_t cap, const H264Sps *s, const H264Pps *p, const H264SliceHeader *h,
                      const uint8_t *picture, const uint8_t *coded)
{
    if (p->entropy_coding_mode || s->chroma_format_idc != 1 || s->bit_depth_luma_minus8 || s->bit_depth_chroma_minus8 ||
        !s->frame_mbs_only)
        return 0;
    const unsigned width = s->width_mbs * 16, height = s->height_map_units * 16, kind = h264_slice_kind(h);
    if (kind == 1 || h->first_mb) return 0;
    const size_t total = (size_t)s->width_mbs * s->height_map_units;
    const size_t room = total * 400 + 256;
    uint8_t *rbsp = malloc(room);
    if (!rbsp) return 0;
    H264Writer w;
    h264w_init(&w, rbsp, room);
    h264_write_slice_header(&w, s, p, h);
    uint32_t skipped = 0;
    for (size_t mb = 0; mb < total; ++mb) {
        if (kind == 0) {
            if (coded && !coded[mb]) { ++skipped; continue; }
            h264w_ue(&w, skipped);
            skipped = 0;
            h264w_ue(&w, 30); /* I_PCM in a P slice: 5 + 25 (Table 7-13) */
        } else {
            h264w_ue(&w, 25); /* I_PCM (Table 7-11) */
        }
        h264w_align_zero(&w);
        put_mb(&w, picture, width, height, (unsigned)(mb % s->width_mbs), (unsigned)(mb / s->width_mbs));
    }
    if (skipped) h264w_ue(&w, skipped);
    h264w_trailing(&w);
    size_t size = w.overflow ? 0 : h264_nal_wrap(out, cap, h->ref_idc, h->nal_type, rbsp, h264w_bytes(&w));
    free(rbsp);
    return size;
}

static void get_mb(H264Reader *r, uint8_t *picture, unsigned width, unsigned height, unsigned mbx, unsigned mby)
{
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x) picture[(mby * 16 + y) * width + mbx * 16 + x] = (uint8_t)h264r_u(r, 8);
    uint8_t *chroma = picture + (size_t)width * height;
    for (unsigned c = 0; c < 2; ++c)
        for (unsigned y = 0; y < 8; ++y)
            for (unsigned x = 0; x < 8; ++x) chroma[(mby * 8 + y) * width + (mbx * 8 + x) * 2 + c] = (uint8_t)h264r_u(r, 8);
}

static void copy_mb(uint8_t *picture, const uint8_t *reference, unsigned width, unsigned height, unsigned mbx, unsigned mby)
{
    for (unsigned y = 0; y < 16; ++y)
        memcpy(picture + (mby * 16 + y) * width + mbx * 16, reference + (mby * 16 + y) * width + mbx * 16, 16);
    const size_t base = (size_t)width * height;
    for (unsigned y = 0; y < 8; ++y)
        memcpy(picture + base + (mby * 8 + y) * width + mbx * 16, reference + base + (mby * 8 + y) * width + mbx * 16, 16);
}

bool h264_pcm_decode(const uint8_t *nal, size_t size, const H264Sps *s, const H264Pps *p, const uint8_t *reference,
                     uint8_t *picture, H264SliceHeader *h, const char **why)
{
    if (size < 2) FAIL("empty NAL");
    if (p->entropy_coding_mode) FAIL("CABAC");
    if (s->chroma_format_idc != 1 || s->bit_depth_luma_minus8 || s->bit_depth_chroma_minus8 || !s->frame_mbs_only)
        FAIL("format");
    uint8_t *rbsp = malloc(size);
    if (!rbsp) FAIL("memory");
    const size_t bytes = h264_unescape(rbsp, nal + 1, size - 1);
    H264Reader r;
    h264r_init(&r, rbsp, bytes);
    h->nal_type = nal[0] & 31u;
    h->ref_idc = nal[0] >> 5 & 3u;
    bool ok = h264_parse_slice_header(&r, s, p, h, why);
    const unsigned width = s->width_mbs * 16, height = s->height_map_units * 16, kind = h264_slice_kind(h);
    const size_t total = (size_t)s->width_mbs * s->height_map_units;
    size_t mb = h->first_mb;
    if (ok && (kind == 1 || (kind == 0 && !reference))) { ok = false; if (why) *why = "slice needs a reference"; }
    bool more = true, copied = false;
    while (ok && more) {
        if (kind == 0) {
            const uint32_t run = h264r_ue(&r);
            copied |= run != 0;
            for (uint32_t i = 0; i < run && mb < total; ++i, ++mb)
                copy_mb(picture, reference, width, height, (unsigned)(mb % s->width_mbs), (unsigned)(mb / s->width_mbs));
            if (run) more = h264r_more_rbsp_data(&r);
            if (!more) break;
        }
        const uint32_t type = h264r_ue(&r);
        if (type != (kind == 0 ? 30u : 25u)) { ok = false; if (why) *why = "macroblock other than I_PCM or P_Skip"; break; }
        if (mb >= total) { ok = false; if (why) *why = "too many macroblocks"; break; }
        while (r.pos % 8) if (h264r_u(&r, 1)) { ok = false; if (why) *why = "pcm_alignment_zero_bit"; }
        get_mb(&r, picture, width, height, (unsigned)(mb % s->width_mbs), (unsigned)(mb / s->width_mbs));
        ++mb;
        more = h264r_more_rbsp_data(&r);
        if (r.error) { ok = false; if (why) *why = "slice data truncated"; }
    }
    if (ok && mb != total) { ok = false; if (why) *why = "macroblock count"; }
    /* Edges between I_PCM macroblocks (QP 0) are never filtered; next to P_Skip they would be. */
    if (ok && copied && h->disable_deblocking != 1) { ok = false; if (why) *why = "P_Skip with deblocking"; }
    free(rbsp);
    return ok;
}

bool h264_index(const uint8_t *data, size_t size, H264Sps *sps, H264Pps *pps, H264Picture *pictures, unsigned max,
                unsigned *count, unsigned *other_units, const char **why)
{
    enum { UNITS = 512 };
    H264Nal *nals = malloc(sizeof(H264Nal) * UNITS);
    uint8_t *rbsp = malloc(size ? size : 1);
    bool have_sps = false, have_pps = false, ok = nals && rbsp;
    H264PocState poc = {0};
    *count = *other_units = 0;
    if (!ok && why) *why = "memory";
    const size_t found = ok ? h264_split(data, size, nals, UNITS) : 0;
    if (ok && found == UNITS) { ok = false; if (why) *why = "too many units"; }
    for (size_t i = 0; ok && i < found; ++i) {
        const H264Nal *nal = &nals[i];
        const size_t n = nal->size > 1 ? h264_unescape(rbsp, data + nal->start + 1, nal->size - 1) : 0;
        if (nal->type == 7) { ok = h264_parse_sps(rbsp, n, sps, why); have_sps = true; continue; }
        if (nal->type == 8) { ok = h264_parse_pps(rbsp, n, pps, why); have_pps = true; continue; }
        if (nal->type != 1 && nal->type != 5) { ++*other_units; continue; }
        if (!have_sps || !have_pps) { ok = false; if (why) *why = "slice before parameter sets"; break; }
        H264Reader r;
        h264r_init(&r, rbsp, n);
        H264SliceHeader h = {.nal_type = nal->type, .ref_idc = nal->ref_idc};
        if (!(ok = h264_parse_slice_header(&r, sps, pps, &h, why))) break;
        if (h.first_mb == 0) {
            const unsigned kind = h264_slice_kind(&h);
            const uint32_t active = h.num_ref_idx_override ? h.num_ref_idx_l0_minus1 : pps->num_ref_idx_l0_default_minus1;
            if (*count == max) { ok = false; if (why) *why = "too many pictures"; break; }
            if (kind == 1) { ok = false; if (why) *why = "B picture"; break; }
            if (kind == 0 && (active != 0 || h.list_mod_l0 || *count == 0)) { ok = false; if (why) *why = "reference list beyond the previous picture"; break; }
            if (h.mmco_count || h.long_term_reference) { ok = false; if (why) *why = "memory management operations"; break; }
            if (kind == 0 && !pictures[*count - 1].header.ref_idc) { ok = false; if (why) *why = "reference is not a reference picture"; break; }
            H264Picture *p = &pictures[(*count)++];
            *p = (H264Picture){.header = h, .reference = kind == 0 ? (int)*count - 2 : -1};
            p->poc_top = h264_poc(&poc, sps, &h);
            p->poc_bottom = p->poc_top + (sps->poc_type == 0 ? h.delta_poc_bottom : 0);
        } else if (!*count) {
            ok = false; if (why) *why = "slice without its picture"; break;
        }
        H264Picture *p = &pictures[*count - 1];
        if (p->slices == H264_MAX_SLICES) { ok = false; if (why) *why = "too many slices"; break; }
        p->slice_offset[p->slices] = nal->offset;
        p->slice_size[p->slices++] = nal->start + nal->size - nal->offset;
    }
    if (ok && (!have_sps || !have_pps)) { ok = false; if (why) *why = "parameter sets missing"; }
    free(nals);
    free(rbsp);
    return ok;
}

/* Never 0: early editions of H.264 forbade PCM samples of 0. */
static uint8_t pcm_sample(unsigned frame, unsigned plane, unsigned x, unsigned y)
{
    const unsigned raw = plane == 0 ? x * 2 + y * 3 + frame * 29 + ((x >> 3) ^ (y >> 3)) * 7
                       : plane == 1 ? 128 + x * 5 - y * 3 + frame * 41 + (x * y >> 4)
                                    : 64 + y * 7 + x + frame * 13 + ((x ^ y) & 31);
    return (uint8_t)(1 + raw % 255);
}

bool h264_pcm_stream(H264PcmStream *stream)
{
    *stream = (H264PcmStream){0};
    H264Sps *s = &stream->sps;
    *s = (H264Sps){.profile_idc = 77, .constraint_flags = 0x40, .level_idc = 30, .chroma_format_idc = 1,
                   .log2_max_frame_num_minus4 = 0, .poc_type = 2, .max_num_ref_frames = 1, .frame_mbs_only = true,
                   .direct_8x8_inference = true, .width_mbs = PCM_WIDTH / 16, .height_map_units = PCM_HEIGHT / 16};
    H264Pps *p = &stream->pps;
    *p = (H264Pps){.deblocking_filter_control = true};
    uint8_t rbsp[64];
    size_t n = h264_write_sps(s, rbsp, sizeof(rbsp));
    stream->sps_nal = malloc(2 * n + 8);
    stream->sps_size = n && stream->sps_nal ? h264_nal_wrap(stream->sps_nal, 2 * n + 8, 3, 7, rbsp, n) : 0;
    n = h264_write_pps(p, rbsp, sizeof(rbsp));
    stream->pps_nal = malloc(2 * n + 8);
    stream->pps_size = n && stream->pps_nal ? h264_nal_wrap(stream->pps_nal, 2 * n + 8, 3, 8, rbsp, n) : 0;
    stream->expected = malloc((size_t)PCM_FRAMES * PCM_FRAME_BYTES);
    uint8_t *fresh = malloc(PCM_FRAME_BYTES);
    const unsigned mbs_x = PCM_WIDTH / 16, mbs_y = PCM_HEIGHT / 16;
    uint8_t coded[(PCM_WIDTH / 16) * (PCM_HEIGHT / 16)];
    bool ok = stream->sps_size && stream->pps_size && stream->expected && fresh;
    H264PocState poc = {0};
    for (unsigned k = 0; ok && k < PCM_FRAMES; ++k) {
        const bool idr = k % 3 == 0;
        uint8_t *picture = stream->expected + (size_t)k * PCM_FRAME_BYTES;
        for (unsigned y = 0; y < PCM_HEIGHT; ++y)
            for (unsigned x = 0; x < PCM_WIDTH; ++x) fresh[y * PCM_WIDTH + x] = pcm_sample(k, 0, x, y);
        for (unsigned y = 0; y < PCM_HEIGHT / 2; ++y)
            for (unsigned x = 0; x < PCM_WIDTH / 2; ++x) {
                fresh[PCM_WIDTH * PCM_HEIGHT + y * PCM_WIDTH + 2 * x] = pcm_sample(k, 1, x, y);
                fresh[PCM_WIDTH * PCM_HEIGHT + y * PCM_WIDTH + 2 * x + 1] = pcm_sample(k, 2, x, y);
            }
        unsigned count = 0;
        if (idr) {
            memcpy(picture, fresh, PCM_FRAME_BYTES);
            count = mbs_x * mbs_y;
        } else {
            /* A quarter of the macroblocks is new, the rest is the reference's. */
            memcpy(picture, picture - PCM_FRAME_BYTES, PCM_FRAME_BYTES);
            for (unsigned my = 0; my < mbs_y; ++my)
                for (unsigned mx = 0; mx < mbs_x; ++mx) {
                    const bool now = (mx * 3 + my * 5 + k) % 4 == 0;
                    coded[my * mbs_x + mx] = now;
                    if (now) { copy_mb(picture, fresh, PCM_WIDTH, PCM_HEIGHT, mx, my); ++count; }
                }
        }
        H264SliceHeader h = {.nal_type = idr ? 5 : 1, .ref_idc = idr ? 3 : 2, .slice_type = idr ? 7 : 5,
                             .frame_num = k % 3, .idr_pic_id = idr ? k / 3 : 0, .disable_deblocking = 1};
        const size_t room = (size_t)PCM_FRAME_BYTES * 2 + 4096;
        stream->frame[k].nal = malloc(room);
        stream->frame[k].header = h;
        stream->frame[k].coded_mbs = count;
        stream->frame[k].poc = h264_poc(&poc, s, &h);
        stream->frame[k].size = stream->frame[k].nal ? h264_pcm_slice(stream->frame[k].nal, room, s, p, &h, picture,
                                                                      idr ? NULL : coded) : 0;
        ok = stream->frame[k].size != 0;
    }
    free(fresh);
    if (!ok) h264_pcm_stream_free(stream);
    return ok;
}

void h264_pcm_stream_free(H264PcmStream *stream)
{
    free(stream->sps_nal);
    free(stream->pps_nal);
    free(stream->expected);
    for (unsigned k = 0; k < PCM_FRAMES; ++k) free(stream->frame[k].nal);
    *stream = (H264PcmStream){0};
}

void video_source_frame(uint8_t *nv12, unsigned width, unsigned height, unsigned index)
{
    const int left = 16 + 14 * (int)index, top = 24 + 6 * (int)index, side = 40;
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) {
            int v = 48 + (int)(x * 120 / width) + (int)(y * 50 / height);
            v += (int)(12.0 * sin((x + 3.0 * index) * 0.11) * cos(y * 0.07));
            if ((int)x >= left && (int)x < left + side && (int)y >= top && (int)y < top + side) v = 220 - (int)(x - left) / 2;
            nv12[y * width + x] = (uint8_t)(v < 16 ? 16 : v > 235 ? 235 : v);
        }
    uint8_t *chroma = nv12 + (size_t)width * height;
    for (unsigned y = 0; y < height / 2; ++y)
        for (unsigned x = 0; x < width / 2; ++x) {
            const bool inside = (int)(2 * x) >= left && (int)(2 * x) < left + side && (int)(2 * y) >= top && (int)(2 * y) < top + side;
            chroma[y * width + 2 * x] = (uint8_t)(inside ? 90 : 112 + (int)(x * 32 / (width / 2)));
            chroma[y * width + 2 * x + 1] = (uint8_t)(inside ? 200 : 140 - (int)(y * 24 / (height / 2)));
        }
}

double video_psnr(const uint8_t *a, const uint8_t *b, size_t count)
{
    double sum = 0;
    for (size_t i = 0; i < count; ++i) { const double d = (double)a[i] - b[i]; sum += d * d; }
    if (sum == 0 || !count) return 999.0;
    return 10.0 * log10(255.0 * 255.0 * (double)count / sum);
}
