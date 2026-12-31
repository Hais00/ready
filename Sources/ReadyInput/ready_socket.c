// SPDX-License-Identifier: GPL-3.0-only
/* See ready_input_socket.h. The wire format is dlls/winebus.sys/obelisk_input_protocol.h
 * of the Wine pinned in Engine/LinuxWine/source.json, version 1. */
#include "ready_input_socket.h"
#include "ready_input_direct.h"
#include "ready_service_private.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <poll.h>
#include <pthread/qos.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum { WIRE_VERSION = 1, WIRE_PAYLOAD = 1024, WIRE_USB = 1 };
enum { WIRE_HELLO = 1, WIRE_RUMBLE = 2, WIRE_EV_HELLO = 101, WIRE_EV_ADDED = 102, WIRE_EV_REMOVED = 103, WIRE_EV_STATE = 104 };
enum { WIRE_CAP_RUMBLE = 1, WIRE_CAP_TRIGGER_RUMBLE = 2 };

struct wire_header { uint32_t type, size; };
struct wire_hello { uint32_t version, pid; };
struct wire_removed { uint32_t id; };
struct wire_added {
    uint32_t id;
    uint16_t vendor, product, version, bus;
    uint32_t capabilities;
    char name[128], serial[64];
};
/* Sticks with Y growing downwards, triggers 0-32767. */
struct wire_state { uint32_t id, buttons; int16_t axes[6]; };
struct wire_rumble { uint32_t id; uint16_t low, high, left_trigger, right_trigger; uint32_t milliseconds; };
_Static_assert(sizeof(struct wire_header) == 8 && sizeof(struct wire_hello) == 8 && sizeof(struct wire_removed) == 4 &&
               sizeof(struct wire_added) == 208 && sizeof(struct wire_state) == 20 && sizeof(struct wire_rumble) == 16, "wire layout");

#define CLIENTS 8

/* Wine 11 frees a device that is still being enumerated when it is unplugged soon
 * after it was plugged in, or together with another one: every HID device of the
 * session is gone then. (Engine/Wine/patches/0010 repairs the same in Ready's own
 * Wine.) All pads look the same here, so one that is replaced, or comes back in time,
 * keeps its Windows device. That also spares the game a lost controller when a
 * Bluetooth link drops for a moment. */
#define UNPLUG_DELAY_MS 3000
#define PLUG_GAP_MS     1000 /* after an unplug, before anything else */

struct client_pad {
    uint32_t id;         /* 0: not announced */
    uint32_t generation;
    uint32_t position;   /* last report taken from the ring */
    uint64_t lost;       /* when the controller left; 0: it is there */
    uint32_t identity;   /* enum ready_input_identity it was announced with */
    bool     rumbling;
    struct wire_state last;
};

struct client {
    int      fd;         /* -1: free */
    bool     greeted, broken;
    uint8_t  input[sizeof(struct wire_header) + WIRE_PAYLOAD];
    size_t   input_size;
    uint8_t  output[512]; /* what the socket did not take, sent before anything else */
    size_t   output_size;
    uint64_t unplugged;   /* when the last pad was */
    struct client_pad pads[READY_INPUT_PADS];
};

struct ready_input_socket {
    struct ready_input_bus *bus;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int listener, wake[2];
    _Atomic bool stopped;
    pthread_t sender, reader;
    os_unfair_lock lock; /* the clients; held only around calls that do not block */
    struct client clients[CLIENTS];
    /* ready_input_direct.h: the page, and what the sender last wrote and read there. */
    struct ready_direct_page *direct;
    char direct_path[sizeof(((struct sockaddr_un *)0)->sun_path) + 8];
    struct ready_direct_pad direct_last[READY_DIRECT_PADS];
    os_unfair_lock direct_lock; /* the page has two writers: the publisher (mirror) and the sender */
    char bus_name[64];
};

/* The sockets of this process with a page, for ready_input_socket_mirror. */
#define MIRRORS 4
static ready_input_socket *mirrors[MIRRORS];
static os_unfair_lock mirrors_lock = OS_UNFAIR_LOCK_INIT;

/* ---- To Wine, with the lock ---- */

static void flush(struct client *client) {
    while (client->output_size && !client->broken) {
        ssize_t sent = send(client->fd, client->output, client->output_size, MSG_DONTWAIT);
        if (sent < 0 && errno == EINTR) continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)) return;
        if (sent <= 0) { client->broken = true; return; }
        client->output_size -= (size_t)sent;
        memmove(client->output, client->output + sent, client->output_size);
    }
}

/* Callers leave room: at most three messages between two empty buffers. */
static void queue(struct client *client, uint32_t type, const void *payload, size_t size) {
    struct wire_header header = { type, (uint32_t)size };
    memcpy(client->output + client->output_size, &header, sizeof(header));
    memcpy(client->output + client->output_size + sizeof(header), payload, size);
    client->output_size += sizeof(header) + size;
}

static void convert(struct wire_state *wire, uint32_t id, const struct ready_input_state *state) {
    /* Position: button number on the wire, the order of SDL_GamepadButton. Those that
     * the other side ignores (touchpad, paddles, share) are not sent. */
    static const uint32_t buttons[] = {
        READY_BUTTON_SOUTH, READY_BUTTON_EAST, READY_BUTTON_WEST, READY_BUTTON_NORTH, READY_BUTTON_BACK,
        READY_BUTTON_GUIDE, READY_BUTTON_START, READY_BUTTON_L3, READY_BUTTON_R3, READY_BUTTON_L1, READY_BUTTON_R1,
        READY_BUTTON_UP, READY_BUTTON_DOWN, READY_BUTTON_LEFT, READY_BUTTON_RIGHT };
    *wire = (struct wire_state){ .id = id, .axes = {
        /* The other side computes -y - 1 again, so every value survives. */
        state->lx, (int16_t)(-state->ly - 1), state->rx, (int16_t)(-state->ry - 1),
        (int16_t)(state->lt >> 1), (int16_t)(state->rt >> 1) } };
    for (unsigned i = 0; i < sizeof(buttons) / sizeof(*buttons); i++)
        if (state->buttons & buttons[i]) wire->buttons |= 1u << i;
    /* SDL's misc1 and touchpad: only Wine's PlayStation pads have them, a bus without them ignores them. */
    if (state->buttons & READY_BUTTON_MUTE) wire->buttons |= 1u << 15;
    if (state->buttons & READY_BUTTON_TOUCHPAD) wire->buttons |= 1u << 20;
}

/* What Windows sees, as the profile chose it (ready_input_protocol.h). Wine's bus gives a
 * PlayStation pad its own HID descriptor and reports, and no XInput, as a real one has. */
static struct wire_added announcement(uint32_t identity) {
    struct wire_added added = { .vendor = 0x045e, .product = 0x028e, .version = 0x0114, .bus = WIRE_USB,
                                .capabilities = WIRE_CAP_RUMBLE | WIRE_CAP_TRIGGER_RUMBLE, .name = "Xbox 360 Controller" };
    if (identity == READY_IDENTITY_DUALSENSE)
        added = (struct wire_added){ .vendor = 0x054c, .product = 0x0ce6, .version = 0x0100, .bus = WIRE_USB,
                                     .capabilities = WIRE_CAP_RUMBLE, .name = "DualSense Wireless Controller" };
    else if (identity == READY_IDENTITY_DUALSHOCK4)
        added = (struct wire_added){ .vendor = 0x054c, .product = 0x09cc, .version = 0x0100, .bus = WIRE_USB,
                                     .capabilities = WIRE_CAP_RUMBLE, .name = "Wireless Controller" };
    return added;
}

/* The id of the pad in a slot on the wire: the same for the same slot and kind, never 0. Wine's
 * bus makes the Windows device's serial number and instance path from it, so a pad that comes
 * back in the same place, after its device was removed, is the same device for the game, as
 * a pad plugged back into the same port on Windows. A game that lost it (DirectInput's
 * Acquire, a HID handle) opens it again by the path it had; with a new id that path stays
 * gone and the game never sees the pad again. Rocket League's DirectInput does just that.
 * Wine forgets a removed id at once, and the next one comes PLUG_GAP_MS later. */
static uint32_t wire_id(unsigned slot, uint32_t identity) {
    return 1 + slot + READY_INPUT_PADS * identity;
}

/* A real pad only reports changes, and motion alone is not one for this format. */
static void queue_state(struct client *client, struct client_pad *pad, const struct ready_input_state *state, bool always) {
    struct wire_state wire;
    convert(&wire, pad->id, state);
    if (!always && !memcmp(&wire, &pad->last, sizeof(wire))) return;
    pad->last = wire;
    queue(client, WIRE_EV_STATE, &wire, sizeof(wire));
}

static void consumed(struct ready_input_pad *slot, uint32_t report) {
    if ((int32_t)(report - atomic_load_explicit(&slot->consumed_report, memory_order_relaxed)) <= 0) return;
    atomic_store_explicit(&slot->consumed_time, mach_absolute_time(), memory_order_relaxed);
    atomic_store_explicit(&slot->consumed_report, report, memory_order_release);
}

static void rumble(ready_input_socket *socket, unsigned index, struct client_pad *pad, const struct wire_rumble *wanted) {
    struct ready_input_pad *slot = &socket->bus->pads[index];
    struct ready_input_feedback now;
    uint32_t sequence;
    /* A pad on its way out must not touch the next one in its place. */
    if (atomic_load(&slot->generation) != pad->generation) return;
    pad->rumbling = wanted->low || wanted->high || wanted->left_trigger || wanted->right_trigger;
    if (ready_input_feedback_read(slot, &now, &sequence) && (now.valid & READY_FEEDBACK_RUMBLE) &&
        now.low_motor == wanted->low && now.high_motor == wanted->high &&
        now.left_trigger_motor == wanted->left_trigger && now.right_trigger_motor == wanted->right_trigger) return;
    sequence = ready_input_feedback_begin(slot, 10000);
    slot->feedback.low_motor = wanted->low;
    slot->feedback.high_motor = wanted->high;
    slot->feedback.left_trigger_motor = wanted->left_trigger;
    slot->feedback.right_trigger_motor = wanted->right_trigger;
    slot->feedback.valid |= READY_FEEDBACK_RUMBLE | READY_FEEDBACK_TRIGGER_RUMBLE;
    if (ready_input_feedback_end(socket->bus, slot, sequence)) ready_bus_wake(&socket->bus->feedback_activity);
}

static void forget(ready_input_socket *socket, struct client *client, unsigned index) {
    struct client_pad *pad = &client->pads[index];
    if (pad->rumbling) rumble(socket, index, pad, &(struct wire_rumble){ .id = pad->id });
    *pad = (struct client_pad){0};
}

static uint64_t milliseconds(uint64_t count) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    return count * 1000000 * base.denom / base.numer;
}
static void sooner(uint64_t *next, uint64_t time) { if (!*next || time < *next) *next = time; }

/* Behind by more than one report (Wine read slowly, or the sender woke late), a report is
 * left out when it carries no press or release of its own: the next one has the same
 * buttons, or it has the buttons Wine already has. It would only bring older sticks and
 * triggers. Every press and release still goes out, in order, and so does the newest state. */
static bool superseded(const struct ready_input_pad *slot, const struct client_pad *pad, uint32_t report,
                       uint32_t head, const struct ready_input_state *state) {
    struct ready_input_state next;
    struct wire_state now, later;
    uint32_t following = report + 1 ? report + 1 : 1; /* zero is never a report number */
    if (report == head || !ready_input_read(slot, following, &next)) return false;
    convert(&now, pad->id, state);
    convert(&later, pad->id, &next);
    return now.buttons == later.buttons || now.buttons == pad->last.buttons;
}

/* next: the time when a delayed plug or unplug is due, 0 for none. */
static void pump_pad(ready_input_socket *socket, struct client *client, unsigned index, uint64_t *next) {
    static const struct ready_input_state neutral = { .battery = 255 };
    struct ready_input_pad *slot = &socket->bus->pads[index];
    struct client_pad *pad = &client->pads[index];
    uint32_t generation = atomic_load(&slot->generation);
    bool connected = atomic_load(&slot->connected) && atomic_load(&socket->bus->owner_pid) && generation;
    uint64_t now = mach_absolute_time(), quiet = client->unplugged ? client->unplugged + milliseconds(PLUG_GAP_MS) : 0;
    struct ready_input_state state;

    if (!connected) {
        if (!pad->id) return;
        if (!pad->lost) {
            pad->lost = now;
            pad->rumbling = false; /* the service forgot it with the pad */
            queue_state(client, pad, &neutral, false);
            flush(client);
        }
        uint64_t due = pad->lost + milliseconds(UNPLUG_DELAY_MS);
        if (due < quiet) due = quiet;
        if (now < due) { sooner(next, due); return; }
        if (client->output_size) return;
        queue(client, WIRE_EV_REMOVED, &(struct wire_removed){ pad->id }, sizeof(struct wire_removed));
        client->unplugged = now;
        forget(socket, client, index);
        flush(client);
        return;
    }
    uint32_t identity = atomic_load(&slot->identity);
    if (pad->id && pad->identity != identity && !client->output_size) {
        /* Another kind of pad for Windows: this one goes, the new one comes after the gap. */
        queue(client, WIRE_EV_REMOVED, &(struct wire_removed){ pad->id }, sizeof(struct wire_removed));
        client->unplugged = now;
        forget(socket, client, index);
        flush(client);
        sooner(next, now + milliseconds(PLUG_GAP_MS));
        return;
    }
    if (!pad->id || pad->lost || pad->generation != generation) {
        bool plug = !pad->id;
        if (plug && now < quiet) { sooner(next, quiet); return; }
        if (plug) {
            /* Always with rumble: the device may outlive this pad, and one without motors ignores it. */
            struct wire_added added = announcement(identity);
            pad->identity = identity;
            pad->id = added.id = wire_id(index, identity);
            queue(client, WIRE_EV_ADDED, &added, sizeof(added));
        }
        pad->lost = 0;
        pad->rumbling = false;
        pad->generation = generation;
        pad->position = atomic_load_explicit(&slot->head, memory_order_acquire);
        if (ready_input_latest(slot, &state)) pad->position = state.report; else state = neutral;
        queue_state(client, pad, &state, plug);
        flush(client);
    }
    uint32_t head = atomic_load_explicit(&slot->head, memory_order_acquire);
    /* Wine was away for longer than the ring: the oldest presses are lost, not the order. */
    if (head - pad->position > READY_INPUT_RING) pad->position = head - READY_INPUT_RING;
    while (pad->position != head && !client->output_size) {
        /* zero is never a report number, also when the counter wraps */
        if (++pad->position && ready_input_read(slot, pad->position, &state) &&
            !superseded(slot, pad, pad->position, head, &state)) {
            queue_state(client, pad, &state, false);
            flush(client);
        }
    }
    consumed(slot, pad->position);
}

/* Returns true when a socket is full, so that the reader has to wait for room. */
static bool pump(ready_input_socket *socket, uint64_t *next) {
    bool full = false;
    for (int i = 0; i < CLIENTS; i++) {
        struct client *client = &socket->clients[i];
        if (client->fd < 0 || !client->greeted || client->broken) continue;
        flush(client);
        for (unsigned pad = 0; pad < READY_INPUT_PADS && !client->output_size && !client->broken; pad++)
            pump_pad(socket, client, pad, next);
        /* The reader closes it. */
        if (client->broken) shutdown(client->fd, SHUT_RDWR);
        full |= client->output_size != 0;
    }
    return full;
}

/* ---- The page that Ready's XInput reads (ready_input_direct.h), written only by the sender ---- */

/* What the page says of pad i with this state; connected 0 when it has no XInput pad there. */
static struct ready_direct_pad direct_of(ready_input_socket *socket, unsigned i, const struct ready_input_state *state) {
    struct ready_input_pad *slot = &socket->bus->pads[i];
    struct ready_direct_pad next = {0};
    /* A PlayStation pad has no XInput, on Windows or here. */
    if (state && atomic_load(&slot->connected) && atomic_load(&socket->bus->owner_pid) && atomic_load(&slot->generation) &&
        atomic_load(&slot->identity) == READY_IDENTITY_XBOX360) {
        next.connected = 1;
        /* Bits 0-9 and 12-15 of Ready's buttons are XInput's, 10 is the guide button. */
        next.buttons = (uint16_t)(state->buttons & 0xf7ff);
        next.left_trigger = (uint8_t)(state->lt >> 8);
        next.right_trigger = (uint8_t)(state->rt >> 8);
        next.lx = state->lx; next.ly = state->ly; next.rx = state->rx; next.ry = state->ry;
        next.battery = state->battery;
        next.charging = state->charging;
        next.publish_time = state->publish_time;
    }
    return next;
}

/* direct_lock held. Writes pad i when it changed. */
static void direct_write(ready_input_socket *socket, unsigned i, struct ready_direct_pad next) {
    struct ready_direct_pad *out = &socket->direct->pads[i], *last = &socket->direct_last[i];
    {
        if (next.connected == last->connected && next.buttons == last->buttons && next.left_trigger == last->left_trigger &&
            next.right_trigger == last->right_trigger && next.lx == last->lx && next.ly == last->ly && next.rx == last->rx &&
            next.ry == last->ry && next.battery == last->battery && next.charging == last->charging) return;
        next.packet = last->packet + 1;
        *last = next;
        const uint32_t sequence = out->sequence;
        __atomic_store_n(&out->sequence, sequence + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        out->connected = next.connected;
        out->packet = next.packet;
        out->buttons = next.buttons;
        out->left_trigger = next.left_trigger;
        out->right_trigger = next.right_trigger;
        out->lx = next.lx; out->ly = next.ly; out->rx = next.rx; out->ry = next.ry;
        out->battery = next.battery;
        out->charging = next.charging;
        out->publish_time = next.publish_time;
        __atomic_store_n(&out->sequence, sequence + 2, __ATOMIC_RELEASE);
    }
}

/* From the sender, after any change of the bus: plugs, unplugs and kinds, and a state the
 * mirror did not write. */
static void direct_publish(ready_input_socket *socket) {
    if (!socket->direct) return;
    for (unsigned i = 0; i < READY_DIRECT_PADS && i < READY_INPUT_PADS; i++) {
        struct ready_input_state state;
        bool have = ready_input_latest(&socket->bus->pads[i], &state);
        os_unfair_lock_lock(&socket->direct_lock);
        /* The mirror may have written a newer state meanwhile: never go back to an older report. */
        struct ready_direct_pad next = direct_of(socket, i, have ? &state : NULL);
        if (!next.connected || !socket->direct_last[i].connected || next.publish_time >= socket->direct_last[i].publish_time)
            direct_write(socket, i, next);
        os_unfair_lock_unlock(&socket->direct_lock);
    }
}

void ready_input_socket_mirror(const char *bus, unsigned pad, const struct ready_input_state *state) {
    if (pad >= READY_DIRECT_PADS || pad >= READY_INPUT_PADS) return;
    os_unfair_lock_lock(&mirrors_lock);
    for (int m = 0; m < MIRRORS; m++) {
        ready_input_socket *socket = mirrors[m];
        if (!socket || strcmp(socket->bus_name, bus)) continue;
        os_unfair_lock_lock(&socket->direct_lock);
        direct_write(socket, pad, direct_of(socket, pad, state));
        os_unfair_lock_unlock(&socket->direct_lock);
    }
    os_unfair_lock_unlock(&mirrors_lock);
}

static void direct_open(ready_input_socket *socket) {
    char folder[sizeof(socket->path)];
    strlcpy(folder, socket->path, sizeof(folder));
    if (snprintf(socket->direct_path, sizeof(socket->direct_path), "%s/" READY_DIRECT_NAME, dirname(folder)) >=
        (int)sizeof(socket->direct_path)) return;
    const char *off = getenv("READY_LINUX_XINPUT");
    if (off && !strcmp(off, "wine")) return;
    unlink(socket->direct_path);
    int fd = open(socket->direct_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return;
    void *page = MAP_FAILED;
    if (!ftruncate(fd, READY_DIRECT_BYTES)) page = mmap(NULL, READY_DIRECT_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (page == MAP_FAILED) { unlink(socket->direct_path); return; }
    mlock(page, READY_DIRECT_BYTES); /* best effort: a store never waits for the disk that has the file */
    socket->direct = page;
    socket->direct->bytes = READY_DIRECT_BYTES;
    socket->direct->version = READY_DIRECT_VERSION;
    socket->direct->writer_pid = (uint32_t)getpid();
    __atomic_store_n(&socket->direct->magic, READY_DIRECT_MAGIC, __ATOMIC_RELEASE);
}

static void poke(ready_input_socket *socket) { (void)!write(socket->wake[1], "", 1); }

/* Nanoseconds for ready_wait, 0 without a limit. */
static uint64_t remaining(uint64_t time) {
    if (!time) return 0;
    uint64_t now = mach_absolute_time(), ticks = time > now ? time - now : 1;
    return ticks * 1000000 / milliseconds(1) + 1;
}

static void *sender_main(void *context) {
    ready_input_socket *socket = context;
    pthread_setname_np("ready.input.socket");
    ready_thread_realtime();
    while (!atomic_load(&socket->stopped)) {
        uint32_t activity = atomic_load(&socket->bus->activity);
        uint64_t next = 0;
        direct_publish(socket);
        os_unfair_lock_lock(&socket->lock);
        bool full = pump(socket, &next);
        os_unfair_lock_unlock(&socket->lock);
        if (full) poke(socket);
        atomic_fetch_add(&socket->bus->activity_waiters, 1);
        /* The writer adds to the word before it looks at the waiters. */
        if (!atomic_load(&socket->stopped)) ready_wait(&socket->bus->activity, activity, remaining(next), true);
        atomic_fetch_sub(&socket->bus->activity_waiters, 1);
    }
    return NULL;
}

/* ---- From Wine ---- */

static void drop(ready_input_socket *socket, struct client *client) {
    for (unsigned i = 0; i < READY_INPUT_PADS; i++) forget(socket, client, i);
    shutdown(client->fd, SHUT_RDWR);
    close(client->fd);
    *client = (struct client){ .fd = -1 };
}

static void receive(ready_input_socket *socket, struct client *client, uint32_t type, const uint8_t *payload, size_t size) {
    if (type == WIRE_HELLO && size >= sizeof(struct wire_hello) && !client->greeted) {
        struct wire_hello hello;
        memcpy(&hello, payload, sizeof(hello));
        uint32_t theirs = hello.version;
        hello = (struct wire_hello){ WIRE_VERSION, (uint32_t)getpid() };
        queue(client, WIRE_EV_HELLO, &hello, sizeof(hello));
        flush(client);
        if (theirs != WIRE_VERSION) client->broken = true; else client->greeted = true;
    } else if (type == WIRE_RUMBLE && size >= sizeof(struct wire_rumble)) {
        struct wire_rumble wanted;
        memcpy(&wanted, payload, sizeof(wanted));
        /* XInput motors run until they are told to stop. The time in the request is a
         * default of Wine's own descriptor that no program sets. */
        if (!wanted.milliseconds) wanted = (struct wire_rumble){ .id = wanted.id };
        for (unsigned i = 0; wanted.id && i < READY_INPUT_PADS; i++)
            if (client->pads[i].id == wanted.id) rumble(socket, i, &client->pads[i], &wanted);
    }
}

static void read_client(ready_input_socket *socket, struct client *client) {
    ssize_t count = recv(client->fd, client->input + client->input_size, sizeof(client->input) - client->input_size, MSG_DONTWAIT);
    if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (count <= 0) { client->broken = true; return; }
    client->input_size += (size_t)count;
    size_t used = 0;
    struct wire_header header;
    while (!client->broken && client->input_size - used >= sizeof(header)) {
        memcpy(&header, client->input + used, sizeof(header));
        if (header.size > WIRE_PAYLOAD) { client->broken = true; return; }
        if (client->input_size - used < sizeof(header) + header.size) break;
        receive(socket, client, header.type, client->input + used + sizeof(header), header.size);
        used += sizeof(header) + header.size;
    }
    client->input_size -= used;
    memmove(client->input, client->input + used, client->input_size);
}

static void accept_client(ready_input_socket *socket) {
    int fd = accept(socket->listener, NULL, NULL), one = 1;
    if (fd < 0) return;
    uid_t uid;
    gid_t gid;
    if (!getpeereid(fd, &uid, &gid) && uid == geteuid() && !fcntl(fd, F_SETFD, FD_CLOEXEC) && !fcntl(fd, F_SETFL, O_NONBLOCK) &&
        !setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)))
        for (int i = 0; i < CLIENTS; i++)
            if (socket->clients[i].fd < 0) { socket->clients[i] = (struct client){ .fd = fd }; return; }
    close(fd);
}

static void *reader_main(void *context) {
    ready_input_socket *socket = context;
    pthread_setname_np("ready.input.socket.read");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    while (!atomic_load(&socket->stopped)) {
        struct pollfd polled[2 + CLIENTS] = { { .fd = socket->wake[0], .events = POLLIN }, { .fd = socket->listener, .events = POLLIN } };
        os_unfair_lock_lock(&socket->lock);
        for (int i = 0; i < CLIENTS; i++) {
            struct client *client = &socket->clients[i];
            polled[2 + i].fd = client->fd;
            polled[2 + i].events = client->output_size ? POLLIN | POLLOUT : POLLIN;
        }
        os_unfair_lock_unlock(&socket->lock);
        if (poll(polled, 2 + CLIENTS, -1) < 0) { if (errno == EINTR) continue; break; }
        if (polled[0].revents) { char bytes[64]; (void)!read(socket->wake[0], bytes, sizeof(bytes)); }
        os_unfair_lock_lock(&socket->lock);
        bool work = false;
        for (int i = 0; i < CLIENTS; i++) {
            struct client *client = &socket->clients[i];
            if (client->fd < 0 || !polled[2 + i].revents) continue;
            work = true;
            if (polled[2 + i].revents & ~POLLOUT) read_client(socket, client);
        }
        if (polled[1].revents) accept_client(socket);
        /* The sender keeps the time of what is delayed, and this may have started it. */
        uint64_t next = 0;
        if (work) pump(socket, &next);
        if (next) ready_bus_signal(socket->bus);
        for (int i = 0; i < CLIENTS; i++)
            if (socket->clients[i].fd >= 0 && socket->clients[i].broken) drop(socket, &socket->clients[i]);
        os_unfair_lock_unlock(&socket->lock);
    }
    return NULL;
}

/* ---- Life ---- */

static struct ready_input_bus *open_bus(const char *name) {
    int fd = -1;
    errno = EINVAL;
    if (!strncmp(name, "shm:", 4)) fd = shm_open(name + 4, O_RDWR);
    else if (!strncmp(name, "file:", 5)) fd = open(name + 5, O_RDWR | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat info;
    struct ready_input_bus *bus = MAP_FAILED;
    if (!fstat(fd, &info) && info.st_size >= (off_t)sizeof(*bus))
        bus = mmap(NULL, sizeof(*bus), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (bus == MAP_FAILED) { errno = EINVAL; return NULL; }
    if (ready_input_bus_valid(bus) && atomic_load(&bus->owner_pid)) return bus;
    munmap(bus, sizeof(*bus));
    errno = ENXIO;
    return NULL;
}

static int listen_at(const char *path) {
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if (strlcpy(address.sun_path, path, sizeof(address.sun_path)) >= sizeof(address.sun_path)) { errno = ENAMETOOLONG; return -1; }
    address.sun_len = (uint8_t)SUN_LEN(&address);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    bool bound = !fcntl(fd, F_SETFD, FD_CLOEXEC) && !fcntl(fd, F_SETFL, O_NONBLOCK) &&
                 !bind(fd, (struct sockaddr *)&address, address.sun_len);
    if (bound && !chmod(path, 0600) && !listen(fd, CLIENTS)) return fd;
    int error = errno;
    if (bound) unlink(path);
    close(fd);
    errno = error;
    return -1;
}

static void dispose(ready_input_socket *socket) {
    int error = errno;
    if (socket->listener >= 0) { close(socket->listener); unlink(socket->path); }
    for (int i = 0; i < 2; i++) if (socket->wake[i] >= 0) close(socket->wake[i]);
    if (socket->bus) munmap(socket->bus, sizeof(*socket->bus));
    if (socket->direct) { munmap(socket->direct, READY_DIRECT_BYTES); unlink(socket->direct_path); }
    free(socket);
    errno = error;
}

static void halt(ready_input_socket *socket, bool reading) {
    atomic_store(&socket->stopped, true);
    poke(socket);
    atomic_fetch_add(&socket->bus->activity, 1); /* one harmless extra activity for the others */
    ready_bus_wake(&socket->bus->activity);
    pthread_join(socket->sender, NULL);
    if (reading) pthread_join(socket->reader, NULL);
}

ready_input_socket *ready_input_socket_start(const char *bus, const char *path) {
    ready_input_socket *socket = calloc(1, sizeof(*socket));
    if (!socket) return NULL;
    socket->listener = socket->wake[0] = socket->wake[1] = -1;
    socket->lock = OS_UNFAIR_LOCK_INIT;
    for (int i = 0; i < CLIENTS; i++) socket->clients[i].fd = -1;
    strlcpy(socket->path, path, sizeof(socket->path));
    milliseconds(1); /* reads the time base before there are threads */
    if (!(socket->bus = open_bus(bus)) || pipe(socket->wake)) { dispose(socket); return NULL; }
    for (int i = 0; i < 2; i++) { fcntl(socket->wake[i], F_SETFD, FD_CLOEXEC); fcntl(socket->wake[i], F_SETFL, O_NONBLOCK); }
    if ((socket->listener = listen_at(path)) < 0) { dispose(socket); return NULL; }
    direct_open(socket);
    socket->direct_lock = OS_UNFAIR_LOCK_INIT;
    strlcpy(socket->bus_name, bus, sizeof(socket->bus_name));
    if ((errno = pthread_create(&socket->sender, NULL, sender_main, socket))) { dispose(socket); return NULL; }
    int error = pthread_create(&socket->reader, NULL, reader_main, socket);
    if (error) { halt(socket, false); errno = error; dispose(socket); return NULL; }
    if (socket->direct) {
        os_unfair_lock_lock(&mirrors_lock);
        for (int m = 0; m < MIRRORS; m++) if (!mirrors[m]) { mirrors[m] = socket; break; }
        os_unfair_lock_unlock(&mirrors_lock);
    }
    return socket;
}

void ready_input_socket_stop(ready_input_socket *socket) {
    if (!socket) return;
    os_unfair_lock_lock(&mirrors_lock);
    for (int m = 0; m < MIRRORS; m++) if (mirrors[m] == socket) mirrors[m] = NULL;
    os_unfair_lock_unlock(&mirrors_lock);
    halt(socket, true);
    for (int i = 0; i < CLIENTS; i++) if (socket->clients[i].fd >= 0) drop(socket, &socket->clients[i]);
    dispose(socket);
}

int ready_input_socket_clients(ready_input_socket *socket) {
    int count = 0;
    os_unfair_lock_lock(&socket->lock);
    for (int i = 0; i < CLIENTS; i++) count += socket->clients[i].fd >= 0 && socket->clients[i].greeted;
    os_unfair_lock_unlock(&socket->lock);
    return count;
}
