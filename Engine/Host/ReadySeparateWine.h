// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#import <Foundation/Foundation.h>
#include <stdbool.h>
#include "DisplayLibrary/ReadyResidentDisplay.h"

/* This process has its own driver and no card: the owner started it. */
bool ready_separate_wine_client(void);
/* ReadyGPU.dylib, or the client one that talks to the owner. */
NSURL *ready_gpu_backend(NSURL *frameworks);
/* READY_SEPARATE_WINE=1 and this command line is the first one to use the card. */
/* What ReadyGPUOwner needs, with the card's monitor for the library or without. Nil: it cannot start. */
NSDictionary<NSString *, NSString *> *ready_gpu_owner_environment(bool monitor);
/* Becomes the owner of the card for the library and every game, at SOCKET. Returns only on failure. */
int ready_enter_gpu_service(const char *socket);
bool ready_wants_gpu_owner(int argc, const char *argv[]);
int ready_enter_gpu_owner(int argc, const char *argv[]);
/* A resident Linux title in this process, for the Ready at the other end of the socket. */
int ready_linux_title_host(const char *socket_path);
/* The same for a process whose descendants are the owner's clients. Before anything of Cocoa runs. */
int ready_linux_title_family(const char *socket_path);
/* The title draws on the Mac's own GPU: no owner of a card, and each process opens Mesa's driver on Metal. */
bool ready_linux_title_apple(void);
/* ReadyEngine --wine-title-root ARGS: the first program of a Darwin Wine family. Runs ARGS and
 * waits for every process of the title, not only that one. */
int ready_wine_title_root(int argc, const char *argv[]);
/* The program that one of its descendants becomes when its guest calls execve. */
int ready_linux_title_again(bool mode);
/* wineboot, regedit, ... (ReadyWineLauncher.m): they never start the GPU. */
bool ready_wine_setup_program(const char *name);
/* ReadyInProcess.m: the plan's display settings and the paths of the display modules, for this process. */
bool ready_display_environment(NSDictionary<NSString *, NSString *> *settings);
/* ReadyInProcess.m: the resident runtime on the main thread, until it is told to quit. */
int ready_run_embedded_display_v1(const char *model, const char *const *environment, size_t count, void *owner,
                                  ReadyResidentDisplayConnect connect, ReadyResidentDisplayReceive receive);
