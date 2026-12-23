#ifndef OUROS_INPUT_AXIS_H
#define OUROS_INPUT_AXIS_H
#include <stdint.h>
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
#endif
