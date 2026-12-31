// SPDX-License-Identifier: GPL-3.0-only
#include "Protocol/Compression.hpp"

#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <limits>
#include <memory>

namespace readysteam::protocol {

namespace {

bool inflate_with_window_bits(
    std::span<const uint8_t> compressed,
    int window_bits,
    std::vector<uint8_t>& out,
    size_t max_output_bytes) {
    if (compressed.empty() || max_output_bytes == 0 || max_output_bytes > kMaxDecompressedBytes) {
        return false;
    }

    z_stream zs{};
    if (inflateInit2(&zs, window_bits) != Z_OK) {
        return false;
    }
    struct ZStreamGuard {
        z_stream* ptr;
        ~ZStreamGuard() { inflateEnd(ptr); }
    } guard{&zs};

    std::vector<uint8_t> result;
    result.reserve(std::min<size_t>(max_output_bytes, std::max<size_t>(compressed.size() * 4, 4096)));

    size_t input_offset = 0;
    uint8_t chunk[32768];

    while (true) {
        if (zs.avail_in == 0 && input_offset < compressed.size()) {
            const size_t avail = std::min<size_t>(
                compressed.size() - input_offset,
                static_cast<size_t>(std::numeric_limits<uInt>::max()));
            zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(compressed.data() + input_offset));
            zs.avail_in = static_cast<uInt>(avail);
            input_offset += avail;
        }

        zs.next_out = chunk;
        zs.avail_out = sizeof(chunk);

        const int rc = inflate(&zs, Z_NO_FLUSH);
        const size_t produced = sizeof(chunk) - zs.avail_out;
        if (produced > 0) {
            if (result.size() > max_output_bytes || produced > max_output_bytes - result.size()) {
                return false;
            }
            result.insert(result.end(), chunk, chunk + produced);
        }

        if (rc == Z_STREAM_END) {
            break;
        }
        if (rc != Z_OK && rc != Z_BUF_ERROR) {
            return false;
        }
        if (rc == Z_BUF_ERROR && zs.avail_in == 0 && input_offset >= compressed.size() && produced == 0) {
            return false;
        }
    }

    out = std::move(result);
    return true;
}

} // namespace

bool gzip_inflate(
    std::span<const uint8_t> compressed,
    std::vector<uint8_t>& out,
    size_t max_output_bytes) {
    return inflate_with_window_bits(compressed, 16 + MAX_WBITS, out, max_output_bytes);
}

bool zlib_inflate(
    std::span<const uint8_t> compressed,
    std::vector<uint8_t>& out,
    size_t max_output_bytes) {
    return inflate_with_window_bits(compressed, MAX_WBITS, out, max_output_bytes);
}

bool raw_deflate_inflate(
    std::span<const uint8_t> compressed,
    std::vector<uint8_t>& out,
    size_t max_output_bytes) {
    return inflate_with_window_bits(compressed, -MAX_WBITS, out, max_output_bytes);
}

bool zstd_decompress(
    std::span<const uint8_t> compressed,
    std::vector<uint8_t>& out,
    size_t max_output_bytes) {
    if (compressed.empty() || max_output_bytes == 0 || max_output_bytes > kMaxDecompressedBytes) {
        return false;
    }

    const unsigned long long content_size = ZSTD_getFrameContentSize(compressed.data(), compressed.size());
    if (content_size == ZSTD_CONTENTSIZE_ERROR) {
        return false;
    }
    if (content_size != ZSTD_CONTENTSIZE_UNKNOWN && content_size > max_output_bytes) {
        return false;
    }

    struct ZstdDStreamDeleter {
        void operator()(ZSTD_DStream* dstream) const noexcept {
            if (dstream) ZSTD_freeDStream(dstream);
        }
    };
    std::unique_ptr<ZSTD_DStream, ZstdDStreamDeleter> dstream(ZSTD_createDStream());
    if (!dstream) {
        return false;
    }
    if (ZSTD_isError(ZSTD_initDStream(dstream.get()))) {
        return false;
    }

    std::vector<uint8_t> result;
    if (content_size != ZSTD_CONTENTSIZE_UNKNOWN) {
        result.reserve(static_cast<size_t>(content_size));
    }

    const size_t out_chunk_size = std::min<size_t>(ZSTD_DStreamOutSize(), 65536);
    std::vector<uint8_t> out_chunk(out_chunk_size);

    ZSTD_inBuffer in_buf{compressed.data(), compressed.size(), 0};
    size_t last_rc = 0;
    while (in_buf.pos < in_buf.size) {
        ZSTD_outBuffer out_buf{out_chunk.data(), out_chunk.size(), 0};
        last_rc = ZSTD_decompressStream(dstream.get(), &out_buf, &in_buf);
        if (ZSTD_isError(last_rc)) {
            return false;
        }
        if (out_buf.pos > 0) {
            if (result.size() > max_output_bytes || out_buf.pos > max_output_bytes - result.size()) {
                return false;
            }
            result.insert(result.end(), out_chunk.data(), out_chunk.data() + out_buf.pos);
        }
    }

    // Drain any buffered output at the end of a frame.
    while (last_rc > 0) {
        ZSTD_outBuffer out_buf{out_chunk.data(), out_chunk.size(), 0};
        last_rc = ZSTD_decompressStream(dstream.get(), &out_buf, &in_buf);
        if (ZSTD_isError(last_rc)) {
            return false;
        }
        if (out_buf.pos > 0) {
            if (result.size() > max_output_bytes || out_buf.pos > max_output_bytes - result.size()) {
                return false;
            }
            result.insert(result.end(), out_chunk.data(), out_chunk.data() + out_buf.pos);
        } else if (last_rc > 0) {
            return false;
        }
    }

    out = std::move(result);
    return true;
}

} // namespace readysteam::protocol
