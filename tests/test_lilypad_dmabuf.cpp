#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/LinuxDmabuf/linux_dmabuf_v1.h>

#include "linux-dmabuf-v1-client-protocol.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <set>

using namespace lilypad;

namespace
{
    constexpr uint64_t k_ulTiled = 0x0100000000000001ul;

    class TestModifiers final : public RcObjectOverridable, public IDrmModifierProvider
    {
    public:
        RC_FORWARD( RcObjectOverridable )

        const DrmFormatModifierSet &GetSupportedDrmModifiers() const override
        {
            return m_modifiers;
        }

        DrmFormatModifierSet m_modifiers =
        {
            { DRM_FORMAT_ARGB8888, { DRM_FORMAT_MOD_INVALID, DRM_FORMAT_MOD_LINEAR } },
            { DRM_FORMAT_XRGB8888, { DRM_FORMAT_MOD_INVALID, DRM_FORMAT_MOD_LINEAR, k_ulTiled } },
        };
    };

    using FormatModifier = std::pair<uint32_t, uint64_t>;

    struct DmabufTest
    {
        WaylandTestDisplay server;
        lilypad::Rc<WaylandGlobal> compositorGlobal;
        lilypad::Rc<WaylandGlobal> dmabufGlobal;
        WaylandTestClient client{ server };
        wl_compositor *compositor = nullptr;
        zwp_linux_dmabuf_v1 *dmabuf = nullptr;
        dev_t device = makedev( 226, 128 );

        DmabufTest( uint32_t version = 4 )
        {
            server.Run( [this]
            {
                server.display.LinkDrmModifierProvider( new TestModifiers, device );
                compositorGlobal = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
                dmabufGlobal = WaylandGlobal::Create<LinuxDmabufV1>( server.display.GetWlDisplay() );
            } );
            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
            dmabuf = client.Bind<zwp_linux_dmabuf_v1>( &zwp_linux_dmabuf_v1_interface, version );
        }

        ~DmabufTest()
        {
            server.Run( [this]
            {
                compositorGlobal = nullptr;
                dmabufGlobal = nullptr;
                server.display.LinkDrmModifierProvider( nullptr, 0 );
            } );
        }

        // Regular memfd stands in for a dmabuf since the protocol only passes the fd through.
        static int CreateFile( size_t size )
        {
            int nFd = memfd_create( "lilypad-test-dmabuf", MFD_CLOEXEC );
            REQUIRE( nFd >= 0 );
            REQUIRE( ftruncate( nFd, size ) == 0 );
            return nFd;
        }
    };

    struct Feedback
    {
        int nTableFd = -1;
        uint32_t uTableSize = 0;
        dev_t mainDevice = 0;
        dev_t trancheDevice = 0;
        std::vector<uint16_t> indices;
        int nTranches = 0;
        bool bDone = false;
    };

    const zwp_linux_dmabuf_feedback_v1_listener s_FeedbackListener =
    {
        .done = []( void *pData, zwp_linux_dmabuf_feedback_v1 * ) { static_cast<Feedback *>( pData )->bDone = true; },
        .format_table = []( void *pData, zwp_linux_dmabuf_feedback_v1 *, int32_t nFd, uint32_t uSize )
        {
            Feedback *pFeedback = static_cast<Feedback *>( pData );
            pFeedback->nTableFd = nFd;
            pFeedback->uTableSize = uSize;
        },
        .main_device = []( void *pData, zwp_linux_dmabuf_feedback_v1 *, wl_array *pDevice )
        {
            REQUIRE( pDevice->size == sizeof( dev_t ) );
            memcpy( &static_cast<Feedback *>( pData )->mainDevice, pDevice->data, sizeof( dev_t ) );
        },
        .tranche_done = []( void *pData, zwp_linux_dmabuf_feedback_v1 * ) { static_cast<Feedback *>( pData )->nTranches++; },
        .tranche_target_device = []( void *pData, zwp_linux_dmabuf_feedback_v1 *, wl_array *pDevice )
        {
            REQUIRE( pDevice->size == sizeof( dev_t ) );
            memcpy( &static_cast<Feedback *>( pData )->trancheDevice, pDevice->data, sizeof( dev_t ) );
        },
        .tranche_formats = []( void *pData, zwp_linux_dmabuf_feedback_v1 *, wl_array *pIndices )
        {
            Feedback *pFeedback = static_cast<Feedback *>( pData );
            const uint16_t *pFirst = static_cast<const uint16_t *>( pIndices->data );
            pFeedback->indices.assign( pFirst, pFirst + pIndices->size / sizeof( uint16_t ) );
        },
        .tranche_flags = []( void *, zwp_linux_dmabuf_feedback_v1 *, uint32_t ) {},
    };

    struct Params
    {
        wl_buffer *created = nullptr;
        bool bFailed = false;
    };

    const zwp_linux_buffer_params_v1_listener s_ParamsListener =
    {
        .created = []( void *pData, zwp_linux_buffer_params_v1 *, wl_buffer *buffer ) { static_cast<Params *>( pData )->created = buffer; },
        .failed = []( void *pData, zwp_linux_buffer_params_v1 * ) { static_cast<Params *>( pData )->bFailed = true; },
    };
}

TEST_CASE( "linux-dmabuf feedback lists the provider's formats on its device", "[wayland_dmabuf]" )
{
    DmabufTest test;

    Feedback feedback;
    zwp_linux_dmabuf_feedback_v1 *object = nullptr;
    SECTION( "by default" )
    {
        object = zwp_linux_dmabuf_v1_get_default_feedback( test.dmabuf );
    }
    SECTION( "and for a surface" )
    {
        object = zwp_linux_dmabuf_v1_get_surface_feedback( test.dmabuf, wl_compositor_create_surface( test.compositor ) );
    }
    zwp_linux_dmabuf_feedback_v1_add_listener( object, &s_FeedbackListener, &feedback );
    REQUIRE( test.client.Roundtrip() >= 0 );

    REQUIRE( feedback.bDone );
    REQUIRE( feedback.nTranches == 1 );
    REQUIRE( feedback.mainDevice == test.device );
    REQUIRE( feedback.trancheDevice == test.device );
    REQUIRE( feedback.uTableSize == 5 * 16 );
    REQUIRE( feedback.indices.size() == 5 );

    struct Entry
    {
        uint32_t uFormat;
        uint32_t uPadding;
        uint64_t ulModifier;
    };
    const Entry *pTable = static_cast<const Entry *>( mmap( nullptr, feedback.uTableSize, PROT_READ, MAP_PRIVATE, feedback.nTableFd, 0 ) );
    REQUIRE( pTable != MAP_FAILED );

    std::set<FormatModifier> listed;
    for ( uint16_t uIndex : feedback.indices )
    {
        REQUIRE( uIndex < 5 );
        listed.emplace( pTable[uIndex].uFormat, pTable[uIndex].ulModifier );
    }

    const std::set<FormatModifier> expected =
    {
        { DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_INVALID }, { DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR },
        { DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID }, { DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR },
        { DRM_FORMAT_XRGB8888, k_ulTiled },
    };
    REQUIRE( listed == expected );

    munmap( const_cast<Entry *>( pTable ), feedback.uTableSize );
    close( feedback.nTableFd );
}

TEST_CASE( "linux-dmabuf sends its modifiers to clients older than feedback", "[wayland_dmabuf]" )
{
    DmabufTest test{ 3 };

    std::set<FormatModifier> listed;
    static const zwp_linux_dmabuf_v1_listener s_Listener =
    {
        .format = []( void *, zwp_linux_dmabuf_v1 *, uint32_t ) {},
        .modifier = []( void *pData, zwp_linux_dmabuf_v1 *, uint32_t uFormat, uint32_t uHi, uint32_t uLo )
        {
            static_cast<std::set<FormatModifier> *>( pData )->emplace( uFormat, ( uint64_t( uHi ) << 32 ) | uLo );
        },
    };
    zwp_linux_dmabuf_v1_add_listener( test.dmabuf, &s_Listener, &listed );
    REQUIRE( test.client.Roundtrip() >= 0 );

    // A format with only INVALID and LINEAR is sent as INVALID alone.
    const std::set<FormatModifier> expected =
    {
        { DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_INVALID },
        { DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID }, { DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR },
        { DRM_FORMAT_XRGB8888, k_ulTiled },
    };
    REQUIRE( listed == expected );
}

TEST_CASE( "linux-dmabuf sends bare formats to clients older than modifiers", "[wayland_dmabuf]" )
{
    DmabufTest test{ 2 };

    std::set<uint32_t> listed;
    static const zwp_linux_dmabuf_v1_listener s_Listener =
    {
        .format = []( void *pData, zwp_linux_dmabuf_v1 *, uint32_t uFormat ) { static_cast<std::set<uint32_t> *>( pData )->emplace( uFormat ); },
        .modifier = []( void *, zwp_linux_dmabuf_v1 *, uint32_t, uint32_t, uint32_t ) { FAIL( "a modifier before version 3" ); },
    };
    zwp_linux_dmabuf_v1_add_listener( test.dmabuf, &s_Listener, &listed );
    REQUIRE( test.client.Roundtrip() >= 0 );

    REQUIRE( listed == std::set<uint32_t>{ DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888 } );
}

TEST_CASE( "linux-dmabuf buffers reach the surface with their planes", "[wayland_dmabuf]" )
{
    DmabufTest test;

    int nFd = DmabufTest::CreateFile( 64 * 256 + 128 );
    zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params( test.dmabuf );
    zwp_linux_buffer_params_v1_add( params, nFd, 0, 128, 256, k_ulTiled >> 32, k_ulTiled & 0xffffffff );

    wl_buffer *buffer = nullptr;
    Params result;
    SECTION( "made at once" )
    {
        buffer = zwp_linux_buffer_params_v1_create_immed( params, 64, 64, DRM_FORMAT_XRGB8888, 0 );
    }
    SECTION( "made when the compositor answers" )
    {
        zwp_linux_buffer_params_v1_add_listener( params, &s_ParamsListener, &result );
        zwp_linux_buffer_params_v1_create( params, 64, 64, DRM_FORMAT_XRGB8888, 0 );
        REQUIRE( test.client.Roundtrip() >= 0 );
        REQUIRE( !result.bFailed );
        buffer = result.created;
    }
    REQUIRE( buffer != nullptr );

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    lilypad::Rc<WlSurface> object = test.client.ServerObject<WlSurface>( surface );
    wl_surface_attach( surface, buffer, 0, 0 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    bool bDmabuf = false;
    DmabufAttributes attributes;
    test.server.Run( [&]
    {
        Rc<TextureImport> pTexture = object->GetCurrent().buffer->Texture();
        bDmabuf = pTexture->IsDmabuf();
        attributes = pTexture->Get<DmabufAttributes>();
        object = nullptr;
    } );

    REQUIRE( bDmabuf );
    REQUIRE( attributes.width == 64 );
    REQUIRE( attributes.height == 64 );
    REQUIRE( attributes.format == DRM_FORMAT_XRGB8888 );
    REQUIRE( attributes.modifier == k_ulTiled );
    REQUIRE( attributes.planeCount == 1 );
    REQUIRE( attributes.plane[0].offset == 128 );
    REQUIRE( attributes.plane[0].stride == 256 );

    struct stat ours, theirs;
    REQUIRE( fstat( nFd, &ours ) == 0 );
    REQUIRE( fstat( *attributes.plane[0].fd, &theirs ) == 0 );
    REQUIRE( ours.st_ino == theirs.st_ino );
    close( nFd );
}

TEST_CASE( "linux-dmabuf params refuse planes that do not make a buffer", "[wayland_dmabuf]" )
{
    DmabufTest test;
    int nFd = DmabufTest::CreateFile( 64 * 256 );
    zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params( test.dmabuf );

    SECTION( "a plane past the last" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 4, 0, 256, 0, 0 );
        REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX );
    }
    SECTION( "a plane set twice" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, 0, 0 );
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, 0, 0 );
        REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET );
    }
    SECTION( "planes that disagree on the modifier" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, 0, 0 );
        zwp_linux_buffer_params_v1_add( params, nFd, 1, 0, 256, k_ulTiled >> 32, k_ulTiled & 0xffffffff );
        REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT );
    }
    SECTION( "no plane at all" )
    {
        zwp_linux_buffer_params_v1_create_immed( params, 64, 64, DRM_FORMAT_XRGB8888, 0 );
        REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE );
    }
    SECTION( "a gap in the planes" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 1, 0, 256, 0, 0 );
        zwp_linux_buffer_params_v1_create_immed( params, 64, 64, DRM_FORMAT_XRGB8888, 0 );
        REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE );
    }
    SECTION( "no size" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, 0, 0 );
        zwp_linux_buffer_params_v1_create_immed( params, 0, 64, DRM_FORMAT_XRGB8888, 0 );
        REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS );
    }
    SECTION( "used a second time" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, 0, 0 );
        zwp_linux_buffer_params_v1_create_immed( params, 64, 64, DRM_FORMAT_XRGB8888, 0 );
        zwp_linux_buffer_params_v1_create_immed( params, 64, 64, DRM_FORMAT_XRGB8888, 0 );
        REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED );
    }

    close( nFd );
}

TEST_CASE( "linux-dmabuf params refuse what the compositor did not list", "[wayland_dmabuf]" )
{
    DmabufTest test;
    int nFd = DmabufTest::CreateFile( 64 * 256 );
    zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params( test.dmabuf );

    SECTION( "a format" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, 0, 0 );
        zwp_linux_buffer_params_v1_create( params, 64, 64, DRM_FORMAT_RGB565, 0 );
    }
    SECTION( "a format, made at once" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, 0, 0 );
        zwp_linux_buffer_params_v1_create_immed( params, 64, 64, DRM_FORMAT_RGB565, 0 );
    }
    SECTION( "a modifier for its format" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, k_ulTiled >> 32, k_ulTiled & 0xffffffff );
        zwp_linux_buffer_params_v1_create( params, 64, 64, DRM_FORMAT_ARGB8888, 0 );
    }

    REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT );
    close( nFd );
}

TEST_CASE( "linux-dmabuf params fail a flag the compositor does not act on", "[wayland_dmabuf]" )
{
    DmabufTest test;
    int nFd = DmabufTest::CreateFile( 64 * 256 );
    zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params( test.dmabuf );
    zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, 0, 0 );

    SECTION( "with an answer when asked" )
    {
        Params result;
        zwp_linux_buffer_params_v1_add_listener( params, &s_ParamsListener, &result );
        zwp_linux_buffer_params_v1_create( params, 64, 64, DRM_FORMAT_XRGB8888, ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT );
        REQUIRE( test.client.ProtocolError() == -1 );
        REQUIRE( result.bFailed );
        REQUIRE( result.created == nullptr );
    }
    SECTION( "with an error when made at once" )
    {
        zwp_linux_buffer_params_v1_create_immed( params, 64, 64, DRM_FORMAT_XRGB8888, ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT );
        REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER );
    }

    close( nFd );
}

TEST_CASE( "linux-dmabuf params refuse planes that leave their file", "[wayland_dmabuf]" )
{
    DmabufTest test;
    int nFd = DmabufTest::CreateFile( 64 * 256 );
    zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params( test.dmabuf );

    SECTION( "an offset past the end" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 64 * 256 + 1, 256, 0, 0 );
        zwp_linux_buffer_params_v1_create_immed( params, 1, 1, DRM_FORMAT_XRGB8888, 0 );
    }
    SECTION( "no stride" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 0, 0, 0 );
        zwp_linux_buffer_params_v1_create_immed( params, 64, 64, DRM_FORMAT_XRGB8888, 0 );
    }
    SECTION( "a row past the end" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 64 * 256 - 128, 256, 0, 0 );
        zwp_linux_buffer_params_v1_create_immed( params, 64, 1, DRM_FORMAT_XRGB8888, 0 );
    }
    SECTION( "more rows than the first plane holds" )
    {
        zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, 0, 0 );
        zwp_linux_buffer_params_v1_create_immed( params, 64, 65, DRM_FORMAT_XRGB8888, 0 );
    }
    SECTION( "a size that wraps, in a file that cannot be measured" )
    {
        int nPipe[2];
        REQUIRE( pipe2( nPipe, O_CLOEXEC ) == 0 );
        zwp_linux_buffer_params_v1_add( params, nPipe[0], 0, 0, 0x10000000, 0, 0 );
        zwp_linux_buffer_params_v1_create_immed( params, 64, 16, DRM_FORMAT_XRGB8888, 0 );
        close( nPipe[0] );
        close( nPipe[1] );
    }

    REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS );
    close( nFd );
}

TEST_CASE( "linux-dmabuf params refuse what the protocol does not allow", "[wayland_dmabuf]" )
{
    DmabufTest test;
    int nFd = DmabufTest::CreateFile( 64 * 256 );
    zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params( test.dmabuf );
    zwp_linux_buffer_params_v1_add( params, nFd, 0, 0, 256, 0, 0 );

    SECTION( "a flag it does not have" )
    {
        zwp_linux_buffer_params_v1_create( params, 64, 64, DRM_FORMAT_XRGB8888, 0x100 );
        REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT );
    }
    SECTION( "a plane once they are used" )
    {
        zwp_linux_buffer_params_v1_create( params, 64, 64, DRM_FORMAT_XRGB8888, ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT );
        zwp_linux_buffer_params_v1_add( params, nFd, 1, 0, 256, 0, 0 );
        REQUIRE( test.client.ProtocolError() == ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED );
    }

    close( nFd );
}

TEST_CASE( "linux-dmabuf params take a plane whose file cannot be measured", "[wayland_dmabuf]" )
{
    DmabufTest test;

    int nPipe[2];
    REQUIRE( pipe2( nPipe, O_CLOEXEC ) == 0 );
    zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params( test.dmabuf );
    zwp_linux_buffer_params_v1_add( params, nPipe[0], 0, 0, 256, 0, 0 );

    Params result;
    zwp_linux_buffer_params_v1_add_listener( params, &s_ParamsListener, &result );
    zwp_linux_buffer_params_v1_create( params, 64, 64, DRM_FORMAT_XRGB8888, 0 );
    REQUIRE( test.client.ProtocolError() == -1 );
    REQUIRE( result.created != nullptr );

    close( nPipe[0] );
    close( nPipe[1] );
}
