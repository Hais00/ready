/* SPDX-License-Identifier: GPL-3.0-only */
#include "ready_display_state.h"
#include <assert.h>

int main(void)
{
    const uint8_t locked[] = {0x77, 0x77, 0x01, 0x03};
    const uint8_t no_stream[] = {0x77, 0x77, 0x81, 0x02};
    const uint8_t no_alignment[] = {0x77, 0x77, 0x80, 0x03};
    const uint8_t partial[] = {0x73, 0x77, 0x01, 0x03};
    assert(ready_dp_stream_locked(4, locked));
    assert(!ready_dp_stream_locked(4, no_stream));
    assert(!ready_dp_stream_locked(4, no_alignment));
    assert(!ready_dp_stream_locked(4, partial));
    assert(!ready_dp_stream_locked(0, locked));
    assert(!ready_dp_stream_locked(3, locked));
    ready_display_state state = {
        .kind = READY_DISPLAY_KIND_HDMI,
        .connected = 1,
        .awake = 1,
        .signal = 1,
        .locked = 1,
        .power_mode = 2,
        .input = 0x11,
    };
    assert(!ready_display_receiver_awake(&state));
    state.power_mode = 1;
    state.input = 0x0f;
    assert(!ready_display_receiver_awake(&state));
    state.kind = READY_DISPLAY_KIND_DISPLAYPORT;
    assert(ready_display_receiver_awake(&state));
    state.input = 0x12;
    assert(!ready_display_receiver_awake(&state));
    state.kind = READY_DISPLAY_KIND_HDMI;
    state.signal = state.locked = 0;
    assert(ready_display_receiver_awake(&state));
    state.power_mode = state.input = -1;
    assert(ready_display_receiver_awake(&state));
    state.awake = 0;
    assert(!ready_display_receiver_awake(&state));
    state.awake = 1;
    state.connected = 0;
    assert(!ready_display_receiver_awake(&state));
}
