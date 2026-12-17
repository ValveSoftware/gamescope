#pragma once

#include <Lilypad/Math/Angle.h>

namespace lilypad::Math
{
    inline float sin(const Radian& theta) { return sinf(static_cast<float>(theta)); }
    inline float cos(const Radian& theta) { return cosf(static_cast<float>(theta)); }
    inline float tan(const Radian& theta) { return tanf(static_cast<float>(theta)); }

    inline Radian asin(float a) { return Radian(asinf(a)); }
    inline Radian acos(float a) { return Radian(acosf(a)); }
    inline Radian atan(float a) { return Radian(atanf(a)); }
    inline Radian atan2(float y, float x) { return Radian(atan2f(y, x)); }

    constexpr u32 DivRoundUp( u32 a, u32 b )
    {
        return ( a + ( b - 1u ) ) / b;
    }

    constexpr u64 DivRoundUp( u64 a, u64 b )
    {
        return ( a + ( b - 1u ) ) / b;
    }
}
