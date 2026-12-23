#include <Lilypad/Wayland/WP/zwp_relative_pointer_v1.h>

#include <algorithm>

namespace lilypad
{

    ZwpRelativePointerV1::ZwpRelativePointerV1(
        WaylandResourceDesc desc,
        RelativePointerManagerV1 *manager,
        WlPointer *pointer )
        : WaylandResource{ desc }
        , m_pointerDestroy{ [this]( void * ) { MakeInert(); } }
    {
        wl_list_init( &m_pointerDestroy.Get()->link );

        if ( !manager || !pointer || !pointer->GetSeat() || !pointer->IsAlive() )
        {
            m_inert = true;
            return;
        }

        m_manager = manager;
        m_seat = pointer->GetSeat();
        m_pointerResource = pointer->GetResource();

        m_manager->m_relativePointers.push_back( this );
        m_seat->AddObserver( this );
        wl_resource_add_destroy_listener( m_pointerResource, m_pointerDestroy.Get() );
    }

    ZwpRelativePointerV1::~ZwpRelativePointerV1()
    {
        MakeInert();
    }

    void ZwpRelativePointerV1::OnResourceDestroyed()
    {
        MakeInert();
    }

    void ZwpRelativePointerV1::OnSeatDestroyed( Seat & )
    {
        MakeInert();
    }

    void ZwpRelativePointerV1::SendRelativeMotion(
        u64 timeUsec,
        double dx,
        double dy,
        double dxUnaccel,
        double dyUnaccel )
    {
        if ( m_inert || !m_seat || !IsAlive() )
            return;

        zwp_relative_pointer_v1_send_relative_motion(
            m_resource,
            static_cast<u32>( timeUsec >> 32 ),
            static_cast<u32>( timeUsec & 0xffffffffu ),
            wl_fixed_from_double( dx ),
            wl_fixed_from_double( dy ),
            wl_fixed_from_double( dxUnaccel ),
            wl_fixed_from_double( dyUnaccel ) );
    }

    void ZwpRelativePointerV1::MakeInert()
    {
        if ( m_inert )
            return;
        m_inert = true;

        wl_list_remove( &m_pointerDestroy.Get()->link );
        wl_list_init( &m_pointerDestroy.Get()->link );

        if ( m_seat )
        {
            m_seat->RemoveObserver( this );
            m_seat = nullptr;
        }

        if ( m_manager )
        {
            std::erase( m_manager->m_relativePointers, this );
            m_manager = nullptr;
        }

        m_pointerResource = nullptr;
    }


    ZwpRelativePointerManagerV1::ZwpRelativePointerManagerV1(
        WaylandResourceDesc desc,
        RelativePointerManagerV1 *manager )
        : WaylandResource{ desc }
        , m_manager{ manager }
    {
        if ( m_manager )
            m_manager->m_clients.push_back( this );
    }

    ZwpRelativePointerManagerV1::~ZwpRelativePointerManagerV1()
    {
        OnResourceDestroyed();
    }

    void ZwpRelativePointerManagerV1::OnResourceDestroyed()
    {
        if ( m_manager )
        {
            std::erase( m_manager->m_clients, this );
            m_manager = nullptr;
        }
    }

    void ZwpRelativePointerManagerV1::wire_get_relative_pointer( u32 id, wl_resource *pointerResource )
    {
        WlPointer *pointer = WlPointer::TryFromResource( pointerResource );
        WaylandResource::Create<ZwpRelativePointerV1>( GetClient(), m_version, id, m_manager, pointer );
    }


    RelativePointerManagerV1::RelativePointerManagerV1( WaylandDisplay *display )
        : m_global{ WaylandGlobal::Create<ZwpRelativePointerManagerV1>( display->GetWlDisplay(), this ) }
    {
    }

    RelativePointerManagerV1::~RelativePointerManagerV1()
    {
        for ( ZwpRelativePointerManagerV1 *client : m_clients )
            client->m_manager = nullptr;
        m_clients.clear();

        std::vector<PrivateRc<ZwpRelativePointerV1>> pointers;
        pointers.reserve( m_relativePointers.size() );
        for ( ZwpRelativePointerV1 *pointer : m_relativePointers )
            pointers.emplace_back( pointer );

        for ( const PrivateRc<ZwpRelativePointerV1> &pointer : pointers )
            pointer->MakeInert();
        m_relativePointers.clear();
    }

    void RelativePointerManagerV1::SendRelativeMotion(
        Seat *seat,
        u64 timeUsec,
        double dx,
        double dy,
        double dxUnaccel,
        double dyUnaccel )
    {
        if ( !seat )
            return;

        wl_client *focusedClient = seat->GetPointerFocusClient();
        if ( !focusedClient )
            return;

        for ( ZwpRelativePointerV1 *pointer : m_relativePointers )
        {
            if ( !pointer->IsInert() && pointer->m_seat == seat && pointer->GetClient() == focusedClient )
                pointer->SendRelativeMotion( timeUsec, dx, dy, dxUnaccel, dyUnaccel );
        }
    }

}
