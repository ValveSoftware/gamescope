#pragma once

#include <Lilypad/Wayland/Utils/WaylandProtocol.h>

namespace lilypad
{

    class WlCallback : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_callback, 1 );
        WL_PROTO_DEFAULT_CONSTRUCTOR();

        void SendDone(u32 data)
        {
            if (!IsAlive())
                return;

            wl_callback_send_done(m_resource, data);
            // done is a destructor event.
            DestroyResource();
        }

    private:
    };

	inline const struct wl_callback_interface WlCallback::Implementation =
	{
	};

}
