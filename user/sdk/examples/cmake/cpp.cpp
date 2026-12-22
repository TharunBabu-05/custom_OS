#include "libc.h"
#include <stddef.h>
#include <stdint.h>

template<typename T> class Value {
    T value;
public:
    constexpr explicit Value(T initial) : value(initial) {}
    constexpr T doubled() const { return value + value; }
};

extern "C" int app_main()
{
    constexpr Value<uint32_t> sample(21);
    static_assert(sample.doubled()==42,"freestanding constexpr");
    return puts("PASS: freestanding C++17 SDK.") < 0;
}
