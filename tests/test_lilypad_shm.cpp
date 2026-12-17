#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/Core/wl_shm.h>

#include <set>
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

        ShmFormatSet m_formats =
        {
            DRM_FORMAT_ARGB8888,
            DRM_FORMAT_XRGB8888,
            DRM_FORMAT_RGB565,
            DRM_FORMAT_ABGR16161616F,
            DRM_FORMAT_ABGR2101010,
            DRM_FORMAT_NV12,
        };
    };

    struct ShmTest
    {
        WaylandTestDisplay server;
        lilypad::Rc<WaylandGlobal> compositorGlobal;
        lilypad::Rc<WaylandGlobal> shmGlobal;
        WaylandTestClient client{ server };
        wl_compositor *compositor = nullptr;
        wl_shm *shm = nullptr;
        int nFd = -1;
        uint32_t *pPixels = nullptr;

        ShmTest()
        {
            server.Run( [this]
            {
                server.display.LinkShmFormatProvider( new TestShmFormats );
                compositorGlobal = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
                shmGlobal = WaylandGlobal::Create<WlShm>( server.display.GetWlDisplay() );
            } );
            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
            shm = client.Bind<wl_shm>( &wl_shm_interface, 1 );

            nFd = memfd_create( "lilypad-test-shm", MFD_CLOEXEC );
            REQUIRE( nFd >= 0 );
            REQUIRE( ftruncate( nFd, k_nPoolSize ) == 0 );
            pPixels = static_cast<uint32_t *>( mmap( nullptr, k_nPoolSize, PROT_READ | PROT_WRITE, MAP_SHARED, nFd, 0 ) );
            REQUIRE( pPixels != MAP_FAILED );
        }

        ~ShmTest()
        {
            munmap( pPixels, k_nPoolSize );
            close( nFd );
            server.Run( [this]
            {
                compositorGlobal = nullptr;
                shmGlobal = nullptr;
                server.display.LinkShmFormatProvider( nullptr );
            } );
        }
    };

    const wl_buffer_listener s_ReleaseCounter =
    {
        .release = []( void *pData, wl_buffer * ) { ++*static_cast<int *>( pData ); },
    };
}

TEST_CASE( "wl_shm buffers reach the surface with the client's pixels", "[wayland_shm]" )
{
    ShmTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    // Four pixels in, so the offset is not mistaken for the start of the pool.
    wl_buffer *buffer = wl_shm_pool_create_buffer( pool, 16, 4, 2, 16, WL_SHM_FORMAT_ARGB8888 );
    wl_shm_pool_destroy( pool );

    for ( uint32_t i = 0; i < 8; i++ )
        test.pPixels[4 + i] = 0xff000000u | i;

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );
    wl_surface_attach( surface, buffer, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    bool bShm = false;
    ShmTextureAttributes attributes;
    uint32_t uPixels[8] = {};
    test.server.Run( [&]
    {
        Rc<TextureImport> pTexture = object->GetCurrent().buffer->Texture();
        bShm = pTexture->IsShm();
        attributes = pTexture->Get<ShmTextureAttributes>();
        ShmAccess access = attributes.Access();
        memcpy( uPixels, access.Ptr(), sizeof( uPixels ) );
        attributes.pool = nullptr;
    } );

    REQUIRE( bShm );
    REQUIRE( attributes.offset == 16 );
    REQUIRE( attributes.width == 4 );
    REQUIRE( attributes.height == 2 );
    REQUIRE( attributes.stride == 16 );
    REQUIRE( attributes.format == DRM_FORMAT_ARGB8888 );
    REQUIRE( memcmp( uPixels, test.pPixels + 4, sizeof( uPixels ) ) == 0 );

    test.server.Run( [&] { object = nullptr; } );
}

TEST_CASE( "wl_buffer is released once the surface stops using it", "[wayland_shm]" )
{
    ShmTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *first = wl_shm_pool_create_buffer( pool, 0, 4, 4, 16, WL_SHM_FORMAT_XRGB8888 );
    wl_buffer *second = wl_shm_pool_create_buffer( pool, 64, 4, 4, 16, WL_SHM_FORMAT_XRGB8888 );

    int nFirstReleases = 0, nSecondReleases = 0;
    wl_buffer_add_listener( first, &s_ReleaseCounter, &nFirstReleases );
    wl_buffer_add_listener( second, &s_ReleaseCounter, &nSecondReleases );

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    wl_surface_attach( surface, first, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nFirstReleases == 0 );

    wl_surface_attach( surface, second, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nFirstReleases == 1 );
    REQUIRE( nSecondReleases == 0 );

    // The same buffer again is one use, not two.
    wl_surface_attach( surface, second, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nSecondReleases == 0 );

    wl_surface_destroy( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nFirstReleases == 1 );
    REQUIRE( nSecondReleases == 1 );
}

TEST_CASE( "wl_buffer replaced before its commit gets no release", "[wayland_shm]" )
{
    ShmTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *first = wl_shm_pool_create_buffer( pool, 0, 4, 4, 16, WL_SHM_FORMAT_XRGB8888 );
    wl_buffer *second = wl_shm_pool_create_buffer( pool, 64, 4, 4, 16, WL_SHM_FORMAT_XRGB8888 );

    int nFirstReleases = 0;
    wl_buffer_add_listener( first, &s_ReleaseCounter, &nFirstReleases );

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    wl_surface_attach( surface, first, 0, 0 );
    wl_surface_attach( surface, second, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nFirstReleases == 0 );

    wl_surface_attach( surface, first, 0, 0 );
    wl_surface_destroy( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nFirstReleases == 0 );
}

TEST_CASE( "wl_buffer is released when the surface commits no buffer", "[wayland_shm]" )
{
    ShmTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *buffer = wl_shm_pool_create_buffer( pool, 0, 4, 4, 16, WL_SHM_FORMAT_XRGB8888 );

    int nReleases = 0;
    wl_buffer_add_listener( buffer, &s_ReleaseCounter, &nReleases );

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );
    wl_surface_attach( surface, buffer, 0, 0 );
    wl_surface_commit( surface );
    wl_surface_attach( surface, nullptr, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nReleases == 1 );

    bool bBuffer = true;
    test.server.Run( [&]
    {
        bBuffer = object->GetCurrent().buffer != nullptr;
        object = nullptr;
    } );
    REQUIRE( !bBuffer );
}

TEST_CASE( "wl_shm refuses an empty pool", "[wayland_shm]" )
{
    ShmTest test;
    wl_shm_create_pool( test.shm, test.nFd, 0 );
    REQUIRE( test.client.ProtocolError() == WL_SHM_ERROR_INVALID_STRIDE );
}

TEST_CASE( "wl_shm_pool reads a buffer past its first size after a resize", "[wayland_shm]" )
{
    ShmTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );

    REQUIRE( ftruncate( test.nFd, k_nPoolSize * 2 ) == 0 );
    uint32_t *pGrown = static_cast<uint32_t *>( mmap( nullptr, k_nPoolSize * 2, PROT_READ | PROT_WRITE, MAP_SHARED, test.nFd, 0 ) );
    REQUIRE( pGrown != MAP_FAILED );
    for ( uint32_t i = 0; i < 4; i++ )
        pGrown[k_nPoolSize / 4 + i] = 0xffab0000u | i;

    wl_shm_pool_resize( pool, k_nPoolSize * 2 );
    wl_buffer *buffer = wl_shm_pool_create_buffer( pool, k_nPoolSize, 4, 1, 16, WL_SHM_FORMAT_ARGB8888 );

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );
    wl_surface_attach( surface, buffer, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    uint32_t uPixels[4] = {};
    test.server.Run( [&]
    {
        ShmAccess access = object->GetCurrent().buffer->Texture()->Get<ShmTextureAttributes>().Access();
        memcpy( uPixels, access.Ptr(), sizeof( uPixels ) );
        object = nullptr;
    } );

    REQUIRE( memcmp( uPixels, pGrown + k_nPoolSize / 4, sizeof( uPixels ) ) == 0 );
    munmap( pGrown, k_nPoolSize * 2 );
}

TEST_CASE( "wl_shm_pool refuses to shrink", "[wayland_shm]" )
{
    ShmTest test;
    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_shm_pool_resize( pool, k_nPoolSize / 2 );
    REQUIRE( test.client.ProtocolError() == WL_SHM_ERROR_INVALID_STRIDE );
}

TEST_CASE( "wl_shm_pool keeps a read that is open across a resize", "[wayland_shm]" )
{
    ShmTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *buffer = wl_shm_pool_create_buffer( pool, 0, 4, 4, 16, WL_SHM_FORMAT_ARGB8888 );
    for ( uint32_t i = 0; i < 16; i++ )
        test.pPixels[i] = 0xffcd0000u | i;

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );
    wl_surface_attach( surface, buffer, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    ShmTextureAttributes attributes;
    test.server.Run( [&]
    {
        attributes = object->GetCurrent().buffer->Texture()->Get<ShmTextureAttributes>();
        object = nullptr;
    } );

    {
        // Opened on this thread, while the Wayland thread resizes the pool under it.
        ShmAccess before = attributes.Access();

        REQUIRE( ftruncate( test.nFd, k_nPoolSize * 16 ) == 0 );
        wl_shm_pool_resize( pool, k_nPoolSize * 16 );
        REQUIRE( test.client.Roundtrip() >= 0 );

        ShmAccess after = attributes.Access();
        REQUIRE( after.Ptr() != before.Ptr() );
        REQUIRE( memcmp( before.Ptr(), test.pPixels, 64 ) == 0 );
        REQUIRE( memcmp( after.Ptr(), test.pPixels, 64 ) == 0 );
    }

    test.server.Run( [&] { attributes.pool = nullptr; } );
}

TEST_CASE( "wl_shm_pool refuses buffers that do not fit it", "[wayland_shm]" )
{
    struct BadBuffer
    {
        int32_t nOffset, nWidth, nHeight, nStride;
        uint32_t uFormat;
        int nError;
    };

    static constexpr BadBuffer s_Buffers[] =
    {
        { -4, 4, 4, 16, WL_SHM_FORMAT_ARGB8888, WL_SHM_ERROR_INVALID_STRIDE },
        { 0, 0, 4, 16, WL_SHM_FORMAT_ARGB8888, WL_SHM_ERROR_INVALID_STRIDE },
        { 0, 4, -1, 16, WL_SHM_FORMAT_ARGB8888, WL_SHM_ERROR_INVALID_STRIDE },
        // Narrower than its pixels.
        { 0, 4, 4, 12, WL_SHM_FORMAT_ARGB8888, WL_SHM_ERROR_INVALID_STRIDE },
        // Not a whole number of pixels.
        { 0, 4, 4, 18, WL_SHM_FORMAT_ARGB8888, WL_SHM_ERROR_INVALID_STRIDE },
        // One row past the end of the pool.
        { k_nPoolSize - 48, 4, 4, 16, WL_SHM_FORMAT_ARGB8888, WL_SHM_ERROR_INVALID_STRIDE },
        // Wraps when multiplied in 32 bits.
        { 0, 4, 0x10000000, 16, WL_SHM_FORMAT_ARGB8888, WL_SHM_ERROR_INVALID_STRIDE },
        { 0, 4, 4, 16, WL_SHM_FORMAT_ABGR8888, WL_SHM_ERROR_INVALID_FORMAT },
        // Raw DRM FourCCs for ARGB8888/XRGB8888 are rejected on the wire.
        { 0, 4, 4, 16, DRM_FORMAT_ARGB8888, WL_SHM_ERROR_INVALID_FORMAT },
        // Multi-planar formats cannot be created via wl_shm_pool.
        { 0, 4, 4, 16, WL_SHM_FORMAT_NV12, WL_SHM_ERROR_INVALID_FORMAT },
        // Size check runs before format check.
        { 0, 0, 4, 16, WL_SHM_FORMAT_ABGR8888, WL_SHM_ERROR_INVALID_STRIDE },
        // Format check runs before bpp-based stride check.
        { 0, 4, 4, 18, WL_SHM_FORMAT_ABGR8888, WL_SHM_ERROR_INVALID_FORMAT },
        // Odd stride for 2-bpp RGB565 and 16-bpp stride for 8-bpp ABGR16161616F.
        { 0, 3, 4, 7, WL_SHM_FORMAT_RGB565, WL_SHM_ERROR_INVALID_STRIDE },
        { 0, 4, 4, 16, WL_SHM_FORMAT_ABGR16161616F, WL_SHM_ERROR_INVALID_STRIDE },
    };

    for ( const BadBuffer &bad : s_Buffers )
    {
        ShmTest test;

        wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
        wl_shm_pool_create_buffer( pool, bad.nOffset, bad.nWidth, bad.nHeight, bad.nStride, bad.uFormat );
        CHECK( test.client.ProtocolError() == bad.nError );
    }

    // The last row ends exactly at the end of the pool.
    ShmTest test;
    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_shm_pool_create_buffer( pool, k_nPoolSize - 64, 4, 4, 16, WL_SHM_FORMAT_XRGB8888 );
    REQUIRE( test.client.ProtocolError() == -1 );
}

TEST_CASE( "wl_shm buffers read as zeroes once the client shrinks its file", "[wayland_shm]" )
{
    ShmTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *buffer = wl_shm_pool_create_buffer( pool, 0, 4, 4, 16, WL_SHM_FORMAT_ARGB8888 );
    memset( test.pPixels, 0xff, 64 );

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );
    wl_surface_attach( surface, buffer, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    REQUIRE( ftruncate( test.nFd, 0 ) == 0 );

    uint32_t uPixels[16];
    memset( uPixels, 0xff, sizeof( uPixels ) );
    ShmTextureAttributes attributes;
    test.server.Run( [&]
    {
        attributes = object->GetCurrent().buffer->Texture()->Get<ShmTextureAttributes>();
        object = nullptr;
    } );

    static constexpr uint32_t s_uZeroes[16] = {};

    SECTION( "on the Wayland thread" )
    {
        test.server.Run( [&]
        {
            ShmAccess access = attributes.Access();
            memcpy( uPixels, access.Ptr(), sizeof( uPixels ) );
        } );
        REQUIRE( memcmp( uPixels, s_uZeroes, sizeof( uPixels ) ) == 0 );
    }

    SECTION( "on another thread" )
    {
        ShmAccess access = attributes.Access();
        memcpy( uPixels, access.Ptr(), sizeof( uPixels ) );
        REQUIRE( memcmp( uPixels, s_uZeroes, sizeof( uPixels ) ) == 0 );
    }

    SECTION( "until a resize maps the file again" )
    {
        {
            ShmAccess access = attributes.Access();
            memcpy( uPixels, access.Ptr(), sizeof( uPixels ) );
        }

        REQUIRE( ftruncate( test.nFd, k_nPoolSize ) == 0 );
        // The test's own mapping is of the same file.
        memset( test.pPixels, 0xab, 64 );
        wl_shm_pool_resize( pool, k_nPoolSize );
        REQUIRE( test.client.Roundtrip() >= 0 );

        ShmAccess access = attributes.Access();
        REQUIRE( memcmp( access.Ptr(), test.pPixels, 64 ) == 0 );
    }

    test.server.Run( [&] { attributes.pool = nullptr; } );
}

TEST_CASE( "wl_buffer is released when its last user is on another thread", "[wayland_shm]" )
{
    ShmTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *first = wl_shm_pool_create_buffer( pool, 0, 4, 4, 16, WL_SHM_FORMAT_XRGB8888 );
    wl_buffer *second = wl_shm_pool_create_buffer( pool, 64, 4, 4, 16, WL_SHM_FORMAT_XRGB8888 );

    int nFirstReleases = 0;
    wl_buffer_add_listener( first, &s_ReleaseCounter, &nFirstReleases );

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );
    wl_surface_attach( surface, first, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    lilypad::Rc<WlBuffer> held;
    test.server.Run( [&] { held = object->GetCurrent().buffer; } );

    wl_surface_attach( surface, second, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nFirstReleases == 0 );

    SECTION( "and nothing uses it again" )
    {
        held = nullptr;
        REQUIRE( test.client.Roundtrip() >= 0 );
        REQUIRE( nFirstReleases == 1 );
    }

    SECTION( "unless a use comes back before the release is sent" )
    {
        lilypad::Rc<WlBuffer> again;
        test.server.Run( [&]
        {
            WlBuffer *pBuffer = held.get();
            // Queues the release behind this command.
            std::thread( [&] { held = nullptr; } ).join();
            again = pBuffer;
        } );
        REQUIRE( test.client.Roundtrip() >= 0 );
        REQUIRE( nFirstReleases == 0 );

        test.server.Run( [&] { again = nullptr; } );
        REQUIRE( test.client.Roundtrip() >= 0 );
        REQUIRE( nFirstReleases == 1 );
    }

    SECTION( "and not at all once its client has destroyed it" )
    {
        wl_buffer_destroy( first );
        REQUIRE( test.client.Roundtrip() >= 0 );
        held = nullptr;
        REQUIRE( test.client.Roundtrip() >= 0 );
        REQUIRE( nFirstReleases == 0 );
    }

    test.server.Run( [&] { object = nullptr; } );
}

TEST_CASE( "wl_shm advertises and validates formats from its provider", "[wayland_shm]" )
{
    ShmTest test;

    std::set<uint32_t> advertised;
    static const wl_shm_listener s_shmListener =
    {
        .format = []( void *data, wl_shm *, uint32_t format )
        {
            static_cast<std::set<uint32_t> *>( data )->insert( format );
        },
    };
    wl_shm_add_listener( test.shm, &s_shmListener, &advertised );
    REQUIRE( test.client.Roundtrip() >= 0 );

    REQUIRE( advertised == std::set<uint32_t>{
        WL_SHM_FORMAT_ARGB8888,
        WL_SHM_FORMAT_XRGB8888,
        WL_SHM_FORMAT_RGB565,
        WL_SHM_FORMAT_ABGR16161616F,
        WL_SHM_FORMAT_ABGR2101010,
    } );

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *rgb565 = wl_shm_pool_create_buffer( pool, 0, 3, 2, 6, WL_SHM_FORMAT_RGB565 );
    wl_buffer *fp16 = wl_shm_pool_create_buffer( pool, 64, 4, 2, 32, WL_SHM_FORMAT_ABGR16161616F );
    wl_shm_pool_destroy( pool );
    REQUIRE( test.client.Roundtrip() >= 0 );

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );

    wl_surface_attach( surface, rgb565, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    u32 uFormat = 0, uStride = 0;
    test.server.Run( [&]
    {
        const ShmTextureAttributes &attrs = object->GetCurrent().buffer->Texture()->Get<ShmTextureAttributes>();
        uFormat = attrs.format;
        uStride = attrs.stride;
    } );
    REQUIRE( uFormat == DRM_FORMAT_RGB565 );
    REQUIRE( uStride == 6 );

    wl_surface_attach( surface, fp16, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    test.server.Run( [&]
    {
        const ShmTextureAttributes &attrs = object->GetCurrent().buffer->Texture()->Get<ShmTextureAttributes>();
        uFormat = attrs.format;
        uStride = attrs.stride;
        object = nullptr;
    } );
    REQUIRE( uFormat == DRM_FORMAT_ABGR16161616F );
    REQUIRE( uStride == 32 );
}

TEST_CASE( "WlBuffer TextureRef reads attributes without releasing", "[wayland_shm]" )
{
    ShmTest test;

    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *buffer = wl_shm_pool_create_buffer( pool, 0, 4, 2, 16, WL_SHM_FORMAT_ARGB8888 );
    wl_shm_pool_destroy( pool );

    int nReleases = 0;
    wl_buffer_add_listener( buffer, &s_ReleaseCounter, &nReleases );
    REQUIRE( test.client.Roundtrip() >= 0 );

    uint32_t uBufferId = wl_proxy_get_id( reinterpret_cast<wl_proxy *>( buffer ) );
    lilypad::PrivateRc<WlBuffer> object;
    bool bIsShm = false;
    u32 uWidth = 0;
    test.server.Run( [&]
    {
        wl_resource *resource = wl_client_get_object( test.client.serverClient, uBufferId );
        object = lilypad::WaylandResource::FromWlResource<WlBuffer>( resource );
        if ( object )
        {
            const TextureImport &tex = object->TextureRef();
            bIsShm = tex.IsShm();
            if ( bIsShm )
                uWidth = tex.Get<ShmTextureAttributes>().width;
        }
    } );
    REQUIRE( bIsShm );
    REQUIRE( uWidth == 4 );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nReleases == 0 );

    test.server.Run( [&]
    {
        Rc<TextureImport> owned = object->Texture();
        bIsShm = owned->IsShm();
        object = nullptr;
    } );
    REQUIRE( bIsShm );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( nReleases == 1 );
}

TEST_CASE( "WlBuffer notifies observers once on resource destruction", "[wayland_shm]" )
{
    ShmTest test;
    wl_shm_pool *pool = wl_shm_create_pool( test.shm, test.nFd, k_nPoolSize );
    wl_buffer *buffer = wl_shm_pool_create_buffer( pool, 0, 4, 2, 16, WL_SHM_FORMAT_ARGB8888 );
    wl_shm_pool_destroy( pool );
    REQUIRE( buffer != nullptr );
    REQUIRE( test.client.Roundtrip() >= 0 );

    struct DestroyObserver final : public IWlBufferObserver
    {
        int calls = 0;
        WlBuffer *last = nullptr;
        Rc<WlBuffer> held;
        void OnBufferDestroyed( WlBuffer &b ) override
        {
            ++calls;
            last = &b;
            held = nullptr;
        }
    } observer;

    int nReleases = 0;
    wl_buffer_add_listener( buffer, &s_ReleaseCounter, &nReleases );
    REQUIRE( test.client.Roundtrip() >= 0 );

    uint32_t uBufferId = wl_proxy_get_id( reinterpret_cast<wl_proxy *>( buffer ) );
    PrivateRc<WlBuffer> bufObj;
    test.server.Run( [&]
    {
        wl_resource *resource = wl_client_get_object( test.client.serverClient, uBufferId );
        bufObj = WaylandResource::FromWlResource<WlBuffer>( resource );
        if ( bufObj )
        {
            observer.held = bufObj.get();
            bufObj->AddObserver( &observer );
        }
    } );
    REQUIRE( bufObj.get() != nullptr );

    wl_buffer_destroy( buffer );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( observer.calls == 1 );
    REQUIRE( observer.last == bufObj.get() );
    REQUIRE( nReleases == 0 );

    test.server.Run( [&] { bufObj = nullptr; } );
    REQUIRE( observer.calls == 1 );
    REQUIRE( nReleases == 0 );
}
