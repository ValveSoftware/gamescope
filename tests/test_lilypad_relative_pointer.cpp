#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/Core/wl_seat.h>
#include <Lilypad/Wayland/WP/zwp_relative_pointer_v1.h>

#include <relative-pointer-unstable-v1-client-protocol.h>

using namespace lilypad;

namespace
{
    struct RelMotionEvent
    {
        uint64_t timeUsec = 0;
        double dx = 0.0;
        double dy = 0.0;
        double dxUnaccel = 0.0;
        double dyUnaccel = 0.0;
    };

    const zwp_relative_pointer_v1_listener s_RelPointerListener =
    {
        .relative_motion = [](
            void *data,
            zwp_relative_pointer_v1 *,
            uint32_t utimeHi,
            uint32_t utimeLo,
            wl_fixed_t dx,
            wl_fixed_t dy,
            wl_fixed_t dxUnaccel,
            wl_fixed_t dyUnaccel )
        {
            static_cast<std::vector<RelMotionEvent> *>( data )->push_back( RelMotionEvent
            {
                .timeUsec = ( uint64_t( utimeHi ) << 32 ) | utimeLo,
                .dx = wl_fixed_to_double( dx ),
                .dy = wl_fixed_to_double( dy ),
                .dxUnaccel = wl_fixed_to_double( dxUnaccel ),
                .dyUnaccel = wl_fixed_to_double( dyUnaccel ),
            } );
        },
    };

    struct RelPointerTestFixture
    {
        WaylandTestDisplay server;
        lilypad::Rc<WaylandGlobal> compositorGlobal;
        std::unique_ptr<Seat> seat;
        std::unique_ptr<RelativePointerManagerV1> manager;

        RelPointerTestFixture()
        {
            server.Run( [this]
            {
                compositorGlobal = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
                seat = std::make_unique<Seat>( &server.display, "seat0" );
                manager = std::make_unique<RelativePointerManagerV1>( &server.display );
            } );
        }

        ~RelPointerTestFixture()
        {
            server.Run( [this]
            {
                manager.reset();
                seat.reset();
                compositorGlobal = nullptr;
            } );
        }
    };

    struct RelPointerClient
    {
        WaylandTestClient client;
        wl_compositor *compositor = nullptr;
        wl_seat *seat = nullptr;
        wl_pointer *pointer = nullptr;
        zwp_relative_pointer_manager_v1 *relManager = nullptr;
        wl_surface *surface = nullptr;
        Rc<WlSurface> serverSurface;

        RelPointerClient( RelPointerTestFixture &test )
            : client{ test.server }
        {
            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
            seat = client.Bind<wl_seat>( &wl_seat_interface, WlSeat::Version );
            pointer = wl_seat_get_pointer( seat );
            relManager = client.Bind<zwp_relative_pointer_manager_v1>(
                &zwp_relative_pointer_manager_v1_interface, 1 );
            surface = wl_compositor_create_surface( compositor );
            serverSurface = client.ServerObject<WlSurface>( surface );
        }
    };
}

TEST_CASE( "zwp_relative_pointer_v1 sends 64-bit motion only to pointer-focused client", "[wayland_relative_pointer]" )
{
    RelPointerTestFixture test;
    RelPointerClient a{ test };
    RelPointerClient b{ test };

    zwp_relative_pointer_v1 *aRel1 = zwp_relative_pointer_manager_v1_get_relative_pointer( a.relManager, a.pointer );
    zwp_relative_pointer_v1 *aRel2 = zwp_relative_pointer_manager_v1_get_relative_pointer( a.relManager, a.pointer );
    zwp_relative_pointer_v1 *bRel = zwp_relative_pointer_manager_v1_get_relative_pointer( b.relManager, b.pointer );

    std::vector<RelMotionEvent> aEvents1, aEvents2, bEvents;
    zwp_relative_pointer_v1_add_listener( aRel1, &s_RelPointerListener, &aEvents1 );
    zwp_relative_pointer_v1_add_listener( aRel2, &s_RelPointerListener, &aEvents2 );
    zwp_relative_pointer_v1_add_listener( bRel, &s_RelPointerListener, &bEvents );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( b.client.Roundtrip() >= 0 );

    constexpr uint64_t k_time = 0x123456789abcdef0ull;

    test.server.Run( [&] { test.manager->SendRelativeMotion( test.seat.get(), 100, 1.0, 2.0, 3.0, 4.0 ); } );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( b.client.Roundtrip() >= 0 );
    REQUIRE( aEvents1.empty() );
    REQUIRE( bEvents.empty() );

    test.server.Run( [&]
    {
        test.seat->PointerEnter( a.serverSurface.get(), 10, 10 );
        test.manager->SendRelativeMotion( test.seat.get(), k_time, 12.5, -3.25, 15.0, -4.5 );
    } );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( b.client.Roundtrip() >= 0 );
    REQUIRE( aEvents1.size() == 1 );
    REQUIRE( aEvents2.size() == 1 );
    REQUIRE( bEvents.empty() );
    REQUIRE( aEvents1[0].timeUsec == k_time );
    REQUIRE( aEvents1[0].dx == 12.5 );
    REQUIRE( aEvents1[0].dy == -3.25 );
    REQUIRE( aEvents1[0].dxUnaccel == 15.0 );
    REQUIRE( aEvents1[0].dyUnaccel == -4.5 );

    test.server.Run( [&]
    {
        test.seat->PointerEnter( b.serverSurface.get(), 0, 0 );
        test.manager->SendRelativeMotion( test.seat.get(), 42, 2.0, 3.0, 2.0, 3.0 );
        test.seat->PointerClearFocus();
        test.manager->SendRelativeMotion( test.seat.get(), 99, 5.0, 5.0, 5.0, 5.0 );
    } );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( b.client.Roundtrip() >= 0 );
    REQUIRE( aEvents1.size() == 1 );
    REQUIRE( bEvents.size() == 1 );
    REQUIRE( bEvents[0].timeUsec == 42 );

    zwp_relative_pointer_v1_destroy( aRel1 );
    zwp_relative_pointer_v1_destroy( aRel2 );
    zwp_relative_pointer_v1_destroy( bRel );
}

TEST_CASE( "zwp_relative_pointer_v1 cleans up across pointer, seat, and manager teardown", "[wayland_relative_pointer]" )
{
    SECTION( "wl_pointer destroyed before zwp_relative_pointer_v1" )
    {
        RelPointerTestFixture test;
        RelPointerClient a{ test };
        zwp_relative_pointer_v1 *rel = zwp_relative_pointer_manager_v1_get_relative_pointer( a.relManager, a.pointer );
        std::vector<RelMotionEvent> events;
        zwp_relative_pointer_v1_add_listener( rel, &s_RelPointerListener, &events );
        Rc<ZwpRelativePointerV1> relObj = a.client.ServerObject<ZwpRelativePointerV1>( rel );

        wl_pointer_release( a.pointer );
        REQUIRE( a.client.Roundtrip() >= 0 );

        bool inert = false;
        test.server.Run( [&]
        {
            inert = relObj->IsInert();
            test.seat->PointerEnter( a.serverSurface.get(), 0, 0 );
            test.manager->SendRelativeMotion( test.seat.get(), 10, 1.0, 1.0, 1.0, 1.0 );
            relObj = nullptr;
        } );
        REQUIRE( inert );
        REQUIRE( a.client.Roundtrip() >= 0 );
        REQUIRE( events.empty() );
        zwp_relative_pointer_v1_destroy( rel );
    }

    SECTION( "seat and manager destroyed before client" )
    {
        RelPointerTestFixture test;
        RelPointerClient a{ test };
        zwp_relative_pointer_v1 *rel = zwp_relative_pointer_manager_v1_get_relative_pointer( a.relManager, a.pointer );
        Rc<ZwpRelativePointerV1> relObj = a.client.ServerObject<ZwpRelativePointerV1>( rel );

        bool inertAfterSeat = false;
        test.server.Run( [&]
        {
            test.seat.reset();
            inertAfterSeat = relObj->IsInert();
            test.manager.reset();
            relObj = nullptr;
        } );
        REQUIRE( inertAfterSeat );

        zwp_relative_pointer_v1 *late = zwp_relative_pointer_manager_v1_get_relative_pointer( a.relManager, a.pointer );
        zwp_relative_pointer_v1_destroy( late );
        zwp_relative_pointer_v1_destroy( rel );
        zwp_relative_pointer_manager_v1_destroy( a.relManager );
        REQUIRE( a.client.Roundtrip() >= 0 );
    }
}
