/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <vulkan/vulkan.h>

typedef struct {
    PFN_vkGetInstanceProcAddr get; /* the ICD itself on both paths, no loader */
    const char *path;
    unsigned pass;
    int out;
    uint64_t (*requests)(void); /* to the owner, NULL in process */
    pid_t owner;                /* its CPU time counts too, 0 in process */
    bool pair;
    int member;                 /* -1: both halves in this process */
    void (*together)(int member);
} PathBench;
int rk_path_bench(const PathBench *bench);
