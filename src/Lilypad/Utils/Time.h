#pragma once

#include <Lilypad/Math/Unit.h>
#include <cstdint>
#include <sys/time.h>
#include <time.h>

namespace lilypad
{


    namespace detail
    {
        template <typename T>
        class Time;

        template <typename T>
        class Time : public Unit<Time, T>
        {
        public:
            constexpr Time() = default;

            constexpr explicit Time( T value )
                : Unit<Time, T>( value )
            {
            }

            constexpr Time( const Time &value ) = default;

            constexpr Time( const Unit<Time, T> &value )
                : Unit<Time, T>( value )
            {
            }

            template <typename U>
            constexpr explicit Time( Unit<Time, U> value )
                : Unit<Time, T>( value )
            {
            }

            constexpr explicit Time( const struct timespec &spec )
                : Unit<Time, T>{ spec.tv_sec * 1'000'000'000ll + spec.tv_nsec }
            {
            }

            static Time FromNanos( uint64_t nanos )
            {
                return Time{ nanos };
            }

            static Time MonotonicNow()
            {
                struct timespec ts;
                clock_gettime( CLOCK_MONOTONIC, &ts );

                return Time{ ts };
            }

            static Time Now()
            {
                return MonotonicNow();
            }

            constexpr struct timespec ToTimespec()
            {
                struct timespec ts = {
                    .tv_sec = time_t( this->m_value / 1'000'000'000ll ),
                    .tv_nsec = long( this->m_value % 1'000'000'000ll ),
                };
                return ts;
            }

            constexpr double ToSeconds()
            {
                return this->m_value / 1'000'000'000.0;
            }

            constexpr double ToMilliseconds()
            {
                return this->m_value / 1'000'000.0;
            }

        };
    } // namespace detail

    using Time = detail::Time<int64_t>;

    constexpr Time operator""_ns( unsigned long long int  value ) { return Time{ static_cast<int64_t>( value ) }; }

    static_assert( std::is_trivially_copyable_v<Time> == true );

} // namespace lilypad
