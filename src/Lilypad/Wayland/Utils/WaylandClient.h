#pragma once

#include <Lilypad/Wayland/Utils/WaylandInclude.h>
#include <Lilypad/Wayland/Utils/WaylandListener.h>
#include <Lilypad/Wayland/Utils/WaylandResource.h>

namespace lilypad
{

    class WaylandDisplay;

    class WaylandClient
    {
    public:
        WaylandClient(WaylandDisplay *display, wl_client *client)
            : m_display{ display }
            , m_client{ client }
        {
            wl_client_set_user_data(client, this, [](void *data)
            {
                WaylandClient *client = reinterpret_cast<WaylandClient *>(data);
                delete client;
            });
        }

        static WaylandClient *FromWlClient(wl_client *client)
        {
            WaylandClient *object = reinterpret_cast<WaylandClient *>(wl_client_get_user_data(client));
            return object;
        }

        WaylandDisplay *GetDisplay() const { return m_display; }
        wl_client *GetWlClient() { return m_client; }
    
    private:
        WaylandDisplay *m_display = nullptr;
        wl_client* m_client = nullptr;
    };

}
