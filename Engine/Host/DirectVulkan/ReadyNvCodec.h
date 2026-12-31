// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
#ifndef READY_NV_CODEC_H
#define READY_NV_CODEC_H

/* NVIDIA's video codec libraries for macOS-native programs of a Ready GPU.
 *
 * The Linux AArch64 driver's libnvidia-encode.so.1 (NVENC) and libnvcuvid.so.1
 * (NVDEC and the bitstream parsers) are loaded by Ready's ELF loader as
 * siblings of the NVIDIA Vulkan driver, right after libcuda, when the driver
 * profile has them. They run in the calling process; their kernel calls take
 * the same typed requests to the card's owner as libcuda's and Vulkan's.
 *
 * The functions come from the GPU backend dylib (ReadyGPUClient.dylib in a
 * process started by the owner, ReadyGPU.dylib in process): dlsym these names.
 * Declarations and structures of the NVIDIA APIs are not here: take them from
 * FFmpeg's nv-codec-headers (MIT), nvEncodeAPI.h and dynlink_cuviddec.h /
 * dynlink_nvcuvid.h, of an API version the driver accepts
 * (NvEncodeAPIGetMaxSupportedVersion). CUDA contexts, which both libraries
 * need, come from ready_linux_cuda_symbol_v1 of the same dylib.
 *
 * The program is linked as for macOS 11 (-platform_version macos 11.0), as
 * every client of the Linux driver: the driver's code uses x18. The entry points
 * are called directly; no NVENC or NVDEC function is variadic. The parser's
 * callbacks are native functions the Linux code calls, from inside
 * cuvidParseVideoData, as libcuda calls cuStreamAddCallback's. */

#ifdef __cplusplus
extern "C" {
#endif

#define READY_NV_CODEC_SYMBOL "ready_linux_nvcodec_symbol_v1"
#define READY_NV_CODEC_OPEN "ready_linux_nvcodec_open_v1"

/* The function `name` of libnvidia-encode (NvEncodeAPICreateInstance,
 * NvEncodeAPIGetMaxSupportedVersion) or of libnvcuvid (cuvidGetDecoderCaps,
 * cuvidCreateDecoder, cuvidDecodePicture, cuvidMapVideoFrame64,
 * cuvidCreateVideoParser, ...) or of libnvidia-opticalflow when the profile has
 * it (NvOFAPICreateInstanceCuda, NvOFAPICreateInstanceVk,
 * NvOFGetMaxSupportedApiVersion). NULL when the libraries are not loaded: an AMD
 * card, a driver profile without them, or a driver not opened yet. */
typedef void *(*ReadyNvCodecSymbolV1)(const char *name);
void *ready_linux_nvcodec_symbol_v1(const char *name);

/* ReadyGPUClient.dylib only. For a process that encodes or decodes before it
 * uses Vulkan, or without Vulkan: the process's admission and driver now, the
 * same ones a later Vulkan acquisition or ready_linux_cuda_open_v1 gets.
 * 0 when libcuda, libnvcuvid and libnvidia-encode are loaded; -1 on an AMD
 * card, without a driver, or without the codec libraries. In process, the
 * driver is up once the Vulkan backend is acquired. */
typedef int (*ReadyNvCodecOpenV1)(void);
int ready_linux_nvcodec_open_v1(void);

#ifdef __cplusplus
}
#endif

#endif
