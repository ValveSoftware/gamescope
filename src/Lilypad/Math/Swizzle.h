#pragma once

namespace lilypad
{

    template <typename T, size_t Alignment, size_t Size>
    struct alignas(Alignment) Swizzle
    {
        std::array<T, Size> data;

        // TODO: Deduplicate these constructors... somehow
        constexpr Swizzle()
            : data{ } {}

        constexpr /*explicit*/ Swizzle(T splat)
        {
            Fill(data.begin(), data.end(), splat);
        }

        constexpr Swizzle(const T components[Size])
        {
            Copy(&components[0], &components[Size], data.begin());
        }
    };

    template <typename T, size_t Alignment>
    struct alignas(Alignment) Swizzle<T, Alignment, 1>
    {
        union
        {
            std::array<T, 1> data;
            struct
            {
                T x;
            };
            struct
            {
                T r;
            };
        };

        constexpr Swizzle()
            : data{ } {}

        constexpr /*explicit*/ Swizzle(T splat)
        {
            Fill(data.begin(), data.end(), splat);
        }

        constexpr Swizzle(const T components[1])
        {
            Copy(&components[0], &components[1], data.begin());
        }

        constexpr Swizzle(const Swizzle& other) = default;
    };

    template <typename T, size_t Alignment>
    struct alignas(Alignment) Swizzle<T, Alignment, 2>
    {
        union
        {
            std::array<T, 2> data;
            struct
            {
                T x;
                T y;
            };
            struct
            {
                T r;
                T g;
            };
        };

        constexpr Swizzle()
            : data{ } {}

        constexpr /*explicit*/ Swizzle(T splat)
        {
            Fill(data.begin(), data.end(), splat);
        }

        constexpr Swizzle(const T components[2])
        {
            copy(&components[0], &components[2], data.begin());
        }

        constexpr Swizzle(T x, T y)
            : data {{ x, y }} {}

        constexpr Swizzle(const Swizzle& other) = default;
    };

    template <typename T, size_t Alignment>
    struct alignas(Alignment) Swizzle<T, Alignment, 3>
    {
        union
        {
            std::array<T, 3> data;
            struct
            {
                T x;
                T y;
                T z;
            };
            struct
            {
                T r;
                T g;
                T b;
            };
        };

        constexpr Swizzle()
            : data{ } {}

        constexpr /*explicit*/ Swizzle(T splat)
        {
            Fill(data.begin(), data.end(), splat);
        }

        constexpr Swizzle(const T components[3])
        {
            copy(&components[0], &components[3], data.begin());
        }

        constexpr Swizzle(T x, T y, T z)
            : data {{ x, y, z }} {}

        constexpr Swizzle(const Swizzle& other) = default;
    };

    template <typename T, size_t Alignment>
    struct alignas(Alignment) Swizzle<T, Alignment, 4>
    {
        union
        {
            std::array<T, 4> data;
            struct
            {
                T x;
                T y;
                T z;
                T w;
            };
            struct
            {
                T r;
                T g;
                T b;
                T a;
            };
        };

        constexpr Swizzle()
            : data{ } {}

        constexpr /*explicit*/ Swizzle(T splat)
        {
            Fill(data.begin(), data.end(), splat);
        }

        constexpr Swizzle(const T components[4])
        {
            copy(&components[0], &components[4], data.begin());
        }

        constexpr Swizzle(T x, T y, T z, T w)
            : data {{ x, y, z, w }} {}

        constexpr Swizzle(const Swizzle& other) = default;
    };

}
