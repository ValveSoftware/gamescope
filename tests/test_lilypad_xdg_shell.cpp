#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/Core/wl_output.h>
#include <Lilypad/Wayland/Core/wl_seat.h>
#include <Lilypad/Wayland/Core/wl_shm.h>
#include <Lilypad/Wayland/XDG/xdg_shell.h>

#include <xdg-shell-client-protocol.h>

#include <sys/mman.h>
#include <unistd.h>

using namespace lilypad;

namespace
{
    constexpr int32_t k_nPoolSize = 256 * 256 * 4;

    class XdgTestShmFormats final : public RcObjectOverridable, public IShmFormatProvider
    {
    public:
        RC_FORWARD( RcObjectOverridable )

        const ShmFormatSet &GetSupportedShmFormats() const override
        {
            return m_formats;
        }

        ShmFormatSet m_formats = { DRM_FORMAT_ARGB8888 };
    };

    struct XdgTestShellObserver final : public IXdgShellObserver
    {
        void OnNewToplevel( XdgToplevel &toplevel ) override
        {
            newToplevels.push_back( &toplevel );
            if ( autoConfigureWidth > 0 && autoConfigureHeight > 0 )
            {
                toplevel.SetSize( autoConfigureWidth, autoConfigureHeight );
                toplevel.SetActivated( autoActivate );
            }
        }

        void OnNewPopup( XdgPopup &popup ) override
        {
            newPopups.push_back( &popup );
        }

        void OnPong( XdgWmBase &, uint32_t serial ) override
        {
            pongSerials.push_back( serial );
        }

        std::vector<XdgToplevel *> newToplevels;
        std::vector<XdgPopup *> newPopups;
        std::vector<uint32_t> pongSerials;
        int32_t autoConfigureWidth = 0;
        int32_t autoConfigureHeight = 0;
        bool autoActivate = false;
    };

    struct XdgTestSurfaceObserver final : public IXdgSurfaceObserver
    {
        void OnMap( XdgSurface & ) override { ++mapCount; }
        void OnUnmap( XdgSurface & ) override { ++unmapCount; }
        void OnCommit( XdgSurface &surface ) override
        {
            ++commitCount;
            lastInitialCommit = surface.IsInitialCommit();
            if ( configureOnInitial && surface.IsInitialCommit() )
                surface.ScheduleConfigure();
        }
        void OnDestroy( XdgSurface & ) override { ++destroyCount; }

        bool configureOnInitial = false;
        int mapCount = 0;
        int unmapCount = 0;
        int commitCount = 0;
        int destroyCount = 0;
        bool lastInitialCommit = false;
    };

    struct XdgTestToplevelObserver final : public IXdgToplevelObserver
    {
        void OnRequestMaximize( XdgToplevel & ) override { ++maximizeRequests; }
        void OnRequestFullscreen( XdgToplevel & ) override { ++fullscreenRequests; }
        void OnRequestMinimize( XdgToplevel & ) override { ++minimizeRequests; }
        void OnRequestMove( XdgToplevel &, wl_resource *, uint32_t serial ) override { ++moveRequests; lastSerial = serial; }
        void OnRequestResize( XdgToplevel &, wl_resource *, uint32_t serial, uint32_t edges ) override
        {
            ++resizeRequests;
            lastSerial = serial;
            lastResizeEdges = edges;
        }
        void OnRequestShowWindowMenu( XdgToplevel &, wl_resource *, uint32_t serial, int32_t x, int32_t y ) override
        {
            ++menuRequests;
            lastSerial = serial;
            lastMenuX = x;
            lastMenuY = y;
        }
        void OnSetTitle( XdgToplevel & ) override { ++titleCount; }
        void OnSetAppId( XdgToplevel & ) override { ++appIdCount; }
        void OnSetParent( XdgToplevel & ) override { ++parentCount; }
        void OnDestroy( XdgToplevel & ) override { ++destroyCount; }

        int maximizeRequests = 0;
        int fullscreenRequests = 0;
        int minimizeRequests = 0;
        int moveRequests = 0;
        int resizeRequests = 0;
        int menuRequests = 0;
        int titleCount = 0;
        int appIdCount = 0;
        int parentCount = 0;
        int destroyCount = 0;
        uint32_t lastSerial = 0;
        uint32_t lastResizeEdges = 0;
        int32_t lastMenuX = 0;
        int32_t lastMenuY = 0;
    };

    struct ClientXdgSurfaceEvents
    {
        std::vector<uint32_t> configures;
    };

    struct ClientToplevelEvents
    {
        int configureCount = 0;
        int32_t width = 0;
        int32_t height = 0;
        std::vector<uint32_t> states;
        int closeCount = 0;
        int boundsCount = 0;
        int32_t boundsWidth = 0;
        int32_t boundsHeight = 0;
        int capsCount = 0;
        std::vector<uint32_t> caps;
    };

    struct ClientPopupEvents
    {
        int configureCount = 0;
        int32_t x = 0;
        int32_t y = 0;
        int32_t width = 0;
        int32_t height = 0;
        int popupDoneCount = 0;
        int repositionedCount = 0;
        uint32_t lastRepositionToken = 0;
    };

    const xdg_surface_listener s_XdgSurfaceListener =
    {
        .configure = []( void *data, xdg_surface *, uint32_t serial )
        {
            static_cast<ClientXdgSurfaceEvents *>( data )->configures.push_back( serial );
        },
    };

    const xdg_toplevel_listener s_XdgToplevelListener =
    {
        .configure = []( void *data, xdg_toplevel *, int32_t width, int32_t height, wl_array *states )
        {
            ClientToplevelEvents *ev = static_cast<ClientToplevelEvents *>( data );
            ++ev->configureCount;
            ev->width = width;
            ev->height = height;
            ev->states.clear();
            const uint32_t *ptr = static_cast<const uint32_t *>( states->data );
            size_t count = states->size / sizeof( uint32_t );
            ev->states.assign( ptr, ptr + count );
        },
        .close = []( void *data, xdg_toplevel * )
        {
            ++static_cast<ClientToplevelEvents *>( data )->closeCount;
        },
        .configure_bounds = []( void *data, xdg_toplevel *, int32_t width, int32_t height )
        {
            ClientToplevelEvents *ev = static_cast<ClientToplevelEvents *>( data );
            ++ev->boundsCount;
            ev->boundsWidth = width;
            ev->boundsHeight = height;
        },
        .wm_capabilities = []( void *data, xdg_toplevel *, wl_array *caps )
        {
            ClientToplevelEvents *ev = static_cast<ClientToplevelEvents *>( data );
            ++ev->capsCount;
            ev->caps.clear();
            const uint32_t *ptr = static_cast<const uint32_t *>( caps->data );
            size_t count = caps->size / sizeof( uint32_t );
            ev->caps.assign( ptr, ptr + count );
        },
    };

    const xdg_popup_listener s_XdgPopupListener =
    {
        .configure = []( void *data, xdg_popup *, int32_t x, int32_t y, int32_t width, int32_t height )
        {
            ClientPopupEvents *ev = static_cast<ClientPopupEvents *>( data );
            ++ev->configureCount;
            ev->x = x;
            ev->y = y;
            ev->width = width;
            ev->height = height;
        },
        .popup_done = []( void *data, xdg_popup * )
        {
            ++static_cast<ClientPopupEvents *>( data )->popupDoneCount;
        },
        .repositioned = []( void *data, xdg_popup *, uint32_t token )
        {
            ClientPopupEvents *ev = static_cast<ClientPopupEvents *>( data );
            ++ev->repositionedCount;
            ev->lastRepositionToken = token;
        },
    };

    struct XdgTestFixture
    {
        WaylandTestDisplay server;
        lilypad::Rc<WaylandGlobal> compositorGlobal;
        lilypad::Rc<WaylandGlobal> shmGlobal;
        std::unique_ptr<XdgShell> shell;
        XdgTestShellObserver shellObserver;
        std::unique_ptr<WaylandOutput> output;
        std::unique_ptr<Seat> seat;

        WaylandTestClient client{ server };
        wl_compositor *compositor = nullptr;
        wl_shm *shm = nullptr;
        xdg_wm_base *wmBase = nullptr;
        wl_output *wlOutput = nullptr;
        wl_seat *wlSeat = nullptr;
        std::vector<uint32_t> pings;
        int nFd = -1;

        XdgTestFixture( bool autoPong = true )
        {
            server.Run( [this]
            {
                server.display.LinkShmFormatProvider( new XdgTestShmFormats );
                compositorGlobal = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
                shmGlobal = WaylandGlobal::Create<WlShm>( server.display.GetWlDisplay() );
                shell = std::make_unique<XdgShell>( &server.display );
                shell->AddObserver( &shellObserver );
                output = std::make_unique<WaylandOutput>(
                    server.display.GetWlDisplay(),
                    "DP-1",
                    WaylandOutputMode{ 1920, 1080, 60000 } );
                seat = std::make_unique<Seat>( &server.display, "seat0" );
            } );

            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
            shm = client.Bind<wl_shm>( &wl_shm_interface, 1 );
            wmBase = client.Bind<xdg_wm_base>( &xdg_wm_base_interface, XdgWmBase::Version );
            wlOutput = client.Bind<wl_output>( &wl_output_interface, WlOutput::Version );
            wlSeat = client.Bind<wl_seat>( &wl_seat_interface, WlSeat::Version );

            static const xdg_wm_base_listener s_AutoPongListener =
            {
                .ping = []( void *data, xdg_wm_base *base, uint32_t serial )
                {
                    static_cast<XdgTestFixture *>( data )->pings.push_back( serial );
                    xdg_wm_base_pong( base, serial );
                },
            };
            static const xdg_wm_base_listener s_NoPongListener =
            {
                .ping = []( void *data, xdg_wm_base *, uint32_t serial )
                {
                    static_cast<XdgTestFixture *>( data )->pings.push_back( serial );
                },
            };
            xdg_wm_base_add_listener( wmBase, autoPong ? &s_AutoPongListener : &s_NoPongListener, this );
            REQUIRE( client.Roundtrip() >= 0 );

            nFd = memfd_create( "lilypad-test-xdg", MFD_CLOEXEC );
            REQUIRE( nFd >= 0 );
            REQUIRE( ftruncate( nFd, k_nPoolSize ) == 0 );
        }

        ~XdgTestFixture()
        {
            close( nFd );
            server.Run( [this]
            {
                seat.reset();
                output.reset();
                shell.reset();
                compositorGlobal = nullptr;
                shmGlobal = nullptr;
                server.display.LinkShmFormatProvider( nullptr );
            } );
        }

        wl_buffer *CreateShmBuffer( int32_t width, int32_t height )
        {
            wl_shm_pool *pool = wl_shm_create_pool( shm, nFd, k_nPoolSize );
            wl_buffer *buf = wl_shm_pool_create_buffer( pool, 0, width, height, width * 4, WL_SHM_FORMAT_ARGB8888 );
            wl_shm_pool_destroy( pool );
            return buf;
        }
    };
}

TEST_CASE( "xdg_wm_base ping and pong dispatch to shell observers", "[wayland_xdg_shell]" )
{
    XdgTestFixture test;
    Rc<XdgWmBase> wmBaseObj = test.client.ServerObject<XdgWmBase>( test.wmBase );

    uint32_t serial = 0;
    test.server.Run( [&] { serial = wmBaseObj->SendPing(); } );
    REQUIRE( serial != 0 );
    REQUIRE( test.client.Roundtrip() >= 0 );
    // Extra roundtrip ensures client pong reaches server before reading shellObserver.
    REQUIRE( test.client.Roundtrip() >= 0 );

    REQUIRE( test.pings == std::vector<uint32_t>{ serial } );
    REQUIRE( test.shellObserver.pongSerials == std::vector<uint32_t>{ serial } );

    test.server.Run( [&] { wmBaseObj = nullptr; } );
}

TEST_CASE( "xdg_toplevel configure, map, unmap, and remap lifecycle", "[wayland_xdg_shell]" )
{
    XdgTestFixture test;

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    xdg_surface *xdgSurface = xdg_wm_base_get_xdg_surface( test.wmBase, surface );
    ClientXdgSurfaceEvents xdgEvents;
    xdg_surface_add_listener( xdgSurface, &s_XdgSurfaceListener, &xdgEvents );

    xdg_toplevel *toplevel = xdg_surface_get_toplevel( xdgSurface );
    ClientToplevelEvents tlEvents;
    xdg_toplevel_add_listener( toplevel, &s_XdgToplevelListener, &tlEvents );

    Rc<XdgSurface> xdgObj = test.client.ServerObject<XdgSurface>( xdgSurface );
    Rc<XdgToplevel> tlObj = test.client.ServerObject<XdgToplevel>( toplevel );

    XdgTestSurfaceObserver surfaceObs;
    test.server.Run( [&]
    {
        surfaceObs.configureOnInitial = true;
        xdgObj->AddObserver( &surfaceObs );
        tlObj->SetSize( 800, 600 );
        tlObj->SetActivated( true );
        tlObj->SetMaximized( true );
        tlObj->SetFullscreen( false );
        tlObj->SetTiled( XdgTiledLeft | XdgTiledRight );
        tlObj->SetSuspended( true );
        tlObj->SetBounds( 1920, 1080 );
    } );
    REQUIRE( test.shellObserver.newToplevels.size() == 1 );
    REQUIRE( xdgEvents.configures.empty() );

    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    REQUIRE( surfaceObs.commitCount == 1 );
    REQUIRE( surfaceObs.lastInitialCommit );
    REQUIRE( surfaceObs.mapCount == 0 );
    REQUIRE( xdgEvents.configures.size() == 1 );
    REQUIRE( tlEvents.configureCount == 1 );
    REQUIRE( tlEvents.width == 800 );
    REQUIRE( tlEvents.height == 600 );
    REQUIRE( tlEvents.boundsCount == 1 );
    REQUIRE( tlEvents.boundsWidth == 1920 );
    REQUIRE( tlEvents.boundsHeight == 1080 );
    REQUIRE( tlEvents.capsCount == 1 );
    REQUIRE( tlEvents.caps.size() == 4 );
    REQUIRE( std::ranges::contains( tlEvents.caps, uint32_t( XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE ) ) );
    REQUIRE( std::ranges::contains( tlEvents.states, uint32_t( XDG_TOPLEVEL_STATE_ACTIVATED ) ) );
    REQUIRE( std::ranges::contains( tlEvents.states, uint32_t( XDG_TOPLEVEL_STATE_MAXIMIZED ) ) );
    REQUIRE( std::ranges::contains( tlEvents.states, uint32_t( XDG_TOPLEVEL_STATE_TILED_LEFT ) ) );
    REQUIRE( std::ranges::contains( tlEvents.states, uint32_t( XDG_TOPLEVEL_STATE_TILED_RIGHT ) ) );
    REQUIRE( std::ranges::contains( tlEvents.states, uint32_t( XDG_TOPLEVEL_STATE_SUSPENDED ) ) );

    wl_buffer *buf = test.CreateShmBuffer( 64, 48 );
    xdg_surface_ack_configure( xdgSurface, xdgEvents.configures.back() );
    xdg_surface_set_window_geometry( xdgSurface, 4, 6, 50, 40 );
    wl_surface_attach( surface, buf, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    bool isMapped = false;
    bool isConfigured = false;
    bool isInitialCommit = true;
    XdgBox geometry;
    XdgToplevelConfigureState currentCfg;
    test.server.Run( [&]
    {
        isMapped = xdgObj->IsMapped();
        isConfigured = xdgObj->IsConfigured();
        isInitialCommit = xdgObj->IsInitialCommit();
        geometry = xdgObj->GetGeometry();
        currentCfg = tlObj->GetCurrentConfigure();
    } );
    REQUIRE( isMapped );
    REQUIRE( isConfigured );
    REQUIRE( !isInitialCommit );
    REQUIRE( surfaceObs.mapCount == 1 );
    REQUIRE( geometry == XdgBox{ 4, 6, 50, 40 } );
    REQUIRE( currentCfg.width == 800 );
    REQUIRE( currentCfg.height == 600 );
    REQUIRE( currentCfg.activated );

    test.server.Run( [&] { tlObj->SetActivated( false ); } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( xdgEvents.configures.size() == 2 );
    REQUIRE( tlEvents.configureCount == 2 );
    REQUIRE( !std::ranges::contains( tlEvents.states, uint32_t( XDG_TOPLEVEL_STATE_ACTIVATED ) ) );

    test.server.Run( [&] { tlObj->SendClose(); } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( tlEvents.closeCount == 1 );

    wl_surface_attach( surface, nullptr, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    bool initializedAfterUnmap = true;
    test.server.Run( [&]
    {
        isMapped = xdgObj->IsMapped();
        isConfigured = xdgObj->IsConfigured();
        initializedAfterUnmap = xdgObj->IsInitialized();
    } );
    REQUIRE( !isMapped );
    REQUIRE( !isConfigured );
    REQUIRE( !initializedAfterUnmap );
    REQUIRE( surfaceObs.unmapCount == 1 );

    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( surfaceObs.lastInitialCommit );
    REQUIRE( xdgEvents.configures.size() == 3 );
    REQUIRE( tlEvents.capsCount == 2 );

    xdg_surface_ack_configure( xdgSurface, xdgEvents.configures.back() );
    wl_surface_attach( surface, buf, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( surfaceObs.mapCount == 2 );

    xdg_toplevel_destroy( toplevel );
    xdg_surface_destroy( xdgSurface );
    wl_surface_destroy( surface );
    wl_buffer_destroy( buf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    test.server.Run( [&]
    {
        tlObj = nullptr;
        xdgObj = nullptr;
    } );
}

TEST_CASE( "xdg_toplevel metadata, fullscreen output observer, and parent relations", "[wayland_xdg_shell]" )
{
    XdgTestFixture test;

    wl_surface *parentSurf = wl_compositor_create_surface( test.compositor );
    xdg_surface *parentXdg = xdg_wm_base_get_xdg_surface( test.wmBase, parentSurf );
    xdg_toplevel *parentTl = xdg_surface_get_toplevel( parentXdg );

    wl_surface *surf = wl_compositor_create_surface( test.compositor );
    xdg_surface *xdg = xdg_wm_base_get_xdg_surface( test.wmBase, surf );
    ClientXdgSurfaceEvents xdgEvents;
    xdg_surface_add_listener( xdg, &s_XdgSurfaceListener, &xdgEvents );
    xdg_toplevel *tl = xdg_surface_get_toplevel( xdg );

    Rc<XdgSurface> xdgObj = test.client.ServerObject<XdgSurface>( xdg );
    Rc<XdgToplevel> parentObj = test.client.ServerObject<XdgToplevel>( parentTl );
    Rc<XdgToplevel> tlObj = test.client.ServerObject<XdgToplevel>( tl );

    XdgTestToplevelObserver tlObs;
    test.server.Run( [&] { tlObj->AddObserver( &tlObs ); } );

    xdg_toplevel_set_title( tl, "Main Window" );
    xdg_toplevel_set_app_id( tl, "org.example.App" );
    xdg_toplevel_set_parent( tl, parentTl );
    xdg_toplevel_set_maximized( tl );
    xdg_toplevel_set_fullscreen( tl, test.wlOutput );
    xdg_toplevel_set_minimized( tl );
    xdg_toplevel_set_min_size( tl, 100, 80 );
    xdg_toplevel_set_max_size( tl, 800, 600 );
    wl_surface_commit( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    std::string title, appId;
    XdgToplevel *recordedParent = nullptr;
    XdgToplevelRequested requested;
    XdgToplevelSizeLimits limits;
    test.server.Run( [&]
    {
        title = tlObj->GetTitle();
        appId = tlObj->GetAppId();
        recordedParent = tlObj->GetParent();
        requested = tlObj->GetRequested();
        limits = tlObj->GetCurrentSizeLimits();
    } );
    REQUIRE( title == "Main Window" );
    REQUIRE( appId == "org.example.App" );
    REQUIRE( recordedParent == parentObj.get() );
    REQUIRE( requested.maximized );
    REQUIRE( requested.fullscreen );
    REQUIRE( requested.minimized );
    REQUIRE( requested.fullscreenOutput == test.output.get() );
    REQUIRE( limits.minWidth == 100 );
    REQUIRE( limits.minHeight == 80 );
    REQUIRE( limits.maxWidth == 800 );
    REQUIRE( limits.maxHeight == 600 );
    REQUIRE( tlObs.titleCount == 1 );
    REQUIRE( tlObs.appIdCount == 1 );
    REQUIRE( tlObs.parentCount == 1 );
    REQUIRE( tlObs.maximizeRequests == 1 );
    REQUIRE( tlObs.fullscreenRequests == 1 );
    REQUIRE( tlObs.minimizeRequests == 1 );

    WaylandOutput *fullscreenOutAfterDestroy = test.output.get();
    test.server.Run( [&]
    {
        test.output.reset();
        fullscreenOutAfterDestroy = tlObj->GetRequested().fullscreenOutput;
    } );
    REQUIRE( fullscreenOutAfterDestroy == nullptr );

    uint32_t cfgSerial = 0;
    test.server.Run( [&] { cfgSerial = xdgObj->SendConfigure(); } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    xdg_surface_ack_configure( xdg, cfgSerial );
    xdg_toplevel_move( tl, test.wlSeat, 101 );
    xdg_toplevel_resize( tl, test.wlSeat, 102, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT );
    xdg_toplevel_show_window_menu( tl, test.wlSeat, 103, 12, 34 );
    REQUIRE( test.client.Roundtrip() >= 0 );

    REQUIRE( tlObs.moveRequests == 1 );
    REQUIRE( tlObs.resizeRequests == 1 );
    REQUIRE( tlObs.lastResizeEdges == XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT );
    REQUIRE( tlObs.menuRequests == 1 );
    REQUIRE( tlObs.lastSerial == 103 );
    REQUIRE( tlObs.lastMenuX == 12 );
    REQUIRE( tlObs.lastMenuY == 34 );

    xdg_toplevel_destroy( parentTl );
    xdg_surface_destroy( parentXdg );
    wl_surface_destroy( parentSurf );
    REQUIRE( test.client.Roundtrip() >= 0 );
    test.server.Run( [&] { recordedParent = tlObj->GetParent(); } );
    REQUIRE( recordedParent == nullptr );

    xdg_toplevel_destroy( tl );
    xdg_surface_destroy( xdg );
    wl_surface_destroy( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( tlObs.destroyCount == 1 );

    test.server.Run( [&]
    {
        tlObj = nullptr;
        parentObj = nullptr;
        xdgObj = nullptr;
    } );
}

TEST_CASE( "xdg_positioner geometry and xdg_popup nesting, reposition, and dismissal", "[wayland_xdg_shell]" )
{
    XdgTestFixture test;

    xdg_positioner *pos = xdg_wm_base_create_positioner( test.wmBase );
    xdg_positioner_set_size( pos, 40, 20 );
    xdg_positioner_set_anchor_rect( pos, 100, 50, 30, 10 );
    xdg_positioner_set_anchor( pos, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT );
    xdg_positioner_set_gravity( pos, XDG_POSITIONER_GRAVITY_TOP_LEFT );
    xdg_positioner_set_offset( pos, 5, -3 );
    xdg_positioner_set_reactive( pos );

    Rc<XdgPositioner> posObj = test.client.ServerObject<XdgPositioner>( pos );
    XdgBox computedGeom;
    test.server.Run( [&] { computedGeom = posObj->GetRules().GetGeometry(); } );
    // Bottom-right of (100,50 30x10) is (130, 60). Top-left gravity subtracts (40, 20) -> (90, 40). Plus offset (5, -3) -> (95, 37).
    REQUIRE( computedGeom == XdgBox{ 95, 37, 40, 20 } );
    test.server.Run( [&] { posObj = nullptr; } );

    wl_surface *parentSurf = wl_compositor_create_surface( test.compositor );
    xdg_surface *parentXdg = xdg_wm_base_get_xdg_surface( test.wmBase, parentSurf );
    ClientXdgSurfaceEvents parentXdgEvents;
    xdg_surface_add_listener( parentXdg, &s_XdgSurfaceListener, &parentXdgEvents );
    xdg_toplevel *parentTl = xdg_surface_get_toplevel( parentXdg );

    Rc<XdgSurface> parentXdgObj = test.client.ServerObject<XdgSurface>( parentXdg );
    wl_surface_commit( parentSurf );
    test.server.Run( [&] { parentXdgObj->SendConfigure(); } );
    REQUIRE( test.client.Roundtrip() >= 0 );

    wl_buffer *parentBuf = test.CreateShmBuffer( 240, 240 );
    xdg_surface_ack_configure( parentXdg, parentXdgEvents.configures.back() );
    xdg_surface_set_window_geometry( parentXdg, 10, 10, 200, 200 );
    wl_surface_attach( parentSurf, parentBuf, 0, 0 );
    wl_surface_commit( parentSurf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    xdg_positioner *p1Pos = xdg_wm_base_create_positioner( test.wmBase );
    xdg_positioner_set_size( p1Pos, 80, 40 );
    xdg_positioner_set_anchor_rect( p1Pos, 50, 60, 10, 10 );
    xdg_positioner_set_anchor( p1Pos, XDG_POSITIONER_ANCHOR_TOP_LEFT );
    xdg_positioner_set_gravity( p1Pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT );

    wl_surface *p1Surf = wl_compositor_create_surface( test.compositor );
    xdg_surface *p1Xdg = xdg_wm_base_get_xdg_surface( test.wmBase, p1Surf );
    ClientXdgSurfaceEvents p1XdgEvents;
    xdg_surface_add_listener( p1Xdg, &s_XdgSurfaceListener, &p1XdgEvents );
    xdg_popup *p1 = xdg_surface_get_popup( p1Xdg, parentXdg, p1Pos );
    ClientPopupEvents p1Events;
    xdg_popup_add_listener( p1, &s_XdgPopupListener, &p1Events );
    xdg_positioner_destroy( p1Pos );

    Rc<XdgSurface> p1XdgObj = test.client.ServerObject<XdgSurface>( p1Xdg );
    Rc<XdgPopup> p1Obj = test.client.ServerObject<XdgPopup>( p1 );
    wl_surface_commit( p1Surf );
    test.server.Run( [&] { p1XdgObj->SendConfigure(); } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( test.shellObserver.newPopups.size() == 1 );
    REQUIRE( p1Events.configureCount == 1 );
    REQUIRE( p1Events.x == 50 );
    REQUIRE( p1Events.y == 60 );
    REQUIRE( p1Events.width == 80 );
    REQUIRE( p1Events.height == 40 );

    wl_buffer *p1Buf = test.CreateShmBuffer( 90, 50 );
    xdg_surface_ack_configure( p1Xdg, p1XdgEvents.configures.back() );
    xdg_surface_set_window_geometry( p1Xdg, 5, 5, 80, 40 );
    wl_surface_attach( p1Surf, p1Buf, 0, 0 );
    wl_surface_commit( p1Surf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    xdg_positioner *p2Pos = xdg_wm_base_create_positioner( test.wmBase );
    xdg_positioner_set_size( p2Pos, 30, 20 );
    xdg_positioner_set_anchor_rect( p2Pos, 20, 10, 4, 4 );
    xdg_positioner_set_anchor( p2Pos, XDG_POSITIONER_ANCHOR_TOP_LEFT );
    xdg_positioner_set_gravity( p2Pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT );

    wl_surface *p2Surf = wl_compositor_create_surface( test.compositor );
    xdg_surface *p2Xdg = xdg_wm_base_get_xdg_surface( test.wmBase, p2Surf );
    ClientXdgSurfaceEvents p2XdgEvents;
    xdg_surface_add_listener( p2Xdg, &s_XdgSurfaceListener, &p2XdgEvents );
    xdg_popup *p2 = xdg_surface_get_popup( p2Xdg, p1Xdg, p2Pos );
    ClientPopupEvents p2Events;
    xdg_popup_add_listener( p2, &s_XdgPopupListener, &p2Events );
    xdg_positioner_destroy( p2Pos );

    Rc<XdgSurface> p2XdgObj = test.client.ServerObject<XdgSurface>( p2Xdg );
    Rc<XdgPopup> p2Obj = test.client.ServerObject<XdgPopup>( p2 );
    wl_surface_commit( p2Surf );
    test.server.Run( [&] { p2XdgObj->SendConfigure(); } );
    REQUIRE( test.client.Roundtrip() >= 0 );

    wl_buffer *p2Buf = test.CreateShmBuffer( 30, 20 );
    xdg_surface_ack_configure( p2Xdg, p2XdgEvents.configures.back() );
    wl_surface_attach( p2Surf, p2Buf, 0, 0 );
    wl_surface_commit( p2Surf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    // p1 position = parentGeom(10,10) + p1.geom(50,60) - p1BaseGeom(5,5) = (55, 65).
    // p2 position relative to p1 = p1BaseGeom(5,5) + p2.geom(20,10) - p2BaseGeom(0,0) = (25, 15) -> total (80, 80).
    struct Visited
    {
        WlSurface *surface;
        i32 x;
        i32 y;
    };
    std::vector<Visited> popupVisited;
    WlSurface *hitP2 = nullptr;
    WlSurface *hitP1 = nullptr;
    double hitX = 0.0, hitY = 0.0;
    test.server.Run( [&]
    {
        parentXdgObj->ForEachPopupSurface( [&]( WlSurface *s, i32 x, i32 y )
        {
            popupVisited.push_back( { s, x, y } );
        } );
        hitP2 = parentXdgObj->PopupSurfaceAt( 85.5, 85.5, &hitX, &hitY );
        hitP1 = parentXdgObj->PopupSurfaceAt( 60.0, 70.0, nullptr, nullptr );
    } );
    REQUIRE( popupVisited.size() == 2 );
    REQUIRE( popupVisited[0].surface == p1XdgObj->GetSurface() );
    REQUIRE( popupVisited[0].x == 55 );
    REQUIRE( popupVisited[0].y == 65 );
    REQUIRE( popupVisited[1].surface == p2XdgObj->GetSurface() );
    REQUIRE( popupVisited[1].x == 80 );
    REQUIRE( popupVisited[1].y == 80 );
    REQUIRE( hitP2 == p2XdgObj->GetSurface() );
    REQUIRE( hitX == 5.5 );
    REQUIRE( hitY == 5.5 );
    REQUIRE( hitP1 == p1XdgObj->GetSurface() );

    xdg_popup_reposition( p2, pos, 777 );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( p2Events.repositionedCount == 1 );
    REQUIRE( p2Events.lastRepositionToken == 777 );
    REQUIRE( p2Events.configureCount == 2 );
    REQUIRE( p2Events.x == 95 );
    REQUIRE( p2Events.y == 37 );
    xdg_positioner_destroy( pos );

    wl_surface_attach( parentSurf, nullptr, 0, 0 );
    wl_surface_commit( parentSurf );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( p2Events.popupDoneCount == 1 );
    REQUIRE( p1Events.popupDoneCount == 1 );

    xdg_popup_destroy( p2 );
    xdg_surface_destroy( p2Xdg );
    wl_surface_destroy( p2Surf );
    xdg_popup_destroy( p1 );
    xdg_surface_destroy( p1Xdg );
    wl_surface_destroy( p1Surf );
    xdg_toplevel_destroy( parentTl );
    xdg_surface_destroy( parentXdg );
    wl_surface_destroy( parentSurf );
    wl_buffer_destroy( p2Buf );
    wl_buffer_destroy( p1Buf );
    wl_buffer_destroy( parentBuf );
    test.server.Run( [&]
    {
        p2Obj = nullptr;
        p2XdgObj = nullptr;
        p1Obj = nullptr;
        p1XdgObj = nullptr;
        parentXdgObj = nullptr;
    } );
}

TEST_CASE( "xdg_shell rejects protocol violations with specified errors", "[wayland_xdg_shell]" )
{
    SECTION( "defunct surfaces on wm_base destroy" )
    {
        XdgTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        xdg_wm_base_destroy( test.wmBase );
        REQUIRE( test.client.ProtocolError() == XDG_WM_BASE_ERROR_DEFUNCT_SURFACES );
    }

    SECTION( "role conflict on same wl_surface" )
    {
        XdgTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        REQUIRE( test.client.ProtocolError() == XDG_WM_BASE_ERROR_ROLE );
    }

    SECTION( "buffer attached at xdg_surface creation" )
    {
        XdgTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        wl_buffer *buf = test.CreateShmBuffer( 4, 4 );
        wl_surface_attach( surf, buf, 0, 0 );
        xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        REQUIRE( test.client.ProtocolError() == XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE );
        wl_buffer_destroy( buf );
    }

    SECTION( "unconfigured buffer on commit" )
    {
        XdgTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        xdg_surface *xdg = xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        xdg_surface_get_toplevel( xdg );
        wl_buffer *buf = test.CreateShmBuffer( 4, 4 );
        wl_surface_attach( surf, buf, 0, 0 );
        wl_surface_commit( surf );
        REQUIRE( test.client.ProtocolError() == XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER );
        wl_buffer_destroy( buf );
    }

    SECTION( "commit without role object" )
    {
        XdgTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        wl_surface_commit( surf );
        REQUIRE( test.client.ProtocolError() == XDG_SURFACE_ERROR_NOT_CONSTRUCTED );
    }

    SECTION( "set_window_geometry invalid size" )
    {
        XdgTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        xdg_surface *xdg = xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        xdg_surface_get_toplevel( xdg );
        xdg_surface_set_window_geometry( xdg, 0, 0, 0, 10 );
        REQUIRE( test.client.ProtocolError() == XDG_SURFACE_ERROR_INVALID_SIZE );
    }

    SECTION( "defunct role object on xdg_surface destroy" )
    {
        XdgTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        xdg_surface *xdg = xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        xdg_surface_get_toplevel( xdg );
        xdg_surface_destroy( xdg );
        REQUIRE( test.client.ProtocolError() == XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT );
    }

    SECTION( "unknown ack_configure serial" )
    {
        XdgTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        xdg_surface *xdg = xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        xdg_surface_get_toplevel( xdg );
        xdg_surface_ack_configure( xdg, 99999 );
        REQUIRE( test.client.ProtocolError() == XDG_SURFACE_ERROR_INVALID_SERIAL );
    }

    SECTION( "invalid min/max toplevel size bounds" )
    {
        XdgTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        xdg_surface *xdg = xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        xdg_toplevel *tl = xdg_surface_get_toplevel( xdg );
        xdg_toplevel_set_min_size( tl, 200, 100 );
        xdg_toplevel_set_max_size( tl, 100, 100 );
        wl_surface_commit( surf );
        REQUIRE( test.client.ProtocolError() == XDG_TOPLEVEL_ERROR_INVALID_SIZE );
    }

    SECTION( "toplevel parent cycle" )
    {
        XdgTestFixture test;
        wl_surface *s1 = wl_compositor_create_surface( test.compositor );
        wl_surface *s2 = wl_compositor_create_surface( test.compositor );
        xdg_surface *x1 = xdg_wm_base_get_xdg_surface( test.wmBase, s1 );
        xdg_surface *x2 = xdg_wm_base_get_xdg_surface( test.wmBase, s2 );
        xdg_toplevel *t1 = xdg_surface_get_toplevel( x1 );
        xdg_toplevel *t2 = xdg_surface_get_toplevel( x2 );
        xdg_toplevel_set_parent( t2, t1 );
        xdg_toplevel_set_parent( t1, t2 );
        REQUIRE( test.client.ProtocolError() == XDG_TOPLEVEL_ERROR_INVALID_PARENT );
    }

    SECTION( "toplevel move before configure" )
    {
        XdgTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        xdg_surface *xdg = xdg_wm_base_get_xdg_surface( test.wmBase, surf );
        xdg_toplevel *tl = xdg_surface_get_toplevel( xdg );
        xdg_toplevel_move( tl, test.wlSeat, 1 );
        REQUIRE( test.client.ProtocolError() == XDG_SURFACE_ERROR_NOT_CONSTRUCTED );
    }

    SECTION( "toplevel invalid resize edge" )
    {
        XdgTestFixture test;
        wl_surface *s = wl_compositor_create_surface( test.compositor );
        xdg_surface *x = xdg_wm_base_get_xdg_surface( test.wmBase, s );
        xdg_toplevel *t = xdg_surface_get_toplevel( x );
        xdg_toplevel_resize( t, test.wlSeat, 1, 99 );
        REQUIRE( test.client.ProtocolError() == XDG_TOPLEVEL_ERROR_INVALID_RESIZE_EDGE );
    }

    SECTION( "invalid positioner input" )
    {
        XdgTestFixture test;
        xdg_positioner *bad = xdg_wm_base_create_positioner( test.wmBase );
        xdg_positioner_set_size( bad, 0, 10 );
        REQUIRE( test.client.ProtocolError() == XDG_POSITIONER_ERROR_INVALID_INPUT );
    }

    SECTION( "incomplete positioner" )
    {
        XdgTestFixture test;
        xdg_positioner *incomplete = xdg_wm_base_create_positioner( test.wmBase );
        xdg_positioner_set_size( incomplete, 20, 20 );
        wl_surface *parentSurf = wl_compositor_create_surface( test.compositor );
        xdg_surface *parentXdg = xdg_wm_base_get_xdg_surface( test.wmBase, parentSurf );
        xdg_surface_get_toplevel( parentXdg );
        wl_surface *popSurf = wl_compositor_create_surface( test.compositor );
        xdg_surface *popXdg = xdg_wm_base_get_xdg_surface( test.wmBase, popSurf );
        xdg_surface_get_popup( popXdg, parentXdg, incomplete );
        REQUIRE( test.client.ProtocolError() == XDG_WM_BASE_ERROR_INVALID_POSITIONER );
    }

    SECTION( "popup invalid grab after map" )
    {
        XdgTestFixture test;
        wl_surface *parentSurf = wl_compositor_create_surface( test.compositor );
        xdg_surface *parentXdg = xdg_wm_base_get_xdg_surface( test.wmBase, parentSurf );
        xdg_surface_get_toplevel( parentXdg );

        xdg_positioner *pos = xdg_wm_base_create_positioner( test.wmBase );
        xdg_positioner_set_size( pos, 20, 20 );
        xdg_positioner_set_anchor_rect( pos, 0, 0, 10, 10 );

        wl_surface *p1Surf = wl_compositor_create_surface( test.compositor );
        xdg_surface *p1Xdg = xdg_wm_base_get_xdg_surface( test.wmBase, p1Surf );
        ClientXdgSurfaceEvents p1Cfg;
        xdg_surface_add_listener( p1Xdg, &s_XdgSurfaceListener, &p1Cfg );
        xdg_popup *p1 = xdg_surface_get_popup( p1Xdg, parentXdg, pos );
        Rc<XdgSurface> p1Obj = test.client.ServerObject<XdgSurface>( p1Xdg );
        wl_surface_commit( p1Surf );
        test.server.Run( [&] { p1Obj->SendConfigure(); } );
        REQUIRE( test.client.Roundtrip() >= 0 );

        wl_buffer *buf = test.CreateShmBuffer( 20, 20 );
        xdg_surface_ack_configure( p1Xdg, p1Cfg.configures.back() );
        wl_surface_attach( p1Surf, buf, 0, 0 );
        wl_surface_commit( p1Surf );
        REQUIRE( test.client.Roundtrip() >= 0 );

        xdg_popup_grab( p1, test.wlSeat, 1 );
        REQUIRE( test.client.ProtocolError() == XDG_POPUP_ERROR_INVALID_GRAB );
        wl_buffer_destroy( buf );
        test.server.Run( [&] { p1Obj = nullptr; } );
    }

    SECTION( "popup non-topmost destroy" )
    {
        XdgTestFixture test;
        wl_surface *rootS = wl_compositor_create_surface( test.compositor );
        xdg_surface *rootX = xdg_wm_base_get_xdg_surface( test.wmBase, rootS );
        xdg_surface_get_toplevel( rootX );
        xdg_positioner *pos = xdg_wm_base_create_positioner( test.wmBase );
        xdg_positioner_set_size( pos, 20, 20 );
        xdg_positioner_set_anchor_rect( pos, 0, 0, 10, 10 );

        wl_surface *aS = wl_compositor_create_surface( test.compositor );
        xdg_surface *aX = xdg_wm_base_get_xdg_surface( test.wmBase, aS );
        xdg_popup *aP = xdg_surface_get_popup( aX, rootX, pos );
        wl_surface *bS = wl_compositor_create_surface( test.compositor );
        xdg_surface *bX = xdg_wm_base_get_xdg_surface( test.wmBase, bS );
        xdg_surface_get_popup( bX, aX, pos );

        xdg_popup_destroy( aP );
        REQUIRE( test.client.ProtocolError() == XDG_WM_BASE_ERROR_NOT_THE_TOPMOST_POPUP );
    }
}

TEST_CASE( "xdg_shell handles out-of-order teardown with pending idle configures", "[wayland_xdg_shell]" )
{
    XdgTestFixture test;
    {
        WaylandTestClient transient{ test.server };
        wl_compositor *comp = transient.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
        xdg_wm_base *wm = transient.Bind<xdg_wm_base>( &xdg_wm_base_interface, XdgWmBase::Version );
        wl_surface *s = wl_compositor_create_surface( comp );
        xdg_surface *x = xdg_wm_base_get_xdg_surface( wm, s );
        xdg_surface_get_toplevel( x );
        Rc<XdgSurface> xObj = transient.ServerObject<XdgSurface>( x );
        test.server.Run( [&]
        {
            xObj->ScheduleConfigure();
            xObj = nullptr;
        } );
    }
    REQUIRE( test.client.Roundtrip() >= 0 );

    // Destroying wl_surface before xdg_surface disarms pending configures.
    {
        WaylandTestClient c2{ test.server };
        wl_compositor *comp = c2.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
        xdg_wm_base *wm = c2.Bind<xdg_wm_base>( &xdg_wm_base_interface, XdgWmBase::Version );
        wl_surface *s = wl_compositor_create_surface( comp );
        xdg_surface *x = xdg_wm_base_get_xdg_surface( wm, s );
        ClientXdgSurfaceEvents xEvents;
        xdg_surface_add_listener( x, &s_XdgSurfaceListener, &xEvents );
        xdg_toplevel *tl = xdg_surface_get_toplevel( x );
        Rc<XdgSurface> xObj = c2.ServerObject<XdgSurface>( x );

        struct BatchObserver final : public IXdgSurfaceObserver
        {
            void OnCommit( XdgSurface &surface ) override { surface.ScheduleConfigure(); }
            void OnDestroy( XdgSurface &surface ) override { surface.ScheduleConfigure(); }
        } batchObs;

        test.server.Run( [&] { xObj->AddObserver( &batchObs ); } );

        wl_surface_commit( s );
        wl_surface_destroy( s );
        REQUIRE( c2.Roundtrip() >= 0 );

        u32 postCleanupSerial = 999;
        test.server.Run( [&] { postCleanupSerial = xObj->ScheduleConfigure(); } );
        REQUIRE( postCleanupSerial == 0 );
        REQUIRE( xEvents.configures.empty() );

        test.server.Run( [&] { xObj = nullptr; } );
        xdg_toplevel_destroy( tl );
        xdg_surface_destroy( x );
        REQUIRE( c2.Roundtrip() >= 0 );
    }

    // Destroying an unmapped xdg_toplevel resets xdg_surface and cancels pending configure.
    {
        WaylandTestClient c3{ test.server };
        wl_compositor *comp = c3.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
        xdg_wm_base *wm = c3.Bind<xdg_wm_base>( &xdg_wm_base_interface, XdgWmBase::Version );
        wl_surface *s = wl_compositor_create_surface( comp );
        xdg_surface *x = xdg_wm_base_get_xdg_surface( wm, s );
        ClientXdgSurfaceEvents xEvents;
        xdg_surface_add_listener( x, &s_XdgSurfaceListener, &xEvents );
        xdg_toplevel *tl = xdg_surface_get_toplevel( x );
        Rc<XdgSurface> xObj = c3.ServerObject<XdgSurface>( x );

        struct CommitScheduleObserver final : public IXdgSurfaceObserver
        {
            void OnCommit( XdgSurface &surface ) override { surface.ScheduleConfigure(); }
        } commitObs;

        test.server.Run( [&]
        {
            xObj->AddObserver( &commitObs );
            xObj = nullptr;
        } );
        wl_surface_commit( s );
        xdg_toplevel_destroy( tl );
        REQUIRE( c3.Roundtrip() >= 0 );
        REQUIRE( xEvents.configures.empty() );

        wl_surface_commit( s );
        REQUIRE( c3.ProtocolError() == XDG_SURFACE_ERROR_NOT_CONSTRUCTED );
    }

    // get_popup rejects an xdg_surface whose wl_surface is already gone.
    {
        WaylandTestClient c4{ test.server };
        wl_compositor *comp = c4.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
        xdg_wm_base *wm = c4.Bind<xdg_wm_base>( &xdg_wm_base_interface, XdgWmBase::Version );

        wl_surface *parentSurf = wl_compositor_create_surface( comp );
        xdg_surface *parentXdg = xdg_wm_base_get_xdg_surface( wm, parentSurf );
        xdg_toplevel *parentTl = xdg_surface_get_toplevel( parentXdg );
        wl_surface_destroy( parentSurf );

        xdg_positioner *pos = xdg_wm_base_create_positioner( wm );
        xdg_positioner_set_size( pos, 20, 20 );
        xdg_positioner_set_anchor_rect( pos, 0, 0, 10, 10 );

        wl_surface *popSurf = wl_compositor_create_surface( comp );
        xdg_surface *popXdg = xdg_wm_base_get_xdg_surface( wm, popSurf );
        xdg_surface_get_popup( popXdg, parentXdg, pos );
        REQUIRE( c4.ProtocolError() == XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT );
        xdg_positioner_destroy( pos );
        xdg_toplevel_destroy( parentTl );
        xdg_surface_destroy( parentXdg );
    }

    // In-flight buffer commits on a dismissed popup are ignored.
    {
        wl_surface *parentSurf = wl_compositor_create_surface( test.compositor );
        xdg_surface *parentXdg = xdg_wm_base_get_xdg_surface( test.wmBase, parentSurf );
        xdg_toplevel *parentTl = xdg_surface_get_toplevel( parentXdg );
        ClientXdgSurfaceEvents parentCfg;
        xdg_surface_add_listener( parentXdg, &s_XdgSurfaceListener, &parentCfg );
        Rc<XdgSurface> parentObj = test.client.ServerObject<XdgSurface>( parentXdg );
        wl_surface_commit( parentSurf );
        test.server.Run( [&] { parentObj->SendConfigure(); } );
        REQUIRE( test.client.Roundtrip() >= 0 );

        wl_buffer *parentBuf = test.CreateShmBuffer( 64, 64 );
        xdg_surface_ack_configure( parentXdg, parentCfg.configures.back() );
        wl_surface_attach( parentSurf, parentBuf, 0, 0 );
        wl_surface_commit( parentSurf );
        REQUIRE( test.client.Roundtrip() >= 0 );

        xdg_positioner *pos = xdg_wm_base_create_positioner( test.wmBase );
        xdg_positioner_set_size( pos, 20, 20 );
        xdg_positioner_set_anchor_rect( pos, 0, 0, 10, 10 );

        wl_surface *popSurf = wl_compositor_create_surface( test.compositor );
        xdg_surface *popXdg = xdg_wm_base_get_xdg_surface( test.wmBase, popSurf );
        ClientXdgSurfaceEvents popCfg;
        xdg_surface_add_listener( popXdg, &s_XdgSurfaceListener, &popCfg );
        xdg_popup *pop = xdg_surface_get_popup( popXdg, parentXdg, pos );
        ClientPopupEvents popEvents;
        xdg_popup_add_listener( pop, &s_XdgPopupListener, &popEvents );
        xdg_positioner_destroy( pos );

        Rc<XdgSurface> popXdgObj = test.client.ServerObject<XdgSurface>( popXdg );
        Rc<XdgPopup> popObj = test.client.ServerObject<XdgPopup>( pop );
        wl_surface_commit( popSurf );
        test.server.Run( [&] { popXdgObj->SendConfigure(); } );
        REQUIRE( test.client.Roundtrip() >= 0 );

        test.server.Run( [&] { popObj->SendPopupDone(); } );

        wl_buffer *popBuf = test.CreateShmBuffer( 20, 20 );
        xdg_surface_ack_configure( popXdg, popCfg.configures.back() );
        wl_surface_attach( popSurf, popBuf, 0, 0 );
        wl_surface_commit( popSurf );
        REQUIRE( test.client.Roundtrip() >= 0 );
        REQUIRE( popEvents.popupDoneCount == 1 );

        xdg_popup_destroy( pop );
        xdg_surface_destroy( popXdg );
        wl_surface_destroy( popSurf );
        xdg_toplevel_destroy( parentTl );
        xdg_surface_destroy( parentXdg );
        wl_surface_destroy( parentSurf );
        wl_buffer_destroy( popBuf );
        wl_buffer_destroy( parentBuf );
        test.server.Run( [&]
        {
            popObj = nullptr;
            popXdgObj = nullptr;
            parentObj = nullptr;
        } );
    }
}
