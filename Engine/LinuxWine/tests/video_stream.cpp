// SPDX-License-Identifier: GPL-3.0-only
// Prints what the browser's header parsers read from an IVF file, one JSON
// object per coded frame. test_video_stream.py compares it with FFmpeg.
#include "../arm64/VideoStream.hpp"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
using namespace ready_video;

static std::string line;
static void put(const char *name, long value) { line += (line.empty() ? "{\"" : ",\"") + std::string(name) + "\":" + std::to_string(value); }
template <class T> static void list(const char *name, const T *values, unsigned count)
{
    line += (line.empty() ? "{\"" : ",\"") + std::string(name) + "\":[";
    for (unsigned i = 0; i < count; ++i) line += (i ? "," : "") + std::to_string(long(values[i]));
    line += "]";
}
static void print() { puts((line + "}").c_str()); line.clear(); }

static uint32_t little(const uint8_t *p, unsigned n)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < n; ++i) v |= uint32_t(p[i]) << (8 * i);
    return v;
}

static bool vp9(VP9Stream &stream, Bytes unit)
{
    // A superframe: index at the end.
    std::vector<Bytes> frames;
    const uint8_t last = unit.back();
    const unsigned count = (last & 7) + 1, bytes = (last >> 3 & 3) + 1, index = 2 + count * bytes;
    if ((last & 0xe0) == 0xc0 && unit.size() >= index && unit[unit.size() - index] == last) {
        size_t at = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto size = little(&unit[unit.size() - index + 1 + i * bytes], bytes);
            frames.push_back(unit.subspan(at, size));
            at += size;
        }
    } else frames.push_back(unit);
    for (auto frame : frames) {
        if ((frame[0] & ((frame[0] >> 4 & 3) == 3 ? 4 : 8))) continue; // show_existing_frame
        VP9Frame f;
        if (!stream.parse(frame, f)) return false;
        const auto &i = f.info;
        put("end", 8 * f.compressed);
        put("header_size_in_bytes", f.tiles - f.compressed);
        put("frame_type", i.frame_type), put("show_frame", f.shown), put("error_resilient_mode", i.flags.error_resilient_mode);
        put("width", f.width), put("height", f.height), put("depth", f.depth);
        put("base_q_idx", i.base_q_idx), put("delta_q_y_dc", i.delta_q_y_dc);
        put("tile_cols_log2", i.tile_cols_log2), put("tile_rows_log2", i.tile_rows_log2);
        put("refresh_frame_flags", f.refresh);
        put("loop_filter_level", f.filter.loop_filter_level), put("loop_filter_sharpness", f.filter.loop_filter_sharpness);
        put("segmentation_enabled", i.flags.segmentation_enabled);
        put("allow_high_precision_mv", i.flags.allow_high_precision_mv);
        put("filter", i.interpolation_filter);
        put("sign", i.ref_frame_sign_bias_mask), put("previous_mvs", i.flags.UsePrevFrameMvs);
        put("refresh_frame_context", i.flags.refresh_frame_context), put("frame_parallel_decoding_mode", i.flags.frame_parallel_decoding_mode);
        list("ref_frame_idx", f.references.data(), f.intra ? 0 : 3);
        list("ref_deltas", f.filter.loop_filter_ref_deltas, 4);
        list("tree", f.segments.segmentation_tree_probs, 7);
        list("features", f.segments.FeatureEnabled, 8), list("values", &f.segments.FeatureData[0][0], 32);
        print();
    }
    return true;
}

static bool av1(AV1Stream &stream, Bytes unit)
{
    for (size_t at = 0; at < unit.size();) {
        const unsigned type = unit[at] >> 3 & 15;
        size_t payload = at + 1 + (unit[at] >> 2 & 1), size = 0;
        for (unsigned i = 0;; ++i) {
            size |= size_t(unit[payload] & 0x7f) << (7 * i);
            if (!(unit[payload++] & 0x80)) break;
        }
        const size_t next = payload + size;
        if ((type == 3 || type == 6) && !(unit[payload] & 0x80 && !stream.sequence().flags.reduced_still_picture_header)) {
            AV1Frame f;
            if (!stream.parse(unit, next - 1, f)) return false;
            const auto &i = f.info;
            const auto &q = f.quantization;
            put("separate", type == 3), put("tile", long(f.offsets[0])), put("tiles", long(f.offsets.size())), put("bytes", f.sizes.back() + f.offsets.back());
            put("frame_type", i.frame_type), put("show_frame", f.shown), put("order_hint", i.OrderHint);
            put("width", f.width), put("height", f.height), put("depth", f.depth), put("coded_denom", i.coded_denom);
            put("superres", i.flags.use_superres);
            put("base_q_idx", q.base_q_idx), put("using_qmatrix", q.flags.using_qmatrix), put("qm_y", q.qm_y), put("qm_u", q.qm_u);
            put("dy", q.DeltaQYDc), put("primary_ref_frame", i.primary_ref_frame), put("refresh_frame_flags", f.refresh);
            put("TileCols", f.tileInfo.TileCols), put("TileRows", f.tileInfo.TileRows);
            put("segmentation_enabled", i.flags.segmentation_enabled), put("delta_q_present", i.flags.delta_q_present);
            put("delta_q_res", i.delta_q_res), put("delta_lf_present", i.flags.delta_lf_present);
            put("allow_screen_content_tools", i.flags.allow_screen_content_tools), put("allow_intrabc", i.flags.allow_intrabc);
            put("cdef_bits", f.cdef.cdef_bits), put("cdef_damping_minus_3", f.cdef.cdef_damping_minus_3);
            put("tx_mode", i.TxMode), put("reference_select", i.flags.reference_select);
            put("skip_mode_present", i.flags.skip_mode_present), put("allow_warped_motion", i.flags.allow_warped_motion);
            put("reduced_tx_set", i.flags.reduced_tx_set), put("apply_grain", i.flags.apply_grain);
            put("sharpness", f.filter.loop_filter_sharpness), put("filter", i.interpolation_filter);
            put("grain_seed", f.grain.grain_seed), put("num_y_points", f.grain.num_y_points);
            list("loop_filter_level", f.filter.loop_filter_level, 4);
            list("ref_deltas", f.filter.loop_filter_ref_deltas, 8);
            list("cdef_y_pri", f.cdef.cdef_y_pri_strength, 1 << f.cdef.cdef_bits);
            list("cdef_uv_sec", f.cdef.cdef_uv_sec_strength, 1 << f.cdef.cdef_bits);
            list("lr", f.restoration.FrameRestorationType, 3), list("lr_size", f.restoration.LoopRestorationSize, 3);
            list("ref_frame_idx", f.references.data(), f.intra ? 0 : 7);
            list("motion", f.motion.GmType, 8), list("parameters", &f.motion.gm_params[0][0], 48);
            list("features", f.segments.FeatureEnabled, 8), list("values", &f.segments.FeatureData[0][0], 64);
            list("skip", i.SkipModeFrame, 2);
            print();
        }
        at = next;
    }
    return true;
}

int main(int argc, char **argv)
{
    std::ifstream in(argv[1], std::ios::binary);
    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), {});
    if (data.size() < 32 || std::memcmp(data.data(), "DKIF", 4)) return 2;
    const bool isAV1 = !std::memcmp(&data[8], "AV01", 4);
    // With a number, each unit is cut or damaged from it: nothing may crash.
    unsigned noise = argc > 2 ? unsigned(atoi(argv[2])) : 0;
    VP9Stream nine;
    AV1Stream one;
    for (size_t at = 32; at + 12 <= data.size();) {
        const size_t size = little(&data[at], 4);
        std::vector<uint8_t> unit(data.begin() + long(at + 12), data.begin() + long(at + 12 + size));
        at += 12 + size;
        if (noise) {
            // Only the headers are of interest, and only through the parsers themselves.
            for (unsigned i = 0; i < 4; ++i) noise = noise * 1103515245 + 12345, unit[(noise >> 8) % std::min<size_t>(unit.size(), 64)] ^= uint8_t(noise >> 24);
            if (noise & 1024) unit.resize(1 + (noise >> 12) % unit.size());
            VP9Frame a;
            AV1Frame b;
            isAV1 ? one.parse(unit, (noise >> 5) % unit.size(), b) : nine.parse(unit, a);
        } else if (isAV1 ? !av1(one, unit) : !vp9(nine, unit)) {
            fprintf(stderr, "frame rejected at %zu\n", at);
            return 1;
        }
    }
    return 0;
}
