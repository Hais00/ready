// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_PRESENT_LAYERS_H
#define READY_PRESENT_LAYERS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    READY_PRESENT_LAYERS_MAGIC = 0x594c5052, /* RPLY */
    READY_PRESENT_LAYERS_VERSION = 1,
    READY_PRESENT_LAYERS_HEADER_SIZE = 24,
    READY_PRESENT_LAYER_HEADER_SIZE = 16,
    READY_PRESENT_LAYER_LIMIT = 8,
    READY_PRESENT_LAYER_DIMENSION_LIMIT = 2048,
    READY_PRESENT_LAYER_CANVAS_LIMIT = 16384,
    READY_PRESENT_LAYER_PIXEL_BYTES_LIMIT = 4 * 1024 * 1024,
    READY_PRESENT_LAYER_PACKET_LIMIT = READY_PRESENT_LAYERS_HEADER_SIZE +
        READY_PRESENT_LAYER_LIMIT * READY_PRESENT_LAYER_HEADER_SIZE +
        READY_PRESENT_LAYER_PIXEL_BYTES_LIMIT,
};

typedef struct {
    int32_t x, y;
    uint32_t width, height;
    uint32_t first_pixel;
} ReadyPresentLayer;

typedef struct {
    uint32_t width, height, count, serial;
    ReadyPresentLayer layers[READY_PRESENT_LAYER_LIMIT];
    /* Borrowed from the packet. One tightly packed top-down BGRA8 image per
     * layer, with premultiplied alpha. Later layers draw over earlier ones. */
    const uint8_t *pixels;
    uint32_t pixel_bytes;
} ReadyPresentLayers;

typedef struct {
    int32_t x, y;
    uint32_t width, height;
} ReadyPresentLayerRect;

static inline uint32_t ready_present_layer_read_word(const uint8_t *word)
{
    return (uint32_t)word[0] | ((uint32_t)word[1] << 8) |
        ((uint32_t)word[2] << 16) | ((uint32_t)word[3] << 24);
}

/* RPLY, version, output width and height in pixels, serial, layer count.
 * The table holds signed x/y and unsigned width/height in paint order.
 * Pixel blocks immediately follow the table. All words are little endian.
 * An empty packet clears the previously published layers. */
static inline bool ready_present_layers_decode(const void *packet, size_t size, ReadyPresentLayers *result)
{
    if (!packet || !result || size < READY_PRESENT_LAYERS_HEADER_SIZE ||
        size > READY_PRESENT_LAYER_PACKET_LIMIT)
        return false;
    const uint8_t *bytes = (const uint8_t *)packet;
    if (ready_present_layer_read_word(bytes) != READY_PRESENT_LAYERS_MAGIC ||
        ready_present_layer_read_word(bytes + 4) != READY_PRESENT_LAYERS_VERSION)
        return false;
    ReadyPresentLayers decoded = {0};
    decoded.width = ready_present_layer_read_word(bytes + 8);
    decoded.height = ready_present_layer_read_word(bytes + 12);
    decoded.serial = ready_present_layer_read_word(bytes + 16);
    decoded.count = ready_present_layer_read_word(bytes + 20);
    if (!decoded.width || !decoded.height || decoded.width > READY_PRESENT_LAYER_CANVAS_LIMIT ||
        decoded.height > READY_PRESENT_LAYER_CANVAS_LIMIT || decoded.count > READY_PRESENT_LAYER_LIMIT)
        return false;
    const size_t table_end = READY_PRESENT_LAYERS_HEADER_SIZE +
        decoded.count * READY_PRESENT_LAYER_HEADER_SIZE;
    if (table_end > size) return false;
    decoded.pixels = bytes + table_end;
    for (uint32_t index = 0; index < decoded.count; ++index) {
        const uint8_t *entry = bytes + READY_PRESENT_LAYERS_HEADER_SIZE +
            index * READY_PRESENT_LAYER_HEADER_SIZE;
        const uint32_t x = ready_present_layer_read_word(entry);
        const uint32_t y = ready_present_layer_read_word(entry + 4);
        ReadyPresentLayer *layer = &decoded.layers[index];
        layer->width = ready_present_layer_read_word(entry + 8);
        layer->height = ready_present_layer_read_word(entry + 12);
        if (!layer->width || !layer->height || layer->width > READY_PRESENT_LAYER_DIMENSION_LIMIT ||
            layer->height > READY_PRESENT_LAYER_DIMENSION_LIMIT)
            return false;
        layer->x = (int32_t)(x <= INT32_MAX ? (int64_t)x : (int64_t)x - (INT64_C(1) << 32));
        layer->y = (int32_t)(y <= INT32_MAX ? (int64_t)y : (int64_t)y - (INT64_C(1) << 32));
        layer->first_pixel = decoded.pixel_bytes / 4;
        const uint32_t bytes_in_layer = layer->width * layer->height * 4;
        if (bytes_in_layer > READY_PRESENT_LAYER_PIXEL_BYTES_LIMIT - decoded.pixel_bytes)
            return false;
        decoded.pixel_bytes += bytes_in_layer;
    }
    if (decoded.pixel_bytes != size - table_end) return false;
    *result = decoded;
    return true;
}

static inline bool ready_present_layer_clip(const ReadyPresentLayer *layer, uint32_t width, uint32_t height,
                                            ReadyPresentLayerRect *result)
{
    const int64_t left = layer->x < 0 ? 0 : layer->x;
    const int64_t top = layer->y < 0 ? 0 : layer->y;
    const int64_t right = (int64_t)layer->x + layer->width;
    const int64_t bottom = (int64_t)layer->y + layer->height;
    const int64_t end_x = right < width ? right : width;
    const int64_t end_y = bottom < height ? bottom : height;
    if (end_x <= left || end_y <= top) return false;
    result->x = (int32_t)left;
    result->y = (int32_t)top;
    result->width = (uint32_t)(end_x - left);
    result->height = (uint32_t)(end_y - top);
    return true;
}

#endif
