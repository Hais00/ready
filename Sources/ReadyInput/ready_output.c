// SPDX-License-Identifier: GPL-3.0-only
/* Rumble, lights and trigger effects. One thread, one report in flight for each
 * controller: while a slow Bluetooth write runs, newer requests replace each
 * other and only the last one is sent. The HID thread never waits for this. */
#include "ready_service_private.h"

#include <mach/mach_time.h>

#define MS(ms) (mach_ticks_per_ms() * (ms))

static uint64_t mach_ticks_per_ms(void) {
    static uint64_t ticks;
    if (!ticks) {
        mach_timebase_info_data_t base;
        mach_timebase_info(&base);
        ticks = 1000000ull * base.denom / base.numer;
    }
    return ticks;
}

void ready_output_wake(ready_input_service *service) {
    struct ready_input_bus *bus = service->bus;
    atomic_fetch_add_explicit(&bus->feedback_activity, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&bus->feedback_waiters, memory_order_seq_cst)) ready_bus_wake(&bus->feedback_activity);
}

static uint16_t scale(uint16_t value, float factor) { return (uint16_t)((float)value * factor + 0.5f); }

static void rest(struct ready_input_feedback *f, const ready_controller_config *config, int pad) {
    /* Bars of the DualSense as the console lights them for players 1 to 4. */
    static const uint8_t players[READY_INPUT_PADS] = { 0x04, 0x0a, 0x15, 0x1b };
    memset(f, 0, sizeof(*f));
    f->red = config->lightbar[0]; f->green = config->lightbar[1]; f->blue = config->lightbar[2];
    f->player_leds = pad >= 0 ? players[pad] : 0;
}

static void overlay(struct ready_input_feedback *f, const struct ready_input_feedback *from,
                    const ready_controller_config *config, bool game) {
    uint32_t valid = from->valid;
    if (valid & READY_FEEDBACK_RUMBLE) { f->low_motor = scale(from->low_motor, config->rumble); f->high_motor = scale(from->high_motor, config->rumble); }
    if (valid & READY_FEEDBACK_TRIGGER_RUMBLE) {
        f->left_trigger_motor = scale(from->left_trigger_motor, config->rumble);
        f->right_trigger_motor = scale(from->right_trigger_motor, config->rumble);
    }
    if (config->adaptive_triggers || !game) {
        if (valid & READY_FEEDBACK_LEFT_TRIGGER) memcpy(f->left_trigger, from->left_trigger, 11);
        if (valid & READY_FEEDBACK_RIGHT_TRIGGER) memcpy(f->right_trigger, from->right_trigger, 11);
    }
    if (valid & READY_FEEDBACK_LIGHTBAR && (config->lightbar_from_game || !game)) {
        f->red = from->red; f->green = from->green; f->blue = from->blue;
    }
    if (valid & READY_FEEDBACK_PLAYER_LEDS) f->player_leds = from->player_leds;
    if (valid & READY_FEEDBACK_MUTE_LED) { f->mute_led = from->mute_led; f->valid |= READY_FEEDBACK_MUTE_LED; }
}

static bool acts(const struct ready_input_feedback *f) {
    return f->low_motor || f->high_motor || f->left_trigger_motor || f->right_trigger_motor ||
           f->left_trigger[0] || f->right_trigger[0];
}

/* A game that died leaves its last request in the bus. Its life is seen from the
 * reports it takes: 2 seconds without one while new ones arrive, and the pad goes
 * quiet until the game reads or writes again. */
static bool stale(ready_device *device, const struct ready_input_pad *slot, uint32_t feedback, uint64_t now) {
    uint32_t consumed = atomic_load_explicit(&slot->consumed_report, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&slot->head, memory_order_relaxed);
    if (!device->watched_time || consumed != device->watched_consumed || feedback != device->watched_feedback) {
        device->watched_consumed = consumed;
        device->watched_feedback = feedback;
        device->watched_head = head;
        device->watched_time = now;
        device->watched_stale = false;
    } else if (now - device->watched_time > MS(2000) && head - device->watched_head >= 8) {
        device->watched_stale = true;
    }
    return device->watched_stale;
}

IOReturn ready_device_output(ready_device *device, const uint8_t *data, size_t size) {
    if (device->link.path) return ready_link_output(&device->link, data, size);
    if (device->operations && device->operations->output) return device->operations->output(device->operations_context, data, size);
    return device->synthetic ? kIOReturnSuccess : kIOReturnNotOpen;
}

/* The last word belongs to ready_output_quiet: once it has the lock, nothing of
 * the game can follow it, however late this thread arrives. */
static bool send(ready_device *device, const struct ready_input_feedback *feedback, bool last) {
    uint8_t report[READY_OUTPUT_SIZE];
    bool sent = true;
    pthread_mutex_lock(&device->io);
    if (last || !atomic_load(&device->quiet)) {
        size_t size = ready_output_report(&device->decoder, &device->output_state, feedback, report);
        if (size && ready_device_output(device, report, size)) {
            device->output_state.setup = true;       /* also what goes only in the first report */
            sent = false;
        }
    }
    pthread_mutex_unlock(&device->io);
    return sent;
}

/* Returns when to look again, in mach time from now; 0 = only when something changes. */
static uint64_t update(ready_device *device, uint64_t now) {
    ready_input_service *service = device->service;
    if (!atomic_load(&device->ready) || atomic_load(&device->quiet) || atomic_load(&device->absent) || atomic_load(&device->handshaking)) return 0;
    if (!ready_output_takes(&device->decoder)) return 0;
    struct ready_input_feedback want, local, game = {0};
    pthread_mutex_lock(&service->lock);
    ready_controller_config config = device->config;
    local = device->local_feedback;
    pthread_mutex_unlock(&service->lock);

    int pad = atomic_load(&device->pad);
    rest(&want, &config, pad);
    uint64_t again = 0;
    bool use_game = false;
    if (pad >= 0 && !atomic_load(&service->interface_active)) {
        uint32_t sequence = 0;
        struct ready_input_pad *slot = &service->bus->pads[pad];
        if (!ready_input_feedback_read(slot, &game, &sequence)) return MS(1); /* a writer is in the middle */
        bool dead = stale(device, slot, sequence, now);
        use_game = game.valid && !dead;
        if (acts(&game)) again = MS(500);
    }
    if (use_game) overlay(&want, &game, &config, true);
    else overlay(&want, &local, &config, false);

    if (atomic_exchange(&device->forget, false)) {
        device->sent_valid = false;
        device->retry_ms = 0;
        pthread_mutex_lock(&device->io);
        device->output_state.setup = true;
        pthread_mutex_unlock(&device->io);
    }
    /* A Switch pad lets its motors fade: they have to be fed. */
    bool feed = device->decoder.switch_pro && (want.low_motor || want.high_motor);
    if (feed && (!again || again > MS(50))) again = MS(50);
    if (device->sent_valid && !memcmp(&want, &device->sent, sizeof(want))) {
        if (!feed) return again;
        uint64_t age = now - device->sent_time;
        if (age < MS(45)) return MS(50) - age;
    }
    if (device->retry_ms && now < device->retry_time) return device->retry_time - now;
    /* The radio is shared with the input: no more than one write every 8 ms. */
    uint64_t gap = MS(device->decoder.switch_pro ? 30 : device->decoder.transport == READY_TRANSPORT_BLUETOOTH ? 8 : 2);
    if (device->sent_valid && now - device->sent_time < gap) return gap - (now - device->sent_time);
    if (!send(device, &want, false)) {
        /* Not sent is not done: a lost "stop" would leave the motors on. */
        device->retry_ms = device->retry_ms ? device->retry_ms * 2 : 10;
        if (device->retry_ms > 500) device->retry_ms = 500;
        device->retry_time = now + MS(device->retry_ms);
        return MS(device->retry_ms);
    }
    device->retry_ms = 0;
    device->sent = want;
    device->sent_valid = true;
    device->sent_time = now;
    return again;
}

void ready_output_quiet(ready_device *device) {
    if (atomic_exchange(&device->quiet, true) || !atomic_load(&device->ready)) return;
    struct ready_input_feedback off = { .valid = READY_FEEDBACK_MUTE_LED };
    for (int attempt = 0; attempt < 3 && !send(device, &off, true); attempt++) {}
}

void *ready_output_main(void *context) {
    ready_input_service *service = context;
    struct ready_input_bus *bus = service->bus;
    pthread_setname_np("ready.input.output");
    while (!atomic_load(&service->stopping)) {
        uint32_t word = atomic_load_explicit(&bus->feedback_activity, memory_order_seq_cst);
        uint64_t next = 0;
        for (int i = 0; i < READY_DEVICES; i++) {
            pthread_mutex_lock(&service->lock);
            ready_device *device = service->devices[i];
            if (device) atomic_fetch_add(&device->references, 1);
            pthread_mutex_unlock(&service->lock);
            if (!device) continue;
            uint64_t again = update(device, mach_absolute_time());
            if (again && (!next || again < next)) next = again;
            ready_device_release(device);
        }
        atomic_fetch_add_explicit(&bus->feedback_waiters, 1, memory_order_seq_cst);
        if (!atomic_load(&service->stopping))
            ready_wait(&bus->feedback_activity, word, next ? next * 1000000ull / mach_ticks_per_ms() : 0, true);
        atomic_fetch_sub_explicit(&bus->feedback_waiters, 1, memory_order_seq_cst);
    }
    return NULL;
}
