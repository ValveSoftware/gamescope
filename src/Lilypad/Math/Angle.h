#pragma once

#include <Lilypad/Math/Constants.h>
#include <Lilypad/Math/Include.h>
#include <Lilypad/Math/Unit.h>

namespace lilypad
{

    namespace impl
    {
        template <typename T>
        class Radian;

        template <typename T>
        class Degree : public Unit<Degree, T>
        {
        public:
            constexpr Degree() = default;

            constexpr explicit Degree( T value )
                : Unit<Degree, T>( value )
            {
            }

            constexpr Degree( const Degree &value ) = default;

            constexpr Degree( const Unit<Degree, T> &value )
                : Unit<Degree, T>( value )
            {
            }

            template <typename U>
            constexpr explicit Degree( const Unit<Degree, U> &value )
                : Unit<Degree, T>( value )
            {
            }

            constexpr Degree( const Unit<Radian, T> &value );
        };

        template <typename T>
        class Radian : public Unit<Radian, T>
        {
        public:
            Radian()
            {
            }

            constexpr explicit Radian( T value )
                : Unit<Radian, T>( value )
            {
            }

            constexpr Radian( const Radian &value ) = default;

            constexpr Radian( const Unit<Radian, T> &value )
                : Unit<Radian, T>( value )
            {
            }

            template <typename U>
            constexpr explicit Radian( const Unit<Radian, U> &value )
                : Unit<Radian, T>( value )
            {
            }

            constexpr Radian( const Unit<Degree, T> &value );
        };

        template <typename T>
        constexpr Degree<T>::Degree( const Unit<Radian, T> &value )
            : Unit<Degree, T>( T( 360 ) * T( value ) / Math::Tau )
        {
        }

        template <typename T>
        constexpr Radian<T>::Radian( const Unit<Degree, T> &value )
            : Unit<Radian, T>( T( value ) * Math::Tau / T( 360 ) )
        {
        }
    }

    using Radian = impl::Radian<float>;
    using Degree = impl::Degree<float>;

    constexpr Radian operator""_rad( long double value )
    {
        return Radian{ static_cast<float>( value ) };
    }
    constexpr Radian operator""_rad( unsigned long long value )
    {
        return Radian{ static_cast<float>( value ) };
    }

    constexpr Degree operator""_deg( long double value )
    {
        return Degree{ static_cast<float>( value ) };
    }
    constexpr Degree operator""_deg( unsigned long long value )
    {
        return Degree{ static_cast<float>( value ) };
    }

    struct EulerAngles
    {
        Radian pitch;
        Radian yaw;
        Radian roll;
    };

}
