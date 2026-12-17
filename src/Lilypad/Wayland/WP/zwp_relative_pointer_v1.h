#pragma once

#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/NonCopyable.h>
#include <Lilypad/Wayland/Core/wl_seat.h>
#include <Lilypad/Wayland/Utils/WaylandListener.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>

#include <relative-pointer-unstable-v1-protocol.h>
#include <vector>

namespace lilypad
{

    class RelativePointerManagerV1;
    class ZwpRelativePointerManagerV1;

    class ZwpRelativePointerV1 final : public WaylandResource, public ISeatObserver
    {
    public:
        WL_PROTO_DEFINE( zwp_relative_pointer_v1, 1 );

        ZwpRelativePointerV1( WaylandResourceDesc desc, RelativePointerManagerV1 *manager, WlPointer *pointer );
        ~ZwpRelativePointerV1() override;

        void OnResourceDestroyed() override;
        void OnSeatDestroyed( Seat &seat ) override;

        void SendRelativeMotion( u64 timeUsec, double dx, double dy, double dxUnaccel, double dyUnaccel );
        bool IsInert() const { return m_inert; }

    private:
        friend class RelativePointerManagerV1;

        void MakeInert();

        RelativePointerManagerV1 *m_manager = nullptr;
        Seat *m_seat = nullptr;
        wl_resource *m_pointerResource = nullptr;
        WaylandListener m_pointerDestroy;
        bool m_inert = false;
    };

    inline const struct zwp_relative_pointer_v1_interface ZwpRelativePointerV1::Implementation =
    {
        WL_PROTO_DESTROY( destroy ),
    };

    class ZwpRelativePointerManagerV1 final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( zwp_relative_pointer_manager_v1, 1 );

        ZwpRelativePointerManagerV1( WaylandResourceDesc desc, RelativePointerManagerV1 *manager = nullptr );
        ~ZwpRelativePointerManagerV1() override;

        void OnResourceDestroyed() override;

        void wire_get_relative_pointer( u32 id, wl_resource *pointerResource );

    private:
        friend class RelativePointerManagerV1;

        RelativePointerManagerV1 *m_manager = nullptr;
    };

    inline const struct zwp_relative_pointer_manager_v1_interface ZwpRelativePointerManagerV1::Implementation =
    {
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( ZwpRelativePointerManagerV1, get_relative_pointer ),
    };

    class RelativePointerManagerV1 : public NonCopyable
    {
    public:
        explicit RelativePointerManagerV1( WaylandDisplay *display );
        ~RelativePointerManagerV1();

        void SendRelativeMotion( Seat *seat, u64 timeUsec, double dx, double dy, double dxUnaccel, double dyUnaccel );
        WaylandGlobal *GetGlobal() const { return m_global.get(); }

    private:
        friend class ZwpRelativePointerV1;
        friend class ZwpRelativePointerManagerV1;

        std::vector<ZwpRelativePointerManagerV1 *> m_clients;
        std::vector<ZwpRelativePointerV1 *> m_relativePointers;
        Rc<WaylandGlobal> m_global;
    };

}
