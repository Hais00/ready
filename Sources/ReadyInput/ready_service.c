// SPDX-License-Identifier: GPL-3.0-only
/* The HID thread, the report path and the public functions of the service. */
#include "ready_service_private.h"
#include "ready_input_socket.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double ticks_to_us(double ticks) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    return ticks * base.numer / base.denom / 1000.0;
}
static uint64_t us_to_ticks(double us) { return (uint64_t)(us / ticks_to_us(1.0)); }

bool ready_thread_realtime(void) {
    thread_time_constraint_policy_data_t policy = {
        .period = 0,                                /* reports come when they come */
        .computation = (uint32_t)us_to_ticks(100),
        .constraint = (uint32_t)us_to_ticks(500),
        .preemptible = 1,
    };
    thread_port_t thread = pthread_mach_thread_np(pthread_self());
    return thread_policy_set(thread, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&policy,
                             THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
}

/* ---- Configuration ---- */

void ready_controller_config_default(ready_controller_config *config) {
    memset(config, 0, sizeof(*config));
    config->identity = READY_IDENTITY_XBOX360;
    ready_stick_settings_default(&config->left);
    ready_stick_settings_default(&config->right);
    config->trigger_range[0] = config->trigger_range[1] = 1.0f;
    for (int i = 0; i < 32; i++) config->remap[i] = (uint8_t)i;
    config->rumble = 1.0f;
    config->adaptive_triggers = config->lightbar_from_game = config->motion = config->touchpad = true;
    config->lightbar[2] = 64;
}

static float clamp(float value, float low, float high, float otherwise) {
    if (!isfinite(value)) return otherwise;
    return value < low ? low : value > high ? high : value;
}

static void normalize(ready_controller_config *config) {
    if (config->identity > READY_IDENTITY_DUALSENSE) config->identity = READY_IDENTITY_XBOX360;
    ready_stick_settings_normalize(&config->left);
    ready_stick_settings_normalize(&config->right);
    for (int i = 0; i < 2; i++) {
        config->trigger_deadzone[i] = clamp(config->trigger_deadzone[i], 0, 0.95f, 0);
        config->trigger_range[i] = clamp(config->trigger_range[i], config->trigger_deadzone[i] + 0.01f, 1, 1);
    }
    for (int i = 0; i < 32; i++) if (config->remap[i] > 31) config->remap[i] = 255;
    config->rumble = clamp(config->rumble, 0, 1, 1);
}

/* ---- Calls into the HID thread ---- */

void ready_hid_call(ready_input_service *service, void (*function)(void *), void *argument) {
    if (pthread_equal(pthread_self(), service->hid_thread)) { function(argument); return; }
    ready_call call = { .function = function, .argument = argument, .done = dispatch_semaphore_create(0) };
    call.next = atomic_load_explicit(&service->calls, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&service->calls, &call.next, &call,
                                                  memory_order_release, memory_order_relaxed)) {}
    CFRunLoopSourceSignal(service->hid_source);
    CFRunLoopWakeUp(service->hid_loop);
    dispatch_semaphore_wait(call.done, DISPATCH_TIME_FOREVER);
    dispatch_release(call.done);
}

static void drain_synthetic(ready_device *device) {
    ready_synthetic *synthetic = device->synthetic;
    uint32_t tail = atomic_load_explicit(&synthetic->tail, memory_order_relaxed);
    while (tail != atomic_load_explicit(&synthetic->head, memory_order_acquire)) {
        ready_synthetic_report *report = &synthetic->ring[tail % READY_SYNTHETIC_RING];
        ready_hid_report(device, report->data, report->size, report->time);
        atomic_store_explicit(&synthetic->tail, ++tail, memory_order_release);
    }
}

static void hid_perform(void *context) {
    ready_input_service *service = context;
    /* Reports first: they wait less than the calls can. */
    for (int i = 0; i < READY_DEVICES; i++)
        if (service->hid_devices[i] && service->hid_devices[i]->synthetic) drain_synthetic(service->hid_devices[i]);
    ready_call *call = atomic_exchange_explicit(&service->calls, NULL, memory_order_acquire), *ordered = NULL;
    while (call) { ready_call *next = call->next; call->next = ordered; ordered = call; call = next; }
    while (ordered) {
        ready_call *next = ordered->next;           /* the caller's stack may go away once signalled */
        ordered->function(ordered->argument);
        dispatch_semaphore_signal(ordered->done);
        ordered = next;
    }
}

static void *hid_main(void *context) {
    ready_input_service *service = context;
    pthread_setname_np("ready.input.hid");
    ready_thread_realtime();
    service->hid_loop = CFRunLoopGetCurrent();
    CFRunLoopAddSource(service->hid_loop, service->hid_source, kCFRunLoopDefaultMode);
    dispatch_semaphore_signal(service->started);
    while (!atomic_load(&service->stopping)) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1e10, false);
    return NULL;
}

/* ---- Events for the launcher ---- */

void ready_event_signal(ready_input_service *service) {
    atomic_fetch_add_explicit(&service->event_word, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&service->event_waiters, memory_order_seq_cst)) ready_wake(&service->event_word);
}

void ready_controllers_changed(ready_input_service *service) {
    atomic_store(&service->controllers_changed, true);
    ready_event_signal(service);
}

static void push_event(ready_device *device) {
    ready_input_service *service = device->service;
    uint32_t head = atomic_load_explicit(&service->event_head, memory_order_relaxed);
    if (head - atomic_load_explicit(&service->event_tail, memory_order_acquire) < READY_EVENT_RING) {
        service->events[head % READY_EVENT_RING] = (ready_event){ device->id, device->state };
        atomic_store_explicit(&service->event_head, head + 1, memory_order_release);
    } else {
        atomic_store(&service->events_lost, true);  /* the reader then asks for the latest state */
    }
    ready_event_signal(service);
}

static void *event_main(void *context) {
    ready_input_service *service = context;
    pthread_setname_np("ready.input.events");
    uint64_t settings_time = 0;
    while (!atomic_load(&service->stopping)) {
        uint32_t word = atomic_load(&service->event_word);
        bool later = false;
        if (atomic_exchange(&service->controllers_changed, false) && service->callback)
            service->callback(service->context, READY_EVENT_CONTROLLERS, 0, NULL);
        uint32_t tail = atomic_load_explicit(&service->event_tail, memory_order_relaxed);
        while (tail != atomic_load_explicit(&service->event_head, memory_order_acquire)) {
            ready_event event = service->events[tail % READY_EVENT_RING];
            atomic_store_explicit(&service->event_tail, ++tail, memory_order_release);
            if (service->callback) service->callback(service->context, READY_EVENT_INPUT, event.controller, &event.state);
        }
        bool lost = atomic_exchange(&service->events_lost, false);
        bool due = ticks_to_us((double)(mach_absolute_time() - settings_time)) > 1e6;
        for (int i = 0; i < READY_DEVICES; i++) {
            pthread_mutex_lock(&service->lock);
            ready_device *device = service->devices[i];
            uint64_t id = device && !device->standby ? device->id : 0;
            bool changed = id && atomic_load(&device->settings_changed);
            if (changed && due) atomic_store(&device->settings_changed, false);
            pthread_mutex_unlock(&service->lock);
            if (!id) continue;
            struct ready_input_state state;
            if (lost && service->callback && ready_input_service_latest(service, id, &state, NULL))
                service->callback(service->context, READY_EVENT_INPUT, id, &state);
            if (changed && due && service->callback) {
                settings_time = mach_absolute_time();
                service->callback(service->context, READY_EVENT_SETTINGS, id, NULL);
            } else if (changed) later = true;       /* the learned range grows by steps: once a second */
        }
        atomic_fetch_add_explicit(&service->event_waiters, 1, memory_order_seq_cst);
        if (!atomic_load(&service->stopping))
            ready_wait(&service->event_word, word, later ? 1000000000ull : 0, false);
        atomic_fetch_sub_explicit(&service->event_waiters, 1, memory_order_seq_cst);
    }
    return NULL;
}

/* ---- Report path: HID thread only, no lock, no allocation ---- */

static void latest_store(ready_latest *latest, const struct ready_input_state *state, const float raw[4]) {
    uint64_t words[10];
    memcpy(words, state, sizeof(*state));
    memcpy(words + 8, raw, 4 * sizeof(float));
    uint32_t sequence = atomic_load_explicit(&latest->sequence, memory_order_relaxed);
    atomic_store_explicit(&latest->sequence, sequence + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    for (int i = 0; i < 10; i++) atomic_store_explicit(&latest->words[i], words[i], memory_order_relaxed);
    atomic_store_explicit(&latest->sequence, sequence + 2, memory_order_release);
}

static bool latest_load(ready_latest *latest, struct ready_input_state *state, float raw[4]) {
    uint64_t words[10];
    for (;;) {
        uint32_t sequence = atomic_load_explicit(&latest->sequence, memory_order_acquire);
        if (!sequence) return false;
        if (sequence & 1) continue;
        for (int i = 0; i < 10; i++) words[i] = atomic_load_explicit(&latest->words[i], memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&latest->sequence, memory_order_relaxed) == sequence) break;
    }
    if (state) memcpy(state, words, sizeof(*state));
    if (raw) memcpy(raw, words + 8, 4 * sizeof(float));
    return true;
}

static int16_t stick_value(float value) {
    if (!(value > -1.0f)) return value <= -1.0f ? -32767 : 0; /* and not-a-number */
    return value >= 1.0f ? 32767 : (int16_t)lrintf(value * 32767.0f);
}

static uint16_t trigger_value(uint16_t value, float deadzone, float range) {
    float travel = ((float)value / 65535.0f - deadzone) / (range - deadzone);
    return travel <= 0 ? 0 : travel >= 1 ? 65535 : (uint16_t)lrintf(travel * 65535.0f);
}

static double interval_of(const ready_device *device);

/* Microseconds since the sample the sticks processed last: by the pad's own clock when it
 * has one (Sony), else by the arrival of the reports; for the filter timer, which repeats a
 * report, the time that really passed. The sticks work in time (ready_stick.c). */
static float stick_interval(ready_device *device) {
    const ready_raw *raw = &device->decoder.raw;
    const uint64_t now = mach_absolute_time(), arrival = device->state.arrival_time;
    double us = interval_of(device);
    if (arrival != device->stick_arrival) {
        uint32_t step = raw->sensor_time - device->stick_sensor;
        if (raw->sensor_time && device->stick_sensor && step >= 100 && step <= 50000) us = step;
        else if (device->stick_arrival && arrival > device->stick_arrival) us = ticks_to_us((double)(arrival - device->stick_arrival));
    } else if (device->stick_time && now > device->stick_time) {
        us = ticks_to_us((double)(now - device->stick_time));
    }
    device->stick_arrival = arrival;
    device->stick_sensor = raw->sensor_time;
    device->stick_time = now;
    return (float)us;
}

static void process(ready_device *device) {
    const ready_controller_config *config = &device->active;
    const ready_raw *raw = &device->decoder.raw;
    struct ready_input_state *state = &device->state;
    float out[4];
    const float interval = stick_interval(device);
    for (int i = 0; i < 2; i++) {
        ready_stick_set_interval(device->sticks[i], interval);
        const float *in = raw->stick + 2 * i;
        /* A capture needs its samples in raw mode too. */
        if (!config->raw || device->capturing[i]) ready_stick_process(device->sticks[i], in[0], in[1], &out[2 * i], &out[2 * i + 1]);
        if (config->raw) {
            out[2 * i] = (in[0] - 128.0f) / 127.0f;
            out[2 * i + 1] = (128.0f - in[1]) / 127.0f;
        }
        if (ready_stick_take_dirty(device->sticks[i]) &&
            !atomic_exchange_explicit(&device->settings_changed, true, memory_order_relaxed))
            ready_event_signal(device->service);
    }
    if (device->filtered) {
        device->moving = false;
        for (int i = 0; i < 4; i++) {
            if (fabsf(out[i] - device->output[i]) > 0.000002f) device->moving = true;
            device->output[i] = out[i];
        }
    }
    state->lx = stick_value(out[0]); state->ly = stick_value(out[1]);
    state->rx = stick_value(out[2]); state->ry = stick_value(out[3]);
    if (config->raw) {
        state->lt = raw->trigger[0];
        state->rt = raw->trigger[1];
    } else {
        state->lt = trigger_value(raw->trigger[0], config->trigger_deadzone[0], config->trigger_range[0]);
        state->rt = trigger_value(raw->trigger[1], config->trigger_deadzone[1], config->trigger_range[1]);
    }
    if (device->identity_remap) {
        state->buttons = raw->buttons;
    } else {
        uint32_t pressed = raw->buttons, mapped = 0;
        while (pressed) {
            int bit = __builtin_ctz(pressed);
            pressed &= pressed - 1;
            if (config->remap[bit] < 32) mapped |= 1u << config->remap[bit];
        }
        state->buttons = mapped;
    }
    for (int i = 0; i < 3; i++) {
        state->gyro[i] = config->motion ? raw->gyro[i] : 0;
        state->accel[i] = config->motion ? raw->accel[i] : 0;
    }
    state->sensor_time = raw->sensor_time;
    state->touch[0] = config->touchpad ? raw->touch[0] : raw->touch[0] & ~READY_TOUCH_ACTIVE;
    state->touch[1] = config->touchpad ? raw->touch[1] : raw->touch[1] & ~READY_TOUCH_ACTIVE;
    state->battery = raw->battery;
    state->charging = raw->charging;
}

static void publish(ready_device *device, struct ready_input_state *state) {
    struct ready_input_bus *bus = device->service->bus;
    int pad = atomic_load_explicit(&device->pad, memory_order_relaxed);
    if (pad < 0) return;
    state->publish_time = mach_absolute_time();
    if (ready_input_publish(bus, (unsigned)pad, state)) ready_bus_wake(&bus->activity);
    /* The page of Ready's XInput for the Linux Wine, from this thread: no wake of the socket's sender. */
    ready_input_socket_mirror(device->service->bus_path, (unsigned)pad, state);
}

/* What a game sees while it must not see the player. */
static void publish_neutral(ready_device *device) {
    struct ready_input_state neutral = device->state;
    neutral.buttons = 0;
    neutral.lx = neutral.ly = neutral.rx = neutral.ry = 0;
    neutral.lt = neutral.rt = 0;
    memset(neutral.gyro, 0, sizeof(neutral.gyro));
    neutral.touch[0] &= ~READY_TOUCH_ACTIVE;
    neutral.touch[1] &= ~READY_TOUCH_ACTIVE;
    publish(device, &neutral);
}

static void publish_state(ready_device *device) {
    if (!device->held) { publish(device, &device->state); return; }
    device->held &= device->state.buttons;
    struct ready_input_state state = device->state;
    state.buttons &= ~device->held;
    publish(device, &state);
}

static void notify_interface(ready_device *device, bool active) {
    const struct ready_input_state *state = &device->state;
    uint32_t mask = active ? ~0u : READY_BUTTON_GUIDE;
    bool changed = ((state->buttons ^ device->interface_buttons) & mask) != 0;
    if (active) {
        const int16_t axes[4] = { state->lx, state->ly, state->rx, state->ry };
        for (int i = 0; i < 4; i++) {
            int before = device->interface_axes[i];
            /* Steps of 3%: enough to navigate, and noise does not wake the launcher. */
            if (abs(axes[i] - before) > 1000 || (!axes[i] && before)) changed = true;
        }
        if (changed) memcpy(device->interface_axes, axes, sizeof(axes));
    }
    device->interface_buttons = state->buttons;
    if (changed) push_event(device);
}

static void add(_Atomic uint64_t *value, uint64_t amount) {
    atomic_store_explicit(value, atomic_load_explicit(value, memory_order_relaxed) + amount, memory_order_relaxed);
}
static void peak(_Atomic uint64_t *value, uint64_t sample) {
    if (sample > atomic_load_explicit(value, memory_order_relaxed)) atomic_store_explicit(value, sample, memory_order_relaxed);
}

static void measure(ready_device *device, uint64_t time, uint64_t start, uint64_t end) {
    ready_statistics *s = &device->statistics;
    uint64_t hid = start > time ? start - time : 0;
    add(&s->count, 1);
    add(&s->hid_sum, hid); peak(&s->hid_peak, hid);
    add(&s->process_sum, end - start); peak(&s->process_peak, end - start);
    if (device->last_time && time > device->last_time) {
        uint64_t interval = time - device->last_time;
        add(&s->interval_count, 1);
        add(&s->interval_sum, interval); peak(&s->interval_peak, interval);
        /* Also without filters: the sticks of a pad without its own clock use it. */
        if (ticks_to_us((double)interval) < 40000)
            device->usual_interval += ((float)interval - device->usual_interval) / (device->usual_interval > 0 ? 8 : 1);
    }
    device->last_time = time;
    if (!device->window_start) { device->window_start = time; device->window_count = 0; }
    else if (time > device->window_start) {
        device->window_count++;
        double elapsed = ticks_to_us((double)(time - device->window_start));
        if (elapsed >= 500000) {
            float rate = (float)(device->window_count * 1e6 / elapsed);
            uint32_t bits;
            memcpy(&bits, &rate, 4);
            atomic_store_explicit(&s->rate_bits, bits, memory_order_relaxed);
            device->window_start = time;
            device->window_count = 0;
        }
    }
    int pad = atomic_load_explicit(&device->pad, memory_order_relaxed);
    if (pad < 0) return;
    struct ready_input_pad *slot = &device->service->bus->pads[pad];
    uint32_t report = atomic_load_explicit(&slot->consumed_report, memory_order_acquire);
    if (report == device->consumed_seen || !report) return;
    device->consumed_seen = report;
    uint64_t consumed = atomic_load_explicit(&slot->consumed_time, memory_order_relaxed);
    struct ready_input_state state;
    if (!ready_input_read(slot, report, &state) || consumed < state.publish_time) return;
    add(&s->consume_count, 1);
    add(&s->consume_sum, consumed - state.publish_time); peak(&s->consume_peak, consumed - state.publish_time);
}

static void publish_result(ready_device *device) {
    bool active = atomic_load_explicit(&device->service->interface_active, memory_order_relaxed);
    if (!active) publish_state(device);             /* the game first */
    latest_store(&device->latest, &device->state, device->decoder.raw.stick);
    notify_interface(device, active);
}

static void clear_feedback(struct ready_input_bus *bus, struct ready_input_pad *slot) {
    uint32_t locked = ready_input_feedback_begin(slot, 100000);
    memset(&slot->feedback, 0, sizeof(slot->feedback));
    if (ready_input_feedback_end(bus, slot, locked)) ready_bus_wake(&bus->feedback_activity);
}

static void slot_close(ready_input_service *service, int pad) {
    struct ready_input_pad *slot = &service->bus->pads[pad];
    atomic_store_explicit(&slot->connected, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&slot->generation, 1, memory_order_release);
    /* The next pad here must not start with the rumble of this one. Consumers check the
     * generation before they write, so nothing of the old one follows. */
    clear_feedback(service->bus, slot);
    ready_bus_signal(service->bus);
}

static void slot_open(ready_device *device, int pad) {
    struct ready_input_pad *slot = &device->service->bus->pads[pad];
    atomic_store_explicit(&device->pad, pad, memory_order_relaxed);
    device->consumed_seen = atomic_load(&slot->consumed_report);
    atomic_store_explicit(&slot->identity, device->active.identity, memory_order_relaxed);
    atomic_store_explicit(&slot->capabilities, ready_decoder_capabilities(&device->decoder), memory_order_relaxed);
    /* The first state a consumer can read already belongs to this controller. */
    if (atomic_load(&device->service->interface_active)) publish_neutral(device); else publish_state(device);
    atomic_store_explicit(&slot->connected, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&slot->generation, 1, memory_order_release);
    ready_bus_signal(device->service->bus);
}

/* Player one is the first pad there is: games look at slot 0 first, some only there. */
static void slots_fill(ready_input_service *service) {
    for (;;) {
        bool used[READY_INPUT_PADS] = {0};
        ready_device *waiting = NULL;
        for (int i = 0; i < READY_DEVICES; i++) {
            ready_device *device = service->hid_devices[i];
            if (!device) continue;
            int pad = atomic_load(&device->pad);
            if (pad >= 0) used[pad] = true;
            else if (!atomic_load(&device->absent) && (!waiting || device->link_id < waiting->link_id)) waiting = device;
        }
        int slot = 0;
        while (slot < (int)READY_INPUT_PADS && used[slot]) slot++;
        if (!waiting || slot == (int)READY_INPUT_PADS) return;
        slot_open(waiting, slot);
    }
}

static void slot_release(ready_device *device) {
    int pad = atomic_load(&device->pad);
    if (pad < 0) return;
    publish_neutral(device);
    atomic_store(&device->pad, -1);
    slot_close(device->service, pad);
}

/* ---- What a filter still owes after the last report ---- */

/* A stage with memory goes on after the last report: smoothing and the angular filter
 * catch up, the bidirectional and return corrections go back to the measured position. */
static bool remembers(const ready_stick_settings *s) {
    return s->smoothing || s->angular_filter || s->bidirectional || s->bidirectional_angular || s->return_aggressiveness != 0.0f;
}
static bool filters(const ready_controller_config *config) {
    return !config->raw && (remembers(&config->left) || remembers(&config->right));
}

static double interval_of(const ready_device *device) {
    if (device->usual_interval <= 0) return 4000;    /* not measured yet */
    double us = ticks_to_us((double)device->usual_interval);
    return us < 1000 ? 1000 : us > 16000 ? 16000 : us;
}

static void timer_start(ready_device *device) {
    if (device->timer_set || !device->timer) return;
    device->timer_set = true;
    /* Later than the next report, if there is one. */
    CFRunLoopTimerSetNextFireDate(device->timer, CFAbsoluteTimeGetCurrent() + interval_of(device) * 1.5e-6);
}

static void timer_stop(ready_device *device) {
    if (!device->timer_set) return;
    device->timer_set = false;
    CFRunLoopTimerSetNextFireDate(device->timer, CFAbsoluteTimeGetCurrent() + 1e9);
}

static void timer_fired(CFRunLoopTimerRef timer, void *context) {
    ready_device *device = context;
    if (!device->timer_set) return;
    uint64_t now = mach_absolute_time();
    double interval = interval_of(device), silence = ticks_to_us((double)(now - device->last_time));
    double next = interval;
    if (silence < interval * 1.4) {
        next = interval * 1.5 - silence;             /* reports are coming: nothing to do for them */
    } else if (!device->capturing[0] && !device->capturing[1]) {
        struct ready_input_state before = device->state;
        process(device);
        if (before.lx != device->state.lx || before.ly != device->state.ly || before.rx != device->state.rx || before.ry != device->state.ry) {
            device->state.arrival_time = now;
            publish_result(device);
        }
    }
    if (device->moving) CFRunLoopTimerSetNextFireDate(timer, CFAbsoluteTimeGetCurrent() + next * 1e-6);
    else timer_stop(device);
}

/* Nobody touches the pad any more, as far as games and the interface can tell:
 * before its link closes, or when it stops reporting for good. */
static void hid_rest(ready_device *device) {
    ready_raw *raw = &device->decoder.raw;
    timer_stop(device);
    for (int i = 0; i < 4; i++) raw->stick[i] = 128.0f;
    raw->buttons = 0;
    raw->trigger[0] = raw->trigger[1] = 0;
    raw->touch[0] &= ~READY_TOUCH_ACTIVE;
    raw->touch[1] &= ~READY_TOUCH_ACTIVE;
    memset(raw->gyro, 0, sizeof(raw->gyro));
    /* Empties the filters, or the next report would still carry the old position. */
    if (device->filtered && !device->capturing[0] && !device->capturing[1]) {
        ready_stick_settings settings[2];
        for (int i = 0; i < 2; i++) {
            ready_stick_export(device->sticks[i], &settings[i]);
            if (settings[i].center_calibrated) { raw->stick[2 * i] = settings[i].center_x; raw->stick[2 * i + 1] = settings[i].center_y; }
        }
        for (int n = 0; n < 1000; n++) { process(device); if (!device->moving) break; }
    }
    struct ready_input_state *state = &device->state;
    state->buttons = 0;
    state->lx = state->ly = state->rx = state->ry = 0;
    state->lt = state->rt = 0;
    memset(state->gyro, 0, sizeof(state->gyro));
    state->touch[0] &= ~READY_TOUCH_ACTIVE;
    state->touch[1] &= ~READY_TOUCH_ACTIVE;
    device->held = 0;
    state->arrival_time = mach_absolute_time();
    publish_result(device);
}

/* Rare things of the report path, out of its way. */
static __attribute__((noinline)) void report_not_input(ready_device *device, ready_report_result result) {
    ready_input_service *service = device->service;
    if (result == READY_REPORT_ABSENT) {
        atomic_store(&device->decoded, true);
        if (atomic_exchange(&device->absent, true)) return;
        hid_rest(device);
        slot_release(device);
        slots_fill(service);                         /* a fifth pad may have been waiting */
        ready_output_wake(service);
        ready_controllers_changed(service);
        return;
    }
    if (result == READY_REPORT_CORRUPT) add(&device->corrupt, 1);
    if (atomic_load_explicit(&device->decoded, memory_order_relaxed)) return;
    if (!atomic_load_explicit(&device->undecoded, memory_order_relaxed)) atomic_store(&device->undecoded_since, mach_absolute_time());
    atomic_fetch_add(&device->undecoded, 1);
}

static __attribute__((noinline)) void report_appeared(ready_device *device) {
    ready_input_service *service = device->service;
    atomic_store(&device->absent, false);
    atomic_store(&device->forget, true);             /* a pad that was off starts with its own lights */
    slots_fill(service);
    ready_output_wake(service);
    ready_controllers_changed(service);
}

void ready_hid_report(ready_device *device, const uint8_t *report, size_t size, uint64_t time) {
    uint64_t start = mach_absolute_time();
    if (!time) time = start;
    ready_report_result result = ready_decoder_input(&device->decoder, report, size);
    if (device->decoder.switch_pro) {
        if (report[0] == 0x21 || report[0] == 0x81) ready_switch_reply(device, report, size);
        if (atomic_load_explicit(&device->handshaking, memory_order_relaxed)) return;
        if (report[0] == 0x81) return;
        device->decoder.raw.sensor_time = (uint32_t)(uint64_t)ticks_to_us((double)time);
    }
    if (result != READY_REPORT_INPUT) { report_not_input(device, result); return; }
    if (!atomic_load_explicit(&device->decoded, memory_order_relaxed)) atomic_store(&device->decoded, true);
    device->state.arrival_time = time;
    process(device);
    if (atomic_load_explicit(&device->absent, memory_order_relaxed)) report_appeared(device);
    publish_result(device);
    uint32_t battery = device->decoder.raw.battery | (uint32_t)device->decoder.raw.charging << 8;
    if (battery != atomic_load_explicit(&device->battery, memory_order_relaxed))
        atomic_store_explicit(&device->battery, battery, memory_order_relaxed);
    measure(device, time, start, mach_absolute_time());
    if (device->filtered && device->moving) timer_start(device);
}

/* ---- Configuration and life of a device, on the HID thread ---- */

static void apply(ready_device *device, const ready_controller_config *config) {
    bool identity = device->active.identity != config->identity;
    device->active = *config;
    device->filtered = filters(config);
    device->identity_remap = true;
    for (int i = 0; i < 32; i++) if (config->remap[i] != i) device->identity_remap = false;
    ready_stick_apply(device->sticks[0], &config->left);
    ready_stick_apply(device->sticks[1], &config->right);
    int pad = atomic_load_explicit(&device->pad, memory_order_relaxed);
    if (identity && pad >= 0) { slot_close(device->service, pad); slot_open(device, pad); }
}

typedef struct { ready_device *device, *other; int pad; const ready_controller_config *config; bool result; } device_call;

static void hid_unschedule(ready_device *device) {
    if (device->scheduled) ready_link_unschedule(&device->link, device, device->service->hid_loop);
    device->scheduled = false;
}

static void hid_schedule(ready_device *device) {
    if (device->scheduled || !device->link.path) return;
    ready_link_schedule(&device->link, device, device->service->hid_loop);
    device->scheduled = true;
}

static void hid_timer(ready_device *device, bool create) {
    if (create && !device->timer) {
        CFRunLoopTimerContext context = { .info = device };
        device->timer = CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 1e9, 1e9, 0, 0, timer_fired, &context);
        if (device->timer) CFRunLoopAddTimer(device->service->hid_loop, device->timer, kCFRunLoopDefaultMode);
    } else if (!create && device->timer) {
        CFRunLoopTimerInvalidate(device->timer);
        CFRelease(device->timer);
        device->timer = NULL;
    }
    device->timer_set = false;
}

static void hid_attach(void *argument) {
    device_call *call = argument;
    ready_device *device = call->device;
    ready_input_service *service = device->service;
    for (int i = 0; i < READY_DEVICES && !call->result; i++)
        if (!service->hid_devices[i]) { service->hid_devices[i] = device; call->result = true; }
    if (!call->result) return;
    apply(device, call->config);
    process(device);
    latest_store(&device->latest, &device->state, device->decoder.raw.stick);
    hid_timer(device, true);
    slots_fill(service);
    hid_schedule(device);
    atomic_store(&device->ready, true);
}

static void hid_configure(void *argument) {
    device_call *call = argument;
    ready_device *device = call->device;
    if (!atomic_load(&device->ready)) return;
    apply(device, call->config);
    process(device);                                /* an idle pad sends nothing: show the effect now */
    publish_result(device);
    if (device->filtered && device->moving) timer_start(device);
}

static void hid_pause(void *argument) {
    ready_device *device = argument;
    hid_unschedule(device);
    if (atomic_load(&device->ready)) hid_rest(device);
    atomic_store(&device->decoded, false);
    atomic_store(&device->undecoded, 0);
}

static void hid_resume(void *argument) {
    ready_device *device = argument;
    if (atomic_load(&device->ready)) hid_schedule(device);
}

static void hid_detach(void *argument) {
    ready_device *device = ((device_call *)argument)->device;
    ready_input_service *service = device->service;
    hid_unschedule(device);
    hid_rest(device);
    hid_timer(device, false);
    atomic_store(&device->ready, false);
    for (int i = 0; i < READY_DEVICES; i++) if (service->hid_devices[i] == device) service->hid_devices[i] = NULL;
    for (int i = 0; i < 2; i++) { ready_stick_capture_cancel(device->sticks[i]); device->capturing[i] = false; }
    ready_stick_export(device->sticks[0], &device->active.left);
    ready_stick_export(device->sticks[1], &device->active.right);
    slot_release(device);
    slots_fill(service);
}

/* The same pad goes on through another link: the game sees no disconnection, and
 * the sticks move over with their calibration, even in the middle of a capture.
 * The caller holds service->lock, which guards the identifiers. */
static void hid_takeover(void *argument) {
    device_call *call = argument;
    ready_device *from = call->device, *to = call->other;
    ready_input_service *service = from->service;
    hid_unschedule(from);
    hid_rest(from);
    hid_timer(from, false);
    atomic_store(&from->ready, false);
#define SWAP(field) do { __typeof__(from->field) swap_ = from->field; from->field = to->field; to->field = swap_; } while (0)
    SWAP(sticks[0]); SWAP(sticks[1]); SWAP(id);
#undef SWAP
    to->active = from->active;
    to->identity_remap = from->identity_remap;
    to->filtered = from->filtered;
    for (int i = 0; i < 2; i++) { to->capturing[i] = from->capturing[i]; from->capturing[i] = false; }
    memcpy(to->output, from->output, sizeof(to->output));
    struct ready_input_state state = from->state;
    state.battery = to->decoder.raw.battery;
    state.charging = to->decoder.raw.charging;
    to->state = state;
    to->interface_buttons = 0;
    memset(to->interface_axes, 0, sizeof(to->interface_axes));
    to->consumed_seen = from->consumed_seen;
    to->last_time = 0;
    latest_store(&to->latest, &to->state, to->decoder.raw.stick);
    for (int i = 0; i < READY_DEVICES; i++) if (service->hid_devices[i] == from) service->hid_devices[i] = to;
    atomic_store(&to->absent, false);
    int pad = atomic_load(&from->pad);
    atomic_store(&from->pad, -1);
    atomic_store(&to->pad, pad);
    if (pad >= 0 && ready_decoder_capabilities(&from->decoder) != ready_decoder_capabilities(&to->decoder)) {
        slot_close(service, pad);
        slot_open(to, pad);
    }
    hid_timer(to, true);
    hid_schedule(to);
    atomic_store(&to->forget, true);
    atomic_store(&to->ready, true);
}

static void hid_appear(void *argument) {
    ready_device *device = argument;
    if (atomic_load(&device->ready) && atomic_load(&device->absent)) report_appeared(device);
}

/* ---- Device objects ---- */

/* Until the adapter has a pad, and until a Switch pad has answered. */
static bool starts_absent(const ready_device *device) {
    return (device->vendor == 0x054c && device->product == 0x0ba0) || device->decoder.switch_pro;
}

ready_device *ready_device_create(ready_input_service *service, uint16_t vendor, uint16_t product,
                                  ready_controller_transport transport, const uint8_t *descriptor, size_t size) {
    ready_device *device = calloc(1, sizeof(*device));
    if (!device) return NULL;
    device->service = service;
    device->vendor = vendor;
    device->product = product;
    atomic_init(&device->references, 1);
    atomic_init(&device->pad, -1);
    atomic_init(&device->battery, 255);
    pthread_mutex_init(&device->io, NULL);
    ready_decoder_init(&device->decoder, vendor, product, transport, descriptor, size);
    atomic_init(&device->absent, starts_absent(device));
    atomic_init(&device->handshaking, device->decoder.switch_pro);
    for (int i = 0; i < 2; i++) {
        device->sticks[i] = calloc(1, ready_stick_size());
        if (device->sticks[i]) ready_stick_init(device->sticks[i]);
    }
    device->output_state.setup = true;
    device->output_state.poll_interval = 1;
    const char *poll = getenv("READY_INPUT_DS4_POLL_MS");
    if (poll && atoi(poll) >= 0 && atoi(poll) <= 62) device->output_state.poll_interval = (uint8_t)atoi(poll);
    if (!device->sticks[0] || !device->sticks[1]) { ready_device_release(device); return NULL; }
    pthread_mutex_lock(&service->lock);
    device->id = device->link_id = ++service->next_id;
    pthread_mutex_unlock(&service->lock);
    return device;
}

void ready_device_release(ready_device *device) {
    if (!device || atomic_fetch_sub(&device->references, 1) != 1) return;
    ready_link_close(&device->link);
    free(device->sticks[0]);
    free(device->sticks[1]);
    if (device->synthetic) { pthread_mutex_destroy(&device->synthetic->producers); free(device->synthetic); }
    pthread_mutex_destroy(&device->io);
    free(device);
}

static ready_device *primary_of(ready_input_service *service, const char *key) {
    for (int i = 0; i < READY_DEVICES; i++)
        if (service->devices[i] && !service->devices[i]->standby && !strcmp(service->devices[i]->key, key)) return service->devices[i];
    return NULL;
}

ready_device *ready_device_find_link(ready_input_service *service, uint64_t link) {
    ready_device *found = NULL;
    pthread_mutex_lock(&service->lock);
    for (int i = 0; i < READY_DEVICES; i++) if (service->devices[i] && service->devices[i]->link_id == link) found = service->devices[i];
    if (found) atomic_fetch_add(&found->references, 1);
    pthread_mutex_unlock(&service->lock);
    return found;
}

ready_device *ready_device_find(ready_input_service *service, uint64_t id) {
    ready_device *found = NULL;
    pthread_mutex_lock(&service->lock);
    for (int i = 0; i < READY_DEVICES; i++)
        if (service->devices[i] && !service->devices[i]->standby && service->devices[i]->id == id) found = service->devices[i];
    /* A link that joined another controller still leads to it. */
    for (int i = 0; i < READY_DEVICES && !found; i++)
        if (service->devices[i] && service->devices[i]->link_id == id) found = primary_of(service, service->devices[i]->key);
    if (found) atomic_fetch_add(&found->references, 1);
    pthread_mutex_unlock(&service->lock);
    return found;
}

static bool works(const ready_device *device) { return device->access != READY_ACCESS_DENIED; }

static void takeover(ready_device *from, ready_device *to) {
    ready_input_service *service = from->service;
    device_call call = { .device = from, .other = to };
    pthread_mutex_lock(&service->lock);              /* the HID thread never waits for it */
    ready_hid_call(service, hid_takeover, &call);
    from->standby = true;
    to->standby = false;
    to->config = from->config;
    to->local_feedback = from->local_feedback;
    pthread_mutex_unlock(&service->lock);
    ready_output_wake(service);
}

static ready_device *spare_of(ready_device *device) {
    ready_device *spare = NULL;
    for (int i = 0; i < READY_DEVICES; i++) {
        ready_device *other = device->service->devices[i];
        if (other && other != device && other->standby && works(other) && !strcmp(other->key, device->key)) spare = other;
    }
    return spare;
}

bool ready_device_attach(ready_device *device) {
    ready_input_service *service = device->service;
    ready_controller_config *config = malloc(sizeof(*config));
    int place = -1;
    if (!config) return false;
    pthread_mutex_lock(&service->lock);
    ready_device *twin = primary_of(service, device->key);
    bool same_pad = twin && twin->unique_key && device->unique_key;
    /* Two pads without an address share a key: the second one gets a suffix. */
    char base[sizeof(device->key)];
    strlcpy(base, device->key, sizeof(base));
    for (int n = 2; !same_pad && primary_of(service, device->key) && n <= READY_DEVICES; n++)
        snprintf(device->key, sizeof(device->key), "%.58s#%d", base, n);
    for (int i = 0; i < READY_DEVICES && place < 0; i++) if (!service->devices[i]) place = i;
    ready_controller_config_default(config);
    for (int i = 0; i < READY_DEVICES; i++)
        if (!strcmp(service->saved[i].key, device->key)) *config = service->saved[i].config;
    if (same_pad) *config = twin->config;
    device->config = *config;
    device->standby = same_pad;
    if (place >= 0) service->devices[place] = device;
    pthread_mutex_unlock(&service->lock);
    if (place < 0) { free(config); return false; }

    bool attach = works(device) && !same_pad;
    if (same_pad && works(device) &&
        (!works(twin) || device->decoder.transport == READY_TRANSPORT_USB || twin->decoder.transport != READY_TRANSPORT_USB)) {
        if (atomic_load(&twin->ready)) takeover(twin, device);
        else {
            pthread_mutex_lock(&service->lock);
            twin->standby = true;
            device->standby = false;
            pthread_mutex_unlock(&service->lock);
            attach = true;
        }
    }
    if (attach) {
        device_call call = { .device = device, .config = config };
        ready_hid_call(service, hid_attach, &call);
        /* A configuration that came while the device was being attached. */
        pthread_mutex_lock(&service->lock);
        bool newer = memcmp(config, &device->config, sizeof(*config)) != 0;
        if (newer) *config = device->config;
        pthread_mutex_unlock(&service->lock);
        if (newer) ready_hid_call(service, hid_configure, &call);
    }
    free(config);
    ready_output_wake(service);
    ready_controllers_changed(service);
    return true;
}

/* Out of the HID thread, with what it learned. Another link of the pad goes on if
 * there is one, and is returned. */
static ready_device *leave(ready_device *device) {
    ready_input_service *service = device->service;
    if (!atomic_load(&device->ready)) return NULL;
    ready_device *spare = spare_of(device);
    if (spare) { takeover(device, spare); return spare; }
    device_call call = { .device = device };
    ready_hid_call(service, hid_detach, &call);
    pthread_mutex_lock(&service->lock);
    device->config = device->active;
    unsigned place = service->saved_next++ % READY_DEVICES;
    for (unsigned i = 0; i < READY_DEVICES; i++) if (!strcmp(service->saved[i].key, device->key)) place = i;
    strlcpy(service->saved[place].key, device->key, sizeof(service->saved[place].key));
    service->saved[place].config = device->config;
    pthread_mutex_unlock(&service->lock);
    return NULL;
}

static void forget_device(ready_device *device) {
    pthread_mutex_lock(&device->service->lock);
    for (int i = 0; i < READY_DEVICES; i++) if (device->service->devices[i] == device) device->service->devices[i] = NULL;
    pthread_mutex_unlock(&device->service->lock);
}

void ready_device_detach(ready_device *device) {
    ready_input_service *service = device->service;
    ready_device *next = leave(device);
    forget_device(device);
    if (next) ready_device_prepare(next);
    ready_controllers_changed(service);
    ready_device_release(device);
}

void ready_device_deny(ready_device *device, int error, bool give_up) {
    ready_input_service *service = device->service;
    ready_device *next = leave(device);
    pthread_mutex_lock(&service->lock);
    device->access = READY_ACCESS_DENIED;
    device->error = error;
    pthread_mutex_unlock(&service->lock);
    device->given_up = give_up;
    atomic_store(&device->absent, false);            /* shown, so that the launcher knows it has to help */
    pthread_mutex_lock(&device->io);
    ready_link_close(&device->link);
    pthread_mutex_unlock(&device->io);
    if (next) ready_device_prepare(next);
    ready_controllers_changed(service);
}

void ready_device_rekey(ready_device *device, const char *key) {
    leave(device);
    forget_device(device);
    strlcpy(device->key, key, sizeof(device->key));
    device->unique_key = true;
    atomic_store(&device->absent, false);
    ready_device_attach(device);                     /* there is room: it was just in the list */
}

/* Off the list and as new, its link closed: ready_device_attach follows. */
void ready_device_withdraw(ready_device *device) {
    leave(device);
    forget_device(device);
    device->standby = false;
    atomic_store(&device->absent, starts_absent(device));
    atomic_store(&device->handshaking, device->decoder.switch_pro);
    atomic_store(&device->decoded, false);
    atomic_store(&device->undecoded, 0);
}

void ready_device_appear(ready_device *device) { ready_hid_call(device->service, hid_appear, device); }
void ready_device_pause(ready_device *device) { ready_hid_call(device->service, hid_pause, device); }
void ready_device_resume(ready_device *device) { ready_hid_call(device->service, hid_resume, device); }

typedef struct { ready_device *device; const ready_decoder *from; } decoder_call;
static void hid_set_decoder(void *argument) {
    decoder_call *call = argument;
    call->device->decoder.motion = call->from->motion;
    memcpy(call->device->decoder.range, call->from->range, sizeof(call->from->range));
}
void ready_device_set_decoder(ready_device *device, const ready_decoder *from) {
    decoder_call call = { device, from };
    ready_hid_call(device->service, hid_set_decoder, &call);
}

/* ---- Public functions ---- */

/* From inside the loop: a stop from outside is lost if the loop is just starting. */
static void hid_stop(void *argument) { CFRunLoopStop(((ready_input_service *)argument)->hid_loop); }

static void service_free(ready_input_service *service) {
    if (service->hid_source) CFRelease(service->hid_source);
    if (service->control_source) CFRelease(service->control_source);
    if (service->bus) ready_bus_destroy(service->bus, service->bus_path, service->bus_lock);
    if (service->started) dispatch_release(service->started);
    pthread_mutex_destroy(&service->lock);
    pthread_mutex_destroy(&service->topology);
    free(service);
}

static int create_thread(pthread_t *thread, void *(*function)(void *), void *context, qos_class_t quality) {
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_set_qos_class_np(&attributes, quality, 0);
    int error = pthread_create(thread, &attributes, function, context);
    pthread_attr_destroy(&attributes);
    return error;
}

static ready_input_service *start_service(const char *bus_path, ready_input_callback callback, void *context,
                                          bool discover_devices, bool exclusive, const ready_usb_provider *usb) {
    ready_input_service *service = calloc(1, sizeof(*service));
    if (!service) return NULL;
    service->bus_lock = -1;
    service->callback = callback;
    service->context = context;
    atomic_init(&service->exclusive, exclusive);
    if (usb && usb->capture) { service->usb = *usb; service->has_usb = true; }
    pthread_mutex_init(&service->lock, NULL);
    pthread_mutex_init(&service->topology, NULL);
    service->started = dispatch_semaphore_create(0);
    service->bus = ready_bus_create(bus_path, service->bus_path, sizeof(service->bus_path), &service->bus_lock);
    if (!service->bus) { int error = errno; service_free(service); errno = error; return NULL; }
    CFRunLoopSourceContext source = { .info = service, .perform = hid_perform };
    service->hid_source = CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &source);

    int error = create_thread(&service->hid_thread, hid_main, service, QOS_CLASS_USER_INTERACTIVE);
    if (error) { service_free(service); errno = error; return NULL; }
    dispatch_semaphore_wait(service->started, DISPATCH_TIME_FOREVER);
    error = create_thread(&service->event_thread, event_main, service, QOS_CLASS_USER_INTERACTIVE);
    int output = error ? error : create_thread(&service->output_thread, ready_output_main, service, QOS_CLASS_USER_INTERACTIVE);
    if (!error && !output && ready_devices_start(service, discover_devices)) return service;

    /* Only what started has to stop. */
    int saved = error ? error : output ? output : EAGAIN;
    atomic_store(&service->stopping, true);
    ready_event_signal(service);
    ready_output_wake(service);
    ready_hid_call(service, hid_stop, service);
    pthread_join(service->hid_thread, NULL);
    if (!error) pthread_join(service->event_thread, NULL);
    if (!error && !output) pthread_join(service->output_thread, NULL);
    service_free(service);
    errno = saved;
    return NULL;
}

ready_input_service *ready_input_service_start(const char *bus_path, ready_input_callback callback, void *context) {
    return start_service(bus_path, callback, context, true, true, NULL);
}

ready_input_service *ready_input_service_start_isolated(const char *bus_path, ready_input_callback callback, void *context) {
    return start_service(bus_path, callback, context, false, true, NULL);
}

ready_input_service *ready_input_service_start_with(const char *bus_path, ready_input_callback callback, void *context,
                                                    const ready_input_options *options) {
    ready_input_options none = { .exclusive = true };
    if (!options) options = &none;
    return start_service(bus_path, callback, context, !options->isolated, options->exclusive, options->usb);
}

void ready_input_service_stop(ready_input_service *service) {
    if (!service) return;
    if (service->control_source) ready_devices_stop(service);
    pthread_mutex_lock(&service->topology);
    /* Links in reserve first, or they would take over from those in use. */
    for (int reserve = 1; reserve >= 0; reserve--)
        for (int i = 0; i < READY_DEVICES; i++) {
            ready_device *device = service->devices[i];
            if (!device || device->standby != (bool)reserve) continue;
            ready_output_quiet(device);
            ready_device_detach(device);
        }
    ready_devices_update_awake(service);
    pthread_mutex_unlock(&service->topology);
    atomic_store(&service->stopping, true);
    ready_output_wake(service);
    ready_event_signal(service);
    pthread_join(service->output_thread, NULL);
    pthread_join(service->event_thread, NULL);
    ready_hid_call(service, hid_stop, service);
    pthread_join(service->hid_thread, NULL);
    service_free(service);
}

const char *ready_input_service_bus(const ready_input_service *service) { return service->bus_path; }

int ready_input_service_controllers(ready_input_service *service, ready_controller_info *infos, int capacity) {
    int count = 0;
    pthread_mutex_lock(&service->lock);
    for (int i = 0; i < READY_DEVICES; i++) {
        ready_device *device = service->devices[i];
        if (!device || device->standby || atomic_load(&device->absent)) continue;
        if (count < capacity) {
            ready_controller_info *info = &infos[count];
            memset(info, 0, sizeof(*info));
            info->id = device->id;
            strlcpy(info->key, device->key, sizeof(info->key));
            strlcpy(info->name, device->name, sizeof(info->name));
            info->vendor = device->vendor;
            info->product = device->product;
            info->family = device->decoder.family;
            info->transport = device->decoder.transport;
            info->access = device->access;
            info->confirmed = device->confirmed;
            info->error = device->error;
            info->mode = device->mode;
            strlcpy(info->fallback, device->fallback, sizeof(info->fallback));
            info->pad = atomic_load(&device->pad);
            info->capabilities = ready_decoder_capabilities(&device->decoder);
            uint32_t battery = atomic_load(&device->battery);
            info->battery = (uint8_t)battery;
            info->charging = (uint8_t)(battery >> 8);
            uint32_t rate = (uint32_t)atomic_load(&device->statistics.rate_bits);
            memcpy(&info->report_rate, &rate, 4);
            info->axis_bits = ready_decoder_axis_bits(&device->decoder);
        }
        count++;
    }
    pthread_mutex_unlock(&service->lock);
    return count;
}

bool ready_input_service_latest(ready_input_service *service, uint64_t controller,
                                struct ready_input_state *processed, float raw[4]) {
    ready_device *device = ready_device_find(service, controller);
    if (!device) return false;
    bool result = latest_load(&device->latest, processed, raw);
    ready_device_release(device);
    return result;
}

void ready_input_service_configure(ready_input_service *service, uint64_t controller, const ready_controller_config *config) {
    ready_device *device = ready_device_find(service, controller);
    if (!device) return;
    ready_controller_config *copy = malloc(sizeof(*copy));
    if (copy) {
        *copy = *config;
        normalize(copy);
        pthread_mutex_lock(&service->lock);
        device->config = *copy;
        pthread_mutex_unlock(&service->lock);
        device_call call = { .device = device, .config = copy };
        ready_hid_call(service, hid_configure, &call);
        free(copy);
        ready_output_wake(service);
    }
    ready_device_release(device);
}

typedef struct { ready_device *device; ready_controller_config *config; bool result; } export_call;
static void hid_export(void *argument) {
    export_call *call = argument;
    if (!(call->result = atomic_load(&call->device->ready))) return;
    *call->config = call->device->active;
    ready_stick_export(call->device->sticks[0], &call->config->left);
    ready_stick_export(call->device->sticks[1], &call->config->right);
}

bool ready_input_service_configuration(ready_input_service *service, uint64_t controller, ready_controller_config *config) {
    ready_device *device = ready_device_find(service, controller);
    if (!device) return false;
    export_call call = { .device = device, .config = config };
    ready_hid_call(service, hid_export, &call);
    if (!call.result) {
        pthread_mutex_lock(&service->lock);
        *config = device->config;
        pthread_mutex_unlock(&service->lock);
    }
    ready_device_release(device);
    return true;
}

static void hid_assign(void *argument) {
    device_call *call = argument;
    ready_device *device = call->device, *other = NULL;
    ready_input_service *service = device->service;
    if (!atomic_load(&device->ready) || atomic_load(&device->absent)) return;
    call->result = true;
    int from = atomic_load(&device->pad);
    if (from == call->pad) return;
    for (int i = 0; i < READY_DEVICES; i++)
        if (service->hid_devices[i] && atomic_load(&service->hid_devices[i]->pad) == call->pad) other = service->hid_devices[i];
    slot_release(device);
    if (other) { slot_release(other); if (from >= 0) slot_open(other, from); }
    slot_open(device, call->pad);
    slots_fill(service);
}

bool ready_input_service_assign(ready_input_service *service, uint64_t controller, int pad) {
    if (pad < 0 || pad >= (int)READY_INPUT_PADS) return false;
    pthread_mutex_lock(&service->topology);
    ready_device *device = ready_device_find(service, controller);
    device_call call = { .device = device, .pad = pad };
    if (device) ready_hid_call(service, hid_assign, &call);
    if (call.result) {
        ready_output_wake(service);
        ready_controllers_changed(service);
    }
    ready_device_release(device);
    pthread_mutex_unlock(&service->topology);
    return call.result;
}

typedef struct { ready_input_service *service; bool active; } interface_call;
static void hid_interface(void *argument) {
    interface_call *call = argument;
    ready_input_service *service = call->service;
    if (atomic_exchange(&service->interface_active, call->active) == call->active) return;
    for (int i = 0; i < READY_DEVICES; i++) {
        ready_device *device = service->hid_devices[i];
        if (!device) continue;
        device->interface_buttons = device->state.buttons;
        if (call->active) publish_neutral(device);
        else {
            /* The button that closed the interface is still down: the game must not get it. */
            device->held = device->state.buttons;
            publish_state(device);
        }
    }
}

void ready_input_service_set_interface(ready_input_service *service, bool active) {
    interface_call call = { service, active };
    ready_hid_call(service, hid_interface, &call);
    ready_output_wake(service);
}

void ready_input_service_clear_feedback(ready_input_service *service) {
    for (unsigned i = 0; i < READY_INPUT_PADS; i++) clear_feedback(service->bus, &service->bus->pads[i]);
}

void ready_input_service_feedback(ready_input_service *service, uint64_t controller, const struct ready_input_feedback *feedback) {
    ready_device *device = ready_device_find(service, controller);
    if (!device) return;
    pthread_mutex_lock(&service->lock);
    if (feedback) device->local_feedback = *feedback;
    else memset(&device->local_feedback, 0, sizeof(device->local_feedback));
    pthread_mutex_unlock(&service->lock);
    ready_output_wake(service);
    ready_device_release(device);
}

static float average(_Atomic uint64_t *sum, _Atomic uint64_t *count) {
    uint64_t n = atomic_load(count);
    return n ? (float)(ticks_to_us((double)atomic_load(sum)) / (double)n) : 0;
}
static float microseconds(_Atomic uint64_t *value) { return (float)ticks_to_us((double)atomic_load(value)); }

void ready_input_service_latency(ready_input_service *service, uint64_t controller, ready_controller_latency *latency) {
    memset(latency, 0, sizeof(*latency));
    ready_device *device = ready_device_find(service, controller);
    if (!device) return;
    ready_statistics *s = &device->statistics;
    latency->count = (uint32_t)atomic_load(&s->count);
    latency->hid_average = average(&s->hid_sum, &s->count);
    latency->hid_peak = microseconds(&s->hid_peak);
    latency->process_average = average(&s->process_sum, &s->count);
    latency->process_peak = microseconds(&s->process_peak);
    latency->consume_average = average(&s->consume_sum, &s->consume_count);
    latency->consume_peak = microseconds(&s->consume_peak);
    latency->interval_average = average(&s->interval_sum, &s->interval_count);
    latency->interval_peak = microseconds(&s->interval_peak);
    uint32_t rate = (uint32_t)atomic_load(&s->rate_bits);
    memcpy(&latency->report_rate, &rate, 4);
    ready_device_release(device);
}

static void hid_reset(void *argument) {
    ready_statistics *s = &((ready_device *)argument)->statistics;
    uint64_t rate = atomic_load(&s->rate_bits);
    _Atomic uint64_t *values = (_Atomic uint64_t *)s;
    for (size_t i = 0; i < sizeof(*s) / sizeof(*values); i++) atomic_store_explicit(&values[i], 0, memory_order_relaxed);
    atomic_store(&s->rate_bits, rate);
}

void ready_input_service_latency_reset(ready_input_service *service, uint64_t controller) {
    ready_device *device = ready_device_find(service, controller);
    if (device) ready_hid_call(service, hid_reset, device);
    ready_device_release(device);
}

/* ---- Calibration ---- */

typedef enum { CAPTURE_BEGIN, CAPTURE_SNAPSHOT, CAPTURE_CENTER, CAPTURE_FINISH, CAPTURE_CANCEL } capture_action;
typedef struct {
    ready_device *device; int stick; capture_action action; ready_capture_step step;
    ready_capture_snapshot *snapshot; ready_flick_result *flick; bool result;
} capture_call;

static void hid_capture(void *argument) {
    capture_call *call = argument;
    if (!atomic_load(&call->device->ready)) return;
    ready_stick *stick = call->device->sticks[call->stick];
    switch (call->action) {
    case CAPTURE_BEGIN:
        ready_stick_capture_begin(stick, call->step);
        call->device->capturing[call->stick] = call->step != READY_CAPTURE_IDLE;
        call->result = true;
        break;
    case CAPTURE_SNAPSHOT: ready_stick_capture_snapshot(stick, call->snapshot); call->result = true; break;
    case CAPTURE_CENTER: call->result = ready_stick_capture_center_session(stick); break;
    case CAPTURE_FINISH:
        call->result = ready_stick_capture_finish(stick, call->flick);
        if (call->result) call->device->capturing[call->stick] = false;
        break;
    case CAPTURE_CANCEL:
        ready_stick_capture_cancel(stick);
        call->device->capturing[call->stick] = false;
        call->result = true;
        break;
    }
    if (call->action == CAPTURE_FINISH && call->result) {   /* a resting pad may send nothing for a while */
        process(call->device);
        publish_result(call->device);
    }
}

static bool capture(ready_input_service *service, uint64_t controller, capture_call call) {
    if (call.stick < 0 || call.stick > 1 || !(call.device = ready_device_find(service, controller))) return false;
    ready_hid_call(service, hid_capture, &call);
    ready_device_release(call.device);
    return call.result;
}

void ready_input_service_capture_begin(ready_input_service *service, uint64_t controller, int stick, ready_capture_step step) {
    capture(service, controller, (capture_call){ .stick = stick, .action = CAPTURE_BEGIN, .step = step });
}
bool ready_input_service_capture_snapshot(ready_input_service *service, uint64_t controller, int stick, ready_capture_snapshot *snapshot) {
    return capture(service, controller, (capture_call){ .stick = stick, .action = CAPTURE_SNAPSHOT, .snapshot = snapshot });
}
bool ready_input_service_capture_center_session(ready_input_service *service, uint64_t controller, int stick) {
    return capture(service, controller, (capture_call){ .stick = stick, .action = CAPTURE_CENTER });
}
bool ready_input_service_capture_finish(ready_input_service *service, uint64_t controller, int stick, ready_flick_result *flick) {
    return capture(service, controller, (capture_call){ .stick = stick, .action = CAPTURE_FINISH, .flick = flick });
}
void ready_input_service_capture_cancel(ready_input_service *service, uint64_t controller, int stick) {
    capture(service, controller, (capture_call){ .stick = stick, .action = CAPTURE_CANCEL });
}

/* ---- Synthetic controllers ---- */

uint64_t ready_synthetic_add(ready_input_service *service, uint16_t vendor, uint16_t product,
                             ready_controller_transport transport, const uint8_t *descriptor, size_t size,
                             const char *key, const ready_device_operations *operations, void *context) {
    ready_device *device = ready_device_create(service, vendor, product, transport, descriptor, size);
    if (!device) return 0;
    device->synthetic = calloc(1, sizeof(*device->synthetic));
    if (!device->synthetic) { ready_device_release(device); return 0; }
    pthread_mutex_init(&device->synthetic->producers, NULL);
    device->operations = operations;
    device->operations_context = context;
    static const char *const names[] = { "Controller simulato", "DualSense simulato", "DualShock 4 simulato", "Xbox simulato" };
    strlcpy(device->name, names[device->decoder.family], sizeof(device->name));
    if (key) snprintf(device->key, sizeof(device->key), "synthetic-%.50s", key);
    else snprintf(device->key, sizeof(device->key), "synthetic-%04x%04x-%d", vendor, product, (int)transport);
    device->unique_key = key != NULL;
    uint64_t id = device->link_id;
    if (operations && operations->identified) operations->identified(context, id);
    pthread_mutex_lock(&service->topology);
    bool attached = ready_device_attach(device);
    if (attached) ready_device_prepare(device); else ready_device_release(device);
    ready_devices_update_awake(service);
    pthread_mutex_unlock(&service->topology);
    return attached ? id : 0;
}

uint64_t ready_input_service_synthetic_add(ready_input_service *service, uint16_t vendor, uint16_t product,
                                           ready_controller_transport transport, const uint8_t *descriptor, size_t descriptor_size) {
    return ready_synthetic_add(service, vendor, product, transport, descriptor, descriptor_size, NULL, NULL, NULL);
}

bool ready_input_service_synthetic_report(ready_input_service *service, uint64_t controller, const uint8_t *report, size_t size, uint64_t time) {
    if (!report || !size || size > READY_REPORT_SIZE) return false;
    ready_device *device = ready_device_find_link(service, controller);
    if (!device || !device->synthetic) { ready_device_release(device); return false; }
    ready_synthetic *synthetic = device->synthetic;
    bool result = false;
    pthread_mutex_lock(&synthetic->producers);
    uint32_t head = atomic_load_explicit(&synthetic->head, memory_order_relaxed);
    /* A full ring means the test feeds faster than one thread processes: wait a little. */
    for (int wait = 0; wait < 20000 && atomic_load(&device->ready); wait++) {
        if (head - atomic_load_explicit(&synthetic->tail, memory_order_acquire) < READY_SYNTHETIC_RING) {
            ready_synthetic_report *slot = &synthetic->ring[head % READY_SYNTHETIC_RING];
            slot->size = (uint16_t)size;
            slot->time = time ? time : mach_absolute_time();
            memcpy(slot->data, report, size);
            atomic_store_explicit(&synthetic->head, head + 1, memory_order_release);
            result = true;
            break;
        }
        nanosleep(&(struct timespec){ .tv_nsec = 50000 }, NULL);
    }
    pthread_mutex_unlock(&synthetic->producers);
    if (result) { CFRunLoopSourceSignal(service->hid_source); CFRunLoopWakeUp(service->hid_loop); }
    ready_device_release(device);
    return result;
}

void ready_input_service_synthetic_remove(ready_input_service *service, uint64_t controller) {
    pthread_mutex_lock(&service->topology);
    ready_device *device = ready_device_find_link(service, controller);
    if (device && device->synthetic) ready_device_detach(device);
    ready_device_release(device);
    ready_devices_update_awake(service);
    pthread_mutex_unlock(&service->topology);
}
