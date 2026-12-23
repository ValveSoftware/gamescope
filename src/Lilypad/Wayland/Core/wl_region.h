#pragma once

#include <vector>

#include <Lilypad/Utils/Region.h>
#include <Lilypad/Wayland/Utils/WaylandResource.h>

namespace lilypad
{
    class WlRegion : public WaylandResource
    {
    public:
		WL_PROTO_DEFINE( wl_region, 1 );
		WL_PROTO_DEFAULT_CONSTRUCTOR();

        void wire_add(i32 x, i32 y, i32 width, i32 height)
        {
            if (width <= 0 || height <= 0)
                return;

            m_region.Union(Region{ x, y, static_cast<u32>(width), static_cast<u32>(height) });
        }

        void wire_subtract(i32 x, i32 y, i32 width, i32 height)
        {
            if (width <= 0 || height <= 0)
                return;

            m_region.Subtract(Region{ x, y, static_cast<u32>(width), static_cast<u32>(height) });
        }

        Region &GetRegion() { return m_region; }

    private:
        Region m_region;
    };

	inline const struct wl_region_interface WlRegion::Implementation =
	{
        WL_PROTO_DESTROY( destroy ),
		WL_PROTO_WIRE( WlRegion, add ),
		WL_PROTO_WIRE( WlRegion, subtract ),
	};

}
