#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/Core/wl_shm.h>

#include <sys/mman.h>
#include <unistd.h>

using namespace lilypad;

namespace
{
    struct SurfaceTest
    {
        WaylandTestDisplay server;
        lilypad::Rc<WaylandGlobal> global;
        WaylandTestClient client{ server };
        wl_compositor *compositor = nullptr;

        SurfaceTest( uint32_t version = WlCompositor::Version )
        {
            server.Run( [this] { global = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() ); } );
            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, version );
        }

        ~SurfaceTest()
        {
            server.Run( [this] { global = nullptr; } );
        }
    };
}

TEST_CASE( "wl_surface applies its regions on commit", "[wayland_surface]" )
{
    SurfaceTest test;

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    wl_region *region = wl_compositor_create_region( test.compositor );
    wl_region_add( region, 10, 10, 20, 20 );
    wl_region_subtract( region, 15, 15, 5, 5 );
    wl_surface_set_input_region( surface, region );
    wl_surface_set_opaque_region( surface, region );
    wl_region_destroy( region );

    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );

    bool bBeforeInput = false, bBeforeOpaque = false;
    test.server.Run( [&]
    {
        bBeforeInput = object->GetCurrent().inputRegion.ContainsPoint( 0, 0 );
        bBeforeOpaque = object->GetCurrent().opaqueRegion.IsEmpty();
    } );
    REQUIRE( bBeforeInput );
    REQUIRE( bBeforeOpaque );

    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    bool bOutside = true, bInside = false, bHole = true, bOpaque = false;
    test.server.Run( [&]
    {
        const WlSurfaceState &state = object->GetCurrent();
        bOutside = state.inputRegion.ContainsPoint( 0, 0 );
        bInside = state.inputRegion.ContainsPoint( 12, 12 );
        bHole = state.inputRegion.ContainsPoint( 17, 17 );
        bOpaque = state.opaqueRegion.ContainsPoint( 12, 12 );
    } );
    REQUIRE( !bOutside );
    REQUIRE( bInside );
    REQUIRE( !bHole );
    REQUIRE( bOpaque );

    wl_surface_set_input_region( surface, nullptr );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    test.server.Run( [&] { bOutside = object->GetCurrent().inputRegion.ContainsPoint( 0, 0 ); } );
    REQUIRE( bOutside );

    wl_surface_destroy( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( !object->IsAlive() );
}

TEST_CASE( "wl_surface damage and offset last one commit", "[wayland_surface]" )
{
    SurfaceTest test;

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    wl_surface_damage( surface, 0, 0, 10, 10 );
    wl_surface_damage_buffer( surface, 20, 20, 10, 10 );
    wl_surface_offset( surface, 3, 4 );
    wl_surface_set_buffer_scale( surface, 2 );
    wl_surface_set_buffer_transform( surface, WL_OUTPUT_TRANSFORM_90 );
    wl_surface_commit( surface );

    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );

    bool bDamage = false, bBufferDamage = false;
    int32_t dx = 0, dy = 0, scale = 0, transform = 0;
    auto read = [&]
    {
        const WlSurfaceState &state = object->GetCurrent();
        bDamage = state.surfaceDamage.ContainsPoint( 5, 5 );
        bBufferDamage = state.bufferDamage.ContainsPoint( 25, 25 );
        dx = state.dx;
        dy = state.dy;
        scale = state.scale;
        transform = state.transform;
    };

    test.server.Run( read );
    REQUIRE( bDamage );
    REQUIRE( bBufferDamage );
    REQUIRE( dx == 3 );
    REQUIRE( dy == 4 );
    REQUIRE( scale == 2 );
    REQUIRE( transform == WL_OUTPUT_TRANSFORM_90 );

    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    test.server.Run( read );
    REQUIRE( !bDamage );
    REQUIRE( !bBufferDamage );
    REQUIRE( dx == 0 );
    REQUIRE( dy == 0 );
    REQUIRE( scale == 2 );
    REQUIRE( transform == WL_OUTPUT_TRANSFORM_90 );
}

TEST_CASE( "wl_surface frame callbacks wait for their commit", "[wayland_surface]" )
{
    SurfaceTest test;

    static const wl_callback_listener s_listener =
    {
        .done = []( void *data, wl_callback *callback, uint32_t time )
        {
            *static_cast<uint32_t *>( data ) = time;
            wl_callback_destroy( callback );
        },
    };

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    uint32_t uDone = 0;
    wl_callback_add_listener( wl_surface_frame( surface ), &s_listener, &uDone );

    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );

    test.server.Run( [&] { object->SendFrameDone( 111 ); } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( uDone == 0 );

    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    test.server.Run( [&] { object->SendFrameDone( 222 ); } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( uDone == 222 );

    uDone = 0;
    test.server.Run( [&] { object->SendFrameDone( 333 ); } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( uDone == 0 );

    uint32_t uCommitted = 0, uPending = 0;
    wl_callback *committed = wl_surface_frame( surface );
    wl_callback_add_listener( committed, &s_listener, &uCommitted );
    wl_surface_commit( surface );
    wl_callback *pending = wl_surface_frame( surface );
    wl_callback_add_listener( pending, &s_listener, &uPending );
    REQUIRE( test.client.Roundtrip() >= 0 );

    uint32_t uCommittedId = wl_proxy_get_id( reinterpret_cast<wl_proxy *>( committed ) );
    uint32_t uPendingId = wl_proxy_get_id( reinterpret_cast<wl_proxy *>( pending ) );
    bool bCommittedLives = false, bPendingLives = false;
    auto lookup = [&]
    {
        bCommittedLives = wl_client_get_object( test.client.serverClient, uCommittedId ) != nullptr;
        bPendingLives = wl_client_get_object( test.client.serverClient, uPendingId ) != nullptr;
    };
    test.server.Run( lookup );
    REQUIRE( bCommittedLives );
    REQUIRE( bPendingLives );

    wl_surface_destroy( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    test.server.Run( [&]
    {
        lookup();
        object->SendFrameDone( 444 );
    } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( !bCommittedLives );
    REQUIRE( !bPendingLives );
    REQUIRE( uCommitted == 0 );
    REQUIRE( uPending == 0 );
    wl_callback_destroy( committed );
    wl_callback_destroy( pending );
}

TEST_CASE( "wl_surface rejects invalid state", "[wayland_surface]" )
{
    SECTION( "scale" )
    {
        SurfaceTest test;
        wl_surface *surface = wl_compositor_create_surface( test.compositor );
        wl_surface_set_buffer_scale( surface, 0 );
        REQUIRE( test.client.ProtocolError() == WL_SURFACE_ERROR_INVALID_SCALE );
    }

    SECTION( "transform" )
    {
        SurfaceTest test;
        wl_surface *surface = wl_compositor_create_surface( test.compositor );
        wl_surface_set_buffer_transform( surface, 8 );
        REQUIRE( test.client.ProtocolError() == WL_SURFACE_ERROR_INVALID_TRANSFORM );
    }

    SECTION( "attach offset from version 5" )
    {
        SurfaceTest test;
        wl_surface *surface = wl_compositor_create_surface( test.compositor );
        wl_surface_attach( surface, nullptr, 1, 0 );
        REQUIRE( test.client.ProtocolError() == WL_SURFACE_ERROR_INVALID_OFFSET );
    }

    SECTION( "attach offset before version 5" )
    {
        SurfaceTest test{ 4 };
        wl_surface *surface = wl_compositor_create_surface( test.compositor );
        wl_surface_attach( surface, nullptr, 1, 2 );
        wl_surface_commit( surface );

        lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );
        int32_t dx = 0, dy = 0;
        test.server.Run( [&]
        {
            dx = object->GetCurrent().dx;
            dy = object->GetCurrent().dy;
        } );
        REQUIRE( dx == 1 );
        REQUIRE( dy == 2 );
    }
}

namespace
{
    struct TestRole final : public IWaylandSurfaceRole
    {
        TestRole( WaylandRoleHaver *haver, const char *name )
            : IWaylandSurfaceRole{ haver, name }
        {
        }

        bool OnClientCommit() override
        {
            ++clientCommits;
            return interceptCommit;
        }

        void OnCommit() override
        {
            ++commits;
        }

        void OnSurfaceDestroyed() override
        {
            ++destroys;
            DetachRole();
        }

        bool interceptCommit = false;
        int clientCommits = 0;
        int commits = 0;
        int destroys = 0;
    };

    struct TestSurfaceObserver final : public IWlSurfaceObserver
    {
        void OnCommit( WlSurface &surface ) override
        {
            ++commits;
            if ( removeOnCommit )
                surface.RemoveObserver( this );
        }

        void OnSurfaceDestroyed( WlSurface &surface ) override
        {
            ++destroys;
            if ( removeOnDestroy )
                surface.RemoveObserver( this );
        }

        bool removeOnCommit = false;
        bool removeOnDestroy = false;
        int commits = 0;
        int destroys = 0;
    };
}

TEST_CASE( "wl_surface enforces permanent roles and notifies hooks", "[wayland_surface]" )
{
    SurfaceTest test;

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );

    std::unique_ptr<TestRole> role;
    TestSurfaceObserver selfRemoving;
    selfRemoving.removeOnCommit = true;
    TestSurfaceObserver steady;

    bool bInitialCan = false;
    bool bConflictActive = true;
    test.server.Run( [&]
    {
        bInitialCan = object->CanSetRole( "xdg_toplevel" );
        role = std::make_unique<TestRole>( object.get(), "xdg_toplevel" );
        bConflictActive = object->CanSetRole( "xdg_toplevel" ) || object->CanSetRole( "wl_subsurface" );
        object->AddObserver( &selfRemoving );
        object->AddObserver( &steady );
    } );
    REQUIRE( bInitialCan );
    REQUIRE( !bConflictActive );

    wl_surface_commit( surface );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    REQUIRE( role->clientCommits == 2 );
    REQUIRE( role->commits == 2 );
    REQUIRE( selfRemoving.commits == 1 );
    REQUIRE( steady.commits == 2 );

    role->interceptCommit = true;
    wl_surface_set_buffer_scale( surface, 3 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( role->clientCommits == 3 );
    REQUIRE( role->commits == 2 );

    int32_t scaleBefore = 0;
    int32_t scaleAfter = 0;
    test.server.Run( [&]
    {
        scaleBefore = object->GetCurrent().scale;
        object->ApplyState( object->TakePending( true ) );
        scaleAfter = object->GetCurrent().scale;
    } );
    REQUIRE( scaleBefore == 1 );
    REQUIRE( scaleAfter == 3 );
    REQUIRE( role->commits == 3 );
    REQUIRE( steady.commits == 3 );

    bool bCanDifferent = true;
    bool bCanSame = false;
    test.server.Run( [&]
    {
        role.reset();
        bCanDifferent = object->CanSetRole( "wl_subsurface" );
        bCanSame = object->CanSetRole( "xdg_toplevel" );
        role = std::make_unique<TestRole>( object.get(), "xdg_toplevel" );
    } );
    REQUIRE( !bCanDifferent );
    REQUIRE( bCanSame );

    steady.removeOnDestroy = true;
    wl_surface_destroy( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( role->destroys == 1 );
    REQUIRE( steady.destroys == 1 );

    test.server.Run( [&]
    {
        role.reset();
        object = nullptr;
    } );
}

namespace
{
    class SurfaceTestShmFormats final : public RcObjectOverridable, public IShmFormatProvider
    {
    public:
        RC_FORWARD( RcObjectOverridable )

        const ShmFormatSet &GetSupportedShmFormats() const override
        {
            return m_formats;
        }

        ShmFormatSet m_formats = { DRM_FORMAT_ARGB8888 };
    };
}

TEST_CASE( "wl_surface reports buffer presence, transformed size, and input hits", "[wayland_surface]" )
{
    WaylandTestDisplay server;
    lilypad::Rc<WaylandGlobal> compositorGlobal;
    lilypad::Rc<WaylandGlobal> shmGlobal;
    server.Run( [&]
    {
        server.display.LinkShmFormatProvider( new SurfaceTestShmFormats );
        compositorGlobal = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
        shmGlobal = WaylandGlobal::Create<WlShm>( server.display.GetWlDisplay() );
    } );

    WaylandTestClient client{ server };
    wl_compositor *compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
    wl_shm *shm = client.Bind<wl_shm>( &wl_shm_interface, 1 );

    int fd = memfd_create( "lilypad-test-surface-geom", MFD_CLOEXEC );
    REQUIRE( fd >= 0 );
    REQUIRE( ftruncate( fd, 64 * 16 * 4 ) == 0 );
    wl_shm_pool *pool = wl_shm_create_pool( shm, fd, 64 * 16 * 4 );
    wl_buffer *buffer = wl_shm_pool_create_buffer( pool, 0, 12, 8, 48, WL_SHM_FORMAT_ARGB8888 );
    wl_shm_pool_destroy( pool );
    close( fd );

    wl_surface *surface = wl_compositor_create_surface( compositor );
    lilypad::Rc<WlSurface> obj = client.ServerObject<WlSurface>( surface );

    bool hasBuf = false, hasPending = false, hasPendingOrCurr = false, willHave = false;
    auto snapshotFlags = [&]
    {
        hasBuf = obj->HasBuffer();
        hasPending = obj->HasPendingBuffer();
        hasPendingOrCurr = obj->HasPendingOrCommittedBuffer();
        willHave = obj->WillHaveBufferOnCommit();
    };

    server.Run( snapshotFlags );
    REQUIRE( !hasBuf );
    REQUIRE( !hasPending );
    REQUIRE( !hasPendingOrCurr );
    REQUIRE( !willHave );

    wl_surface_attach( surface, buffer, 0, 0 );
    REQUIRE( client.Roundtrip() >= 0 );
    server.Run( snapshotFlags );
    REQUIRE( !hasBuf );
    REQUIRE( hasPending );
    REQUIRE( hasPendingOrCurr );
    REQUIRE( willHave );

    wl_surface_set_buffer_scale( surface, 2 );
    wl_surface_set_buffer_transform( surface, WL_OUTPUT_TRANSFORM_90 );
    wl_surface_commit( surface );
    REQUIRE( client.Roundtrip() >= 0 );

    int32_t bufW = 0, bufH = 0, w = 0, h = 0;
    server.Run( [&]
    {
        snapshotFlags();
        bufW = obj->GetBufferWidth();
        bufH = obj->GetBufferHeight();
        w = obj->GetWidth();
        h = obj->GetHeight();
    } );
    REQUIRE( hasBuf );
    REQUIRE( !hasPending );
    REQUIRE( hasPendingOrCurr );
    REQUIRE( willHave );
    REQUIRE( bufW == 12 );
    REQUIRE( bufH == 8 );
    REQUIRE( w == 4 );
    REQUIRE( h == 6 );

    wl_region *region = wl_compositor_create_region( compositor );
    wl_region_add( region, 1, 2, 2, 3 );
    wl_surface_set_input_region( surface, region );
    wl_region_destroy( region );
    wl_surface_commit( surface );
    REQUIRE( client.Roundtrip() >= 0 );

    WlSurface *hitInside = nullptr;
    WlSurface *hitOutsideRegion = nullptr;
    WlSurface *hitOutsideBounds = nullptr;
    double subX = 0.0, subY = 0.0;
    server.Run( [&]
    {
        hitInside = obj->SurfaceAt( 1.5, 2.5, &subX, &subY );
        hitOutsideRegion = obj->SurfaceAt( 0.5, 0.5, nullptr, nullptr );
        hitOutsideBounds = obj->SurfaceAt( 4.0, 2.5, nullptr, nullptr );
    } );
    REQUIRE( hitInside == obj.get() );
    REQUIRE( subX == 1.5 );
    REQUIRE( subY == 2.5 );
    REQUIRE( hitOutsideRegion == nullptr );
    REQUIRE( hitOutsideBounds == nullptr );

    wl_surface_attach( surface, nullptr, 0, 0 );
    REQUIRE( client.Roundtrip() >= 0 );
    server.Run( snapshotFlags );
    REQUIRE( hasBuf );
    REQUIRE( !hasPending );
    REQUIRE( hasPendingOrCurr );
    REQUIRE( !willHave );

    wl_surface_commit( surface );
    REQUIRE( client.Roundtrip() >= 0 );
    server.Run( snapshotFlags );
    REQUIRE( !hasBuf );
    REQUIRE( !hasPending );
    REQUIRE( !hasPendingOrCurr );
    REQUIRE( !willHave );

    wl_buffer_destroy( buffer );
    wl_surface_destroy( surface );
    server.Run( [&]
    {
        obj = nullptr;
        compositorGlobal = nullptr;
        shmGlobal = nullptr;
        server.display.LinkShmFormatProvider( nullptr );
    } );
}

TEST_CASE( "Compositor global notifies observers and WlSurface converts damage and resources", "[wayland_surface]" )
{
    WaylandTestDisplay server;
    std::unique_ptr<Compositor> compManager;
    lilypad::Rc<WaylandGlobal> shmGlobal;
    std::vector<WlSurface *> createdSurfaces;

    struct Observer final : public ICompositorObserver
    {
        std::vector<WlSurface *> *out = nullptr;
        void OnNewSurface( WlSurface &surface ) override
        {
            out->push_back( &surface );
        }
    } observer;
    observer.out = &createdSurfaces;

    server.Run( [&]
    {
        server.display.LinkShmFormatProvider( new SurfaceTestShmFormats );
        compManager = std::make_unique<Compositor>( &server.display );
        compManager->AddObserver( &observer );
        shmGlobal = WaylandGlobal::Create<WlShm>( server.display.GetWlDisplay() );
    } );

    REQUIRE( compManager->GetGlobal()->GetWlGlobal() != nullptr );

    WaylandTestClient client{ server };
    wl_compositor *compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
    wl_shm *shm = client.Bind<wl_shm>( &wl_shm_interface, 1 );
    wl_surface *surface = wl_compositor_create_surface( compositor );

    int fd = memfd_create( "lilypad-damage-test", MFD_CLOEXEC );
    REQUIRE( fd >= 0 );
    REQUIRE( ftruncate( fd, 12 * 8 * 4 ) == 0 );
    wl_shm_pool *pool = wl_shm_create_pool( shm, fd, 12 * 8 * 4 );
    wl_buffer *buffer = wl_shm_pool_create_buffer( pool, 0, 12, 8, 12 * 4, WL_SHM_FORMAT_ARGB8888 );
    wl_shm_pool_destroy( pool );
    close( fd );

    wl_surface_attach( surface, buffer, 0, 0 );
    wl_surface_set_buffer_scale( surface, 2 );
    wl_surface_set_buffer_transform( surface, WL_OUTPUT_TRANSFORM_90 );
    wl_surface_damage( surface, 1, 0, 1, 2 );
    wl_surface_damage_buffer( surface, 10, 1, 5, 2 );
    wl_surface_commit( surface );
    REQUIRE( client.Roundtrip() >= 0 );
    REQUIRE( createdSurfaces.size() == 1 );

    Rc<WlSurface> obj = client.ServerObject<WlSurface>( surface );
    int sentinel = 42;
    WlSurface *fromSurf = nullptr;
    WlSurface *fromNull = nullptr;
    WlSurface *fromShm = nullptr;
    void *userData = nullptr;
    Box dmgExtents{};
    bool hasSurfaceDamageMapped = false;
    bool hasClampedBufferDamage = false;
    bool hasOutOfBounds = true;
    bool hasEffectiveInput = false;
    bool hasOutOfBoundsInput = true;

    wl_resource *shmRes = nullptr;
    server.Run( [&]
    {
        fromSurf = WlSurface::TryFromResource( obj->GetResource() );
        fromNull = WlSurface::TryFromResource( nullptr );
        shmRes = wl_client_get_object( client.serverClient, wl_proxy_get_id( reinterpret_cast<wl_proxy *>( shm ) ) );
        fromShm = WlSurface::TryFromResource( shmRes );

        obj->SetUserData( &sentinel );
        userData = obj->GetUserData();

        Region effInput = obj->GetEffectiveInputRegion();
        hasEffectiveInput = effInput.ContainsPoint( 3, 5 );
        hasOutOfBoundsInput = effInput.ContainsPoint( 4, 5 );

        Region eff = obj->GetEffectiveBufferDamage();
        dmgExtents = *pixman_region32_extents( eff.Raw() );
        hasSurfaceDamageMapped = eff.ContainsPoint( 0, 4 ) && eff.ContainsPoint( 3, 5 );
        hasClampedBufferDamage = eff.ContainsPoint( 10, 1 ) && eff.ContainsPoint( 11, 2 );
        hasOutOfBounds = eff.ContainsPoint( 12, 1 );
        obj = nullptr;
        compManager->RemoveObserver( &observer );
        compManager.reset();
        shmGlobal = nullptr;
        server.display.LinkShmFormatProvider( nullptr );
    } );

    REQUIRE( fromSurf == createdSurfaces[0] );
    REQUIRE( fromNull == nullptr );
    REQUIRE( fromShm == nullptr );
    REQUIRE( userData == &sentinel );
    REQUIRE( hasEffectiveInput );
    REQUIRE( !hasOutOfBoundsInput );
    REQUIRE( hasSurfaceDamageMapped );
    REQUIRE( hasClampedBufferDamage );
    REQUIRE( !hasOutOfBounds );
    REQUIRE( dmgExtents.x1 == 0 );
    REQUIRE( dmgExtents.y1 == 1 );
    REQUIRE( dmgExtents.x2 == 12 );
    REQUIRE( dmgExtents.y2 == 6 );

    wl_buffer_destroy( buffer );
    wl_surface_destroy( surface );
}
