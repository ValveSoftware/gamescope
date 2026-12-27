#pragma once

#include <Lilypad/Wayland/Utils/WaylandInclude.h>

#include <functional>

namespace lilypad
{

    class WaylandListener
    {
    public:
        WaylandListener(std::function<void(void *)> func)
            : m_func{ std::move(func) }
        {
            m_listener =
            {
                .link = {},
                .notify = [](struct wl_listener *listener, void *data)
                {
                    WaylandListener *object = wl_container_of(listener, object, m_listener);
                    object->m_func(data);
                },
            };
        }

        wl_listener *Get() { return &m_listener; }
    private:
        std::function<void(void *)> m_func;
        wl_listener m_listener;
    };

}
