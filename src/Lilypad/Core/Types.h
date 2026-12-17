#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <sys/types.h>
#include <type_traits>

namespace lilypad
{
    template <typename To, typename From>
    constexpr bool FitsIn(From value)
    {
        static_assert(std::is_integral_v<From>);
        static_assert(std::is_integral_v<To>);

        using ToLimits = std::numeric_limits<To>;

        if constexpr (std::is_signed_v<From> == std::is_signed_v<To>)
        {
            return value >= static_cast<From>(ToLimits::min()) &&
                value <= static_cast<From>(ToLimits::max());
        }
        else if constexpr (std::is_signed_v<From>)
        {
            return value >= 0 &&
                static_cast<std::make_unsigned_t<From>>(value) <= ToLimits::max();
        }
        else
        {
            return value <= static_cast<std::make_unsigned_t<To>>(ToLimits::max());
        }
    }

    template <typename To, typename From>
    constexpr To narrow_cast(From val)
    {
        //assert(FitsIn<To, From>(val));
        To result = static_cast<To>( val );
        return result;
    }

    template <typename T>
    using Optional = std::optional<T>;

    using i8 = int8_t;
    using i16 = int16_t;
    using i32 = int32_t;
    using i64 = int64_t;

    using u8 = uint8_t;
    using u16 = uint16_t;
    using u32 = uint32_t;
    using u64 = uint64_t;

    using f32 = float;
    using f64 = double;

    using usize = size_t;
    using isize = ssize_t;

    constexpr i32 ClampI32(i64 value)
    {
        constexpr i64 minVal = std::numeric_limits<i32>::min();
        constexpr i64 maxVal = std::numeric_limits<i32>::max();
        return static_cast<i32>(value < minVal ? minVal : value > maxVal ? maxVal : value);
    }

    template <typename T>
    using Limits = std::numeric_limits<T>;

    template <size_t Length, size_t Alignment>
    struct AlignedStorage
    {
        alignas(Alignment) uint8_t data[Length];
    };

}
