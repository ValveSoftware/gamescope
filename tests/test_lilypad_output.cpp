#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_output.h>

using namespace lilypad;

namespace
{
    struct OutputEvents
    {
        int geometryCount = 0;
        int modeCount = 0;
        int scaleCount = 0;
        int nameCount = 0;
        int descriptionCount = 0;
        int doneCount = 0;

        int32_t physWidth = 0;
        int32_t physHeight = 0;
        uint32_t modeFlags = 0;
        int32_t width = 0;
        int32_t height = 0;
        int32_t refresh = 0;
        int32_t scale = 0;
        std::string name;
        std::string description;
    };

    const wl_output_listener s_OutputListener =
    {
        .geometry = []( void *data, wl_output *, int32_t, int32_t, int32_t physWidth, int32_t physHeight,
                        int32_t, const char *, const char *, int32_t )
        {
            OutputEvents *events = static_cast<OutputEvents *>( data );
            ++events->geometryCount;
            events->physWidth = physWidth;
            events->physHeight = physHeight;
        },
        .mode = []( void *data, wl_output *, uint32_t flags, int32_t width, int32_t height, int32_t refresh )
        {
            OutputEvents *events = static_cast<OutputEvents *>( data );
            ++events->modeCount;
            events->modeFlags = flags;
            events->width = width;
            events->height = height;
            events->refresh = refresh;
        },
        .done = []( void *data, wl_output * )
        {
            ++static_cast<OutputEvents *>( data )->doneCount;
        },
        .scale = []( void *data, wl_output *, int32_t factor )
        {
            OutputEvents *events = static_cast<OutputEvents *>( data );
            ++events->scaleCount;
            events->scale = factor;
        },
        .name = []( void *data, wl_output *, const char *name )
        {
            OutputEvents *events = static_cast<OutputEvents *>( data );
            ++events->nameCount;
            events->name = name;
        },
        .description = []( void *data, wl_output *, const char *description )
        {
            OutputEvents *events = static_cast<OutputEvents *>( data );
            ++events->descriptionCount;
            events->description = description;
        },
    };

    struct TestOutputObserver final : public IWaylandOutputObserver
    {
        void OnOutputDestroyed( WaylandOutput & ) override
        {
            ++destroyCount;
        }

        int destroyCount = 0;
    };
}

TEST_CASE( "wl_output sends initial events according to bound version", "[wayland_output]" )
{
    WaylandTestDisplay server;
    std::unique_ptr<WaylandOutput> output;
    server.Run( [&]
    {
        output = std::make_unique<WaylandOutput>(
            server.display.GetWlDisplay(),
            "HDMI-A-1",
            WaylandOutputMode{ 1920, 1080, 60000 } );
        output->SetInfo( "Primary Panel", 520, 290 );
    } );

    WaylandTestClient v4Client{ server };
    wl_output *v4Proxy = v4Client.Bind<wl_output>( &wl_output_interface, 4 );
    OutputEvents v4Events;
    wl_output_add_listener( v4Proxy, &s_OutputListener, &v4Events );
    REQUIRE( v4Client.Roundtrip() >= 0 );

    REQUIRE( v4Events.geometryCount == 1 );
    REQUIRE( v4Events.physWidth == 520 );
    REQUIRE( v4Events.physHeight == 290 );
    REQUIRE( v4Events.modeCount == 1 );
    REQUIRE( v4Events.modeFlags == WL_OUTPUT_MODE_CURRENT );
    REQUIRE( v4Events.width == 1920 );
    REQUIRE( v4Events.height == 1080 );
    REQUIRE( v4Events.refresh == 60000 );
    REQUIRE( v4Events.scaleCount == 1 );
    REQUIRE( v4Events.scale == 1 );
    REQUIRE( v4Events.nameCount == 1 );
    REQUIRE( v4Events.name == "HDMI-A-1" );
    REQUIRE( v4Events.descriptionCount == 1 );
    REQUIRE( v4Events.description == "Primary Panel" );
    REQUIRE( v4Events.doneCount == 1 );

    WaylandTestClient v1Client{ server };
    wl_output *v1Proxy = v1Client.Bind<wl_output>( &wl_output_interface, 1 );
    OutputEvents v1Events;
    wl_output_add_listener( v1Proxy, &s_OutputListener, &v1Events );
    REQUIRE( v1Client.Roundtrip() >= 0 );

    REQUIRE( v1Events.geometryCount == 1 );
    REQUIRE( v1Events.modeCount == 1 );
    REQUIRE( v1Events.scaleCount == 0 );
    REQUIRE( v1Events.nameCount == 0 );
    REQUIRE( v1Events.descriptionCount == 0 );
    REQUIRE( v1Events.doneCount == 0 );

    wl_output_release( v4Proxy );
    wl_output_destroy( v1Proxy );
    REQUIRE( v4Client.Roundtrip() >= 0 );
    REQUIRE( v1Client.Roundtrip() >= 0 );

    server.Run( [&] { output.reset(); } );
}

TEST_CASE( "wl_output updates mode and coalesces info across clients", "[wayland_output]" )
{
    WaylandTestDisplay server;
    std::unique_ptr<WaylandOutput> output;
    server.Run( [&]
    {
        output = std::make_unique<WaylandOutput>(
            server.display.GetWlDisplay(),
            "DP-1",
            WaylandOutputMode{ 1280, 800, 60000 } );
    } );

    WaylandTestClient client1{ server };
    wl_output *out1 = client1.Bind<wl_output>( &wl_output_interface, 4 );
    OutputEvents ev1;
    wl_output_add_listener( out1, &s_OutputListener, &ev1 );
    REQUIRE( client1.Roundtrip() >= 0 );
    REQUIRE( ev1.doneCount == 1 );
    REQUIRE( ev1.descriptionCount == 0 );

    WaylandTestClient client2{ server };
    wl_output *out2 = client2.Bind<wl_output>( &wl_output_interface, 2 );
    OutputEvents ev2;
    wl_output_add_listener( out2, &s_OutputListener, &ev2 );
    REQUIRE( client2.Roundtrip() >= 0 );
    REQUIRE( ev2.doneCount == 1 );

    server.Run( [&]
    {
        output->SetMode( WaylandOutputMode{ 1280, 800, 60000 } );
        output->SetMode( WaylandOutputMode{ 2560, 1440, 120000 } );
    } );
    REQUIRE( client1.Roundtrip() >= 0 );
    REQUIRE( client2.Roundtrip() >= 0 );

    REQUIRE( ev1.modeCount == 2 );
    REQUIRE( ev1.width == 2560 );
    REQUIRE( ev1.height == 1440 );
    REQUIRE( ev1.refresh == 120000 );
    REQUIRE( ev1.doneCount == 2 );
    REQUIRE( ev2.modeCount == 2 );
    REQUIRE( ev2.doneCount == 2 );

    server.Run( [&] { output->SetInfo( "Desk Display", 0, 0 ); } );
    REQUIRE( client1.Roundtrip() >= 0 );
    REQUIRE( client2.Roundtrip() >= 0 );
    REQUIRE( ev1.geometryCount == 1 );
    REQUIRE( ev1.descriptionCount == 1 );
    REQUIRE( ev1.description == "Desk Display" );
    REQUIRE( ev1.doneCount == 3 );
    REQUIRE( ev2.geometryCount == 1 );
    REQUIRE( ev2.doneCount == 2 );

    server.Run( [&]
    {
        output->SetInfo( "Desk Display", 0, 0 );
        output->SetInfo( "Desk Display V2", 600, 340 );
    } );
    REQUIRE( client1.Roundtrip() >= 0 );
    REQUIRE( client2.Roundtrip() >= 0 );
    REQUIRE( ev1.geometryCount == 2 );
    REQUIRE( ev1.physWidth == 600 );
    REQUIRE( ev1.physHeight == 340 );
    REQUIRE( ev1.descriptionCount == 2 );
    REQUIRE( ev1.description == "Desk Display V2" );
    REQUIRE( ev1.doneCount == 4 );
    REQUIRE( ev2.geometryCount == 2 );
    REQUIRE( ev2.descriptionCount == 0 );
    REQUIRE( ev2.doneCount == 3 );

    wl_output_release( out1 );
    REQUIRE( client1.Roundtrip() >= 0 );

    server.Run( [&] { output->SetMode( WaylandOutputMode{ 1920, 1200, 90000 } ); } );
    REQUIRE( client2.Roundtrip() >= 0 );
    REQUIRE( ev2.width == 1920 );
    REQUIRE( ev2.doneCount == 4 );

    wl_output_destroy( out2 );
    REQUIRE( client2.Roundtrip() >= 0 );
    server.Run( [&] { output.reset(); } );
}

TEST_CASE( "wl_output handles WaylandOutput destruction while bound", "[wayland_output]" )
{
    WaylandTestDisplay server;
    std::unique_ptr<WaylandOutput> output;
    TestOutputObserver observer;
    server.Run( [&]
    {
        output = std::make_unique<WaylandOutput>(
            server.display.GetWlDisplay(),
            "eDP-1",
            WaylandOutputMode{ 1280, 800, 90000 } );
        output->AddObserver( &observer );
    } );

    WaylandTestClient client{ server };
    wl_output *proxy = client.Bind<wl_output>( &wl_output_interface, 4 );
    OutputEvents events;
    wl_output_add_listener( proxy, &s_OutputListener, &events );
    REQUIRE( client.Roundtrip() >= 0 );

    Rc<WlOutput> serverObj = client.ServerObject<WlOutput>( proxy );
    WaylandOutput *ptrBefore = nullptr;
    server.Run( [&] { ptrBefore = serverObj->GetOutput(); } );
    REQUIRE( ptrBefore == output.get() );

    WaylandOutput *ptrAfter = nullptr;
    server.Run( [&]
    {
        output.reset();
        ptrAfter = serverObj->GetOutput();
        serverObj = nullptr;
    } );
    REQUIRE( observer.destroyCount == 1 );
    REQUIRE( ptrAfter == nullptr );

    wl_output_release( proxy );
    REQUIRE( client.Roundtrip() >= 0 );
}
