#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/Core/wl_shm.h>
#include <Lilypad/Wayland/Core/wl_subcompositor.h>

#include <sys/mman.h>
#include <unistd.h>

using namespace lilypad;

namespace
{
    constexpr int32_t k_nPoolSize = 4096;

    class TestShmFormats final : public RcObjectOverridable, public IShmFormatProvider
    {
    public:
        RC_FORWARD( RcObjectOverridable )

        const ShmFormatSet &GetSupportedShmFormats() const override
        {
            return m_formats;
        }

        ShmFormatSet m_formats = { DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888 };
    };

    struct SubsurfaceTest
    {
        WaylandTestDisplay server;
        lilypad::Rc<WaylandGlobal> compositorGlobal;
        lilypad::Rc<WaylandGlobal> subcompositorGlobal;
        lilypad::Rc<WaylandGlobal> shmGlobal;
        WaylandTestClient client{ server };
        wl_compositor *compositor = nullptr;
        wl_subcompositor *subcompositor = nullptr;
        wl_shm *shm = nullptr;
        int nFd = -1;

        SubsurfaceTest()
        {
            server.Run( [this]
            {
                server.display.LinkShmFormatProvider( new TestShmFormats );
                compositorGlobal = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
                subcompositorGlobal = WaylandGlobal::Create<WlSubcompositor>( server.display.GetWlDisplay() );
                shmGlobal = WaylandGlobal::Create<WlShm>( server.display.GetWlDisplay() );
            } );
            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
            subcompositor = client.Bind<wl_subcompositor>( &wl_subcompositor_interface, WlSubcompositor::Version );
            shm = client.Bind<wl_shm>( &wl_shm_interface, 1 );

            nFd = memfd_create( "lilypad-test-subsurface", MFD_CLOEXEC );
            REQUIRE( nFd >= 0 );
            REQUIRE( ftruncate( nFd, k_nPoolSize ) == 0 );
        }

        ~SubsurfaceTest()
        {
            close( nFd );
            server.Run( [this]
            {
                compositorGlobal = nullptr;
                subcompositorGlobal = nullptr;
                shmGlobal = nullptr;
                server.display.LinkShmFormatProvider( nullptr );
            } );
        }

        wl_buffer *CreateShmBuffer( wl_shm_pool *pool, int32_t offset )
        {
            return wl_shm_pool_create_buffer( pool, offset, 4, 4, 16, WL_SHM_FORMAT_ARGB8888 );
        }
    };

    const wl_buffer_listener s_ReleaseCounter =
    {
        .release = []( void *pData, wl_buffer * ) { ++*static_cast<int *>( pData ); },
    };
}

TEST_CASE( "wl_subsurface caches synchronized commits until parent commits", "[wayland_subsurface]" )
{
    SubsurfaceTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *first = test.CreateShmBuffer( pool, 0 );
    wl_buffer *second = test.CreateShmBuffer( pool, 64 );
    wl_shm_pool_destroy( pool );

    int nFirstReleases = 0, nSecondReleases = 0;
    wl_buffer_add_listener( first, &s_ReleaseCounter, &nFirstReleases );
    wl_buffer_add_listener( second, &s_ReleaseCounter, &nSecondReleases );

    wl_surface *parent = wl_compositor_create_surface( test.compositor );
    wl_surface *child = wl_compositor_create_surface( test.compositor );
    wl_subsurface *sub = wl_subcompositor_get_subsurface( test.subcompositor, child, parent );

    lilypad::Rc<WlSurface> parentObj = test.client.ServerObject<WlSurface>( parent );
    lilypad::Rc<WlSurface> childObj = test.client.ServerObject<WlSurface>( child );
    lilypad::Rc<WlSubsurface> subObj = test.client.ServerObject<WlSubsurface>( sub );

    // Subsurfaces start synchronized, so child commits wait for the parent.
    wl_surface_attach( child, first, 0, 0 );
    wl_surface_set_buffer_scale( child, 2 );
    wl_surface_commit( child );
    wl_surface_attach( child, second, 0, 0 );
    wl_surface_set_buffer_scale( child, 3 );
    wl_surface_commit( child );
    REQUIRE( test.client.Roundtrip() >= 0 );

    bool bHasChildBuffer = true;
    size_t nAboveCount = 99;
    int32_t scale = 0;
    test.server.Run( [&]
    {
        bHasChildBuffer = childObj->GetCurrent().buffer != nullptr;
        scale = childObj->GetCurrent().scale;
        nAboveCount = parentObj->GetCurrentSubsurfacesAbove().size();
    } );
    REQUIRE( !bHasChildBuffer );
    REQUIRE( scale == 1 );
    REQUIRE( nAboveCount == 0 );
    // Merging into a single cached commit releases the superseded buffer immediately.
    REQUIRE( nFirstReleases == 1 );
    REQUIRE( nSecondReleases == 0 );

    wl_surface_commit( parent );
    REQUIRE( test.client.Roundtrip() >= 0 );

    bool bSameSecond = false;
    test.server.Run( [&]
    {
        nAboveCount = parentObj->GetCurrentSubsurfacesAbove().size();
        scale = childObj->GetCurrent().scale;
        bSameSecond = childObj->GetCurrent().buffer != nullptr;
    } );
    REQUIRE( nAboveCount == 1 );
    REQUIRE( scale == 3 );
    REQUIRE( bSameSecond );
    REQUIRE( nFirstReleases == 1 );
    REQUIRE( nSecondReleases == 0 );

    wl_subsurface_destroy( sub );
    wl_surface_destroy( child );
    wl_surface_destroy( parent );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nSecondReleases == 1 );

    test.server.Run( [&]
    {
        subObj = nullptr;
        childObj = nullptr;
        parentObj = nullptr;
    } );
}

TEST_CASE( "wl_subsurface set_desync applies immediately and flushes cache", "[wayland_subsurface]" )
{
    SubsurfaceTest test;

    wl_surface *parent = wl_compositor_create_surface( test.compositor );
    wl_surface *child = wl_compositor_create_surface( test.compositor );
    wl_subsurface *sub = wl_subcompositor_get_subsurface( test.subcompositor, child, parent );
    wl_surface_commit( parent );

    lilypad::Rc<WlSurface> childObj = test.client.ServerObject<WlSurface>( child );

    wl_surface_set_buffer_scale( child, 2 );
    wl_surface_commit( child );
    REQUIRE( test.client.Roundtrip() >= 0 );

    int32_t scale = 0;
    test.server.Run( [&] { scale = childObj->GetCurrent().scale; } );
    REQUIRE( scale == 1 );

    wl_subsurface_set_desync( sub );
    REQUIRE( test.client.Roundtrip() >= 0 );
    test.server.Run( [&] { scale = childObj->GetCurrent().scale; } );
    REQUIRE( scale == 2 );

    wl_surface_set_buffer_scale( child, 4 );
    wl_surface_commit( child );
    REQUIRE( test.client.Roundtrip() >= 0 );
    test.server.Run( [&]
    {
        scale = childObj->GetCurrent().scale;
        childObj = nullptr;
    } );
    REQUIRE( scale == 4 );
}

TEST_CASE( "nested subsurfaces inherit effective synchronization", "[wayland_subsurface]" )
{
    SubsurfaceTest test;

    wl_surface *root = wl_compositor_create_surface( test.compositor );
    wl_surface *mid = wl_compositor_create_surface( test.compositor );
    wl_surface *leaf = wl_compositor_create_surface( test.compositor );
    wl_subsurface *midSub = wl_subcompositor_get_subsurface( test.subcompositor, mid, root );
    wl_subsurface *leafSub = wl_subcompositor_get_subsurface( test.subcompositor, leaf, mid );
    wl_surface_commit( mid );
    wl_surface_commit( root );
    REQUIRE( test.client.Roundtrip() >= 0 );

    lilypad::Rc<WlSurface> midObj = test.client.ServerObject<WlSurface>( mid );
    lilypad::Rc<WlSurface> leafObj = test.client.ServerObject<WlSurface>( leaf );

    // Desync leaf stays effectively synchronized while mid is synchronized.
    wl_subsurface_set_desync( leafSub );
    wl_surface_set_buffer_scale( leaf, 2 );
    wl_surface_commit( leaf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    int32_t leafScale = 0;
    test.server.Run( [&] { leafScale = leafObj->GetCurrent().scale; } );
    REQUIRE( leafScale == 1 );

    // Switching mid to desync flushes leaf even when mid had no cached commits.
    wl_subsurface_set_desync( midSub );
    REQUIRE( test.client.Roundtrip() >= 0 );
    test.server.Run( [&] { leafScale = leafObj->GetCurrent().scale; } );
    REQUIRE( leafScale == 2 );

    wl_subsurface_set_sync( midSub );
    wl_subsurface_set_sync( leafSub );
    wl_surface_set_buffer_scale( leaf, 3 );
    wl_surface_commit( leaf );
    wl_surface_set_buffer_scale( mid, 5 );
    wl_surface_commit( mid );
    REQUIRE( test.client.Roundtrip() >= 0 );

    int32_t midScale = 0;
    test.server.Run( [&]
    {
        midScale = midObj->GetCurrent().scale;
        leafScale = leafObj->GetCurrent().scale;
    } );
    REQUIRE( midScale == 1 );
    REQUIRE( leafScale == 2 );

    wl_surface_commit( root );
    REQUIRE( test.client.Roundtrip() >= 0 );
    test.server.Run( [&]
    {
        midScale = midObj->GetCurrent().scale;
        leafScale = leafObj->GetCurrent().scale;
        midObj = nullptr;
        leafObj = nullptr;
    } );
    REQUIRE( midScale == 5 );
    REQUIRE( leafScale == 3 );

    // Pending-only desync child also flushes when its parent switches to desync without committing.
    wl_surface *pendingLeaf = wl_compositor_create_surface( test.compositor );
    wl_subsurface *pendingLeafSub = wl_subcompositor_get_subsurface( test.subcompositor, pendingLeaf, mid );
    lilypad::Rc<WlSurface> pendingLeafObj = test.client.ServerObject<WlSurface>( pendingLeaf );
    wl_subsurface_set_desync( pendingLeafSub );
    wl_surface_set_buffer_scale( pendingLeaf, 6 );
    wl_surface_commit( pendingLeaf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    int32_t pendingLeafScale = 0;
    test.server.Run( [&] { pendingLeafScale = pendingLeafObj->GetCurrent().scale; } );
    REQUIRE( pendingLeafScale == 1 );

    wl_subsurface_set_desync( midSub );
    REQUIRE( test.client.Roundtrip() >= 0 );
    test.server.Run( [&]
    {
        pendingLeafScale = pendingLeafObj->GetCurrent().scale;
        pendingLeafObj = nullptr;
    } );
    REQUIRE( pendingLeafScale == 6 );
}

TEST_CASE( "wl_subsurface double-buffers position and stacking order", "[wayland_subsurface]" )
{
    SubsurfaceTest test;

    wl_surface *parent = wl_compositor_create_surface( test.compositor );
    wl_surface *a = wl_compositor_create_surface( test.compositor );
    wl_surface *b = wl_compositor_create_surface( test.compositor );
    wl_subsurface *subA = wl_subcompositor_get_subsurface( test.subcompositor, a, parent );
    wl_subsurface *subB = wl_subcompositor_get_subsurface( test.subcompositor, b, parent );

    lilypad::Rc<WlSurface> parentObj = test.client.ServerObject<WlSurface>( parent );
    lilypad::Rc<WlSubsurface> objA = test.client.ServerObject<WlSubsurface>( subA );
    lilypad::Rc<WlSubsurface> objB = test.client.ServerObject<WlSubsurface>( subB );

    wl_subsurface_set_position( subA, 15, -25 );
    wl_subsurface_place_below( subA, parent );
    wl_subsurface_place_below( subB, a );
    REQUIRE( test.client.Roundtrip() >= 0 );

    int32_t ax = -1, ay = -1;
    size_t nBelow = 99, nAbove = 99;
    test.server.Run( [&]
    {
        ax = objA->GetX();
        ay = objA->GetY();
        nBelow = parentObj->GetCurrentSubsurfacesBelow().size();
        nAbove = parentObj->GetCurrentSubsurfacesAbove().size();
    } );
    REQUIRE( ax == 0 );
    REQUIRE( ay == 0 );
    REQUIRE( nBelow == 0 );
    REQUIRE( nAbove == 0 );

    wl_surface_commit( parent );
    REQUIRE( test.client.Roundtrip() >= 0 );

    std::vector<WlSubsurface *> below;
    std::vector<WlSubsurface *> above;
    test.server.Run( [&]
    {
        ax = objA->GetX();
        ay = objA->GetY();
        below = parentObj->GetCurrentSubsurfacesBelow();
        above = parentObj->GetCurrentSubsurfacesAbove();
    } );
    REQUIRE( ax == 15 );
    REQUIRE( ay == -25 );
    REQUIRE( below == std::vector<WlSubsurface *>{ objB.get(), objA.get() } );
    REQUIRE( above.empty() );

    wl_subsurface_place_above( subB, parent );
    wl_subsurface_place_above( subA, b );
    wl_surface_commit( parent );
    REQUIRE( test.client.Roundtrip() >= 0 );

    test.server.Run( [&]
    {
        below = parentObj->GetCurrentSubsurfacesBelow();
        above = parentObj->GetCurrentSubsurfacesAbove();
    } );
    REQUIRE( below.empty() );
    REQUIRE( above == std::vector<WlSubsurface *>{ objB.get(), objA.get() } );

    test.server.Run( [&]
    {
        objA = nullptr;
        objB = nullptr;
        parentObj = nullptr;
    } );
}

TEST_CASE( "wl_subcompositor and wl_subsurface reject invalid surfaces and cycles", "[wayland_subsurface]" )
{
    SECTION( "self-parenting" )
    {
        SubsurfaceTest test;
        wl_surface *s = wl_compositor_create_surface( test.compositor );
        wl_subcompositor_get_subsurface( test.subcompositor, s, s );
        REQUIRE( test.client.ProtocolError() == WL_SUBCOMPOSITOR_ERROR_BAD_PARENT );
    }

    SECTION( "ancestor cycle" )
    {
        SubsurfaceTest test;
        wl_surface *a = wl_compositor_create_surface( test.compositor );
        wl_surface *b = wl_compositor_create_surface( test.compositor );
        wl_subcompositor_get_subsurface( test.subcompositor, b, a );
        wl_subcompositor_get_subsurface( test.subcompositor, a, b );
        REQUIRE( test.client.ProtocolError() == WL_SUBCOMPOSITOR_ERROR_BAD_PARENT );
    }

    SECTION( "duplicate active role" )
    {
        SubsurfaceTest test;
        wl_surface *p = wl_compositor_create_surface( test.compositor );
        wl_surface *c = wl_compositor_create_surface( test.compositor );
        wl_subcompositor_get_subsurface( test.subcompositor, c, p );
        wl_subcompositor_get_subsurface( test.subcompositor, c, p );
        REQUIRE( test.client.ProtocolError() == WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE );
    }

    SECTION( "place_above non-sibling" )
    {
        SubsurfaceTest test;
        wl_surface *p = wl_compositor_create_surface( test.compositor );
        wl_surface *c = wl_compositor_create_surface( test.compositor );
        wl_surface *stranger = wl_compositor_create_surface( test.compositor );
        wl_subsurface *sub = wl_subcompositor_get_subsurface( test.subcompositor, c, p );
        wl_subsurface_place_above( sub, stranger );
        REQUIRE( test.client.ProtocolError() == WL_SUBSURFACE_ERROR_BAD_SURFACE );
    }

    SECTION( "place_below self" )
    {
        SubsurfaceTest test;
        wl_surface *p = wl_compositor_create_surface( test.compositor );
        wl_surface *c = wl_compositor_create_surface( test.compositor );
        wl_subsurface *sub = wl_subcompositor_get_subsurface( test.subcompositor, c, p );
        wl_subsurface_place_below( sub, c );
        REQUIRE( test.client.ProtocolError() == WL_SUBSURFACE_ERROR_BAD_SURFACE );
    }
}

TEST_CASE( "wl_subsurface cleans up cleanly across all destruction orders", "[wayland_subsurface]" )
{
    SECTION( "subsurface destroyed first" )
    {
        SubsurfaceTest test;
        wl_surface *p = wl_compositor_create_surface( test.compositor );
        wl_surface *c = wl_compositor_create_surface( test.compositor );
        wl_subsurface *sub = wl_subcompositor_get_subsurface( test.subcompositor, c, p );
        wl_surface_commit( p );
        REQUIRE( test.client.Roundtrip() >= 0 );

        lilypad::Rc<WlSurface> pObj = test.client.ServerObject<WlSurface>( p );
        lilypad::Rc<WlSurface> cObj = test.client.ServerObject<WlSurface>( c );

        wl_subsurface_destroy( sub );
        wl_surface_set_buffer_scale( c, 2 );
        wl_surface_commit( c );
        REQUIRE( test.client.Roundtrip() >= 0 );

        size_t nAbove = 99;
        int32_t cScale = 0;
        test.server.Run( [&]
        {
            nAbove = pObj->GetCurrentSubsurfacesAbove().size();
            cScale = cObj->GetCurrent().scale;
            pObj = nullptr;
            cObj = nullptr;
        } );
        REQUIRE( nAbove == 0 );
        REQUIRE( cScale == 2 );
    }

    SECTION( "child surface destroyed first" )
    {
        SubsurfaceTest test;
        wl_surface *p = wl_compositor_create_surface( test.compositor );
        wl_surface *c = wl_compositor_create_surface( test.compositor );
        wl_subsurface *sub = wl_subcompositor_get_subsurface( test.subcompositor, c, p );
        wl_surface_commit( p );
        REQUIRE( test.client.Roundtrip() >= 0 );

        lilypad::Rc<WlSurface> pObj = test.client.ServerObject<WlSurface>( p );
        lilypad::Rc<WlSubsurface> subObj = test.client.ServerObject<WlSubsurface>( sub );

        wl_surface_destroy( c );
        REQUIRE( test.client.Roundtrip() >= 0 );

        wl_subsurface_set_position( sub, 5, 6 );
        wl_subsurface_set_desync( sub );
        wl_subsurface_place_above( sub, p );
        wl_surface_commit( p );
        REQUIRE( test.client.Roundtrip() >= 0 );

        size_t nAbove = 99;
        bool bLinked = true;
        test.server.Run( [&]
        {
            nAbove = pObj->GetCurrentSubsurfacesAbove().size();
            bLinked = subObj->IsLinked();
            pObj = nullptr;
            subObj = nullptr;
        } );
        REQUIRE( nAbove == 0 );
        REQUIRE( !bLinked );
        wl_subsurface_destroy( sub );
    }

    SECTION( "parent surface destroyed first" )
    {
        SubsurfaceTest test;
        wl_surface *p = wl_compositor_create_surface( test.compositor );
        wl_surface *c = wl_compositor_create_surface( test.compositor );
        wl_subsurface *sub = wl_subcompositor_get_subsurface( test.subcompositor, c, p );
        wl_surface_set_buffer_scale( c, 3 );
        wl_surface_commit( c );
        wl_surface_commit( p );
        REQUIRE( test.client.Roundtrip() >= 0 );

        lilypad::Rc<WlSubsurface> subObj = test.client.ServerObject<WlSubsurface>( sub );

        wl_surface_destroy( p );
        REQUIRE( test.client.Roundtrip() >= 0 );

        wl_subsurface_set_position( sub, 1, 2 );
        wl_subsurface_set_sync( sub );
        wl_surface_commit( c );
        REQUIRE( test.client.Roundtrip() >= 0 );

        bool bLinked = true;
        test.server.Run( [&]
        {
            bLinked = subObj->IsLinked();
            subObj = nullptr;
        } );
        REQUIRE( !bLinked );
        wl_subsurface_destroy( sub );
        wl_surface_destroy( c );
    }

    SECTION( "duplicate get_subsurface after parent destroyed while resource lives" )
    {
        SubsurfaceTest test;
        wl_surface *p = wl_compositor_create_surface( test.compositor );
        wl_surface *p2 = wl_compositor_create_surface( test.compositor );
        wl_surface *c = wl_compositor_create_surface( test.compositor );
        wl_subcompositor_get_subsurface( test.subcompositor, c, p );
        REQUIRE( test.client.Roundtrip() >= 0 );

        wl_surface_destroy( p );
        REQUIRE( test.client.Roundtrip() >= 0 );

        wl_subcompositor_get_subsurface( test.subcompositor, c, p2 );
        REQUIRE( test.client.ProtocolError() == WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE );
    }
}

TEST_CASE( "wl_surface tree traversal, hit-testing, and extents handle subsurfaces", "[wayland_subsurface]" )
{
    SubsurfaceTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *parentBuf = wl_shm_pool_create_buffer( pool, 0, 20, 20, 80, WL_SHM_FORMAT_ARGB8888 );
    wl_buffer *belowBuf = wl_shm_pool_create_buffer( pool, 0, 10, 10, 40, WL_SHM_FORMAT_ARGB8888 );
    wl_buffer *aboveBuf = wl_shm_pool_create_buffer( pool, 0, 8, 8, 32, WL_SHM_FORMAT_ARGB8888 );
    wl_buffer *leafBuf = wl_shm_pool_create_buffer( pool, 0, 4, 4, 16, WL_SHM_FORMAT_ARGB8888 );
    wl_shm_pool_destroy( pool );

    wl_surface *parent = wl_compositor_create_surface( test.compositor );
    wl_surface *below = wl_compositor_create_surface( test.compositor );
    wl_surface *above = wl_compositor_create_surface( test.compositor );
    wl_surface *leaf = wl_compositor_create_surface( test.compositor );

    wl_subsurface *subBelow = wl_subcompositor_get_subsurface( test.subcompositor, below, parent );
    wl_subsurface *subAbove = wl_subcompositor_get_subsurface( test.subcompositor, above, parent );
    wl_subsurface *subLeaf = wl_subcompositor_get_subsurface( test.subcompositor, leaf, above );

    wl_subsurface_place_below( subBelow, parent );
    wl_subsurface_set_position( subBelow, -5, -4 );
    wl_subsurface_place_above( subAbove, parent );
    wl_subsurface_set_position( subAbove, 10, 10 );
    wl_subsurface_set_position( subLeaf, 16, 15 );

    wl_surface_attach( parent, parentBuf, 0, 0 );
    wl_surface_attach( below, belowBuf, 0, 0 );
    wl_surface_attach( above, aboveBuf, 0, 0 );
    wl_surface_attach( leaf, leafBuf, 0, 0 );

    wl_region *aboveInput = wl_compositor_create_region( test.compositor );
    wl_region_add( aboveInput, 4, 4, 4, 4 );
    wl_surface_set_input_region( above, aboveInput );
    wl_region_destroy( aboveInput );

    wl_surface_commit( leaf );
    wl_surface_commit( above );
    wl_surface_commit( below );
    wl_surface_commit( parent );
    REQUIRE( test.client.Roundtrip() >= 0 );

    Rc<WlSurface> parentObj = test.client.ServerObject<WlSurface>( parent );
    Rc<WlSurface> belowObj = test.client.ServerObject<WlSurface>( below );
    Rc<WlSurface> aboveObj = test.client.ServerObject<WlSurface>( above );
    Rc<WlSurface> leafObj = test.client.ServerObject<WlSurface>( leaf );

    WlSurface *rootFromLeaf = nullptr;
    struct Visited
    {
        WlSurface *surface;
        i32 x;
        i32 y;
    };
    std::vector<Visited> visited;
    SurfaceBox extents;
    WlSurface *hitAbove = nullptr;
    WlSurface *hitFallthrough = nullptr;
    WlSurface *hitBelow = nullptr;
    WlSurface *hitLeaf = nullptr;
    double subX = 0.0, subY = 0.0;
    double leafX = 0.0, leafY = 0.0;

    test.server.Run( [&]
    {
        rootFromLeaf = leafObj->GetRootSurface();
        parentObj->ForEachSurface( [&]( WlSurface *s, i32 x, i32 y )
        {
            visited.push_back( { s, x, y } );
        } );
        extents = parentObj->GetExtents();
        hitAbove = parentObj->SurfaceAt( 15.0, 15.0, &subX, &subY );
        hitFallthrough = parentObj->SurfaceAt( 11.0, 11.0, nullptr, nullptr );
        hitBelow = parentObj->SurfaceAt( -2.0, -1.0, nullptr, nullptr );
        hitLeaf = parentObj->SurfaceAt( 27.5, 26.5, &leafX, &leafY );
    } );

    REQUIRE( rootFromLeaf == parentObj.get() );
    REQUIRE( visited.size() == 4 );
    REQUIRE( visited[0].surface == belowObj.get() );
    REQUIRE( visited[0].x == -5 );
    REQUIRE( visited[0].y == -4 );
    REQUIRE( visited[1].surface == parentObj.get() );
    REQUIRE( visited[1].x == 0 );
    REQUIRE( visited[1].y == 0 );
    REQUIRE( visited[2].surface == aboveObj.get() );
    REQUIRE( visited[2].x == 10 );
    REQUIRE( visited[2].y == 10 );
    REQUIRE( visited[3].surface == leafObj.get() );
    REQUIRE( visited[3].x == 26 );
    REQUIRE( visited[3].y == 25 );

    // Min (-5, -4) and max at leaf (26 + 4, 25 + 4) = (30, 29) give width 35 and height 33.
    REQUIRE( extents == SurfaceBox{ -5, -4, 35, 33 } );

    REQUIRE( hitAbove == aboveObj.get() );
    REQUIRE( subX == 5.0 );
    REQUIRE( subY == 5.0 );
    REQUIRE( hitFallthrough == parentObj.get() );
    REQUIRE( hitBelow == belowObj.get() );
    REQUIRE( hitLeaf == leafObj.get() );
    REQUIRE( leafX == 1.5 );
    REQUIRE( leafY == 1.5 );

    wl_subsurface_destroy( subLeaf );
    wl_subsurface_destroy( subAbove );
    wl_subsurface_destroy( subBelow );
    wl_surface_destroy( leaf );
    wl_surface_destroy( above );
    wl_surface_destroy( below );
    wl_surface_destroy( parent );
    wl_buffer_destroy( leafBuf );
    wl_buffer_destroy( aboveBuf );
    wl_buffer_destroy( belowBuf );
    wl_buffer_destroy( parentBuf );
    test.server.Run( [&]
    {
        leafObj = nullptr;
        aboveObj = nullptr;
        belowObj = nullptr;
        parentObj = nullptr;
    } );
}

TEST_CASE( "wl_surface GetExtents clamps extreme subsurface offsets without overflow", "[wayland_subsurface]" )
{
    SubsurfaceTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *bufA = test.CreateShmBuffer( pool, 0 );
    wl_buffer *bufB = test.CreateShmBuffer( pool, 64 );
    wl_buffer *bufParent = test.CreateShmBuffer( pool, 128 );
    wl_shm_pool_destroy( pool );

    wl_surface *parent = wl_compositor_create_surface( test.compositor );
    wl_surface *leftFar = wl_compositor_create_surface( test.compositor );
    wl_surface *rightFar = wl_compositor_create_surface( test.compositor );
    wl_subsurface *subLeft = wl_subcompositor_get_subsurface( test.subcompositor, leftFar, parent );
    wl_subsurface *subRight = wl_subcompositor_get_subsurface( test.subcompositor, rightFar, parent );

    wl_subsurface_set_position( subLeft, INT32_MIN + 10, 0 );
    wl_subsurface_set_position( subRight, INT32_MAX - 1, 0 );
    wl_surface_attach( parent, bufParent, 0, 0 );
    wl_surface_attach( leftFar, bufA, 0, 0 );
    wl_surface_attach( rightFar, bufB, 0, 0 );
    wl_surface_commit( leftFar );
    wl_surface_commit( rightFar );
    wl_surface_commit( parent );
    REQUIRE( test.client.Roundtrip() >= 0 );

    Rc<WlSurface> parentObj = test.client.ServerObject<WlSurface>( parent );
    SurfaceBox extents;
    test.server.Run( [&] { extents = parentObj->GetExtents(); } );
    REQUIRE( extents == SurfaceBox{ INT32_MIN + 10, 0, INT32_MAX, 4 } );

    wl_subsurface_destroy( subRight );
    wl_subsurface_destroy( subLeft );
    wl_surface_destroy( rightFar );
    wl_surface_destroy( leftFar );
    wl_surface_destroy( parent );
    wl_buffer_destroy( bufParent );
    wl_buffer_destroy( bufB );
    wl_buffer_destroy( bufA );
    test.server.Run( [&] { parentObj = nullptr; } );
}
