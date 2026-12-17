#include <catch2/catch_test_macros.hpp>

#include <Lilypad/Core/Pch.h>
#include <Lilypad/Wayland/Utils/WaylandDisplay.h>

#include <sys/socket.h>
#include <unistd.h>

using namespace lilypad;

namespace
{
    class TestCallback final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_callback, 1 );
        WL_PROTO_DEFAULT_CONSTRUCTOR();
    };

    // wl_callback has no requests.
    const struct wl_callback_interface TestCallback::Implementation = {};
}

TEST_CASE( "WaylandDisplay runs commands on its thread", "[wayland_display]" )
{
    WaylandDisplay display;
    REQUIRE( !display.IsCommandThread() );

    bool bOnThread = false;
    bool bNested = false;
    display.EmitAndWait( [&]
    {
        bOnThread = display.IsCommandThread();
        // Queued behind this command it would never run.
        display.EmitAndWait( [&] { bNested = true; } );
    } );

    REQUIRE( bOnThread );
    REQUIRE( bNested );

    display.EmitAndWait( [&] { display.Destroy(); } );
    REQUIRE( display.GetWlDisplay() == nullptr );
}

TEST_CASE( "WaylandDisplay hands its clients and their resources back to it", "[wayland_display]" )
{
    WaylandDisplay display;

    int nFds[2];
    REQUIRE( socketpair( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, nFds ) == 0 );

    WaylandClient *pClient = nullptr;
    WaylandDisplay *pResourceDisplay = nullptr;
    Rc<TestCallback> pCallback;
    display.EmitAndWait( [&]
    {
        wl_client *client = wl_client_create( display.GetWlDisplay(), nFds[0] );
        pClient = WaylandClient::FromWlClient( client );
        pCallback = WaylandResource::Create<TestCallback>( client, 1, 0 );
        pResourceDisplay = pCallback->GetDisplay();
    } );

    REQUIRE( pClient != nullptr );
    REQUIRE( pClient->GetDisplay() == &display );
    REQUIRE( pCallback != nullptr );
    REQUIRE( pResourceDisplay == &display );
    REQUIRE( pCallback->IsAlive() );

    display.EmitAndWait( [&] { wl_client_destroy( pClient->GetWlClient() ); } );

    // The object outlives its resource for as long as it is held.
    REQUIRE( !pCallback->IsAlive() );

    pCallback = nullptr;
    display.EmitAndWait( [&] { display.Destroy(); } );
    close( nFds[1] );
}

TEST_CASE( "WaylandDisplay destroys its protocols before its wl_display", "[wayland_display]" )
{
    WaylandDisplay display;

    display.EmitAndWait( [&]
    {
        display.AddProtocol<WaylandProtocol<TestCallback>>();
        display.Destroy();
    } );

    REQUIRE( display.GetWlDisplay() == nullptr );
}
