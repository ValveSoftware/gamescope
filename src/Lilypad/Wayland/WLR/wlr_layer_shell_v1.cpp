#include <Lilypad/Wayland/WLR/wlr_layer_shell_v1.h>

#include <algorithm>
#include <limits>
#include <string_view>

namespace lilypad
{

    WlrLayerSurfaceV1::WlrLayerSurfaceV1(
        WaylandResourceDesc desc,
        WlSurface *surface,
        WaylandOutput *output,
        zwlr_layer_shell_v1_layer layer,
        std::string ns )
        : WaylandResource{ desc }
        , IWaylandSurfaceRole{ surface, k_RoleName }
        , m_surface{ surface }
        , m_output{ output }
        , m_namespace{ std::move( ns ) }
    {
        m_pending.layer = layer;
        m_current.layer = layer;
        if ( m_output )
            m_output->AddObserver( this );
    }

    WlrLayerSurfaceV1::~WlrLayerSurfaceV1()
    {
        DismissPopups();
        CleanupSurface();
    }

    WlrLayerSurfaceV1 *WlrLayerSurfaceV1::TryFromResource( wl_resource *resource )
    {
        return WaylandResource::TryFromWlResource<WlrLayerSurfaceV1>( resource );
    }

    WlrLayerSurfaceV1 *WlrLayerSurfaceV1::TryFromSurface( WlSurface *surface )
    {
        return surface ? surface->TryGetRole<WlrLayerSurfaceV1>() : nullptr;
    }

    void WlrLayerSurfaceV1::OnResourceDestroyed()
    {
        DismissPopups();
        CleanupSurface();
    }

    void WlrLayerSurfaceV1::OnSurfaceDestroyed()
    {
        CleanupSurface();
    }

    void WlrLayerSurfaceV1::OnOutputDestroyed( WaylandOutput &output )
    {
        if ( m_output == &output )
        {
            output.RemoveObserver( this );
            m_output = nullptr;
        }
    }

    bool WlrLayerSurfaceV1::OnClientCommit()
    {
        if ( m_cleanedUp || m_closed || !m_surface )
            return false;

        constexpr u32 k_HorizAnchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
        if ( m_pending.desiredWidth == 0 && ( m_pending.anchor & k_HorizAnchors ) != k_HorizAnchors )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
                "width 0 requested without setting left and right anchors" );
            return true;
        }

        constexpr u32 k_VertAnchors = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
        if ( m_pending.desiredHeight == 0 && ( m_pending.anchor & k_VertAnchors ) != k_VertAnchors )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
                "height 0 requested without setting top and bottom anchors" );
            return true;
        }

        if ( !m_configured && m_surface->WillHaveBufferOnCommit() )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                "layer_surface has never been configured" );
            return true;
        }

        return false;
    }

    void WlrLayerSurfaceV1::OnCommit()
    {
        if ( m_cleanedUp || m_closed || !m_surface )
            return;

        PrivateRc<WlrLayerSurfaceV1> self{ this };

        u32 configureWidth = m_current.configureWidth;
        u32 configureHeight = m_current.configureHeight;
        u32 configureSerial = m_current.configureSerial;
        if ( m_hasPendingConfigure )
        {
            configureWidth = m_pendingConfigure.width;
            configureHeight = m_pendingConfigure.height;
            configureSerial = m_pendingConfigure.serial;
            m_hasPendingConfigure = false;
        }

        m_current = m_pending;
        m_current.configureWidth = configureWidth;
        m_current.configureHeight = configureHeight;
        m_current.configureSerial = configureSerial;

        bool hasBuffer = m_surface->HasBuffer();
        if ( m_mapped && !hasBuffer )
        {
            Unmap();
            if ( m_cleanedUp || m_closed || !IsAlive() )
                return;
        }
        else
        {
            m_initialCommit = !m_initialized;
            m_initialized = true;
        }

        if ( !m_mapped && hasBuffer && m_configured )
        {
            m_mapped = true;
            m_observers.Notify( [&]( IWlrLayerSurfaceV1Observer &observer )
            {
                observer.OnMap( *this );
            } );
            if ( m_cleanedUp || m_closed || !IsAlive() )
                return;
        }

        m_observers.Notify( [&]( IWlrLayerSurfaceV1Observer &observer )
        {
            observer.OnCommit( *this );
        } );
    }

    XdgBox WlrLayerSurfaceV1::GetPopupParentGeometry() const
    {
        if ( !m_surface )
            return {};

        return { 0, 0, m_surface->GetWidth(), m_surface->GetHeight() };
    }

    void WlrLayerSurfaceV1::AddPopup( XdgPopup *popup )
    {
        if ( popup && !std::ranges::contains( m_popups, popup ) )
            m_popups.push_back( popup );
    }

    void WlrLayerSurfaceV1::RemovePopup( XdgPopup *popup )
    {
        std::erase( m_popups, popup );
    }

    XdgPopup *WlrLayerSurfaceV1::GetTopmostPopup() const
    {
        return m_popups.empty() ? nullptr : m_popups.back();
    }

    void WlrLayerSurfaceV1::AddObserver( IWlrLayerSurfaceV1Observer *observer )
    {
        m_observers.Add( observer );
    }

    void WlrLayerSurfaceV1::RemoveObserver( IWlrLayerSurfaceV1Observer *observer )
    {
        m_observers.Remove( observer );
    }

    void WlrLayerSurfaceV1::wire_set_size( u32 width, u32 height )
    {
        if ( m_cleanedUp || m_closed )
            return;

        if ( width > static_cast<u32>( std::numeric_limits<i32>::max() ) ||
             height > static_cast<u32>( std::numeric_limits<i32>::max() ) )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
                "layer_surface size cannot exceed INT32_MAX" );
            return;
        }

        m_pending.desiredWidth = width;
        m_pending.desiredHeight = height;
    }

    void WlrLayerSurfaceV1::wire_set_anchor( u32 anchor )
    {
        if ( m_cleanedUp || m_closed )
            return;

        if ( !zwlr_layer_surface_v1_anchor_is_valid( anchor, m_version ) )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR,
                "invalid anchor %u", anchor );
            return;
        }

        m_pending.anchor = anchor;
    }

    void WlrLayerSurfaceV1::wire_set_exclusive_zone( i32 zone )
    {
        if ( m_cleanedUp || m_closed )
            return;

        m_pending.exclusiveZone = zone;
    }

    void WlrLayerSurfaceV1::wire_set_margin( i32 top, i32 right, i32 bottom, i32 left )
    {
        if ( m_cleanedUp || m_closed )
            return;

        m_pending.margin = { top, right, bottom, left };
    }

    void WlrLayerSurfaceV1::wire_set_keyboard_interactivity( u32 interactivity )
    {
        if ( m_cleanedUp || m_closed )
            return;

        if ( m_version < ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND_SINCE_VERSION )
        {
            m_pending.keyboardInteractivity = interactivity
                ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
                : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
            return;
        }

        if ( !zwlr_layer_surface_v1_keyboard_interactivity_is_valid( interactivity, m_version ) )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY,
                "wrong keyboard interactivity value: %u", interactivity );
            return;
        }

        m_pending.keyboardInteractivity = static_cast<zwlr_layer_surface_v1_keyboard_interactivity>( interactivity );
    }

    void WlrLayerSurfaceV1::wire_get_popup( wl_resource *popupResource )
    {
        if ( m_cleanedUp || m_closed )
        {
            XdgPopup *popup = XdgPopup::TryFromResource( popupResource );
            if ( popup && !popup->GetParent() )
                popup->SendPopupDone();
            return;
        }

        XdgPopup *popup = XdgPopup::TryFromResource( popupResource );
        if ( !popup || !popup->SetParent( this ) )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                "xdg_popup already has a parent" );
            return;
        }

        m_observers.Notify( [&]( IWlrLayerSurfaceV1Observer &observer )
        {
            observer.OnNewPopup( *this, *popup );
        } );
    }

    void WlrLayerSurfaceV1::wire_ack_configure( u32 serial )
    {
        if ( m_cleanedUp || m_closed )
            return;

        auto iter = std::ranges::find( m_configureList, serial, &ConfigureEntry::serial );
        if ( iter == m_configureList.end() )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                "wrong configure serial: %u", serial );
            return;
        }

        m_pendingConfigure = *iter;
        m_hasPendingConfigure = true;
        m_configureList.erase( m_configureList.begin(), iter + 1 );
        m_configured = true;
    }

    void WlrLayerSurfaceV1::wire_set_layer( u32 layer )
    {
        if ( m_cleanedUp || m_closed )
            return;

        if ( !zwlr_layer_shell_v1_layer_is_valid( layer, m_version ) )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                "invalid layer %u", layer );
            return;
        }

        m_pending.layer = static_cast<zwlr_layer_shell_v1_layer>( layer );
    }

    u32 WlrLayerSurfaceV1::Configure( u32 width, u32 height )
    {
        if ( m_cleanedUp || !IsAlive() || m_closed )
            return 0;

        WaylandDisplay *display = GetDisplay();
        if ( !display )
            return 0;

        u32 serial = display->NextSerial();
        m_configureList.push_back( { serial, width, height } );
        zwlr_layer_surface_v1_send_configure( m_resource, serial, width, height );
        return serial;
    }

    void WlrLayerSurfaceV1::SendClosed()
    {
        if ( m_cleanedUp || m_closed )
            return;

        PrivateRc<WlrLayerSurfaceV1> self{ this };
        m_closed = true;
        Unmap();

        if ( IsAlive() )
            zwlr_layer_surface_v1_send_closed( m_resource );
    }

    void WlrLayerSurfaceV1::ForEachPopupSurface( const std::function<void( WlSurface *, i32, i32 )> &fn ) const
    {
        for ( XdgPopup *popup : m_popups )
        {
            XdgSurface *base = popup->GetBase();
            if ( !base || !base->IsMapped() || !base->GetSurface() )
                continue;

            double popupX = 0.0;
            double popupY = 0.0;
            popup->GetPosition( &popupX, &popupY );

            i64 baseX = static_cast<i64>( popupX );
            i64 baseY = static_cast<i64>( popupY );
            base->GetSurface()->ForEachSurface( [&]( WlSurface *sub, i32 x, i32 y )
            {
                fn( sub, ClampI32( baseX + x ), ClampI32( baseY + y ) );
            } );
            base->ForEachPopupSurface( [&]( WlSurface *sub, i32 x, i32 y )
            {
                fn( sub, ClampI32( baseX + x ), ClampI32( baseY + y ) );
            } );
        }
    }

    WlSurface *WlrLayerSurfaceV1::PopupSurfaceAt( double sx, double sy, double *subX, double *subY ) const
    {
        for ( auto it = m_popups.rbegin(); it != m_popups.rend(); ++it )
        {
            XdgPopup *popup = *it;
            XdgSurface *base = popup->GetBase();
            if ( !base || !base->IsMapped() )
                continue;

            double popupX = 0.0;
            double popupY = 0.0;
            popup->GetPosition( &popupX, &popupY );

            if ( WlSurface *hit = base->SurfaceAt( sx - popupX, sy - popupY, subX, subY ) )
                return hit;
        }

        return nullptr;
    }

    WlSurface *WlrLayerSurfaceV1::SurfaceAt( double sx, double sy, double *subX, double *subY ) const
    {
        if ( WlSurface *popupHit = PopupSurfaceAt( sx, sy, subX, subY ) )
            return popupHit;

        return m_surface ? m_surface->SurfaceAt( sx, sy, subX, subY ) : nullptr;
    }

    void WlrLayerSurfaceV1::DismissPopups()
    {
        std::vector<PrivateRc<XdgPopup>> popups;
        popups.reserve( m_popups.size() );
        for ( XdgPopup *popup : m_popups )
            popups.emplace_back( popup );

        for ( const PrivateRc<XdgPopup> &popup : popups )
        {
            if ( std::ranges::contains( m_popups, popup.get() ) )
                popup->SendPopupDone();
        }
        m_popups.clear();
    }

    void WlrLayerSurfaceV1::Unmap()
    {
        PrivateRc<WlrLayerSurfaceV1> self{ this };
        DismissPopups();

        bool wasMapped = std::exchange( m_mapped, false );
        m_initialized = false;
        m_initialCommit = false;
        m_configured = false;
        m_hasPendingConfigure = false;
        m_configureList.clear();
        m_current.configureWidth = 0;
        m_current.configureHeight = 0;
        m_current.configureSerial = 0;

        if ( wasMapped )
        {
            m_observers.Notify( [&]( IWlrLayerSurfaceV1Observer &observer )
            {
                observer.OnUnmap( *this );
            } );
        }
    }

    void WlrLayerSurfaceV1::CleanupSurface()
    {
        if ( m_cleanedUp )
            return;
        m_cleanedUp = true;

        Unmap();

        if ( m_output )
        {
            m_output->RemoveObserver( this );
            m_output = nullptr;
        }

        m_observers.Notify( [&]( IWlrLayerSurfaceV1Observer &observer )
        {
            observer.OnDestroy( *this );
        } );

        DetachRole();
        m_surface = nullptr;
    }


    ZwlrLayerShellV1::ZwlrLayerShellV1( WaylandResourceDesc desc, WlrLayerShellV1 *shell )
        : WaylandResource{ desc }
        , m_shell{ shell }
    {
        if ( m_shell )
            m_shell->m_clients.push_back( this );
    }

    ZwlrLayerShellV1::~ZwlrLayerShellV1()
    {
        OnResourceDestroyed();
    }

    void ZwlrLayerShellV1::OnResourceDestroyed()
    {
        if ( m_shell )
        {
            std::erase( m_shell->m_clients, this );
            m_shell = nullptr;
        }
    }

    void ZwlrLayerShellV1::wire_get_layer_surface(
        u32 id,
        wl_resource *surfaceResource,
        wl_resource *outputResource,
        u32 layer,
        const char *ns )
    {
        if ( !zwlr_layer_shell_v1_layer_is_valid( layer, m_version ) )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
                "invalid layer %u", layer );
            return;
        }

        WlSurface *surface = WaylandResource::FromWlResource<WlSurface>( surfaceResource );
        if ( !surface || !surface->CanSetRole( WlrLayerSurfaceV1::k_RoleName ) )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SHELL_V1_ERROR_ROLE,
                "wl_surface@%u already has a role", wl_resource_get_id( surfaceResource ) );
            return;
        }

        if ( surface->HasPendingOrCommittedBuffer() )
        {
            wl_resource_post_error( m_resource, ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED,
                "layer_surface must not have a buffer at creation" );
            return;
        }

        WaylandOutput *output = nullptr;
        if ( outputResource )
        {
            if ( WlOutput *wlOutput = WlOutput::TryFromResource( outputResource ) )
                output = wlOutput->GetOutput();
        }

        WlrLayerSurfaceV1 *layerSurface = WaylandResource::Create<WlrLayerSurfaceV1>(
            GetClient(),
            m_version,
            id,
            surface,
            output,
            static_cast<zwlr_layer_shell_v1_layer>( layer ),
            ns ? std::string{ ns } : std::string{} );
        if ( !layerSurface )
            return;

        if ( m_shell )
            m_shell->NotifyNewLayerSurface( *layerSurface );
    }


    WlrLayerShellV1::WlrLayerShellV1( WaylandDisplay *display )
        : m_global{ WaylandGlobal::Create<ZwlrLayerShellV1>( display->GetWlDisplay(), this ) }
    {
    }

    WlrLayerShellV1::~WlrLayerShellV1()
    {
        for ( ZwlrLayerShellV1 *client : m_clients )
            client->m_shell = nullptr;
        m_clients.clear();
    }

    void WlrLayerShellV1::AddObserver( IWlrLayerShellV1Observer *observer )
    {
        m_observers.Add( observer );
    }

    void WlrLayerShellV1::RemoveObserver( IWlrLayerShellV1Observer *observer )
    {
        m_observers.Remove( observer );
    }

    void WlrLayerShellV1::NotifyNewLayerSurface( WlrLayerSurfaceV1 &surface )
    {
        m_observers.Notify( [&]( IWlrLayerShellV1Observer &observer )
        {
            observer.OnNewLayerSurface( surface );
        } );
    }

}
