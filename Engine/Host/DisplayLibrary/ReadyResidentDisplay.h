// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_RESIDENT_DISPLAY_H
#define READY_RESIDENT_DISPLAY_H

#ifdef __cplusplus
extern "C" {
#endif

/* The Swift library projects the catalog once Qt has initialized Cocoa.
 * Open returns an owned path (free(3)) and a retained projection. The
 * renderer closes the projection after retiring its scene and driver. */
typedef char *(*ReadyResidentModelOpen)(const char *data_root, void **owner);
typedef void (*ReadyResidentModelClose)(void *owner);
typedef int (*ReadyResidentDisplayRun)(int argc, char **argv, const char *data_root,
                                       ReadyResidentModelOpen open_model,
                                       ReadyResidentModelClose close_model);

/* Calls and control registration run on the Cocoa main thread. The receiver
 * copies the message during the callback. A null control ends registration. */
typedef void (*ReadyResidentDisplaySend)(void *control, const char *line);
typedef void (*ReadyResidentDisplayConnect)(void *owner, void *control, ReadyResidentDisplaySend send);
typedef void (*ReadyResidentDisplayReceive)(void *owner, const char *line);
typedef struct {
    void *owner;
    ReadyResidentDisplayConnect connect;
    ReadyResidentDisplayReceive receive;
} ReadyResidentDisplayClient;
typedef int (*ReadyResidentDisplayEmbed)(const char *executable, const char *model, const ReadyResidentDisplayClient *client);

#ifdef __cplusplus
}
#endif
#endif
