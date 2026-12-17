#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/Core/wl_output.h>
#include <Lilypad/Wayland/Core/wl_shm.h>
#include <Lilypad/Wayland/WLR/wlr_layer_shell_v1.h>
#include <Lilypad/Wayland/XDG/xdg_shell.h>

#define namespace _namespace
#include <wlr-layer-shell-unstable-v1-client-protocol.h>
#undef namespace
#include <xdg-shell-client-protocol.h>

#include <sys/mman.h>
#include <unistd.h>

using namespace lilypad;

namespace
{
    constexpr int32_t k_nPoolSize = 256 * 256 * 4;

    class LayerTestShmFormats final : public RcObjectOverridable, public IShmFormatProvider
    {
    public:
        RC_FORWARD( RcObjectOverridable )

        const ShmFormatSet &GetSupportedShmFormats() const override
        {
            return m_formats;
        }

        ShmFormatSet m_formats = { DRM_FORMAT_ARGB8888 };
    };

    struct TestLayerShellObserver final : public IWlrLayerShellV1Observer
    {
        void OnNewLayerSurface( WlrLayerSurfaceV1 &surface ) override
        {
            surfaces.push_back( &surface );
        }

        std::vector<WlrLayerSurfaceV1 *> surfaces;
    };

    struct TestLayerSurfaceObserver final : public IWlrLayerSurfaceV1Observer
    {
        void OnMap( WlrLayerSurfaceV1 & ) override { ++mapCount; }
        void OnUnmap( WlrLayerSurfaceV1 & ) override { ++unmapCount; }
        void OnCommit( WlrLayerSurfaceV1 &surface ) override
        {
            ++commitCount;
            lastInitialCommit = surface.IsInitialCommit();
            if ( configureOnInitial && surface.IsInitialCommit() )
                surface.Configure( configureWidth, configureHeight );
        }
        void OnNewPopup( WlrLayerSurfaceV1 &, XdgPopup & ) override { ++newPopupCount; }
        void OnDestroy( WlrLayerSurfaceV1 & ) override { ++destroyCount; }

        bool configureOnInitial = false;
        u32 configureWidth = 300;
        u32 configureHeight = 40;
        int mapCount = 0;
        int unmapCount = 0;
        int commitCount = 0;
        int newPopupCount = 0;
        int destroyCount = 0;
        bool lastInitialCommit = false;
    };

    struct ClientLayerEvents
    {
        struct Configure
        {
            uint32_t serial = 0;
            uint32_t width = 0;
            uint32_t height = 0;
        };
        std::vector<Configure> configures;
        int closedCount = 0;
    };

    struct ClientXdgSurfaceEvents
    {
        std::vector<uint32_t> configures;
    };

    struct ClientPopupEvents
    {
        int configureCount = 0;
        int popupDoneCount = 0;
    };

    const zwlr_layer_surface_v1_listener s_LayerSurfaceListener =
    {
        .configure = []( void *data, zwlr_layer_surface_v1 *, uint32_t serial, uint32_t width, uint32_t height )
        {
            static_cast<ClientLayerEvents *>( data )->configures.push_back( { serial, width, height } );
        },
        .closed = []( void *data, zwlr_layer_surface_v1 * )
        {
            ++static_cast<ClientLayerEvents *>( data )->closedCount;
        },
    };

    const xdg_surface_listener s_XdgSurfaceListener =
    {
        .configure = []( void *data, xdg_surface *, uint32_t serial )
        {
            static_cast<ClientXdgSurfaceEvents *>( data )->configures.push_back( serial );
        },
    };

    const xdg_popup_listener s_XdgPopupListener =
    {
        .configure = []( void *data, xdg_popup *, int32_t, int32_t, int32_t, int32_t )
        {
            ++static_cast<ClientPopupEvents *>( data )->configureCount;
        },
        .popup_done = []( void *data, xdg_popup * )
        {
            ++static_cast<ClientPopupEvents *>( data )->popupDoneCount;
        },
    };

    struct LayerTestFixture
    {
        WaylandTestDisplay server;
        lilypad::Rc<WaylandGlobal> compositorGlobal;
        lilypad::Rc<WaylandGlobal> shmGlobal;
        std::unique_ptr<WaylandOutput> output;
        std::unique_ptr<XdgShell> xdgShell;
        std::unique_ptr<WlrLayerShellV1> layerShell;
        TestLayerShellObserver shellObserver;

        WaylandTestClient client{ server };
        wl_compositor *compositor = nullptr;
        wl_shm *shm = nullptr;
        wl_output *wlOutput = nullptr;
        xdg_wm_base *wmBase = nullptr;
        zwlr_layer_shell_v1 *zwlrLayerShell = nullptr;
        int nFd = -1;

        LayerTestFixture( uint32_t layerShellVersion = ZwlrLayerShellV1::Version )
        {
            server.Run( [this]
            {
                server.display.LinkShmFormatProvider( new LayerTestShmFormats );
                compositorGlobal = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
                shmGlobal = WaylandGlobal::Create<WlShm>( server.display.GetWlDisplay() );
                output = std::make_unique<WaylandOutput>(
                    server.display.GetWlDisplay(),
                    "DP-1",
                    WaylandOutputMode{ 1920, 1080, 60000 } );
                xdgShell = std::make_unique<XdgShell>( &server.display );
                layerShell = std::make_unique<WlrLayerShellV1>( &server.display );
                layerShell->AddObserver( &shellObserver );
            } );

            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
            shm = client.Bind<wl_shm>( &wl_shm_interface, 1 );
            wlOutput = client.Bind<wl_output>( &wl_output_interface, WlOutput::Version );
            wmBase = client.Bind<xdg_wm_base>( &xdg_wm_base_interface, XdgWmBase::Version );
            zwlrLayerShell = client.Bind<zwlr_layer_shell_v1>( &zwlr_layer_shell_v1_interface, layerShellVersion );

            nFd = memfd_create( "lilypad-test-layer", MFD_CLOEXEC );
            REQUIRE( nFd >= 0 );
            REQUIRE( ftruncate( nFd, k_nPoolSize ) == 0 );
        }

        ~LayerTestFixture()
        {
            close( nFd );
            server.Run( [this]
            {
                layerShell.reset();
                xdgShell.reset();
                output.reset();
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

TEST_CASE( "zwlr_layer_surface_v1 full lifecycle, double-buffered state, and remap", "[wayland_layer_shell]" )
{
    LayerTestFixture test;

    wl_surface *surf = wl_compositor_create_surface( test.compositor );
    zwlr_layer_surface_v1 *layerSurf = zwlr_layer_shell_v1_get_layer_surface(
        test.zwlrLayerShell,
        surf,
        test.wlOutput,
        ZWLR_LAYER_SHELL_V1_LAYER_TOP,
        "gamescope-overlay" );
    ClientLayerEvents events;
    zwlr_layer_surface_v1_add_listener( layerSurf, &s_LayerSurfaceListener, &events );

    Rc<WlrLayerSurfaceV1> obj = test.client.ServerObject<WlrLayerSurfaceV1>( layerSurf );
    TestLayerSurfaceObserver obs;
    WaylandOutput *recordedOutput = nullptr;
    std::string recordedNs;
    test.server.Run( [&]
    {
        obs.configureOnInitial = true;
        obs.configureWidth = 1920;
        obs.configureHeight = 48;
        obj->AddObserver( &obs );
        recordedOutput = obj->GetOutput();
        recordedNs = obj->GetNamespace();
    } );
    REQUIRE( test.shellObserver.surfaces.size() == 1 );
    REQUIRE( recordedOutput == test.output.get() );
    REQUIRE( recordedNs == "gamescope-overlay" );

    zwlr_layer_surface_v1_set_size( layerSurf, 0, 48 );
    zwlr_layer_surface_v1_set_anchor(
        layerSurf,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT );
    zwlr_layer_surface_v1_set_exclusive_zone( layerSurf, 48 );
    zwlr_layer_surface_v1_set_margin( layerSurf, 4, 8, 0, 8 );
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        layerSurf,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND );
    zwlr_layer_surface_v1_set_layer( layerSurf, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY );
    REQUIRE( test.client.Roundtrip() >= 0 );

    LayerSurfaceState beforeCommit;
    test.server.Run( [&] { beforeCommit = obj->GetCurrent(); } );
    REQUIRE( beforeCommit.layer == ZWLR_LAYER_SHELL_V1_LAYER_TOP );
    REQUIRE( beforeCommit.desiredHeight == 0 );
    REQUIRE( beforeCommit.exclusiveZone == 0 );

    wl_surface_commit( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( obs.commitCount == 1 );
    REQUIRE( obs.lastInitialCommit );
    REQUIRE( obs.mapCount == 0 );
    REQUIRE( events.configures.size() == 1 );
    REQUIRE( events.configures[0].width == 1920 );
    REQUIRE( events.configures[0].height == 48 );

    LayerSurfaceState committed;
    test.server.Run( [&] { committed = obj->GetCurrent(); } );
    REQUIRE( committed.layer == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY );
    REQUIRE( committed.desiredWidth == 0 );
    REQUIRE( committed.desiredHeight == 48 );
    REQUIRE( committed.exclusiveZone == 48 );
    REQUIRE( committed.margin == LayerSurfaceMargin{ 4, 8, 0, 8 } );
    REQUIRE( committed.keyboardInteractivity == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND );

    wl_buffer *buf = test.CreateShmBuffer( 200, 48 );
    zwlr_layer_surface_v1_ack_configure( layerSurf, events.configures[0].serial );
    wl_surface_attach( surf, buf, 0, 0 );
    wl_surface_commit( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    bool isMapped = false;
    bool isConfigured = false;
    bool isInitial = true;
    test.server.Run( [&]
    {
        isMapped = obj->IsMapped();
        isConfigured = obj->IsConfigured();
        isInitial = obj->IsInitialCommit();
        committed = obj->GetCurrent();
    } );
    REQUIRE( isMapped );
    REQUIRE( isConfigured );
    REQUIRE( !isInitial );
    REQUIRE( obs.mapCount == 1 );
    REQUIRE( committed.configureWidth == 1920 );
    REQUIRE( committed.configureHeight == 48 );
    REQUIRE( committed.configureSerial == events.configures[0].serial );

    wl_surface_attach( surf, nullptr, 0, 0 );
    wl_surface_commit( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );
    test.server.Run( [&]
    {
        isMapped = obj->IsMapped();
        isConfigured = obj->IsConfigured();
    } );
    REQUIRE( !isMapped );
    REQUIRE( !isConfigured );
    REQUIRE( obs.unmapCount == 1 );

    wl_surface_commit( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( obs.lastInitialCommit );
    REQUIRE( events.configures.size() == 2 );

    zwlr_layer_surface_v1_ack_configure( layerSurf, events.configures.back().serial );
    wl_surface_attach( surf, buf, 0, 0 );
    wl_surface_commit( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( obs.mapCount == 2 );

    zwlr_layer_surface_v1_destroy( layerSurf );
    wl_surface_destroy( surf );
    wl_buffer_destroy( buf );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( obs.destroyCount == 1 );

    test.server.Run( [&] { obj = nullptr; } );
}

TEST_CASE( "zwlr_layer_surface_v1 version 3 keyboard interactivity coercion and output destroy", "[wayland_layer_shell]" )
{
    LayerTestFixture test{ 3 };

    wl_surface *surf = wl_compositor_create_surface( test.compositor );
    zwlr_layer_surface_v1 *layerSurf = zwlr_layer_shell_v1_get_layer_surface(
        test.zwlrLayerShell,
        surf,
        test.wlOutput,
        ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
        "panel" );
    zwlr_layer_surface_v1_set_size( layerSurf, 100, 100 );
    zwlr_layer_surface_v1_set_keyboard_interactivity( layerSurf, 2 );
    wl_surface_commit( surf );

    Rc<WlrLayerSurfaceV1> obj = test.client.ServerObject<WlrLayerSurfaceV1>( layerSurf );
    zwlr_layer_surface_v1_keyboard_interactivity interactivity =
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
    WaylandOutput *outputPtr = nullptr;
    test.server.Run( [&]
    {
        interactivity = obj->GetCurrent().keyboardInteractivity;
        test.output.reset();
        outputPtr = obj->GetOutput();
    } );
    REQUIRE( interactivity == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE );
    REQUIRE( outputPtr == nullptr );

    zwlr_layer_surface_v1_destroy( layerSurf );
    wl_surface_destroy( surf );
    test.server.Run( [&] { obj = nullptr; } );
}

TEST_CASE( "zwlr_layer_surface_v1 hosts xdg_popup, traverses, and dismisses on unmap or close", "[wayland_layer_shell]" )
{
    LayerTestFixture test;

    wl_surface *layerWlSurf = wl_compositor_create_surface( test.compositor );
    zwlr_layer_surface_v1 *layerProxy = zwlr_layer_shell_v1_get_layer_surface(
        test.zwlrLayerShell,
        layerWlSurf,
        test.wlOutput,
        ZWLR_LAYER_SHELL_V1_LAYER_TOP,
        "dock" );
    ClientLayerEvents layerEvents;
    zwlr_layer_surface_v1_add_listener( layerProxy, &s_LayerSurfaceListener, &layerEvents );
    zwlr_layer_surface_v1_set_size( layerProxy, 200, 40 );

    Rc<WlrLayerSurfaceV1> layerObj = test.client.ServerObject<WlrLayerSurfaceV1>( layerProxy );
    TestLayerSurfaceObserver layerObs;
    test.server.Run( [&]
    {
        layerObs.configureOnInitial = true;
        layerObs.configureWidth = 200;
        layerObs.configureHeight = 40;
        layerObj->AddObserver( &layerObs );
    } );

    wl_surface_commit( layerWlSurf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    wl_buffer *layerBuf = test.CreateShmBuffer( 200, 40 );
    zwlr_layer_surface_v1_ack_configure( layerProxy, layerEvents.configures[0].serial );
    wl_surface_attach( layerWlSurf, layerBuf, 0, 0 );
    wl_surface_commit( layerWlSurf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    xdg_positioner *pos = xdg_wm_base_create_positioner( test.wmBase );
    xdg_positioner_set_size( pos, 80, 50 );
    xdg_positioner_set_anchor_rect( pos, 10, 30, 20, 10 );
    xdg_positioner_set_anchor( pos, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT );
    xdg_positioner_set_gravity( pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT );

    wl_surface *popSurf = wl_compositor_create_surface( test.compositor );
    xdg_surface *popXdg = xdg_wm_base_get_xdg_surface( test.wmBase, popSurf );
    ClientXdgSurfaceEvents popXdgEvents;
    xdg_surface_add_listener( popXdg, &s_XdgSurfaceListener, &popXdgEvents );
    xdg_popup *popProxy = xdg_surface_get_popup( popXdg, nullptr, pos );
    ClientPopupEvents popEvents;
    xdg_popup_add_listener( popProxy, &s_XdgPopupListener, &popEvents );
    zwlr_layer_surface_v1_get_popup( layerProxy, popProxy );
    xdg_positioner_destroy( pos );

    Rc<XdgSurface> popXdgObj = test.client.ServerObject<XdgSurface>( popXdg );
    wl_surface_commit( popSurf );
    test.server.Run( [&] { popXdgObj->SendConfigure(); } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( layerObs.newPopupCount == 1 );
    REQUIRE( popEvents.configureCount == 1 );

    wl_buffer *popBuf = test.CreateShmBuffer( 80, 50 );
    xdg_surface_ack_configure( popXdg, popXdgEvents.configures[0] );
    wl_surface_attach( popSurf, popBuf, 0, 0 );
    wl_surface_commit( popSurf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    struct Visited
    {
        WlSurface *surface;
        i32 x;
        i32 y;
    };
    std::vector<Visited> visited;
    WlSurface *hitPop = nullptr;
    WlSurface *hitLayer = nullptr;
    double hitX = 0.0, hitY = 0.0;
    test.server.Run( [&]
    {
        layerObj->ForEachPopupSurface( [&]( WlSurface *s, i32 x, i32 y )
        {
            visited.push_back( { s, x, y } );
        } );
        hitPop = layerObj->SurfaceAt( 25.0, 55.0, &hitX, &hitY );
        hitLayer = layerObj->SurfaceAt( 150.0, 20.0, nullptr, nullptr );
    } );
    REQUIRE( visited.size() == 1 );
    REQUIRE( visited[0].surface == popXdgObj->GetSurface() );
    REQUIRE( visited[0].x == 10 );
    REQUIRE( visited[0].y == 40 );
    REQUIRE( hitPop == popXdgObj->GetSurface() );
    REQUIRE( hitX == 15.0 );
    REQUIRE( hitY == 15.0 );
    REQUIRE( hitLayer == layerObj->GetSurface() );

    test.server.Run( [&] { layerObj->SendClosed(); } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( layerEvents.closedCount == 1 );
    REQUIRE( popEvents.popupDoneCount == 1 );
    REQUIRE( layerObs.unmapCount == 1 );

    xdg_popup_destroy( popProxy );
    xdg_surface_destroy( popXdg );
    wl_surface_destroy( popSurf );
    zwlr_layer_surface_v1_destroy( layerProxy );
    wl_surface_destroy( layerWlSurf );
    wl_buffer_destroy( popBuf );
    wl_buffer_destroy( layerBuf );
    test.server.Run( [&]
    {
        popXdgObj = nullptr;
        layerObj = nullptr;
    } );
}

TEST_CASE( "wlr_layer_shell_v1 rejects protocol errors cleanly", "[wayland_layer_shell]" )
{
    SECTION( "invalid layer at creation" )
    {
        LayerTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        zwlr_layer_shell_v1_get_layer_surface( test.zwlrLayerShell, surf, nullptr, 99, "bad" );
        REQUIRE( test.client.ProtocolError() == ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER );
    }

    SECTION( "role conflict" )
    {
        LayerTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        zwlr_layer_shell_v1_get_layer_surface(
            test.zwlrLayerShell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "a" );
        zwlr_layer_shell_v1_get_layer_surface(
            test.zwlrLayerShell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "b" );
        REQUIRE( test.client.ProtocolError() == ZWLR_LAYER_SHELL_V1_ERROR_ROLE );
    }

    SECTION( "buffer attached before layer surface creation" )
    {
        LayerTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        wl_buffer *buf = test.CreateShmBuffer( 8, 8 );
        wl_surface_attach( surf, buf, 0, 0 );
        zwlr_layer_shell_v1_get_layer_surface(
            test.zwlrLayerShell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel" );
        REQUIRE( test.client.ProtocolError() == ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED );
        wl_buffer_destroy( buf );
    }

    SECTION( "buffer committed before configure" )
    {
        LayerTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(
            test.zwlrLayerShell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel" );
        zwlr_layer_surface_v1_set_size( layer, 20, 20 );
        wl_buffer *buf = test.CreateShmBuffer( 20, 20 );
        wl_surface_attach( surf, buf, 0, 0 );
        wl_surface_commit( surf );
        REQUIRE( test.client.ProtocolError() == ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE );
        wl_buffer_destroy( buf );
    }

    SECTION( "zero width without left and right anchors" )
    {
        LayerTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(
            test.zwlrLayerShell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel" );
        zwlr_layer_surface_v1_set_size( layer, 0, 40 );
        zwlr_layer_surface_v1_set_anchor( layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP );
        wl_surface_commit( surf );
        REQUIRE( test.client.ProtocolError() == ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE );
    }

    SECTION( "zero height without top and bottom anchors" )
    {
        LayerTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(
            test.zwlrLayerShell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel" );
        zwlr_layer_surface_v1_set_size( layer, 40, 0 );
        zwlr_layer_surface_v1_set_anchor( layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT );
        wl_surface_commit( surf );
        REQUIRE( test.client.ProtocolError() == ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE );
    }

    SECTION( "invalid anchor bitfield" )
    {
        LayerTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(
            test.zwlrLayerShell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel" );
        zwlr_layer_surface_v1_set_anchor( layer, 0x10 );
        REQUIRE( test.client.ProtocolError() == ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR );
    }

    SECTION( "invalid keyboard interactivity on version 4" )
    {
        LayerTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(
            test.zwlrLayerShell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel" );
        zwlr_layer_surface_v1_set_keyboard_interactivity( layer, 99 );
        REQUIRE( test.client.ProtocolError() == ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY );
    }

    SECTION( "unknown ack_configure serial" )
    {
        LayerTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(
            test.zwlrLayerShell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "panel" );
        zwlr_layer_surface_v1_ack_configure( layer, 12345 );
        REQUIRE( test.client.ProtocolError() == ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE );
    }
}

TEST_CASE( "wlr_layer_shell_v1 cleans up across out-of-order teardown", "[wayland_layer_shell]" )
{
    LayerTestFixture test;
    {
        WaylandTestClient transient{ test.server };
        wl_compositor *comp = transient.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
        zwlr_layer_shell_v1 *shell = transient.Bind<zwlr_layer_shell_v1>(
            &zwlr_layer_shell_v1_interface,
            ZwlrLayerShellV1::Version );
        wl_surface *surf = wl_compositor_create_surface( comp );
        zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(
            shell,
            surf,
            nullptr,
            ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
            "transient" );
        zwlr_layer_surface_v1_set_size( layer, 10, 10 );
        wl_surface_commit( surf );
        REQUIRE( transient.Roundtrip() >= 0 );

        Rc<WlrLayerSurfaceV1> layerObj = transient.ServerObject<WlrLayerSurfaceV1>( layer );
        wl_surface_destroy( surf );
        REQUIRE( transient.Roundtrip() >= 0 );

        u32 inertConfigure = 999;
        test.server.Run( [&]
        {
            inertConfigure = layerObj->Configure( 50, 50 );
            layerObj->SendClosed();
            layerObj = nullptr;
        } );
        REQUIRE( inertConfigure == 0 );
        zwlr_layer_surface_v1_set_size( layer, 20, 20 );
        REQUIRE( transient.Roundtrip() >= 0 );
    }
    REQUIRE( test.client.Roundtrip() >= 0 );

    // Post-close commits consume pending buffers without mapping or wedging buffer release.
    {
        WaylandTestClient c2{ test.server };
        wl_compositor *comp = c2.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
        wl_shm *shm = c2.Bind<wl_shm>( &wl_shm_interface, 1 );
        zwlr_layer_shell_v1 *shell = c2.Bind<zwlr_layer_shell_v1>(
            &zwlr_layer_shell_v1_interface,
            ZwlrLayerShellV1::Version );

        wl_shm_pool *pool = wl_shm_create_pool( shm, test.nFd, k_nPoolSize );
        wl_buffer *buf1 = wl_shm_pool_create_buffer( pool, 0, 16, 16, 64, WL_SHM_FORMAT_ARGB8888 );
        wl_buffer *buf2 = wl_shm_pool_create_buffer( pool, 1024, 16, 16, 64, WL_SHM_FORMAT_ARGB8888 );
        wl_shm_pool_destroy( pool );

        int buf1Release = 0;
        static const wl_buffer_listener s_BufListener =
        {
            .release = []( void *data, wl_buffer * ) { ++*static_cast<int *>( data ); },
        };
        wl_buffer_add_listener( buf1, &s_BufListener, &buf1Release );

        wl_surface *surf = wl_compositor_create_surface( comp );
        zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(
            shell, surf, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "closed-buf" );
        ClientLayerEvents ev;
        zwlr_layer_surface_v1_add_listener( layer, &s_LayerSurfaceListener, &ev );
        zwlr_layer_surface_v1_set_size( layer, 16, 16 );
        wl_surface_commit( surf );

        Rc<WlrLayerSurfaceV1> obj = c2.ServerObject<WlrLayerSurfaceV1>( layer );
        test.server.Run( [&] { obj->Configure( 16, 16 ); } );
        REQUIRE( c2.Roundtrip() >= 0 );

        zwlr_layer_surface_v1_ack_configure( layer, ev.configures[0].serial );
        wl_surface_attach( surf, buf1, 0, 0 );
        wl_surface_commit( surf );
        REQUIRE( c2.Roundtrip() >= 0 );

        test.server.Run( [&] { obj->SendClosed(); } );
        REQUIRE( c2.Roundtrip() >= 0 );

        wl_surface_attach( surf, buf2, 0, 0 );
        wl_surface_commit( surf );
        REQUIRE( c2.Roundtrip() >= 0 );
        REQUIRE( buf1Release == 1 );

        bool mappedAfterClose = true;
        test.server.Run( [&]
        {
            mappedAfterClose = obj->IsMapped();
            obj = nullptr;
        } );
        REQUIRE( !mappedAfterClose );

        zwlr_layer_surface_v1_destroy( layer );
        wl_surface_destroy( surf );
        wl_buffer_destroy( buf2 );
        wl_buffer_destroy( buf1 );
        REQUIRE( c2.Roundtrip() >= 0 );
    }

    {
        WaylandTestClient c3{ test.server };
        wl_compositor *comp = c3.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
        xdg_wm_base *wm = c3.Bind<xdg_wm_base>( &xdg_wm_base_interface, XdgWmBase::Version );
        zwlr_layer_shell_v1 *shell = c3.Bind<zwlr_layer_shell_v1>(
            &zwlr_layer_shell_v1_interface,
            ZwlrLayerShellV1::Version );

        wl_surface *layerA = wl_compositor_create_surface( comp );
        zwlr_layer_surface_v1 *proxyA = zwlr_layer_shell_v1_get_layer_surface(
            shell, layerA, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "a" );
        zwlr_layer_surface_v1_set_size( proxyA, 40, 40 );
        wl_surface_commit( layerA );

        wl_surface *layerB = wl_compositor_create_surface( comp );
        zwlr_layer_surface_v1 *proxyB = zwlr_layer_shell_v1_get_layer_surface(
            shell, layerB, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "b" );
        zwlr_layer_surface_v1_set_size( proxyB, 40, 40 );
        wl_surface_commit( layerB );

        xdg_positioner *pos = xdg_wm_base_create_positioner( wm );
        xdg_positioner_set_size( pos, 20, 20 );
        xdg_positioner_set_anchor_rect( pos, 0, 0, 10, 10 );

        wl_surface *popSurf = wl_compositor_create_surface( comp );
        xdg_surface *popXdg = xdg_wm_base_get_xdg_surface( wm, popSurf );
        xdg_popup *pop = xdg_surface_get_popup( popXdg, nullptr, pos );
        xdg_positioner_destroy( pos );
        zwlr_layer_surface_v1_get_popup( proxyA, pop );

        Rc<WlrLayerSurfaceV1> objA = c3.ServerObject<WlrLayerSurfaceV1>( proxyA );
        test.server.Run( [&]
        {
            objA->SendClosed();
            objA = nullptr;
        } );
        REQUIRE( c3.Roundtrip() >= 0 );

        zwlr_layer_surface_v1_get_popup( proxyB, pop );
        REQUIRE( c3.ProtocolError() == ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE );
    }
}
