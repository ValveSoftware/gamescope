#pragma once

#include <Lilypad/Wayland/Utils/WaylandInclude.h>
#include <Lilypad/Wayland/Utils/WaylandClient.h>
#include <wayland-server-core.h>

namespace lilypad
{

	namespace detail
	{
		template <typename... Args>
		using WaylandNullFn = void (*)(Args...);

		template <typename... Args>
		using WaylandRequestFn = void (*)(wl_client *, wl_resource *, Args...);

		struct WaylandProtoNull
		{
			template <typename... Args>
			static void Invoke(Args...) {}

			template <typename... Args>
			constexpr operator WaylandNullFn<Args...>() const
			{
				return &Invoke<Args...>;
			}
		};

		struct WaylandProtoDestroy
		{
			template <typename... Args>
			static void Invoke(wl_client *, wl_resource *resource, Args...)
			{
				wl_resource_destroy(resource);
			}

			template <typename... Args>
			constexpr operator WaylandRequestFn<Args...>() const
			{
				return &Invoke<Args...>;
			}
		};

		template <typename T, auto Method>
		struct WaylandProtoThunk
		{
			template <typename... Args>
			static void Invoke(wl_client *, wl_resource *resource, Args... args)
			{
				T *object = reinterpret_cast<T *>(wl_resource_get_user_data(resource));
				PrivateRc<T> self{ object };
				(object->*Method)(std::forward<Args>(args)...);
			}

			template <typename... Args>
			constexpr operator WaylandRequestFn<Args...>() const
			{
				return &Invoke<Args...>;
			}
		};
	}

	#define CONCAT1(x, y) x ## y
	#define CONCAT(x, y) CONCAT1(x, y)

	#define WL_PROTO_NULL() ::lilypad::detail::WaylandProtoNull{}
	#define WL_PROTO_DESTROY(wire_name) . wire_name = ::lilypad::detail::WaylandProtoDestroy{}
	#define WL_PROTO(type, wire_name, name) . wire_name = ::lilypad::detail::WaylandProtoThunk<type, &type::name>{}
	#define WL_PROTO_WIRE(type, wire_name) \
		WL_PROTO( type, wire_name, CONCAT(wire_, wire_name) )

	#define WL_PROTO_DEFINE(type, version) \
		static constexpr uint32_t Version = version; \
		static constexpr const struct wl_interface *Interface = & type##_interface; \
		static const struct type##_interface Implementation;

	#define WL_PROTO_DEFAULT_CONSTRUCTOR() \
		using WaylandResource::WaylandResource;

	struct WaylandResourceDesc
	{
		wl_resource *resource;
		uint32_t version;
	};

	class WaylandDisplay;

	class WaylandResource : public RcObjectOverridable
	{
	public:

		WaylandResource(WaylandResourceDesc desc)
			: m_resource{ desc.resource }
			, m_version { desc.version }
		{
		}

		~WaylandResource()
		{
		}

		template <typename T>
		static bool CheckAllocation(const T &object, wl_client *client)
		{
			if (!object)
			{
				wl_client_post_no_memory(client);
				return false;
			}

			return true;
		}

		template <typename T>
		bool CheckAllocation(const T &object)
		{
			return CheckAllocation(object, GetClient());
		}

		template <typename T>
		static T *FromWlResource(wl_resource *resource)
		{
			if (!resource)
				return nullptr;

			T *object = reinterpret_cast<T*>(wl_resource_get_user_data(resource));
			return object;
		}

		template <typename T>
		static T *TryFromWlResource(wl_resource *resource)
		{
			if (!resource || !wl_resource_instance_of(resource, T::Interface, &T::Implementation))
				return nullptr;

			return FromWlResource<T>(resource);
		}

		template <typename T, typename... Args>
		static T *Create(wl_client *client, uint32_t version, uint32_t uId, Args... args)
		{
			wl_resource *resource = wl_resource_create(client, T::Interface, version, uId);
			if (!CheckAllocation(resource, client))
				return nullptr;

			WaylandResourceDesc desc =
			{
				.resource = resource,
				.version = version,
			};
			T *object = new T{ desc, std::forward<Args>(args)... };
			if (!CheckAllocation(object, client))
				return nullptr;

			const void *implementation = nullptr;
			if constexpr (requires { T::Implementation; })
				implementation = &T::Implementation;

			wl_resource_set_implementation(resource, implementation, object, &DestroyResourceCallback<T>);

			object->AddRefPrivate();
			return object;
		}

		static uint64_t ToUint64(uint32_t hi, uint32_t lo)
		{
			return (uint64_t(hi) << 32) | lo;
		}

		wl_client *GetClient() const
		{
			if (!m_resource)
				return nullptr;

			return wl_resource_get_client(m_resource);
		}
		wl_resource *GetResource() const { return m_resource; }
		uint32_t    GetVersion()   const { return m_version; }

		WaylandDisplay *GetDisplay() const
		{
			wl_client *client = GetClient();
			if (!client)
				return nullptr;

			return WaylandClient::FromWlClient(client)->GetDisplay();
		}

		bool IsAlive()
		{
			return m_resource != nullptr;
		}

		void DestroyResource()
		{
			wl_resource_destroy( m_resource );
		}

		virtual void OnResourceDestroyed() {}
	protected:
		wl_resource *m_resource = nullptr;
		uint32_t m_version = 0;

	private:
		template <typename T>
		static void DestroyResourceCallback(wl_resource *resource)
		{
			T *object = WaylandResource::FromWlResource<T>(resource);
			if (!object)
				return;
			object->OnResourceDestroyed();
			assert(object->m_resource == resource);
			object->m_resource = nullptr;
			object->ReleasePrivate();
		}
	};

}
