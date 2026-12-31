#ifndef OUROS_INPUT_AXIS_H
#define OUROS_INPUT_AXIS_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
/* Desktop coordinates are normalized to 0..32767, irrespective of device units. */
static inline int input_absolute(int32_t value, int32_t minimum, int32_t maximum)
{
    if (maximum <= minimum || value <= minimum) { return 0; }
    if (value >= maximum) { return 32767; }
    return (int)(((int64_t)value - minimum) * 32767 / ((int64_t)maximum - minimum));
}
static inline int input_relative(int accumulated, int32_t delta)
{
    int64_t value = (int64_t)accumulated + delta;
    return value > 32767 ? 32767 : value < -32767 ? -32767 : (int)value;
}

/* A protocol-B contact snapshot. Coordinates use the same range as the tablet. */
enum { INPUT_TOUCH_SLOTS = 10, INPUT_TOUCH_TAP_SLOP = 768, INPUT_TOUCH_STEP = 1024, INPUT_TOUCH_PINCH = 4096 };
struct input_touch_contact {
    int x, y;
    int32_t tracking;
    bool active, has_x, has_y;
};
struct input_touch {
    struct input_touch_contact slots[INPUT_TOUCH_SLOTS];
    unsigned selected, previous_count, previous_slots;
    int x, y, start_x, start_y, distance, scroll_y;
    uint64_t started_ms;
    bool tap_candidate;
};
struct input_gesture {
    int x, y, wheel, zoom;
    bool pointer, tap;
};

static inline int input_touch_abs(int a) { return a < 0 ? -a : a; }

/* Consume a complete SYN_REPORT so partial coordinates cannot create a tap. */
static inline struct input_gesture input_touch_frame(struct input_touch *state, uint64_t now_ms)
{
    struct input_gesture out = {0};
    const struct input_touch_contact *first = NULL, *second = NULL;
    unsigned count = 0, mask = 0;
    for (unsigned i = 0; i < INPUT_TOUCH_SLOTS; ++i) {
        const struct input_touch_contact *c = &state->slots[i];
        if (!c->active) { continue; }
        ++count;
        mask |= 1u << i;
        if (c->has_x && c->has_y) {
            if (!first) {
                first = c;
            } else if (!second) {
                second = c;
            }
        }
    }
    if ((count == 1 && !first) || (count == 2 && !second)) {
        if (count > 1) { state->tap_candidate = false; }
        return out;
    }
    bool same = mask == state->previous_slots;
    if (count == 1 && first) {
        state->x = first->x;
        state->y = first->y;
        if (!state->previous_count) {
            state->start_x = state->x;
            state->start_y = state->y;
            state->started_ms = now_ms;
            state->tap_candidate = true;
        } else if (!same || input_touch_abs(state->x - state->start_x) > INPUT_TOUCH_TAP_SLOP ||
                   input_touch_abs(state->y - state->start_y) > INPUT_TOUCH_TAP_SLOP) {
            state->tap_candidate = false;
        }
        out.pointer = true;
    } else if (count == 2 && first && second) {
        state->tap_candidate = false;
        state->x = (first->x + second->x) / 2;
        state->y = (first->y + second->y) / 2;
        int distance = input_touch_abs(first->x - second->x) + input_touch_abs(first->y - second->y);
        if (!same) {
            state->distance = distance;
            state->scroll_y = state->y;
        } else if (input_touch_abs(distance - state->distance) >= INPUT_TOUCH_PINCH) {
            out.zoom = distance > state->distance ? 1 : -1;
            state->distance = distance;
            state->scroll_y = state->y;
        } else {
            int steps = (state->y - state->scroll_y) / INPUT_TOUCH_STEP;
            if (steps > 8) { steps = 8; }
            if (steps < -8) { steps = -8; }
            out.wheel = -steps;
            state->scroll_y += steps * INPUT_TOUCH_STEP;
        }
        out.pointer = true;
    } else {
        out.tap = !count && state->previous_count == 1 && state->tap_candidate && now_ms - state->started_ms <= 500;
        out.pointer = out.tap;
        state->tap_candidate = false;
    }
    out.x = state->x;
    out.y = state->y;
    state->previous_count = count;
    state->previous_slots = mask;
    return out;
}
#endif
