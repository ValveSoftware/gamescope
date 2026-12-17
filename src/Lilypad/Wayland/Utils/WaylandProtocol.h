#pragma once

#include <cstdio>
#include <vector>

#include <Lilypad/Wayland/Utils/WaylandResource.h>
#include <Lilypad/Wayland/Utils/WaylandClient.h>
#include <Lilypad/Utils/DeletePtr.h>

namespace lilypad
{
	class IWaylandProtocol : public NonCopyable
	{
	public:
		virtual ~IWaylandProtocol()
		{
		}
	};

	class WaylandGlobal : public RcObject
	{
	public:
	    using BindFunc = std::function<void(wl_client *, u32, u32)>;

	    WaylandGlobal(BindFunc bind)
			: m_bind{ std::move(bind) }
		{
		}

		wl_global *GetWlGlobal() const { return m_global.get(); }

		template <typename T, typename... Args>
	    static WaylandGlobal *Create(wl_display *display, Args... args)
		{
            WaylandGlobal *object = new WaylandGlobal{ [=](wl_client *client, u32 version, u32 id)
            {
                WaylandResource::Create<T>(client, version, id, args...);
            } };
            object->m_global = wl_global_create(display, T::Interface, T::Version, object,
                [](struct wl_client *client, void *data, u32 version, u32 id)
                {
                    WaylandGlobal *protocol = reinterpret_cast<WaylandGlobal *>(data);
                    protocol->m_bind(client, version, id);
                });
            assert( object->m_global != nullptr );

            return object;
		}
	private:
	    DeletePtr<wl_global, wl_global_destroy> m_global;
	    BindFunc m_bind;
	};

	template <typename... Types>
	class WaylandProtocol : public IWaylandProtocol
	{
	public:
		WaylandProtocol(wl_display *display)
		{
            (CreateGlobal<Types>(display), ...);
		}

		~WaylandProtocol()
		{
		}
	private:

        template <typename T>
        void CreateGlobal(wl_display *display)
        {
            Rc<WaylandGlobal> global = WaylandGlobal::Create<T>(display);
            m_globals.emplace_back(global);
        }

		std::vector<Rc<WaylandGlobal>> m_globals;
	};

}
