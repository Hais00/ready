// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stddef.h>
#include <stdint.h>

// Native, in-process interface only. An item is one instance of a quad.
// The shader reads the alpha atlas from the same resident storage buffer.
// Offsets in glyph items are relative to the start of the alpha data.
enum {
    READY_HUD_RECT = 0, READY_HUD_GLYPH = 1, READY_HUD_LINE = 2,
    READY_HUD_ITEM_LIMIT = 8192, READY_HUD_ATLAS_LIMIT = 1024 * 1024,
    READY_HUD_ATLAS_OFFSET = 262144
};

typedef struct {
    float x, y, w, h;      // Line items store both endpoints instead.
    uint32_t color;        // Straight-alpha AARRGGBB.
    uint32_t kind;
    uint32_t offset;
    float parameter;       // Radius or thickness, in physical pixels.
} ReadyHUDItem;

typedef struct {
    int32_t x, y;
    uint32_t width, height;
    const ReadyHUDItem *items;
    uint32_t count;
    const uint8_t *atlas;
    uint32_t atlasBytes;   // Multiple of four for vkCmdUpdateBuffer.
} ReadyHUDScene;

typedef struct {
    void *(*begin)(const char *session);
    int (*publish)(void *writer, const ReadyHUDScene *scene);
    void (*end)(void *writer);
} ReadyHUDPublisherAPI;

#ifdef __cplusplus
static_assert(sizeof(ReadyHUDItem) == 32);
static_assert(READY_HUD_ITEM_LIMIT * sizeof(ReadyHUDItem) == READY_HUD_ATLAS_OFFSET);
extern "C" {
#endif
__attribute__((visibility("default"))) const ReadyHUDPublisherAPI *ready_native_hud_publisher_v1(void);
#ifdef __cplusplus
}
#endif
