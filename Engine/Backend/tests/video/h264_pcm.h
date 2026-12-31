/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * A small part of H.264 that is known exactly: bit writer and reader, NAL
 * framing, SPS/PPS/slice header, and slices made only of I_PCM and P_Skip
 * macroblocks (CAVLC, no deblocking). Every decoded sample of such a stream is
 * a sample this code wrote, so a decoder's output can be compared byte for byte.
 *
 * Used by the generator (video_gen.c), the Vulkan Video probe (video_probe.c)
 * and the offline mock driver (video_mock_icd.c). No Vulkan here.
 *
 * Pictures are NV12: w*h luma bytes, then h/2 rows of w bytes with Cb, Cr
 * interleaved. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *data;
    size_t cap, bits;
    bool overflow;
} H264Writer;

typedef struct {
    const uint8_t *data;
    size_t size, pos, end; /* bits; end = position of the rbsp_stop_one_bit */
    bool error;
} H264Reader;

void h264w_init(H264Writer *w, uint8_t *buffer, size_t cap);
void h264w_u(H264Writer *w, uint32_t value, unsigned bits);
void h264w_ue(H264Writer *w, uint32_t value);
void h264w_se(H264Writer *w, int32_t value);
void h264w_align_zero(H264Writer *w);
void h264w_trailing(H264Writer *w);
size_t h264w_bytes(const H264Writer *w);

void h264r_init(H264Reader *r, const uint8_t *rbsp, size_t size);
uint32_t h264r_u(H264Reader *r, unsigned bits);
uint32_t h264r_ue(H264Reader *r);
int32_t h264r_se(H264Reader *r);
bool h264r_more_rbsp_data(const H264Reader *r);

/* Start code 00 00 00 01, NAL header, payload with emulation prevention. */
size_t h264_nal_wrap(uint8_t *out, size_t cap, unsigned ref_idc, unsigned type, const uint8_t *rbsp, size_t size);
/* Removes emulation prevention bytes. out may equal in. */
size_t h264_unescape(uint8_t *out, const uint8_t *in, size_t size);

typedef struct {
    size_t offset; /* first byte of the start code */
    size_t start;  /* NAL header byte */
    size_t size;   /* NAL bytes from the header on, trailing zero bytes removed */
    unsigned type, ref_idc;
} H264Nal;
/* Annex B units in data. Returns how many were found (at most max). */
size_t h264_split(const uint8_t *data, size_t size, H264Nal *nals, size_t max);

typedef struct {
    uint8_t profile_idc, constraint_flags, level_idc, sps_id;
    uint8_t chroma_format_idc, bit_depth_luma_minus8, bit_depth_chroma_minus8;
    bool separate_colour_plane, qpprime_y_zero_transform_bypass, scaling_matrix;
    uint8_t log2_max_frame_num_minus4, poc_type, log2_max_poc_lsb_minus4, max_num_ref_frames;
    bool delta_pic_order_always_zero, gaps_in_frame_num, frame_mbs_only, mb_adaptive_frame_field, direct_8x8_inference;
    uint32_t width_mbs, height_map_units; /* not minus 1 */
    bool frame_cropping, vui;
    uint32_t crop_left, crop_right, crop_top, crop_bottom;
    bool full_range;
} H264Sps;

typedef struct {
    uint8_t pps_id, sps_id;
    bool entropy_coding_mode, bottom_field_pic_order, weighted_pred, deblocking_filter_control,
        constrained_intra_pred, redundant_pic_cnt, transform_8x8_mode, scaling_matrix;
    uint8_t num_ref_idx_l0_default_minus1, num_ref_idx_l1_default_minus1, weighted_bipred_idc;
    int8_t pic_init_qp_minus26, pic_init_qs_minus26, chroma_qp_index_offset, second_chroma_qp_index_offset;
} H264Pps;

typedef struct {
    unsigned nal_type, ref_idc;
    uint32_t first_mb, slice_type, pps_id, frame_num, idr_pic_id, poc_lsb;
    int32_t delta_poc_bottom;
    bool field_pic, num_ref_idx_override, list_mod_l0, list_mod_l1;
    uint32_t num_ref_idx_l0_minus1, num_ref_idx_l1_minus1;
    bool no_output_of_prior_pics, long_term_reference, adaptive_marking;
    unsigned mmco_count;
    uint32_t cabac_init_idc, disable_deblocking;
    int32_t slice_qp_delta, alpha_div2, beta_div2;
} H264SliceHeader;

size_t h264_write_sps(const H264Sps *s, uint8_t *rbsp, size_t cap);
size_t h264_write_pps(const H264Pps *p, uint8_t *rbsp, size_t cap);
bool h264_parse_sps(const uint8_t *rbsp, size_t size, H264Sps *s, const char **why);
bool h264_parse_pps(const uint8_t *rbsp, size_t size, H264Pps *p, const char **why);
/* Subset written: P and I slices, no list modification, no memory management. */
void h264_write_slice_header(H264Writer *w, const H264Sps *s, const H264Pps *p, const H264SliceHeader *h);
/* General enough for an encoder's slices; weighted P is supported, weighted B is refused. */
bool h264_parse_slice_header(H264Reader *r, const H264Sps *s, const H264Pps *p, H264SliceHeader *h, const char **why);
bool h264_slice_is_idr(const H264SliceHeader *h);
static inline unsigned h264_slice_kind(const H264SliceHeader *h) { return h->slice_type % 5; } /* 0 P, 1 B, 2 I */

typedef struct {
    int32_t prev_msb, prev_lsb;
    uint32_t prev_frame_num, frame_num_offset;
} H264PocState;
/* Decoding order, frames only, no memory management operation 5. */
int32_t h264_poc(H264PocState *state, const H264Sps *s, const H264SliceHeader *h);

/* The pictures of an Annex B stream, for a decoder that is told the picture
 * structure (Vulkan Video): SPS, PPS, then per picture its slices and POC. Only
 * IDR/I and P pictures whose one reference is the previous picture (no
 * reordering, list modification or memory management), as the probe encodes. */
enum { H264_MAX_SLICES = 8 };
typedef struct {
    H264SliceHeader header; /* of the first slice */
    int32_t poc_top, poc_bottom;
    int reference;          /* index of the previous picture for P, else -1 */
    unsigned slices;
    size_t slice_offset[H264_MAX_SLICES], slice_size[H264_MAX_SLICES]; /* start code included */
} H264Picture;
bool h264_index(const uint8_t *data, size_t size, H264Sps *sps, H264Pps *pps, H264Picture *pictures, unsigned max,
                unsigned *count, unsigned *other_units, const char **why);

/* One slice of I_PCM macroblocks (I slice), or I_PCM and P_Skip macroblocks
 * (P slice, coded[mb] != 0 for I_PCM; NULL codes them all). Returns the Annex B
 * unit size written to out. */
size_t h264_pcm_slice(uint8_t *out, size_t cap, const H264Sps *s, const H264Pps *p, const H264SliceHeader *h,
                      const uint8_t *picture, const uint8_t *coded);
/* Decodes such a slice, given as a NAL unit (header byte first, escaped). P_Skip
 * copies the reference, which is exact while every motion vector is zero (true
 * when the reference itself has only I_PCM and P_Skip macroblocks). */
bool h264_pcm_decode(const uint8_t *nal, size_t size, const H264Sps *s, const H264Pps *p, const uint8_t *reference,
                     uint8_t *picture, H264SliceHeader *h, const char **why);

/* The decode test stream: 256x128, Main profile, IDR P P IDR P P. */
enum { PCM_WIDTH = 256, PCM_HEIGHT = 128, PCM_FRAMES = 6, PCM_FRAME_BYTES = PCM_WIDTH * PCM_HEIGHT * 3 / 2 };
typedef struct {
    H264Sps sps;
    H264Pps pps;
    uint8_t *sps_nal, *pps_nal; /* Annex B */
    size_t sps_size, pps_size;
    struct {
        H264SliceHeader header;
        int32_t poc;
        unsigned coded_mbs;
        uint8_t *nal; /* Annex B */
        size_t size;
    } frame[PCM_FRAMES];
    uint8_t *expected; /* PCM_FRAMES NV12 pictures */
} H264PcmStream;
bool h264_pcm_stream(H264PcmStream *stream);
void h264_pcm_stream_free(H264PcmStream *stream);

/* Source frames of the encode test: smooth, with a moving square. */
void video_source_frame(uint8_t *nv12, unsigned width, unsigned height, unsigned index);
/* PSNR of 8-bit samples; 999 when equal. */
double video_psnr(const uint8_t *a, const uint8_t *b, size_t count);
