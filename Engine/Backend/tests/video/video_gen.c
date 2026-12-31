/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The streams of the Vulkan Video probe, for checks without a GPU.
 *
 *   video-gen selftest               unit checks of h264_pcm.c
 *   video-gen pcm STREAM.h264 FRAMES.nv12
 *                                    the decode test stream and its exact pictures
 *   video-gen source FRAMES.nv12 WIDTH HEIGHT COUNT
 *                                    the encode test's source pictures
 *   video-gen parse STREAM.h264      the pictures the probe would hand to a Vulkan
 *                                    decoder (h264_index), for any encoder's stream
 *
 * Scripts/test_video.py decodes STREAM.h264 with the host's ffmpeg and compares
 * every byte with FRAMES.nv12. */
#include "h264_pcm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned failures;

static void report(const char *name, bool ok, const char *detail)
{
    printf("VIDEO_GEN_TEST name=%s ok=%d%s%s\n", name, ok, detail ? " detail=" : "", detail ? detail : "");
    if (!ok) ++failures;
}

static void exp_golomb(void)
{
    static uint8_t buffer[1 << 20];
    H264Writer w;
    h264w_init(&w, buffer, sizeof(buffer));
    for (uint32_t v = 0; v < 70000; v += 1 + v / 64) { h264w_ue(&w, v); h264w_se(&w, (int32_t)v); h264w_se(&w, -(int32_t)v); }
    h264w_ue(&w, UINT32_MAX - 1);
    h264w_u(&w, 0x2a, 7);
    h264w_trailing(&w);
    H264Reader r;
    h264r_init(&r, buffer, h264w_bytes(&w));
    bool ok = !w.overflow;
    for (uint32_t v = 0; v < 70000 && ok; v += 1 + v / 64)
        ok = h264r_ue(&r) == v && h264r_se(&r) == (int32_t)v && h264r_se(&r) == -(int32_t)v;
    ok = ok && h264r_ue(&r) == UINT32_MAX - 1 && h264r_u(&r, 7) == 0x2a && !h264r_more_rbsp_data(&r) && !r.error;
    /* Fixed codes from Table 9-2. */
    uint8_t small[4];
    h264w_init(&w, small, sizeof(small));
    h264w_ue(&w, 0); h264w_ue(&w, 1); h264w_ue(&w, 2); h264w_ue(&w, 3); /* 1 010 011 00100 */
    ok = ok && w.bits == 12 && small[0] == 0xa6 && small[1] == 0x40;
    report("exp_golomb", ok, NULL);
}

static void emulation(void)
{
    uint8_t rbsp[4096], wrapped[8192], back[8192];
    for (size_t i = 0; i < sizeof(rbsp); ++i) rbsp[i] = (uint8_t)(i % 7 < 3 ? 0 : i % 5);
    const size_t n = h264_nal_wrap(wrapped, sizeof(wrapped), 2, 1, rbsp, sizeof(rbsp));
    bool ok = n > sizeof(rbsp) + 5;
    for (size_t i = 4; ok && i + 2 < n; ++i) /* no start code and no 00 00 0x inside */
        if (wrapped[i] == 0 && wrapped[i + 1] == 0 && wrapped[i + 2] <= 2) ok = false;
    const size_t m = h264_unescape(back, wrapped + 5, n - 5);
    ok = ok && m == sizeof(rbsp) && !memcmp(back, rbsp, m);
    report("emulation_prevention", ok, NULL);
}

#define SAME(a, b, f) ((a)->f == (b)->f)
static bool same_sps(const H264Sps *a, const H264Sps *b)
{
    return SAME(a, b, profile_idc) && SAME(a, b, constraint_flags) && SAME(a, b, level_idc) && SAME(a, b, sps_id) &&
           SAME(a, b, chroma_format_idc) && SAME(a, b, bit_depth_luma_minus8) && SAME(a, b, bit_depth_chroma_minus8) &&
           SAME(a, b, separate_colour_plane) && SAME(a, b, qpprime_y_zero_transform_bypass) && SAME(a, b, scaling_matrix) &&
           SAME(a, b, log2_max_frame_num_minus4) && SAME(a, b, poc_type) && SAME(a, b, log2_max_poc_lsb_minus4) &&
           SAME(a, b, max_num_ref_frames) && SAME(a, b, delta_pic_order_always_zero) && SAME(a, b, gaps_in_frame_num) &&
           SAME(a, b, frame_mbs_only) && SAME(a, b, mb_adaptive_frame_field) && SAME(a, b, direct_8x8_inference) &&
           SAME(a, b, width_mbs) && SAME(a, b, height_map_units) && SAME(a, b, frame_cropping) && SAME(a, b, vui) &&
           SAME(a, b, crop_left) && SAME(a, b, crop_right) && SAME(a, b, crop_top) && SAME(a, b, crop_bottom);
}

static bool same_pps(const H264Pps *a, const H264Pps *b)
{
    return SAME(a, b, pps_id) && SAME(a, b, sps_id) && SAME(a, b, entropy_coding_mode) && SAME(a, b, bottom_field_pic_order) &&
           SAME(a, b, weighted_pred) && SAME(a, b, deblocking_filter_control) && SAME(a, b, constrained_intra_pred) &&
           SAME(a, b, redundant_pic_cnt) && SAME(a, b, transform_8x8_mode) && SAME(a, b, scaling_matrix) &&
           SAME(a, b, num_ref_idx_l0_default_minus1) && SAME(a, b, num_ref_idx_l1_default_minus1) &&
           SAME(a, b, weighted_bipred_idc) && SAME(a, b, pic_init_qp_minus26) && SAME(a, b, pic_init_qs_minus26) &&
           SAME(a, b, chroma_qp_index_offset) && SAME(a, b, second_chroma_qp_index_offset);
}

static void parameter_sets(void)
{
    const H264Sps sps[2] = {
        {.profile_idc = 77, .constraint_flags = 0x40, .level_idc = 31, .sps_id = 0, .chroma_format_idc = 1,
         .log2_max_frame_num_minus4 = 2, .poc_type = 0, .log2_max_poc_lsb_minus4 = 4, .max_num_ref_frames = 1,
         .frame_mbs_only = true, .direct_8x8_inference = true, .width_mbs = 20, .height_map_units = 12,
         .frame_cropping = true, .crop_bottom = 4},
        {.profile_idc = 100, .level_idc = 41, .sps_id = 3, .chroma_format_idc = 1, .poc_type = 2,
         .max_num_ref_frames = 4, .frame_mbs_only = true, .width_mbs = 120, .height_map_units = 68},
    };
    const H264Pps pps[2] = {
        {.pps_id = 0, .sps_id = 0, .entropy_coding_mode = true, .deblocking_filter_control = true,
         .pic_init_qp_minus26 = -3, .chroma_qp_index_offset = -2, .second_chroma_qp_index_offset = -2},
        {.pps_id = 5, .sps_id = 3, .transform_8x8_mode = true, .num_ref_idx_l0_default_minus1 = 2,
         .weighted_bipred_idc = 2, .chroma_qp_index_offset = 1, .second_chroma_qp_index_offset = 3},
    };
    bool ok = true;
    for (int i = 0; i < 2; ++i) {
        uint8_t rbsp[128];
        H264Sps s;
        H264Pps p;
        const char *why = NULL;
        size_t n = h264_write_sps(&sps[i], rbsp, sizeof(rbsp));
        ok = ok && n && h264_parse_sps(rbsp, n, &s, &why) && same_sps(&s, &sps[i]);
        n = h264_write_pps(&pps[i], rbsp, sizeof(rbsp));
        ok = ok && n && h264_parse_pps(rbsp, n, &p, &why) && same_pps(&p, &pps[i]);
        if (!ok) { report("parameter_sets", false, why ? why : "field differs"); return; }
    }
    report("parameter_sets", ok, NULL);
}

static void pcm_stream(void)
{
    H264PcmStream st;
    if (!h264_pcm_stream(&st)) { report("pcm_stream", false, "generation"); return; }
    static const int32_t pocs[PCM_FRAMES] = {0, 2, 4, 0, 2, 4};
    uint8_t *picture = malloc((size_t)PCM_FRAMES * PCM_FRAME_BYTES);
    bool ok = picture != NULL;
    unsigned coded = 0;
    const char *why = NULL;
    H264PocState state = {0};
    for (unsigned k = 0; ok && k < PCM_FRAMES; ++k) {
        H264SliceHeader h;
        uint8_t *out = picture + (size_t)k * PCM_FRAME_BYTES;
        ok = h264_pcm_decode(st.frame[k].nal + 4, st.frame[k].size - 4, &st.sps, &st.pps,
                             k ? out - PCM_FRAME_BYTES : NULL, out, &h, &why) &&
             !memcmp(out, st.expected + (size_t)k * PCM_FRAME_BYTES, PCM_FRAME_BYTES) &&
             st.frame[k].poc == pocs[k] && h264_poc(&state, &st.sps, &h) == pocs[k] &&
             h.frame_num == st.frame[k].header.frame_num && h.idr_pic_id == st.frame[k].header.idr_pic_id &&
             h.nal_type == (k % 3 ? 1u : 5u) && h.disable_deblocking == 1;
        coded += st.frame[k].coded_mbs;
        for (size_t i = 0; ok && i < PCM_FRAME_BYTES; ++i) if (!st.expected[(size_t)k * PCM_FRAME_BYTES + i]) ok = false;
    }
    /* P frames change a quarter of the picture, so references matter. */
    ok = ok && coded > 2 * 128 && coded < 6 * 128;
    for (unsigned k = 1; ok && k < PCM_FRAMES; ++k)
        ok = memcmp(st.expected + (size_t)k * PCM_FRAME_BYTES, st.expected + (size_t)(k - 1) * PCM_FRAME_BYTES, PCM_FRAME_BYTES) != 0;
    /* A P frame decoded against the wrong reference differs. */
    if (ok) {
        H264SliceHeader h;
        ok = h264_pcm_decode(st.frame[2].nal + 4, st.frame[2].size - 4, &st.sps, &st.pps, st.expected, picture, &h, &why) &&
             memcmp(picture, st.expected + 2 * (size_t)PCM_FRAME_BYTES, PCM_FRAME_BYTES) != 0;
    }
    /* The units of a file, in order. */
    size_t total = st.sps_size + st.pps_size;
    for (unsigned k = 0; k < PCM_FRAMES; ++k) total += st.frame[k].size;
    uint8_t *file = malloc(total + 3);
    H264Nal nals[16];
    if (ok && file) {
        size_t at = 0;
        memcpy(file + at, st.sps_nal, st.sps_size); at += st.sps_size;
        memcpy(file + at, st.pps_nal, st.pps_size); at += st.pps_size;
        for (unsigned k = 0; k < PCM_FRAMES; ++k) { memcpy(file + at, st.frame[k].nal, st.frame[k].size); at += st.frame[k].size; }
        memset(file + at, 0, 3); /* trailing zero bytes belong to no unit */
        const size_t found = h264_split(file, total + 3, nals, 16);
        ok = found == 2 + PCM_FRAMES && nals[0].type == 7 && nals[1].type == 8 && nals[2].type == 5 && nals[3].type == 1 &&
             nals[5].type == 5 && nals[2].offset == st.sps_size + st.pps_size && nals[2].size == st.frame[0].size - 4 &&
             nals[7].size == st.frame[5].size - 4;
    } else {
        ok = false;
    }
    char detail[64];
    snprintf(detail, sizeof(detail), "coded_mbs=%u", coded);
    report("pcm_stream", ok, ok ? detail : why ? why : "mismatch");
    free(file);
    free(picture);
    h264_pcm_stream_free(&st);
}

/* What the mock driver writes for an encode: every macroblock I_PCM, POC type
 * 0, deblocking left on, CAVLC; a reader with the same parameter sets gets the
 * picture back. */
static void encode_style(void)
{
    const H264Sps s = {.profile_idc = 77, .level_idc = 31, .chroma_format_idc = 1, .poc_type = 0, .log2_max_poc_lsb_minus4 = 4,
                       .max_num_ref_frames = 1, .frame_mbs_only = true, .direct_8x8_inference = true, .width_mbs = 16,
                       .height_map_units = 8};
    const H264Pps p = {.deblocking_filter_control = true};
    uint8_t *source = malloc(PCM_FRAME_BYTES), *picture = malloc(PCM_FRAME_BYTES), *nal = malloc(2 * PCM_FRAME_BYTES);
    bool ok = source && picture && nal;
    H264PocState state = {0};
    const char *why = NULL;
    for (unsigned k = 0; ok && k < 4; ++k) {
        video_source_frame(source, 256, 128, k);
        const H264SliceHeader h = {.nal_type = k ? 1 : 5, .ref_idc = 1, .slice_type = k ? 0 : 2, .frame_num = k,
                                   .poc_lsb = 2 * k, .slice_qp_delta = -2};
        const size_t n = h264_pcm_slice(nal, 2 * PCM_FRAME_BYTES, &s, &p, &h, source, NULL);
        H264SliceHeader back;
        ok = n && h264_pcm_decode(nal + 4, n - 4, &s, &p, source, picture, &back, &why) &&
             !memcmp(picture, source, PCM_FRAME_BYTES) && h264_poc(&state, &s, &back) == (int32_t)(2 * k) &&
             back.slice_qp_delta == -2 && back.disable_deblocking == 0;
    }
    ok = ok && video_psnr(source, source, PCM_FRAME_BYTES) == 999.0;
    report("encode_style", ok, why);
    free(source);
    free(picture);
    free(nal);
}

static int write_file(const char *path, const void *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return 1; }
    const bool ok = fwrite(data, 1, size, f) == size;
    return fclose(f) || !ok;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "selftest")) {
        exp_golomb();
        emulation();
        parameter_sets();
        pcm_stream();
        encode_style();
        printf("VIDEO_GEN_SELFTEST failures=%u\n", failures);
        return failures != 0;
    }
    if (argc == 4 && !strcmp(argv[1], "pcm")) {
        H264PcmStream st;
        if (!h264_pcm_stream(&st)) return 1;
        FILE *f = fopen(argv[2], "wb");
        if (!f) { perror(argv[2]); return 1; }
        size_t bytes = fwrite(st.sps_nal, 1, st.sps_size, f) + fwrite(st.pps_nal, 1, st.pps_size, f);
        for (unsigned k = 0; k < PCM_FRAMES; ++k) bytes += fwrite(st.frame[k].nal, 1, st.frame[k].size, f);
        int rc = fclose(f) != 0;
        rc |= write_file(argv[3], st.expected, (size_t)PCM_FRAMES * PCM_FRAME_BYTES);
        printf("VIDEO_GEN_PCM width=%d height=%d frames=%d stream_bytes=%zu picture_bytes=%d\n", PCM_WIDTH, PCM_HEIGHT,
               PCM_FRAMES, bytes, PCM_FRAMES * PCM_FRAME_BYTES);
        h264_pcm_stream_free(&st);
        return rc;
    }
    if (argc == 6 && !strcmp(argv[1], "source")) {
        const unsigned width = (unsigned)atoi(argv[3]), height = (unsigned)atoi(argv[4]), count = (unsigned)atoi(argv[5]);
        if (!width || !height || width % 2 || height % 2 || !count || count > 64) return 64;
        const size_t one = (size_t)width * height * 3 / 2;
        uint8_t *frames = malloc(one * count);
        if (!frames) return 1;
        for (unsigned k = 0; k < count; ++k) video_source_frame(frames + one * k, width, height, k);
        const int rc = write_file(argv[2], frames, one * count);
        free(frames);
        return rc;
    }
    if (argc == 3 && !strcmp(argv[1], "parse")) {
        FILE *f = fopen(argv[2], "rb");
        if (!f) { perror(argv[2]); return 1; }
        static uint8_t data[64 << 20];
        const size_t size = fread(data, 1, sizeof(data), f);
        fclose(f);
        H264Sps sps = {0};
        H264Pps pps = {0};
        H264Picture pictures[64];
        unsigned count = 0, others = 0;
        const char *why = "ok";
        const bool ok = h264_index(data, size, &sps, &pps, pictures, 64, &count, &others, &why);
        printf("VIDEO_GEN_PARSE ok=%d reason=\"%s\" profile=%u level=%u poc_type=%u cabac=%d transform_8x8=%d vui=%d "
               "width_mbs=%u height_mbs=%u max_refs=%u pictures=%u other_units=%u\n", ok, why, sps.profile_idc, sps.level_idc,
               sps.poc_type, pps.entropy_coding_mode, pps.transform_8x8_mode, sps.vui, sps.width_mbs, sps.height_map_units,
               sps.max_num_ref_frames, count, others);
        for (unsigned k = 0; k < count; ++k) {
            const H264SliceHeader *h = &pictures[k].header;
            printf("VIDEO_GEN_PICTURE index=%u type=%s frame_num=%u idr_pic_id=%u poc=%d reference=%d slices=%u ref_idc=%u "
                   "deblocking=%u\n", k, h264_slice_is_idr(h) ? "IDR" : h264_slice_kind(h) == 2 ? "I" : "P", h->frame_num,
                   h->idr_pic_id, pictures[k].poc_top,
                   pictures[k].reference, pictures[k].slices, h->ref_idc, h->disable_deblocking);
        }
        return !ok;
    }
    fprintf(stderr, "usage: video-gen selftest | pcm STREAM.h264 FRAMES.nv12 | source FRAMES.nv12 W H N | parse STREAM.h264\n");
    return 64;
}
