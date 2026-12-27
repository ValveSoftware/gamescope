#pragma once

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include <Lilypad/Core/Log.h>

extern "C"
{
    // Missing from public headers.
    struct wl_callback_interface
    {
    };
}

namespace lilypad
{
    inline log::LogScope log_wayland{ "wayland" };

    template <typename T>
    constexpr T FromWlFixed( wl_fixed_t val )
    {
        return val / T{ 256 };
    }

    template <typename T>
    constexpr wl_fixed_t ToWlFixed( T val )
    {
        if constexpr ( std::is_floating_point_v<T> )
        {
            return static_cast<wl_fixed_t>( round( val * T{ 256 } ) );
        }
        else
        {
            return static_cast<wl_fixed_t>( val * 256 );
        }
    }

    constexpr wl_fixed_t operator""_wl_fixed( long double value )
    {
        return ToWlFixed( value );
    }
    constexpr wl_fixed_t operator""_wl_fixed( unsigned long long value )
    {
        return ToWlFixed( value );
    }

}
