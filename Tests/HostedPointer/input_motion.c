// SPDX-License-Identifier: GPL-3.0-only
// clang -ISources/ReadyHostedView/include Tests/HostedPointer/input_motion.c -o /tmp/input-motion
#include "../../Sources/ReadyHostedView/RHGInputMotion.h"
#include <assert.h>
#include <stdio.h>

static void move(RHGVirtualPointer *v, RHGPointerSample *last, RHGInput *event)
{
    RHGAbsoluteMotion(last, event, *v, 1600, 1000);
    assert(RHGInputPointerMove(v, event->deltaX, event->deltaY, 1600, 1000));
}

int main(void)
{
    RHGVirtualPointer pointer = {.initialized = true, .associated = true, .x = .5, .y = .5};
    RHGPointerSample last = {.x = .25, .y = .5, .valid = true};
    RHGInput event = {.type = RHG_MOUSE_MOVE, .x = .75, .y = .875};
    move(&pointer, &last, &event);
    assert(event.deltaX == 400 && event.deltaY == 375);
    assert(pointer.x == .75 && pointer.y == .875);

    // Repeated stationary samples after the game warps must not snap back.
    assert(!RHGVirtualPointerRequest(&pointer, RHG_POINTER_WARP, 0, .5, .5, true));
    event.deltaX = event.deltaY = 0;
    move(&pointer, &last, &event);
    assert(pointer.x == .5 && pointer.y == .5);

    // Genuine deltas have priority, even if AppKit also reports a location.
    event = (RHGInput){.type = RHG_MOUSE_MOVE, .x = .1, .y = .3, .deltaX = 400, .deltaY = -250};
    move(&pointer, &last, &event);
    assert(pointer.x == .75 && pointer.y == .25);

    // In relative mode Wine consumes raw motion and owns the virtual point.
    pointer.associated = false;
    event = (RHGInput){.type = RHG_MOUSE_MOVE, .x = .3, .y = .5};
    move(&pointer, &last, &event);
    assert(!event.deltaX && !event.deltaY && pointer.x == .75 && pointer.y == .25);
    event.deltaX = 8;
    move(&pointer, &last, &event);
    assert(event.deltaX == 8 && pointer.x == .75 && pointer.y == .25);
    puts("PASS hosted input motion");
}
