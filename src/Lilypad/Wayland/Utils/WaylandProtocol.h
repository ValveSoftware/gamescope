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
	    WaylandGlobal(wl_global *global)
			: m_global{ global }
		{
		}

		template <typename T>
	    static WaylandGlobal *Create(wl_display *display)
		{
    		wl_global *global = wl_global_create(display, T::Interface, T::Version, nullptr,
          		[](struct wl_client *client, void *data, u32 version, u32 id)
          		{
         			WaylandGlobal *protocol = reinterpret_cast<WaylandGlobal *>(data);
         			protocol->Bind<T>(client, version, id);
          		});
            assert( global );
            WaylandGlobal *object = new WaylandGlobal{ global };
            wl_global_set_user_data(global, object);

            return object;
		}

		template <typename T>
		void Bind(struct wl_client *client, u32 version, u32 id)
		{
			WaylandResource::Create<T>(client, version, id);
		}
	private:
	    DeletePtr<wl_global, wl_global_destroy> m_global;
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
