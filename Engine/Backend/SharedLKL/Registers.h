/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The single register range a Linux NVIDIA client maps: class c361, 64 KiB.
 * Every process on Linux maps the same physical page. It holds two read-only
 * timer words and NOTIFY_CHANNEL_PENDING. RM allocates and checks the object,
 * the owner lends that exact range and no other BAR offset. */
#pragma once
#include "Window.h"

typedef struct {
    pthread_mutex_t lock;
    RKRange range;
    void *alias;          /* the owner's own view, part of the baseline */
    uint64_t object_offset;
    unsigned constant;    /* outside references before the first loan */
} RKRegisters;

typedef struct {
    uint64_t file, nonce;
    uint32_t object, flags, token, writable;
} RKMap;
