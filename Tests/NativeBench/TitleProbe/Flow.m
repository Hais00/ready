// SPDX-License-Identifier: GPL-3.0-only
// The scene of ../Flow.m as a title. Its options pass through: --frames, --pace, --weight, --scenario.
#define main flowScene
#include "../Flow.m"
#undef main
#include "Title.h"

int main(int argc, char **argv) {
    titleStarted("flow");
    return titleEnded("flow", runScene(flowScene, "--apple", argc, argv));
}
