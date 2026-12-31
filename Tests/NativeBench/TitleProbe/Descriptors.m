// SPDX-License-Identifier: GPL-3.0-only
// The scene of ../Descriptors.m as a title.
#define main descriptorsScene
#include "../Descriptors.m"
#undef main
#include "Title.h"

int main(int argc, char **argv) {
    if (argc != 1) return 64;
    titleStarted("descriptors");
    return titleEnded("descriptors", runScene(descriptorsScene, "--apple", argc, argv));
}
