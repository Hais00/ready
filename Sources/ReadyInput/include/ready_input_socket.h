/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The virtual controllers of the bus for Ready's Linux x86-64 Wine.
 *
 * That Wine runs in a Linux guest, so it cannot map the bus or sleep on it. Its
 * winebus has an "Obelisk" backend instead, which connects to a UNIX socket
 * (/run/obelisk/input.sock in the guest) and turns what it reads into XInput
 * pads. This is the server of that socket: one real-time thread sleeps on the
 * bus and writes every change, in order; another one takes rumble requests.
 *
 * The wire format carries buttons, two sticks, two triggers and rumble. A pad is
 * announced as its profile's identity (Xbox 360, DualShock 4 or DualSense); Wine's
 * bus builds that controller's HID reports. Nothing of the physical pad crosses.
 * Beside the socket, the page of Ready's XInput (ready_input_direct.h).
 */
#ifndef READY_INPUT_SOCKET_H
#define READY_INPUT_SOCKET_H

#ifdef __cplusplus
extern "C" {
#endif

#define READY_INPUT_SOCKET_NAME "input.sock"

typedef struct ready_input_socket ready_input_socket;

/* bus: value of ready_input_service_bus, of a service in this process. When the
 * service stops, the pads are unplugged. path: where to create the socket, in a private directory. It must not
 * exist. Returns NULL and sets errno. Create it before Wine starts: a winebus that
 * does not find the socket never looks for it again. */
ready_input_socket *ready_input_socket_start(const char *bus, const char *path);
/* Disconnects Wine, stops the rumble it asked for and removes the socket. */
void ready_input_socket_stop(ready_input_socket *socket);
/* Wine processes connected now. Any thread. */
int ready_input_socket_clients(ready_input_socket *socket);

struct ready_input_state;
/* The publisher of the bus named `bus` gives each new state of a pad also to the page that
 * Ready's XInput reads, from its own thread: the game sees it without waiting for the
 * socket's sender to wake. Call it right after ready_input_publish. Cheap when no socket of
 * that bus has a page. */
void ready_input_socket_mirror(const char *bus, unsigned pad, const struct ready_input_state *state);

#ifdef __cplusplus
}
#endif
#endif
