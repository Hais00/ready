// SPDX-License-Identifier: GPL-3.0-only
#include "VideoStream.hpp"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

namespace ready_video {
namespace {
// Reads past the end give zeros and are found at the end of the header.
struct Bits {
    Bytes data;
    size_t at = 0;
    uint32_t operator()(unsigned count)
    {
        uint32_t value = 0;
        for (; count; --count, ++at)
            value = value << 1 | (at / 8 < data.size() ? data[at / 8] >> (7 - at % 8) & 1u : 0u);
        return value;
    }
    bool flag() { return (*this)(1); }
    int32_t signMagnitude(unsigned count) // VP9 s(n)
    {
        const auto value = int32_t((*this)(count));
        return flag() ? -value : value;
    }
    int32_t twosComplement(unsigned count) // AV1 su(n)
    {
        const auto value = int32_t((*this)(count));
        return value & 1 << (count - 1) ? value - (1 << count) : value;
    }
    uint32_t nonSymmetric(uint32_t n) // AV1 ns(n)
    {
        const unsigned w = std::bit_width(n);
        const uint32_t m = (1u << w) - n, v = (*this)(w - 1);
        return v < m ? v : (v << 1) - m + (*this)(1);
    }
    uint32_t variableLength() // AV1 uvlc()
    {
        unsigned zeros = 0;
        while (zeros < 32 && at < 8 * data.size() && !flag()) ++zeros;
        return zeros >= 32 ? UINT32_MAX : (*this)(zeros) + (1u << zeros) - 1;
    }
    void align() { at = (at + 7) & ~size_t(7); }
    bool overrun() const { return at > 8 * data.size(); }
};
}

// --- VP9 ------------------------------------------------------------------

bool VP9Stream::parse(Bytes data, VP9Frame &out)
{
    State next = state;
    out = {};
    out.data = data;
    if (!header(next, out)) return false;
    state = next;
    out.info.pColorConfig = &out.color;
    out.info.pLoopFilter = &out.filter;
    out.info.pSegmentation = &out.segments;
    return true;
}

bool VP9Stream::header(State &s, VP9Frame &out)
{
    Bits read{out.data};
    auto &info = out.info;
    if (read(2) != 2) return false;
    unsigned profile = read(1);
    profile |= read(1) << 1;
    if (profile == 3 && read.flag()) return false;
    if (read.flag()) return false; // show_existing_frame has nothing to decode
    info.profile = StdVideoVP9Profile(profile);
    out.key = !read.flag();
    out.shown = read.flag();
    const bool resilient = read.flag();
    const auto sync = [&] { return read(24) == 0x498342; };
    const auto colors = [&] {
        s.color = {};
        s.color.BitDepth = profile >= 2 ? (read.flag() ? 12 : 10) : 8;
        s.color.color_space = StdVideoVP9ColorSpace(read(3));
        if (s.color.color_space != STD_VIDEO_VP9_COLOR_SPACE_RGB) {
            s.color.flags.color_range = read(1);
            s.color.subsampling_x = s.color.subsampling_y = 1;
            if (profile & 1) {
                s.color.subsampling_x = uint8_t(read(1));
                s.color.subsampling_y = uint8_t(read(1));
                if (read.flag()) return false;
            }
        } else {
            s.color.flags.color_range = 1;
            if (!(profile & 1) || read.flag()) return false;
        }
        return true;
    };
    Size size;
    const auto readSize = [&] {
        size.width = read(16) + 1;
        size.height = read(16) + 1;
    };
    const auto renderSize = [&] { if (read.flag()) out.renderWidth = read(16) + 1, out.renderHeight = read(16) + 1; };
    bool intraOnly = false;
    unsigned reset = 0;
    info.interpolation_filter = STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP;
    if (out.key) {
        if (!sync() || !colors()) return false;
        out.refresh = 0xff;
        readSize();
        renderSize();
    } else {
        if (!s.any) return false;
        intraOnly = !out.shown && read.flag();
        if (!resilient) reset = read(2);
        if (intraOnly) {
            if (!sync()) return false;
            if (profile > 0) { if (!colors()) return false; }
            else s.color = {{0, 0}, 8, 1, 1, 0, STD_VIDEO_VP9_COLOR_SPACE_BT_601};
            out.refresh = uint8_t(read(8));
            readSize();
            renderSize();
        } else {
            out.refresh = uint8_t(read(8));
            for (unsigned i = 0; i < 3; ++i) {
                out.references[i] = uint8_t(read(3));
                info.ref_frame_sign_bias_mask |= uint8_t(read(1) << (i + 1));
            }
            bool found = false;
            for (unsigned i = 0; i < 3 && !found; ++i)
                if ((found = read.flag())) size = s.slots[out.references[i]];
            if (!found) readSize();
            renderSize();
            info.flags.allow_high_precision_mv = read(1);
            static constexpr StdVideoVP9InterpolationFilter literal[] = {
                STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP_SMOOTH, STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP,
                STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP_SHARP, STD_VIDEO_VP9_INTERPOLATION_FILTER_BILINEAR};
            info.interpolation_filter = read.flag() ? STD_VIDEO_VP9_INTERPOLATION_FILTER_SWITCHABLE : literal[read(2)];
        }
    }
    if (!size.width || !size.height) return false;
    out.intra = out.key || intraOnly;
    info.frame_type = out.key ? STD_VIDEO_VP9_FRAME_TYPE_KEY : STD_VIDEO_VP9_FRAME_TYPE_NON_KEY;
    info.flags.error_resilient_mode = resilient;
    info.flags.intra_only = intraOnly;
    info.flags.show_frame = out.shown;
    info.reset_frame_context = uint8_t(reset);
    info.flags.refresh_frame_context = resilient ? 0 : read(1);
    info.flags.frame_parallel_decoding_mode = resilient ? 1 : read(1);
    info.frame_context_idx = uint8_t(read(2));
    // Neither the deltas nor the segments outlive a frame that may not depend on others.
    if (out.intra || resilient) {
        s.segments = {};
        s.filter = {};
        s.filter.loop_filter_ref_deltas[0] = 1;
        s.filter.loop_filter_ref_deltas[2] = s.filter.loop_filter_ref_deltas[3] = -1;
        info.frame_context_idx = 0;
    }

    auto &filter = s.filter;
    filter.flags = {};
    filter.update_ref_delta = filter.update_mode_delta = 0;
    filter.loop_filter_level = uint8_t(read(6));
    filter.loop_filter_sharpness = uint8_t(read(3));
    filter.flags.loop_filter_delta_enabled = read(1);
    if (filter.flags.loop_filter_delta_enabled && (filter.flags.loop_filter_delta_update = read(1))) {
        for (unsigned i = 0; i < 4; ++i)
            if (read.flag()) {
                filter.update_ref_delta |= uint8_t(1 << i);
                filter.loop_filter_ref_deltas[i] = int8_t(read.signMagnitude(6));
            }
        for (unsigned i = 0; i < 2; ++i)
            if (read.flag()) {
                filter.update_mode_delta |= uint8_t(1 << i);
                filter.loop_filter_mode_deltas[i] = int8_t(read.signMagnitude(6));
            }
    }
    info.base_q_idx = uint8_t(read(8));
    const auto delta = [&] { return int8_t(read.flag() ? read.signMagnitude(4) : 0); };
    info.delta_q_y_dc = delta();
    info.delta_q_uv_dc = delta();
    info.delta_q_uv_ac = delta();

    auto &segments = s.segments;
    segments.flags.segmentation_update_map = segments.flags.segmentation_temporal_update =
        segments.flags.segmentation_update_data = 0;
    std::memset(segments.segmentation_tree_probs, 255, sizeof segments.segmentation_tree_probs);
    std::memset(segments.segmentation_pred_prob, 255, sizeof segments.segmentation_pred_prob);
    info.flags.segmentation_enabled = read(1);
    if (info.flags.segmentation_enabled) {
        const auto probability = [&] { return uint8_t(read.flag() ? read(8) : 255); };
        if ((segments.flags.segmentation_update_map = read(1))) {
            for (auto &p : segments.segmentation_tree_probs) p = probability();
            if ((segments.flags.segmentation_temporal_update = read(1)))
                for (auto &p : segments.segmentation_pred_prob) p = probability();
        }
        if ((segments.flags.segmentation_update_data = read(1))) {
            segments.flags.segmentation_abs_or_delta_update = read(1);
            static constexpr unsigned bits[4] = {8, 6, 2, 0};
            for (unsigned i = 0; i < 8; ++i) {
                segments.FeatureEnabled[i] = 0;
                for (unsigned j = 0; j < 4; ++j) {
                    segments.FeatureData[i][j] = 0;
                    if (!read.flag()) continue;
                    segments.FeatureEnabled[i] |= uint8_t(1 << j);
                    int value = int(read(bits[j]));
                    if (j < 2 && read.flag()) value = -value;
                    segments.FeatureData[i][j] = int16_t(value);
                }
            }
        }
    }

    const unsigned columns = (size.width + 7) / 8, blocks = (columns + 7) / 8;
    unsigned lowest = 0, highest = 1;
    while ((64u << lowest) < blocks) ++lowest;
    while ((blocks >> highest) >= 4) ++highest;
    --highest;
    info.tile_cols_log2 = uint8_t(lowest);
    while (info.tile_cols_log2 < highest && read.flag()) ++info.tile_cols_log2;
    info.tile_rows_log2 = uint8_t(read(1));
    if (info.tile_rows_log2) info.tile_rows_log2 += uint8_t(read(1));
    const uint32_t compressed = read(16);
    read.align();
    if (!compressed || read.overrun() || read.at / 8 + compressed > out.data.size()) return false;
    out.compressed = uint32_t(read.at / 8);
    out.tiles = out.compressed + compressed;

    info.refresh_frame_flags = out.refresh;
    info.flags.UsePrevFrameMvs = !resilient && s.shown && !s.intraOnly && !out.intra &&
        s.last.width == size.width && s.last.height == size.height;
    out.width = size.width;
    out.height = size.height;
    out.depth = s.color.BitDepth;
    out.fullRange = s.color.flags.color_range;
    out.color = s.color;
    out.filter = s.filter;
    out.segments = s.segments;
    for (unsigned i = 0; i < 8; ++i) if (out.refresh >> i & 1) s.slots[i] = size;
    s.last = size;
    s.shown = out.shown;
    s.intraOnly = intraOnly;
    s.any = true;
    return true;
}

// --- AV1 ------------------------------------------------------------------

namespace {
enum { obuSequence = 1, obuDelimiter = 2, obuFrameHeader = 3, obuTileGroup = 4, obuFrame = 6, obuRedundantHeader = 7 };
enum { typeKey, typeInter, typeIntraOnly, typeSwitch };
enum { selectTools = 2, warpedBits = 16, noneReference = 7 };

struct Unit {
    unsigned type = 0, temporal = 0, spatial = 0;
    size_t start = 0, payload = 0, end = 0;
};
bool unit(Bytes data, size_t at, Unit &out)
{
    if (at >= data.size() || data[at] & 0x80) return false;
    const uint8_t header = data[at];
    out = {unsigned(header >> 3 & 15), 0, 0, at, at + 1, data.size()};
    if (header & 4) {
        if (out.payload >= data.size()) return false;
        out.temporal = data[out.payload] >> 5;
        out.spatial = data[out.payload++] >> 3 & 3;
    }
    if (header & 2) {
        uint64_t size = 0;
        for (unsigned i = 0;; ++i) {
            if (i == 8 || out.payload >= data.size()) return false;
            const uint8_t byte = data[out.payload++];
            size |= uint64_t(byte & 0x7f) << (7 * i);
            if (!(byte & 0x80)) break;
        }
        if (size > data.size() - out.payload) return false;
        out.end = out.payload + size_t(size);
    }
    return true;
}
unsigned tileLog(unsigned block, unsigned target)
{
    unsigned k = 0;
    while ((block << k) < target) ++k;
    return k;
}
}

bool AV1Stream::readSequence(State &s, Bytes payload)
{
    Bits read{payload};
    StdVideoAV1SequenceHeader h{};
    StdVideoAV1TimingInfo timing{};
    unsigned level = 0, tier = 0;
    const unsigned profile = read(3);
    h.seq_profile = StdVideoAV1Profile(profile);
    h.flags.still_picture = read(1);
    h.flags.reduced_still_picture_header = read(1);
    s.operatingPoints = 1;
    s.idc = {};
    s.decoderModel = {};
    s.decoderModelInfo = s.equalPictures = false;
    if (h.flags.reduced_still_picture_header) level = read(5);
    else {
        h.flags.timing_info_present_flag = read(1);
        if (h.flags.timing_info_present_flag) {
            timing.num_units_in_display_tick = read(32);
            timing.time_scale = read(32);
            timing.flags.equal_picture_interval = read(1);
            s.equalPictures = timing.flags.equal_picture_interval;
            if (s.equalPictures) timing.num_ticks_per_picture_minus_1 = read.variableLength();
            s.decoderModelInfo = read.flag();
            if (s.decoderModelInfo) {
                s.removalDelayBits = uint8_t(read(5) + 1);
                read(32);
                s.removalTimeBits = uint8_t(read(5) + 1);
                s.presentationBits = uint8_t(read(5) + 1);
            }
        }
        h.flags.initial_display_delay_present_flag = read(1);
        s.operatingPoints = read(5) + 1;
        for (unsigned i = 0; i < s.operatingPoints; ++i) {
            s.idc[i] = uint16_t(read(12));
            const unsigned index = read(5), high = index > 7 ? read(1) : 0;
            if (!i) level = index, tier = high;
            if (s.decoderModelInfo && (s.decoderModel[i] = read.flag())) {
                read(s.removalDelayBits);
                read(s.removalDelayBits);
                read(1);
            }
            if (h.flags.initial_display_delay_present_flag && read.flag()) read(4);
        }
    }
    h.frame_width_bits_minus_1 = uint8_t(read(4));
    h.frame_height_bits_minus_1 = uint8_t(read(4));
    h.max_frame_width_minus_1 = uint16_t(read(h.frame_width_bits_minus_1 + 1u));
    h.max_frame_height_minus_1 = uint16_t(read(h.frame_height_bits_minus_1 + 1u));
    if (!h.flags.reduced_still_picture_header) h.flags.frame_id_numbers_present_flag = read(1);
    if (h.flags.frame_id_numbers_present_flag) {
        h.delta_frame_id_length_minus_2 = uint8_t(read(4));
        h.additional_frame_id_length_minus_1 = uint8_t(read(3));
    }
    h.flags.use_128x128_superblock = read(1);
    h.flags.enable_filter_intra = read(1);
    h.flags.enable_intra_edge_filter = read(1);
    h.seq_force_screen_content_tools = h.seq_force_integer_mv = selectTools;
    if (!h.flags.reduced_still_picture_header) {
        h.flags.enable_interintra_compound = read(1);
        h.flags.enable_masked_compound = read(1);
        h.flags.enable_warped_motion = read(1);
        h.flags.enable_dual_filter = read(1);
        h.flags.enable_order_hint = read(1);
        if (h.flags.enable_order_hint) {
            h.flags.enable_jnt_comp = read(1);
            h.flags.enable_ref_frame_mvs = read(1);
        }
        if (!read.flag()) h.seq_force_screen_content_tools = uint8_t(read(1));
        if (h.seq_force_screen_content_tools && !read.flag()) h.seq_force_integer_mv = uint8_t(read(1));
        if (h.flags.enable_order_hint) h.order_hint_bits_minus_1 = uint8_t(read(3));
    }
    h.flags.enable_superres = read(1);
    h.flags.enable_cdef = read(1);
    h.flags.enable_restoration = read(1);
    StdVideoAV1ColorConfig color{};
    const bool high = read.flag(), twelve = profile == 2 && high && read.flag();
    color.BitDepth = twelve ? 12 : high ? 10 : 8;
    color.flags.mono_chrome = profile == 1 ? 0 : read(1);
    color.color_primaries = STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED;
    color.transfer_characteristics = STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
    color.matrix_coefficients = STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
    color.flags.color_description_present_flag = read(1);
    if (color.flags.color_description_present_flag) {
        color.color_primaries = StdVideoAV1ColorPrimaries(read(8));
        color.transfer_characteristics = StdVideoAV1TransferCharacteristics(read(8));
        color.matrix_coefficients = StdVideoAV1MatrixCoefficients(read(8));
    }
    if (color.flags.mono_chrome) {
        color.flags.color_range = read(1);
        color.subsampling_x = color.subsampling_y = 1;
    } else if (color.color_primaries == 1 && color.transfer_characteristics == 13 && color.matrix_coefficients == 0) {
        color.flags.color_range = 1;
        color.flags.separate_uv_delta_q = read(1);
    } else {
        color.flags.color_range = read(1);
        color.subsampling_x = profile == 0 || (profile == 2 && (!twelve || read.flag()));
        color.subsampling_y = profile == 0 || (profile == 2 && twelve && color.subsampling_x && read.flag());
        if (color.subsampling_x && color.subsampling_y)
            color.chroma_sample_position = StdVideoAV1ChromaSamplePosition(read(2));
        color.flags.separate_uv_delta_q = read(1);
    }
    h.flags.film_grain_params_present = read(1);
    if (read.overrun()) return false;
    s.header = h;
    s.color = color;
    s.timing = timing;
    s.record = {0x81, uint8_t(profile << 5 | level),
                uint8_t(tier << 7 | high << 6 | twelve << 5 | color.flags.mono_chrome << 4 | color.subsampling_x << 3 |
                        color.subsampling_y << 2 | unsigned(color.chroma_sample_position)), 0};
    s.sequenceValid = true;
    return true;
}

bool AV1Stream::readFrame(State &s, Bytes payload, AV1Frame &out, size_t &bits, unsigned temporal, unsigned spatial)
{
    Bits read{payload};
    const auto &seq = s.header;
    auto &info = out.info;
    auto &flags = info.flags;
    const bool reduced = seq.flags.reduced_still_picture_header;
    const unsigned idBits = seq.flags.frame_id_numbers_present_flag ?
        seq.additional_frame_id_length_minus_1 + seq.delta_frame_id_length_minus_2 + 3u : 0u;
    const unsigned hintBits = seq.flags.enable_order_hint ? seq.order_hint_bits_minus_1 + 1u : 0u;
    const auto relative = [&](int a, int b) {
        if (!hintBits) return 0;
        const int difference = a - b, m = 1 << (hintBits - 1);
        return (difference & (m - 1)) - (difference & m);
    };
    unsigned type = typeKey;
    bool showable = false, resilient = true;
    out.shown = true;
    if (!reduced) {
        if (read.flag()) return false; // show_existing_frame has nothing to decode
        type = read(2);
        out.shown = read.flag();
        if (out.shown && s.decoderModelInfo && !s.equalPictures) read(s.presentationBits);
        showable = out.shown ? type != typeKey : read.flag();
        resilient = type == typeSwitch || (type == typeKey && out.shown) || read.flag();
    }
    out.key = type == typeKey;
    out.intra = out.key || type == typeIntraOnly;
    if (out.key && out.shown) for (auto &slot : s.slots) slot.valid = false, slot.hint = 0;
    flags.error_resilient_mode = resilient;
    flags.disable_cdf_update = read(1);
    flags.allow_screen_content_tools = seq.seq_force_screen_content_tools == selectTools
        ? read(1) : seq.seq_force_screen_content_tools;
    if (flags.allow_screen_content_tools)
        flags.force_integer_mv = seq.seq_force_integer_mv == selectTools ? read(1) : seq.seq_force_integer_mv;
    if (out.intra) flags.force_integer_mv = 1;
    if (idBits) {
        info.current_frame_id = read(idBits);
        // 7.20: identifiers that fell out of the window are no longer valid.
        const unsigned length = seq.delta_frame_id_length_minus_2 + 2u;
        for (auto &slot : s.slots) {
            const uint32_t current = info.current_frame_id;
            if (out.key && out.shown) slot.valid = false;
            else if (current > 1u << length) {
                if (slot.id > current || slot.id < current - (1u << length)) slot.valid = false;
            } else if (slot.id > current && slot.id < (1u << idBits) + current - (1u << length)) slot.valid = false;
        }
    }
    flags.frame_size_override_flag = type == typeSwitch ? 1 : reduced ? 0 : read(1);
    info.OrderHint = uint8_t(read(hintBits));
    info.primary_ref_frame = out.intra || resilient ? noneReference : uint8_t(read(3));
    if (s.decoderModelInfo) {
        flags.buffer_removal_time_present_flag = read(1);
        if (flags.buffer_removal_time_present_flag)
            for (unsigned i = 0; i < s.operatingPoints; ++i)
                if (s.decoderModel[i] && (!s.idc[i] || ((s.idc[i] >> temporal & 1) && (s.idc[i] >> (spatial + 8) & 1))))
                    read(s.removalTimeBits);
    }
    out.refresh = type == typeSwitch || (out.key && out.shown) ? 0xff : uint8_t(read(8));
    if ((!out.intra || out.refresh != 0xff) && resilient && hintBits)
        for (auto &slot : s.slots) {
            const auto hint = uint8_t(read(hintBits));
            if (hint != slot.hint || !slot.valid) slot = {}, slot.hint = hint;
        }

    uint32_t upscaled = 0, width = 0, height = 0, renderWidth = 0, renderHeight = 0;
    const auto superres = [&] {
        flags.use_superres = seq.flags.enable_superres ? read(1) : 0;
        info.coded_denom = flags.use_superres ? uint8_t(read(3)) : 0;
        upscaled = width;
        if (flags.use_superres) {
            const uint32_t denominator = info.coded_denom + 9u;
            width = (upscaled * 8 + denominator / 2) / denominator;
        }
    };
    const auto frameSize = [&] {
        width = (flags.frame_size_override_flag ? read(seq.frame_width_bits_minus_1 + 1u) : seq.max_frame_width_minus_1) + 1;
        height = (flags.frame_size_override_flag ? read(seq.frame_height_bits_minus_1 + 1u) : seq.max_frame_height_minus_1) + 1;
        superres();
    };
    const auto renderSize = [&] {
        renderWidth = upscaled, renderHeight = height;
        flags.render_and_frame_size_different = read(1);
        if (flags.render_and_frame_size_different) renderWidth = read(16) + 1, renderHeight = read(16) + 1;
    };
    info.interpolation_filter = STD_VIDEO_AV1_INTERPOLATION_FILTER_EIGHTTAP;
    if (out.intra) {
        frameSize();
        renderSize();
        if (flags.allow_screen_content_tools && upscaled == width) flags.allow_intrabc = read(1);
    } else {
        flags.frame_refs_short_signaling = hintBits ? read(1) : 0;
        if (flags.frame_refs_short_signaling) {
            // 7.8, set frame refs process.
            const unsigned last = read(3), golden = read(3);
            std::array<int, 7> chosen;
            chosen.fill(-1);
            chosen[0] = int(last), chosen[3] = int(golden);
            std::array<bool, 8> used{};
            used[last] = used[golden] = true;
            const int middle = 1 << (hintBits - 1);
            std::array<int, 8> shifted;
            for (unsigned i = 0; i < 8; ++i) shifted[i] = middle + relative(s.slots[i].hint, info.OrderHint);
            const auto latest = [&](bool backward, bool newest) {
                int found = -1, best = 0;
                for (int i = 0; i < 8; ++i) {
                    if (used[i] || (shifted[i] >= middle) != backward) continue;
                    // The two searches break a tie differently: >= for the newest, < for the oldest.
                    if (found < 0 || (newest ? shifted[i] >= best : shifted[i] < best)) found = i, best = shifted[i];
                }
                return found;
            };
            const auto give = [&](unsigned name, int slot) { if (slot >= 0) chosen[name] = slot, used[slot] = true; };
            give(6, latest(true, true));  // ALTREF, the furthest ahead
            give(4, latest(true, false)); // BWDREF
            give(5, latest(true, false)); // ALTREF2
            for (unsigned name : {1u, 2u, 4u, 5u, 6u}) if (chosen[name] < 0) give(name, latest(false, true));
            int oldest = -1;
            for (int i = 0; i < 8; ++i) if (oldest < 0 || shifted[i] < shifted[oldest]) oldest = i;
            for (unsigned i = 0; i < 7; ++i) out.references[i] = uint8_t(chosen[i] < 0 ? oldest : chosen[i]);
        }
        for (unsigned i = 0; i < 7; ++i) {
            if (!flags.frame_refs_short_signaling) out.references[i] = uint8_t(read(3));
            if (idBits) {
                const uint32_t delta = read(seq.delta_frame_id_length_minus_2 + 2u) + 1;
                info.expectedFrameId[i + 1] = (info.current_frame_id + (1u << idBits) - delta) & ((1u << idBits) - 1);
            }
        }
        bool found = false;
        if (flags.frame_size_override_flag && !resilient)
            for (unsigned i = 0; i < 7 && !found; ++i)
                if ((found = read.flag())) {
                    const auto &from = s.slots[out.references[i]];
                    width = from.upscaled, height = from.height;
                    renderWidth = from.renderWidth, renderHeight = from.renderHeight;
                    superres();
                }
        if (!found) {
            frameSize();
            renderSize();
        }
        flags.allow_high_precision_mv = flags.force_integer_mv ? 0 : read(1);
        flags.is_filter_switchable = read(1);
        info.interpolation_filter = flags.is_filter_switchable ? STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE
                                                               : StdVideoAV1InterpolationFilter(read(2));
        flags.is_motion_mode_switchable = read(1);
        flags.use_ref_frame_mvs = resilient || !seq.flags.enable_ref_frame_mvs ? 0 : read(1);
        for (unsigned i = 0; i < 7; ++i) {
            info.OrderHints[i + 1] = s.slots[out.references[i]].hint;
        }
    }
    if (!width || !height) return false;
    uint8_t signBias = 0;
    if (!out.intra)
        for (unsigned i = 1; i < 8; ++i)
            if (relative(info.OrderHints[i], info.OrderHint) > 0) signBias |= uint8_t(1 << i);
    flags.disable_frame_end_update_cdf = reduced || flags.disable_cdf_update ? 1 : read(1);

    // The state of the previous frame, or the defaults.
    const bool fresh = info.primary_ref_frame == noneReference;
    if (!fresh && out.intra) return false;
    const Reference previous = fresh ? Reference{} : s.slots[out.references[info.primary_ref_frame]];
    static constexpr int8_t defaultDeltas[8] = {1, 0, 0, 0, -1, 0, -1, -1};
    if (fresh) std::memcpy(out.filter.loop_filter_ref_deltas, defaultDeltas, 8);
    else {
        std::memcpy(out.filter.loop_filter_ref_deltas, previous.filter.loop_filter_ref_deltas, 8);
        std::memcpy(out.filter.loop_filter_mode_deltas, previous.filter.loop_filter_mode_deltas, 2);
        out.segments = previous.segments;
    }

    // tile_info
    const unsigned miColumns = 2 * ((width + 7) >> 3), miRows = 2 * ((height + 7) >> 3);
    const unsigned shift = seq.flags.use_128x128_superblock ? 5 : 4;
    const unsigned sbColumns = (miColumns + (1u << shift) - 1) >> shift, sbRows = (miRows + (1u << shift) - 1) >> shift;
    const unsigned maxTileWidth = 4096u >> (shift + 2), maxTileArea = (4096u * 2304u) >> (2 * (shift + 2));
    const unsigned minLogColumns = tileLog(maxTileWidth, sbColumns), maxLogColumns = tileLog(1, std::min(sbColumns, 64u)),
        maxLogRows = tileLog(1, std::min(sbRows, 64u)), minLog = std::max(minLogColumns, tileLog(maxTileArea, sbRows * sbColumns));
    unsigned columnsLog = 0, rowsLog = 0, columns = 0, rows = 0;
    auto &tiles = out.tileInfo;
    tiles.flags.uniform_tile_spacing_flag = read(1);
    const auto place = [&](unsigned start, unsigned size, unsigned count, auto &starts, auto &sizes, unsigned &n) {
        if (n >= 64) return false;
        starts[n] = uint16_t(start << shift);
        sizes[n++] = uint16_t(std::min(size, count - start) - 1);
        return true;
    };
    if (tiles.flags.uniform_tile_spacing_flag) {
        columnsLog = minLogColumns;
        while (columnsLog < maxLogColumns && read.flag()) ++columnsLog;
        const unsigned w = (sbColumns + (1u << columnsLog) - 1) >> columnsLog;
        for (unsigned at = 0; at < sbColumns; at += w) if (!place(at, w, sbColumns, out.columns, out.widths, columns)) return false;
        columnsLog = tileLog(1, columns);
        rowsLog = minLog > columnsLog ? minLog - columnsLog : 0;
        while (rowsLog < maxLogRows && read.flag()) ++rowsLog;
        const unsigned h = (sbRows + (1u << rowsLog) - 1) >> rowsLog;
        for (unsigned at = 0; at < sbRows; at += h) if (!place(at, h, sbRows, out.rows, out.heights, rows)) return false;
        rowsLog = tileLog(1, rows);
    } else {
        unsigned widest = 1;
        for (unsigned at = 0; at < sbColumns;) {
            const unsigned size = read.nonSymmetric(std::min(sbColumns - at, maxTileWidth)) + 1;
            if (!place(at, size, sbColumns, out.columns, out.widths, columns)) return false;
            widest = std::max(widest, size);
            at += size;
        }
        columnsLog = tileLog(1, columns);
        const unsigned area = minLog ? (sbRows * sbColumns) >> (minLog + 1) : sbRows * sbColumns;
        const unsigned tallest = std::max(area / widest, 1u);
        for (unsigned at = 0; at < sbRows;) {
            const unsigned size = read.nonSymmetric(std::min(sbRows - at, tallest)) + 1;
            if (!place(at, size, sbRows, out.rows, out.heights, rows)) return false;
            at += size;
        }
        rowsLog = tileLog(1, rows);
    }
    out.columns[columns] = uint16_t(miColumns);
    out.rows[rows] = uint16_t(miRows);
    tiles.TileCols = uint8_t(columns);
    tiles.TileRows = uint8_t(rows);
    if (columnsLog || rowsLog) {
        tiles.context_update_tile_id = uint16_t(read(rowsLog + columnsLog));
        tiles.tile_size_bytes_minus_1 = uint8_t(read(2));
        if (tiles.context_update_tile_id >= columns * rows) return false;
    }

    // quantization_params
    const bool mono = s.color.flags.mono_chrome;
    auto &q = out.quantization;
    const auto delta = [&] { return int8_t(read.flag() ? read.twosComplement(7) : 0); };
    q.base_q_idx = uint8_t(read(8));
    q.DeltaQYDc = delta();
    if (!mono) {
        q.flags.diff_uv_delta = s.color.flags.separate_uv_delta_q ? read(1) : 0;
        q.DeltaQUDc = q.DeltaQVDc = delta();
        q.DeltaQUAc = q.DeltaQVAc = delta();
        if (q.flags.diff_uv_delta) q.DeltaQVDc = delta(), q.DeltaQVAc = delta();
    }
    q.flags.using_qmatrix = read(1);
    if (q.flags.using_qmatrix) {
        q.qm_y = uint8_t(read(4));
        q.qm_u = uint8_t(read(4));
        q.qm_v = s.color.flags.separate_uv_delta_q ? uint8_t(read(4)) : q.qm_u;
    }

    // segmentation_params
    flags.segmentation_enabled = read(1);
    if (flags.segmentation_enabled) {
        flags.segmentation_update_map = flags.segmentation_update_data = 1;
        if (!fresh) {
            flags.segmentation_update_map = read(1);
            if (flags.segmentation_update_map) flags.segmentation_temporal_update = read(1);
            flags.segmentation_update_data = read(1);
        }
        if (flags.segmentation_update_data) {
            static constexpr uint8_t width[8] = {8, 6, 6, 6, 6, 3, 0, 0};
            static constexpr int limit[8] = {255, 63, 63, 63, 63, 7, 0, 0};
            out.segments = {};
            for (unsigned i = 0; i < 8; ++i)
                for (unsigned j = 0; j < 8; ++j) {
                    if (!read.flag()) continue;
                    out.segments.FeatureEnabled[i] |= uint8_t(1 << j);
                    const int value = j < 5 ? read.twosComplement(1 + width[j]) : int(read(width[j]));
                    out.segments.FeatureData[i][j] = int16_t(std::clamp(value, j < 5 ? -limit[j] : 0, limit[j]));
                }
        }
    } else out.segments = {};

    // delta_q_params, delta_lf_params
    if (q.base_q_idx) flags.delta_q_present = read(1);
    if (flags.delta_q_present) {
        info.delta_q_res = uint8_t(read(2));
        if (!flags.allow_intrabc) flags.delta_lf_present = read(1);
        if (flags.delta_lf_present) {
            info.delta_lf_res = uint8_t(read(2));
            flags.delta_lf_multi = read(1);
        }
    }

    bool lossless = true;
    for (unsigned i = 0; i < 8; ++i) {
        int index = q.base_q_idx;
        if (flags.segmentation_enabled && (out.segments.FeatureEnabled[i] & 1))
            index = std::clamp(index + out.segments.FeatureData[i][0], 0, 255);
        lossless &= !index && !q.DeltaQYDc && !q.DeltaQUDc && !q.DeltaQUAc && !q.DeltaQVDc && !q.DeltaQVAc;
    }
    const bool allLossless = lossless && width == upscaled;

    // loop_filter_params
    auto &filter = out.filter;
    if (lossless || flags.allow_intrabc) {
        std::memcpy(filter.loop_filter_ref_deltas, defaultDeltas, 8);
        std::memset(filter.loop_filter_mode_deltas, 0, 2);
    } else {
        filter.loop_filter_level[0] = uint8_t(read(6));
        filter.loop_filter_level[1] = uint8_t(read(6));
        if (!mono && (filter.loop_filter_level[0] || filter.loop_filter_level[1])) {
            filter.loop_filter_level[2] = uint8_t(read(6));
            filter.loop_filter_level[3] = uint8_t(read(6));
        }
        filter.loop_filter_sharpness = uint8_t(read(3));
        filter.flags.loop_filter_delta_enabled = read(1);
        if (filter.flags.loop_filter_delta_enabled && (filter.flags.loop_filter_delta_update = read(1))) {
            for (unsigned i = 0; i < 8; ++i)
                if (read.flag()) {
                    filter.update_ref_delta |= uint8_t(1 << i);
                    filter.loop_filter_ref_deltas[i] = int8_t(read.twosComplement(7));
                }
            for (unsigned i = 0; i < 2; ++i)
                if (read.flag()) {
                    filter.update_mode_delta |= uint8_t(1 << i);
                    filter.loop_filter_mode_deltas[i] = int8_t(read.twosComplement(7));
                }
        }
    }

    // cdef_params. The strengths stay as they are in the stream.
    if (!lossless && !flags.allow_intrabc && seq.flags.enable_cdef) {
        out.cdef.cdef_damping_minus_3 = uint8_t(read(2));
        out.cdef.cdef_bits = uint8_t(read(2));
        for (unsigned i = 0; i < 1u << out.cdef.cdef_bits; ++i) {
            out.cdef.cdef_y_pri_strength[i] = uint8_t(read(4));
            out.cdef.cdef_y_sec_strength[i] = uint8_t(read(2));
            if (mono) continue;
            out.cdef.cdef_uv_pri_strength[i] = uint8_t(read(4));
            out.cdef.cdef_uv_sec_strength[i] = uint8_t(read(2));
        }
    }

    // lr_params. Sizes are log2(size) - 5.
    if (!allLossless && !flags.allow_intrabc && seq.flags.enable_restoration) {
        static constexpr StdVideoAV1FrameRestorationType types[] = {
            STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE, STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SWITCHABLE,
            STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_WIENER, STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SGRPROJ};
        for (unsigned i = 0; i < (mono ? 1u : 3u); ++i) {
            out.restoration.FrameRestorationType[i] = types[read(2)];
            if (out.restoration.FrameRestorationType[i] == STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE) continue;
            flags.UsesLr = 1;
            if (i) flags.usesChromaLr = 1;
        }
        if (flags.UsesLr) {
            unsigned size = read(1), chroma = 0;
            if (seq.flags.use_128x128_superblock) ++size;
            else if (size) size += read(1);
            if (s.color.subsampling_x && s.color.subsampling_y && flags.usesChromaLr) chroma = read(1);
            out.restoration.LoopRestorationSize[0] = uint16_t(1 + size);
            out.restoration.LoopRestorationSize[1] = out.restoration.LoopRestorationSize[2] = uint16_t(1 + size - chroma);
        }
    }

    info.TxMode = lossless ? STD_VIDEO_AV1_TX_MODE_ONLY_4X4
        : read.flag() ? STD_VIDEO_AV1_TX_MODE_SELECT : STD_VIDEO_AV1_TX_MODE_LARGEST;
    flags.reference_select = out.intra ? 0 : read(1);

    // skip_mode_params
    if (!out.intra && flags.reference_select && hintBits) {
        int forward = -1, backward = -1, forwardHint = 0, backwardHint = 0;
        for (int i = 0; i < 7; ++i) {
            const int hint = info.OrderHints[i + 1];
            if (relative(hint, info.OrderHint) < 0) {
                if (forward < 0 || relative(hint, forwardHint) > 0) forward = i, forwardHint = hint;
            } else if (relative(hint, info.OrderHint) > 0) {
                if (backward < 0 || relative(hint, backwardHint) < 0) backward = i, backwardHint = hint;
            }
        }
        int second = backward;
        if (forward >= 0 && backward < 0) {
            int secondHint = 0;
            for (int i = 0; i < 7; ++i) {
                const int hint = info.OrderHints[i + 1];
                if (relative(hint, forwardHint) < 0 && (second < 0 || relative(hint, secondHint) > 0))
                    second = i, secondHint = hint;
            }
        }
        if (forward >= 0 && second >= 0) {
            info.SkipModeFrame[0] = uint8_t(1 + std::min(forward, second));
            info.SkipModeFrame[1] = uint8_t(1 + std::max(forward, second));
            flags.skip_mode_present = read(1);
        }
    }
    if (!out.intra && !resilient && seq.flags.enable_warped_motion) flags.allow_warped_motion = read(1);
    flags.reduced_tx_set = read(1);

    // global_motion_params
    for (unsigned r = 1; r < 8; ++r) out.motion.gm_params[r][2] = out.motion.gm_params[r][5] = 1 << warpedBits;
    out.motion.gm_params[0][2] = out.motion.gm_params[0][5] = 1 << warpedBits;
    if (!out.intra)
        for (unsigned r = 1; r < 8; ++r) {
            const auto type = !read.flag() ? 0 : read.flag() ? 2 : read.flag() ? 1 : 3;
            out.motion.GmType[r] = uint8_t(type);
            auto *values = out.motion.gm_params[r];
            // The defaults of 7.20 unless the previous frame left others.
            int32_t base[6] = {0, 0, 1 << warpedBits, 0, 0, 1 << warpedBits};
            if (!fresh && !resilient) std::memcpy(base, previous.motion.gm_params[r], sizeof base);
            const auto parameter = [&](unsigned index) {
                unsigned absolute = 12, precision = 15;
                if (index < 2) {
                    const unsigned coarse = !flags.allow_high_precision_mv;
                    absolute = type == 1 ? 9 - coarse : 12;
                    precision = type == 1 ? 3 - coarse : 6;
                }
                const unsigned difference = warpedBits - precision;
                const int round = index % 3 == 2 ? 1 << warpedBits : 0, sub = index % 3 == 2 ? 1 << precision : 0;
                const int mx = 1 << absolute, reference = (base[index] >> difference) - sub;
                // decode_signed_subexp_with_ref(-mx, mx + 1, r)
                const int span = 2 * mx + 1, shifted = reference + mx;
                const auto subexponential = [&] {
                    int i = 0, base = 0;
                    for (;;) {
                        const int b = i ? 3 + i - 1 : 3, a = 1 << b;
                        if (span <= base + 3 * a) return int(read.nonSymmetric(uint32_t(span - base))) + base;
                        if (!read.flag()) return int(read(unsigned(b))) + base;
                        ++i;
                        base += a;
                    }
                };
                const auto inverse = [](int v, int r) { return v > 2 * r ? v : v & 1 ? r - ((v + 1) >> 1) : r + (v >> 1); };
                const int coded = subexponential();
                const int value = shifted * 2 <= span ? inverse(coded, shifted) : span - 1 - inverse(coded, span - 1 - shifted);
                values[index] = ((value - mx) * (1 << difference)) + round;
            };
            if (type >= 2) {
                parameter(2);
                parameter(3);
                if (type == 3) parameter(4), parameter(5);
                else values[4] = -values[3], values[5] = values[2];
            }
            if (type >= 1) parameter(0), parameter(1);
        }

    // film_grain_params
    auto &grain = out.grain;
    if (seq.flags.film_grain_params_present && (out.shown || showable)) {
        flags.apply_grain = read(1);
        if (flags.apply_grain) {
            const uint16_t seed = uint16_t(read(16));
            grain.grain_seed = seed;
            const bool update = type == typeInter ? read.flag() : true;
            if (!update) {
                const auto index = uint8_t(read(3));
                grain = s.slots[index].grain;
                grain.film_grain_params_ref_idx = index;
                grain.grain_seed = seed;
                grain.flags.update_grain = 0;
            } else {
                grain.flags.update_grain = 1;
                grain.num_y_points = uint8_t(read(4));
                if (grain.num_y_points > 14) return false;
                for (unsigned i = 0; i < grain.num_y_points; ++i)
                    grain.point_y_value[i] = uint8_t(read(8)), grain.point_y_scaling[i] = uint8_t(read(8));
                grain.flags.chroma_scaling_from_luma = mono ? 0 : read(1);
                if (!mono && !grain.flags.chroma_scaling_from_luma &&
                    !(s.color.subsampling_x && s.color.subsampling_y && !grain.num_y_points)) {
                    grain.num_cb_points = uint8_t(read(4));
                    if (grain.num_cb_points > 10) return false;
                    for (unsigned i = 0; i < grain.num_cb_points; ++i)
                        grain.point_cb_value[i] = uint8_t(read(8)), grain.point_cb_scaling[i] = uint8_t(read(8));
                    grain.num_cr_points = uint8_t(read(4));
                    if (grain.num_cr_points > 10) return false;
                    for (unsigned i = 0; i < grain.num_cr_points; ++i)
                        grain.point_cr_value[i] = uint8_t(read(8)), grain.point_cr_scaling[i] = uint8_t(read(8));
                }
                grain.grain_scaling_minus_8 = uint8_t(read(2));
                grain.ar_coeff_lag = uint8_t(read(2));
                const unsigned luma = 2u * grain.ar_coeff_lag * (grain.ar_coeff_lag + 1u);
                const bool cb = grain.flags.chroma_scaling_from_luma || grain.num_cb_points,
                    cr = grain.flags.chroma_scaling_from_luma || grain.num_cr_points;
                if (grain.num_y_points) for (unsigned i = 0; i < luma; ++i) grain.ar_coeffs_y_plus_128[i] = int8_t(read(8));
                const unsigned chroma = luma + (grain.num_y_points ? 1 : 0);
                if (cb) for (unsigned i = 0; i < chroma; ++i) grain.ar_coeffs_cb_plus_128[i] = int8_t(read(8));
                if (cr) for (unsigned i = 0; i < chroma; ++i) grain.ar_coeffs_cr_plus_128[i] = int8_t(read(8));
                grain.ar_coeff_shift_minus_6 = uint8_t(read(2));
                grain.grain_scale_shift = uint8_t(read(2));
                if (grain.num_cb_points)
                    grain.cb_mult = uint8_t(read(8)), grain.cb_luma_mult = uint8_t(read(8)), grain.cb_offset = uint16_t(read(9));
                if (grain.num_cr_points)
                    grain.cr_mult = uint8_t(read(8)), grain.cr_luma_mult = uint8_t(read(8)), grain.cr_offset = uint16_t(read(9));
                grain.flags.overlap_flag = read(1);
                grain.flags.clip_to_restricted_range = read(1);
            }
        }
    }
    if (read.overrun()) return false;
    bits = read.at;

    info.frame_type = StdVideoAV1FrameType(type);
    info.refresh_frame_flags = out.refresh;
    out.width = upscaled;
    out.height = height;
    out.depth = s.color.BitDepth;
    out.fullRange = s.color.flags.color_range;
    out.monochrome = mono;
    out.showable = showable;
    out.signBias = signBias;
    Reference saved;
    saved.valid = true;
    saved.showable = showable;
    saved.id = info.current_frame_id;
    saved.upscaled = upscaled, saved.width = width, saved.height = height;
    saved.renderWidth = renderWidth, saved.renderHeight = renderHeight;
    saved.type = uint8_t(type);
    saved.hint = info.OrderHint;
    saved.signBias = signBias;
    saved.endUpdateDisabled = flags.disable_frame_end_update_cdf;
    saved.segmentation = flags.segmentation_enabled;
    std::copy_n(info.OrderHints, 8, saved.hints.begin());
    saved.motion = out.motion;
    saved.filter = out.filter;
    saved.segments = out.segments;
    saved.grain = out.grain;
    saved.applyGrain = flags.apply_grain;
    for (unsigned i = 0; i < 8; ++i) if (out.refresh >> i & 1) s.slots[i] = saved;
    return true;
}

// Self-contained AV1 temporal units as supplied by WebCodecs and MSE.
// Only one spatial layer, and explicit OBU sizes. A repeat is a standalone
// frame header with a three-bit slot and trailing_bits().
bool AV1Stream::split(Bytes data, std::vector<Part> &parts)
{
    parts.clear();
    bool separate = false, delimiter = false;
    Unit u;
    for (size_t at = 0; at < data.size(); at = u.end) {
        if ((data[at] & 3) != 2 || !unit(data, at, u) || u.end <= at || u.spatial ||
            ((data[at] & 4) && (data[at + 1] & 7))) return false;
        if (u.type == obuDelimiter) {
            // The caller can prefix a temporal unit with configOBUs from av1C.
            if (delimiter || !parts.empty() || u.payload != u.end) return false;
            delimiter = true;
        } else if (u.type == obuSequence) {
            if (!parts.empty() || u.payload == u.end) return false;
        } else if (u.type == obuFrame || u.type == obuFrameHeader) {
            if (parts.size() >= 16 || u.payload == u.end || (!parts.empty() && parts.back().tile == SIZE_MAX)) return false;
            separate = u.type == obuFrameHeader;
            if (separate && (data[u.payload] & 128)) {
                if (u.end - u.payload != 1 || (data[u.payload] & 15) != 8) return false;
                parts.push_back({SIZE_MAX, data[u.payload] >> 4 & 7});
                separate = false;
            } else parts.push_back({separate ? SIZE_MAX : u.end - 1, -1});
        } else if (u.type == obuTileGroup) {
            if (!separate || u.payload == u.end) return false;
            parts.back().tile = u.end - 1;
        } else if (u.type != 5 && u.type != 15) return false; // metadata, padding
    }
    return !parts.empty() && (parts.back().tile != SIZE_MAX || parts.back().repeat >= 0);
}

bool AV1Stream::parse(Bytes buffer, size_t tile, AV1Frame &out)
{
    State next = state;
    out = {};
    // The last frame header before the wanted tile starts the frame.
    size_t header = SIZE_MAX, end = 0;
    Unit u;
    bool changed = false;
    for (size_t at = 0; at < buffer.size(); at = u.end) {
        if (!unit(buffer, at, u) || u.end <= at) return false;
        if (u.start > tile) break;
        if (u.type == obuSequence) {
            const Bytes whole = buffer.subspan(u.start, u.end - u.start);
            if (!readSequence(next, buffer.subspan(u.payload, u.end - u.payload))) return false;
            if (whole.size() != next.sequence.size() || !std::equal(whole.begin(), whole.end(), next.sequence.begin())) {
                next.sequence.assign(whole.begin(), whole.end());
                changed = true;
            }
        }
        if (u.type == obuFrame || u.type == obuFrameHeader) header = u.start;
    }
    if (!next.sequenceValid || header == SIZE_MAX || !unit(buffer, header, u)) return false;
    const auto saved = next.slots;
    size_t bits = 0;
    if (!readFrame(next, buffer.subspan(u.payload, u.end - u.payload), out, bits, u.temporal, u.spatial)) return false;
    out.header = uint32_t(u.payload - header);

    // tile_group_obu, one or more of them
    const unsigned count = unsigned(out.tileInfo.TileCols) * out.tileInfo.TileRows;
    const unsigned indexBits = tileLog(1, out.tileInfo.TileCols) + tileLog(1, out.tileInfo.TileRows);
    const auto group = [&](size_t from, size_t to) {
        Bits read{buffer.subspan(0, to), 8 * from};
        unsigned first = 0, last = count - 1;
        if (count > 1 && read.flag()) first = read(indexBits), last = read(indexBits);
        read.align();
        size_t at = read.at / 8;
        if (first != out.offsets.size() || last < first || last >= count) return false;
        for (unsigned i = first; i <= last; ++i) {
            size_t size = to - at;
            if (i != last) {
                const unsigned bytes = out.tileInfo.tile_size_bytes_minus_1 + 1u;
                if (at + bytes > to) return false;
                size = 1;
                for (unsigned b = 0; b < bytes; ++b) size += size_t(buffer[at + b]) << (8 * b);
                at += bytes;
            }
            if (at > to || !size || size > to - at) return false;
            out.offsets.push_back(uint32_t(at - header));
            out.sizes.push_back(uint32_t(size));
            at += size;
        }
        return true;
    };
    end = u.end;
    if (u.type == obuFrame && !group(u.payload + (bits + 7) / 8, u.end)) return false;
    while (out.offsets.size() < count) {
        if (!unit(buffer, end, u) || u.end <= end) return false;
        if (u.type == obuTileGroup) {
            if (!group(u.payload, u.end)) return false;
        } else if (u.type == obuFrame || u.type == obuFrameHeader || u.type == obuDelimiter) return false;
        end = u.end;
    }
    if (tile < header || tile >= end) return false;
    state = std::move(next);
    before = saved;
    state.header.pColorConfig = &state.color;
    state.header.pTimingInfo = state.header.flags.timing_info_present_flag ? &state.timing : nullptr;
    out.data = buffer.subspan(header, end - header);
    out.sequenceChanged = changed;
    out.sequence = state.sequence;
    out.tileInfo.pMiColStarts = out.columns.data();
    out.tileInfo.pMiRowStarts = out.rows.data();
    out.tileInfo.pWidthInSbsMinus1 = out.widths.data();
    out.tileInfo.pHeightInSbsMinus1 = out.heights.data();
    out.info.pTileInfo = &out.tileInfo;
    out.info.pQuantization = &out.quantization;
    out.info.pSegmentation = &out.segments;
    out.info.pLoopFilter = &out.filter;
    out.info.pCDEF = &out.cdef;
    out.info.pLoopRestoration = &out.restoration;
    out.info.pGlobalMotion = &out.motion;
    out.info.pFilmGrain = &out.grain;
    return true;
}
}
