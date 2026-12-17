#pragma once

#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/NonCopyable.h>
#include <Lilypad/Utils/ObserverList.h>
#include <Lilypad/Utils/Region.h>
#include <Lilypad/Wayland/Core/wl_region.h>
#include <Lilypad/Wayland/Core/wl_seat.h>
#include <Lilypad/Wayland/Core/wl_surface.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>

#include <pointer-constraints-unstable-v1-protocol.h>
#include <vector>

namespace lilypad
{

    class PointerConstraintsV1;
    class ZwpPointerConstraintsV1;
    class PointerConstraintV1;

    enum class PointerConstraintType
    {
        Locked,
        Confined,
    };

    struct PointerConstraintCursorHint
    {
        bool enabled = false;
        double x = 0.0;
        double y = 0.0;
    };

    struct PointerConstraintState
    {
        Region region;
        bool hasRegion = false;
        PointerConstraintCursorHint cursorHint;
    };

    class IPointerConstraintV1Observer
    {
    public:
        virtual ~IPointerConstraintV1Observer() = default;
        virtual void OnSetRegion( PointerConstraintV1 & ) {}
        virtual void OnDestroy( PointerConstraintV1 & ) {}
    };

    class IPointerConstraintsV1Observer
    {
    public:
        virtual ~IPointerConstraintsV1Observer() = default;
        virtual void OnNewConstraint( PointerConstraintV1 & ) {}
    };

    class PointerConstraintV1 : public WaylandResource, public IWlSurfaceObserver, public ISeatObserver
    {
    public:
        PointerConstraintV1(
            WaylandResourceDesc desc,
            PointerConstraintsV1 *manager,
            WlSurface *surface,
            Seat *seat,
            const Region *initialRegion,
            PointerConstraintType type,
            zwp_pointer_constraints_v1_lifetime lifetime );
        ~PointerConstraintV1() override;

        void OnResourceDestroyed() override;
        void OnSyncCommit( WlSurface &surface ) override;
        void OnSurfaceDestroyed( WlSurface &surface ) override;
        void OnSeatDestroyed( Seat &seat ) override;

        void AddObserver( IPointerConstraintV1Observer *observer );
        void RemoveObserver( IPointerConstraintV1Observer *observer );

        void SendActivated();
        void SendDeactivated();

        WlSurface *GetSurface() const { return m_surface; }
        Seat *GetSeat() const { return m_seat; }
        PointerConstraintType GetType() const { return m_type; }
        zwp_pointer_constraints_v1_lifetime GetLifetime() const { return m_lifetime; }
        const PointerConstraintState &GetCurrent() const { return m_current; }
        const Region &GetEffectiveRegion() const { return m_effectiveRegion; }
        bool IsActive() const { return m_active; }
        bool IsInert() const { return m_cleanedUp; }

    protected:
        void HandleSetRegion( wl_resource *regionResource );
        void HandleSetCursorPositionHint( wl_fixed_t x, wl_fixed_t y );

    private:
        friend class PointerConstraintsV1;

        bool UpdateRegion();
        void Cleanup();

        PointerConstraintsV1 *m_manager = nullptr;
        WlSurface *m_surface = nullptr;
        Seat *m_seat = nullptr;
        PointerConstraintType m_type = PointerConstraintType::Locked;
        zwp_pointer_constraints_v1_lifetime m_lifetime = ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT;

        PointerConstraintState m_pending;
        PointerConstraintState m_current;
        bool m_hasPendingRegion = false;
        bool m_hasPendingHint = false;
        Region m_effectiveRegion;

        bool m_active = false;
        bool m_cleanedUp = false;
        ObserverList<IPointerConstraintV1Observer> m_observers;
    };

    class ZwpLockedPointerV1 final : public PointerConstraintV1
    {
    public:
        WL_PROTO_DEFINE( zwp_locked_pointer_v1, 1 );
        using PointerConstraintV1::PointerConstraintV1;

        void wire_set_cursor_position_hint( wl_fixed_t x, wl_fixed_t y )
        {
            HandleSetCursorPositionHint( x, y );
        }

        void wire_set_region( wl_resource *regionResource )
        {
            HandleSetRegion( regionResource );
        }
    };

    inline const struct zwp_locked_pointer_v1_interface ZwpLockedPointerV1::Implementation =
    {
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( ZwpLockedPointerV1, set_cursor_position_hint ),
        WL_PROTO_WIRE( ZwpLockedPointerV1, set_region ),
    };

    class ZwpConfinedPointerV1 final : public PointerConstraintV1
    {
    public:
        WL_PROTO_DEFINE( zwp_confined_pointer_v1, 1 );
        using PointerConstraintV1::PointerConstraintV1;

        void wire_set_region( wl_resource *regionResource )
        {
            HandleSetRegion( regionResource );
        }
    };

    inline const struct zwp_confined_pointer_v1_interface ZwpConfinedPointerV1::Implementation =
    {
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( ZwpConfinedPointerV1, set_region ),
    };

    class ZwpPointerConstraintsV1 final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( zwp_pointer_constraints_v1, 1 );

        ZwpPointerConstraintsV1( WaylandResourceDesc desc, PointerConstraintsV1 *manager = nullptr );
        ~ZwpPointerConstraintsV1() override;

        void OnResourceDestroyed() override;

        void wire_lock_pointer(
            u32 id,
            wl_resource *surfaceResource,
            wl_resource *pointerResource,
            wl_resource *regionResource,
            u32 lifetime );
        void wire_confine_pointer(
            u32 id,
            wl_resource *surfaceResource,
            wl_resource *pointerResource,
            wl_resource *regionResource,
            u32 lifetime );

    private:
        friend class PointerConstraintsV1;

        void CreateConstraint(
            u32 id,
            wl_resource *surfaceResource,
            wl_resource *pointerResource,
            wl_resource *regionResource,
            u32 lifetime,
            PointerConstraintType type );

        PointerConstraintsV1 *m_manager = nullptr;
    };

    inline const struct zwp_pointer_constraints_v1_interface ZwpPointerConstraintsV1::Implementation =
    {
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( ZwpPointerConstraintsV1, lock_pointer ),
        WL_PROTO_WIRE( ZwpPointerConstraintsV1, confine_pointer ),
    };

    class PointerConstraintsV1 : public NonCopyable
    {
    public:
        explicit PointerConstraintsV1( WaylandDisplay *display );
        ~PointerConstraintsV1();

        void AddObserver( IPointerConstraintsV1Observer *observer );
        void RemoveObserver( IPointerConstraintsV1Observer *observer );

        PointerConstraintV1 *ConstraintForSurface( const WlSurface *surface, const Seat *seat ) const;
        WaylandGlobal *GetGlobal() const { return m_global.get(); }

    private:
        friend class PointerConstraintV1;
        friend class ZwpPointerConstraintsV1;

        void NotifyNewConstraint( PointerConstraintV1 &constraint );

        std::vector<ZwpPointerConstraintsV1 *> m_clients;
        std::vector<PointerConstraintV1 *> m_constraints;
        ObserverList<IPointerConstraintsV1Observer> m_observers;
        Rc<WaylandGlobal> m_global;
    };

}
