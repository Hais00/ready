// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Arguments and results cross the ABI as pointers. The device is an id<MTLDevice>.
// Calls on a decoder must be serialized.
__attribute__((visibility("default")))
void *ReadyPyrowaveDecoderCreate(void *metalDevice);

// One complete PyroWave frame packet. Returns a retained id<MTLTexture> (BGRA8Unorm)
// ready to sample from any command queue on the same Metal device, or NULL.
__attribute__((visibility("default")))
void *ReadyPyrowaveDecoderDecode(void *decoder, const void *bytes, size_t length);

// Optional writable BGRA8Unorm id<MTLTexture> for the final color pass.
// The returned texture is retained and ready to present. If the destination
// is incompatible, it is left untouched and the decoder allocates its own.
__attribute__((visibility("default")))
void *ReadyPyrowaveDecoderDecodeToTexture(void *decoder, const void *bytes, size_t length,
                                          void *destination);

// Schedule presentation on the decode command buffer when the supplied
// id<CAMetalDrawable> is writable and compatible. Register presented handlers
// before calling. A different returned texture still needs a blit and present.
// As above, the returned texture is retained, or NULL on failure.
__attribute__((visibility("default")))
void *ReadyPyrowaveDecoderDecodeToDrawable(void *decoder, const void *bytes, size_t length,
                                           void *drawable);

__attribute__((visibility("default")))
void ReadyPyrowaveDecoderDestroy(void *decoder);

// Each in-flight packet owns a slot. Preparation is independent of decoder
// state and may overlap decoding a different slot. After the call the slot
// retains no Vulkan mappings. Returns the equivalent wire packet size, zero
// for invalid data or SIZE_MAX if the caller should use the packet API.
__attribute__((visibility("default")))
size_t ReadyPyrowavePrepare(void **slot, void *metalDevice, unsigned width, unsigned height, unsigned chroma,
                            const void *raw, size_t rawBytes, const void *metadata, size_t metadataBytes);
__attribute__((visibility("default")))
void ReadyPyrowaveRelease(void *slot);

// Exactly one source (prepared slot or packet bytes). A positive target
// is a Mach presentation time in seconds. Same ownership as DecodeToDrawable.
__attribute__((visibility("default")))
void *ReadyPyrowaveDecodeFrame(void *decoder, void *slot, const void *bytes, size_t length,
                               void *drawable, double target);
#ifdef __cplusplus
}
#endif
