#include "math.h"
#include <stdint.h>

double sqrt(double value)
{
    double result;
    __asm__ volatile("fsqrt %d0, %d1" : "=w"(result) : "w"(value));
    return result;
}
static double reduce(double value)
{
    const double turns = 6.2831853071795864769;
    union {
        double number;
        uint64_t bits;
    } x = {value};
    if ((x.bits >> 52 & 2047) == 2047) { return value - value; }
    double remainder = value < 0 ? -value : value;
    double unit = turns;
    while (unit <= remainder * 0.5) { unit *= 2; }
    while (unit >= turns) {
        if (remainder >= unit) { remainder -= unit; }
        unit *= 0.5;
    }
    return value < 0 ? -remainder : remainder;
}
double sin(double value)
{
    const double pi = 3.1415926535897932385, half = 1.5707963267948966192;
    double x = reduce(value);
    if (x > pi) { x -= 2 * pi; }
    if (x < -pi) { x += 2 * pi; }
    if (x > half) {
        x = pi - x;
    } else if (x < -half) {
        x = -pi - x;
    }
    double square = x * x, term = x, result = x;
    for (unsigned i = 1; i <= 10; ++i) {
        term *= -square / (double)((2 * i) * (2 * i + 1));
        result += term;
    }
    return result;
}
double cos(double value)
{
    const double pi = 3.1415926535897932385, half = 1.5707963267948966192;
    double x = reduce(value);
    if (x < 0) { x = -x; }
    if (x > pi) { x = 2 * pi - x; }
    double sign = 1;
    if (x > half) {
        x = pi - x;
        sign = -1;
    }
    double square = x * x, term = 1, result = 1;
    for (unsigned i = 1; i <= 10; ++i) {
        term *= -square / (double)((2 * i - 1) * (2 * i));
        result += term;
    }
    return sign * result;
}
