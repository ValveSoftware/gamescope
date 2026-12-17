#include <Lilypad/Wayland/WP/zwp_pointer_constraints_v1.h>

#include <algorithm>

namespace lilypad
{

    PointerConstraintV1::PointerConstraintV1(
        WaylandResourceDesc desc,
        PointerConstraintsV1 *manager,
        WlSurface *surface,
        Seat *seat,
        const Region *initialRegion,
        PointerConstraintType type,
        zwp_pointer_constraints_v1_lifetime lifetime )
        : WaylandResource{ desc }
        , m_manager{ manager }
        , m_surface{ surface }
        , m_seat{ seat }
        , m_type{ type }
        , m_lifetime{ lifetime }
    {
        if ( !m_manager || !m_surface || !m_seat )
        {
            m_cleanedUp = true;
            m_manager = nullptr;
            m_surface = nullptr;
            m_seat = nullptr;
            return;
        }

        m_manager->m_constraints.push_back( this );
        m_surface->AddObserver( this );
        m_seat->AddObserver( this );

        if ( initialRegion )
        {
            m_current.region = *initialRegion;
            m_current.hasRegion = true;
        }
        UpdateRegion();
    }

    PointerConstraintV1::~PointerConstraintV1()
    {
        Cleanup();
    }

    void PointerConstraintV1::OnResourceDestroyed()
    {
        Cleanup();
    }

    void PointerConstraintV1::OnSurfaceDestroyed( WlSurface & )
    {
        Cleanup();
    }

    void PointerConstraintV1::OnSeatDestroyed( Seat & )
    {
        Cleanup();
    }

    void PointerConstraintV1::AddObserver( IPointerConstraintV1Observer *observer )
    {
        m_observers.Add( observer );
    }

    void PointerConstraintV1::RemoveObserver( IPointerConstraintV1Observer *observer )
    {
        m_observers.Remove( observer );
    }

    void PointerConstraintV1::HandleSetRegion( wl_resource *regionResource )
    {
        if ( m_cleanedUp )
            return;

        if ( regionResource )
        {
            WlRegion *wlRegion = WaylandResource::FromWlResource<WlRegion>( regionResource );
            if ( wlRegion )
            {
                m_pending.region = wlRegion->GetRegion();
                m_pending.hasRegion = true;
            }
            else
            {
                m_pending.region.Clear();
                m_pending.hasRegion = false;
            }
        }
        else
        {
            m_pending.region.Clear();
            m_pending.hasRegion = false;
        }
        m_hasPendingRegion = true;
    }

    void PointerConstraintV1::HandleSetCursorPositionHint( wl_fixed_t x, wl_fixed_t y )
    {
        if ( m_cleanedUp )
            return;

        m_pending.cursorHint =
        {
            .enabled = true,
            .x = wl_fixed_to_double( x ),
            .y = wl_fixed_to_double( y ),
        };
        m_hasPendingHint = true;
    }

    bool PointerConstraintV1::UpdateRegion()
    {
        Region region;
        if ( m_surface && m_surface->HasBuffer() && m_surface->GetWidth() > 0 && m_surface->GetHeight() > 0 )
        {
            region = Region{ 0, 0, static_cast<u32>( m_surface->GetWidth() ), static_cast<u32>( m_surface->GetHeight() ) };
            region.Intersect( m_surface->GetCurrent().inputRegion );
        }

        if ( m_current.hasRegion )
            region.Intersect( m_current.region );

        if ( region == m_effectiveRegion )
            return false;

        m_effectiveRegion = std::move( region );
        return true;
    }

    void PointerConstraintV1::OnSyncCommit( WlSurface & )
    {
        if ( m_cleanedUp )
            return;

        if ( m_hasPendingRegion )
        {
            m_current.region = m_pending.region;
            m_current.hasRegion = m_pending.hasRegion;
            m_hasPendingRegion = false;
        }

        if ( m_hasPendingHint )
        {
            m_current.cursorHint = m_pending.cursorHint;
            m_hasPendingHint = false;
        }

        if ( UpdateRegion() )
        {
            m_observers.Notify( [&]( IPointerConstraintV1Observer &observer )
            {
                observer.OnSetRegion( *this );
            } );
        }
    }

    void PointerConstraintV1::SendActivated()
    {
        if ( m_cleanedUp || !IsAlive() || m_active )
            return;

        m_active = true;
        if ( m_type == PointerConstraintType::Locked )
            zwp_locked_pointer_v1_send_locked( m_resource );
        else
            zwp_confined_pointer_v1_send_confined( m_resource );
    }

    void PointerConstraintV1::SendDeactivated()
    {
        if ( m_cleanedUp || !IsAlive() || !m_active )
            return;

        m_active = false;
        if ( m_type == PointerConstraintType::Locked )
            zwp_locked_pointer_v1_send_unlocked( m_resource );
        else
            zwp_confined_pointer_v1_send_unconfined( m_resource );

        if ( m_lifetime == ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT )
            Cleanup();
    }

    void PointerConstraintV1::Cleanup()
    {
        if ( m_cleanedUp )
            return;
        m_cleanedUp = true;
        m_active = false;

        if ( m_manager )
        {
            std::erase( m_manager->m_constraints, this );
            m_manager = nullptr;
        }

        m_observers.Notify( [&]( IPointerConstraintV1Observer &observer )
        {
            observer.OnDestroy( *this );
        } );
        m_observers.Clear();

        if ( m_surface )
        {
            m_surface->RemoveObserver( this );
            m_surface = nullptr;
        }

        if ( m_seat )
        {
            m_seat->RemoveObserver( this );
            m_seat = nullptr;
        }

        m_effectiveRegion.Clear();
    }


    ZwpPointerConstraintsV1::ZwpPointerConstraintsV1(
        WaylandResourceDesc desc,
        PointerConstraintsV1 *manager )
        : WaylandResource{ desc }
        , m_manager{ manager }
    {
        if ( m_manager )
            m_manager->m_clients.push_back( this );
    }

    ZwpPointerConstraintsV1::~ZwpPointerConstraintsV1()
    {
        OnResourceDestroyed();
    }

    void ZwpPointerConstraintsV1::OnResourceDestroyed()
    {
        if ( m_manager )
        {
            std::erase( m_manager->m_clients, this );
            m_manager = nullptr;
        }
    }

    void ZwpPointerConstraintsV1::wire_lock_pointer(
        u32 id,
        wl_resource *surfaceResource,
        wl_resource *pointerResource,
        wl_resource *regionResource,
        u32 lifetime )
    {
        CreateConstraint(
            id,
            surfaceResource,
            pointerResource,
            regionResource,
            lifetime,
            PointerConstraintType::Locked );
    }

    void ZwpPointerConstraintsV1::wire_confine_pointer(
        u32 id,
        wl_resource *surfaceResource,
        wl_resource *pointerResource,
        wl_resource *regionResource,
        u32 lifetime )
    {
        CreateConstraint(
            id,
            surfaceResource,
            pointerResource,
            regionResource,
            lifetime,
            PointerConstraintType::Confined );
    }

    void ZwpPointerConstraintsV1::CreateConstraint(
        u32 id,
        wl_resource *surfaceResource,
        wl_resource *pointerResource,
        wl_resource *regionResource,
        u32 lifetime,
        PointerConstraintType type )
    {
        WlSurface *surface = WaylandResource::FromWlResource<WlSurface>( surfaceResource );
        WlPointer *pointer = WlPointer::TryFromResource( pointerResource );
        WlRegion *wlRegion = regionResource ? WaylandResource::FromWlResource<WlRegion>( regionResource ) : nullptr;
        const Region *initialRegion = wlRegion ? &wlRegion->GetRegion() : nullptr;

        Seat *seat = pointer ? pointer->GetSeat() : nullptr;
        zwp_pointer_constraints_v1_lifetime enumLifetime =
            static_cast<zwp_pointer_constraints_v1_lifetime>( lifetime );

        if ( !m_manager || !surface || !seat || !zwp_pointer_constraints_v1_lifetime_is_valid( lifetime, m_version ) )
        {
            if ( type == PointerConstraintType::Locked )
            {
                WaylandResource::Create<ZwpLockedPointerV1>(
                    GetClient(), m_version, id, nullptr, nullptr, nullptr, nullptr, type, enumLifetime );
            }
            else
            {
                WaylandResource::Create<ZwpConfinedPointerV1>(
                    GetClient(), m_version, id, nullptr, nullptr, nullptr, nullptr, type, enumLifetime );
            }
            return;
        }

        if ( m_manager->ConstraintForSurface( surface, seat ) )
        {
            wl_resource_post_error(
                m_resource,
                ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                "a pointer constraint with a wl_pointer of the same wl_seat is already on this surface" );
            return;
        }

        PointerConstraintV1 *constraint = nullptr;
        if ( type == PointerConstraintType::Locked )
        {
            constraint = WaylandResource::Create<ZwpLockedPointerV1>(
                GetClient(), m_version, id, m_manager, surface, seat, initialRegion, type, enumLifetime );
        }
        else
        {
            constraint = WaylandResource::Create<ZwpConfinedPointerV1>(
                GetClient(), m_version, id, m_manager, surface, seat, initialRegion, type, enumLifetime );
        }

        if ( constraint && !constraint->IsInert() )
            m_manager->NotifyNewConstraint( *constraint );
    }


    PointerConstraintsV1::PointerConstraintsV1( WaylandDisplay *display )
        : m_global{ WaylandGlobal::Create<ZwpPointerConstraintsV1>( display->GetWlDisplay(), this ) }
    {
    }

    PointerConstraintsV1::~PointerConstraintsV1()
    {
        for ( ZwpPointerConstraintsV1 *client : m_clients )
            client->m_manager = nullptr;
        m_clients.clear();

        std::vector<PrivateRc<PointerConstraintV1>> constraints;
        constraints.reserve( m_constraints.size() );
        for ( PointerConstraintV1 *constraint : m_constraints )
            constraints.emplace_back( constraint );

        for ( const PrivateRc<PointerConstraintV1> &constraint : constraints )
            constraint->Cleanup();
        m_constraints.clear();
    }

    void PointerConstraintsV1::AddObserver( IPointerConstraintsV1Observer *observer )
    {
        m_observers.Add( observer );
    }

    void PointerConstraintsV1::RemoveObserver( IPointerConstraintsV1Observer *observer )
    {
        m_observers.Remove( observer );
    }

    PointerConstraintV1 *PointerConstraintsV1::ConstraintForSurface( const WlSurface *surface, const Seat *seat ) const
    {
        for ( PointerConstraintV1 *constraint : m_constraints )
        {
            if ( !constraint->IsInert() && constraint->GetSurface() == surface && constraint->GetSeat() == seat )
                return constraint;
        }
        return nullptr;
    }

    void PointerConstraintsV1::NotifyNewConstraint( PointerConstraintV1 &constraint )
    {
        m_observers.Notify( [&]( IPointerConstraintsV1Observer &observer )
        {
            observer.OnNewConstraint( constraint );
        } );
    }

}
