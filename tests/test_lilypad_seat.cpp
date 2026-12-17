#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_seat.h>
#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/Core/wl_subcompositor.h>

#include <cstdarg>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <string>
#include <sys/mman.h>

using namespace lilypad;

namespace
{
    using EventLog = std::vector<std::string>;

    [[gnu::format( printf, 2, 3 )]]
    void Log( void *data, const char *format, ... )
    {
        char buffer[128];
        va_list args;
        va_start( args, format );
        vsnprintf( buffer, sizeof( buffer ), format, args );
        va_end( args );
        static_cast<EventLog *>( data )->emplace_back( buffer );
    }

    const wl_pointer_listener s_pointerListener =
    {
        .enter = []( void *data, wl_pointer *, uint32_t, wl_surface *surface, wl_fixed_t x, wl_fixed_t y )
        {
            Log( data, "enter %s %g %g", surface ? "surface" : "null", wl_fixed_to_double( x ), wl_fixed_to_double( y ) );
        },
        .leave = []( void *data, wl_pointer *, uint32_t, wl_surface *surface )
        {
            Log( data, "leave %s", surface ? "surface" : "null" );
        },
        .motion = []( void *data, wl_pointer *, uint32_t time, wl_fixed_t x, wl_fixed_t y )
        {
            Log( data, "motion %u %g %g", time, wl_fixed_to_double( x ), wl_fixed_to_double( y ) );
        },
        .button = []( void *data, wl_pointer *, uint32_t, uint32_t time, uint32_t button, uint32_t state )
        {
            Log( data, "button %u %u %u", time, button, state );
        },
        .axis = []( void *data, wl_pointer *, uint32_t time, uint32_t axis, wl_fixed_t value )
        {
            Log( data, "axis %u %u %g", time, axis, wl_fixed_to_double( value ) );
        },
        .frame = []( void *data, wl_pointer * )
        {
            Log( data, "frame" );
        },
        .axis_source = []( void *data, wl_pointer *, uint32_t source )
        {
            Log( data, "axis_source %u", source );
        },
        .axis_stop = []( void *data, wl_pointer *, uint32_t time, uint32_t axis )
        {
            Log( data, "axis_stop %u %u", time, axis );
        },
        .axis_discrete = []( void *data, wl_pointer *, uint32_t axis, int32_t discrete )
        {
            Log( data, "axis_discrete %u %d", axis, discrete );
        },
        .axis_value120 = []( void *data, wl_pointer *, uint32_t axis, int32_t value120 )
        {
            Log( data, "axis_value120 %u %d", axis, value120 );
        },
        .axis_relative_direction = []( void *data, wl_pointer *, uint32_t axis, uint32_t direction )
        {
            Log( data, "axis_relative_direction %u %u", axis, direction );
        },
    };

    const wl_keyboard_listener s_keyboardListener =
    {
        .keymap = []( void *data, wl_keyboard *, uint32_t format, int32_t fd, uint32_t size )
        {
            if ( format == WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP )
            {
                Log( data, "keymap none" );
                close( fd );
                return;
            }

            char name[32] = "unreadable";
            void *map = mmap( nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0 );
            if ( map != MAP_FAILED )
            {
                const char *text = static_cast<const char *>( map );
                if ( text[ size - 1 ] == '\0' )
                {
                    if ( const char *marker = strstr( text, "xkb_symbols \"" ) )
                        sscanf( marker, "xkb_symbols \"%31[^\"]", name );
                }
                munmap( map, size );
            }

            // Old clients map keymaps with MAP_SHARED, and none should be able to write to it.
            void *shared = mmap( nullptr, size, PROT_READ, MAP_SHARED, fd, 0 );
            bool bShared = shared != MAP_FAILED;
            if ( bShared )
                munmap( shared, size );
            bool bWritable = mmap( nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 ) != MAP_FAILED || write( fd, "x", 1 ) == 1;

            // Root bypasses mode 0 permissions, so only assert this when running unprivileged.
            char path[64];
            snprintf( path, sizeof( path ), "/proc/self/fd/%d", fd );
            int reopened = geteuid() != 0 ? open( path, O_RDWR | O_CLOEXEC ) : -1;
            if ( reopened >= 0 )
            {
                bWritable = true;
                close( reopened );
            }

            Log( data, "keymap %s%s%s", name, bShared ? "" : " unshareable", bWritable ? " writable" : "" );
            close( fd );
        },
        .enter = []( void *data, wl_keyboard *, uint32_t, wl_surface *surface, wl_array *keys )
        {
            std::string held;
            uint32_t *key;
            for ( key = static_cast<uint32_t *>( keys->data ); (const char *)key < (const char *)keys->data + keys->size; key++ )
                held += " " + std::to_string( *key );
            Log( data, "enter %s [%s ]", surface ? "surface" : "null", held.c_str() );
        },
        .leave = []( void *data, wl_keyboard *, uint32_t, wl_surface *surface )
        {
            Log( data, "leave %s", surface ? "surface" : "null" );
        },
        .key = []( void *data, wl_keyboard *, uint32_t, uint32_t time, uint32_t key, uint32_t state )
        {
            Log( data, "key %u %u %u", time, key, state );
        },
        .modifiers = []( void *data, wl_keyboard *, uint32_t, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group )
        {
            Log( data, "modifiers %u %u %u %u", depressed, latched, locked, group );
        },
        .repeat_info = []( void *data, wl_keyboard *, int32_t rate, int32_t delay )
        {
            Log( data, "repeat_info %d %d", rate, delay );
        },
    };

    // Inline keymap so the test doesn't depend on installed xkb data.
    xkb_keymap *MakeKeymap( const char *name )
    {
        char text[1024];
        snprintf( text, sizeof( text ),
            "xkb_keymap {\n"
            "xkb_keycodes \"test\" { minimum = 8; maximum = 255; <A> = 38; <LFSH> = 50; };\n"
            "xkb_types \"test\" { virtual_modifiers NumLock; type \"ONE_LEVEL\" { modifiers = none; map[None] = Level1; level_name[Level1] = \"Any\"; }; };\n"
            "xkb_compatibility \"test\" { interpret Shift_L { action = SetMods(modifiers=Shift); }; };\n"
            "xkb_symbols \"%s\" { key <A> { [ a ] }; key <LFSH> { [ Shift_L ] }; modifier_map Shift { <LFSH> }; };\n"
            "};\n", name );

        xkb_context *context = xkb_context_new( XKB_CONTEXT_NO_FLAGS );
        xkb_keymap *keymap = xkb_keymap_new_from_string( context, text, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS );
        xkb_context_unref( context );
        return keymap;
    }

    const wl_touch_listener s_touchListener =
    {
        .down = []( void *data, wl_touch *, uint32_t, uint32_t time, wl_surface *surface, int32_t id, wl_fixed_t x, wl_fixed_t y )
        {
            Log( data, "down %u %s %d %g %g", time, surface ? "surface" : "null", id, wl_fixed_to_double( x ), wl_fixed_to_double( y ) );
        },
        .up = []( void *data, wl_touch *, uint32_t, uint32_t time, int32_t id )
        {
            Log( data, "up %u %d", time, id );
        },
        .motion = []( void *data, wl_touch *, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y )
        {
            Log( data, "motion %u %d %g %g", time, id, wl_fixed_to_double( x ), wl_fixed_to_double( y ) );
        },
        .frame = []( void *data, wl_touch * )
        {
            Log( data, "frame" );
        },
        .cancel = []( void *data, wl_touch * )
        {
            Log( data, "cancel" );
        },
        .shape = []( void *, wl_touch *, int32_t, wl_fixed_t, wl_fixed_t ) {},
        .orientation = []( void *, wl_touch *, int32_t, wl_fixed_t ) {},
    };

    struct SeatTest
    {
        WaylandTestDisplay server;
        std::unique_ptr<Seat> seat;
        lilypad::Rc<WaylandGlobal> compositor;

        SeatTest()
        {
            server.Run( [this]
            {
                compositor = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
                seat = std::make_unique<Seat>( &server.display, "seat0" );
            } );
        }

        ~SeatTest()
        {
            server.Run( [this]
            {
                seat = nullptr;
                compositor = nullptr;
            } );
        }
    };

    struct SeatTestClient
    {
        SeatTest &test;
        WaylandTestClient client{ test.server };
        wl_compositor *compositor = nullptr;
        wl_seat *seat = nullptr;
        wl_surface *surface = nullptr;
        lilypad::Rc<WlSurface> serverSurface;

        wl_pointer *pointer = nullptr;
        EventLog pointerEvents;

        SeatTestClient( SeatTest &test, uint32_t seatVersion = WlSeat::Version, bool bPointer = true )
            : test{ test }
        {
            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
            seat = client.Bind<wl_seat>( &wl_seat_interface, seatVersion );
            surface = wl_compositor_create_surface( compositor );
            serverSurface = client.ServerObject<WlSurface>( surface );

            if ( bPointer )
                AddPointer();
        }

        void AddPointer()
        {
            pointer = wl_seat_get_pointer( seat );
            wl_pointer_add_listener( pointer, &s_pointerListener, &pointerEvents );
            REQUIRE( client.Roundtrip() >= 0 );
        }

        wl_keyboard *keyboard = nullptr;
        EventLog keyboardEvents;

        void AddKeyboard()
        {
            keyboard = wl_seat_get_keyboard( seat );
            wl_keyboard_add_listener( keyboard, &s_keyboardListener, &keyboardEvents );
            REQUIRE( client.Roundtrip() >= 0 );
        }

        EventLog TakeKeyboardEvents()
        {
            REQUIRE( client.Roundtrip() >= 0 );
            return std::exchange( keyboardEvents, {} );
        }

        wl_touch *touch = nullptr;
        EventLog touchEvents;

        void AddTouch()
        {
            touch = wl_seat_get_touch( seat );
            wl_touch_add_listener( touch, &s_touchListener, &touchEvents );
            REQUIRE( client.Roundtrip() >= 0 );
        }

        EventLog TakeTouchEvents()
        {
            REQUIRE( client.Roundtrip() >= 0 );
            return std::exchange( touchEvents, {} );
        }

        EventLog TakePointerEvents()
        {
            REQUIRE( client.Roundtrip() >= 0 );
            return std::exchange( pointerEvents, {} );
        }
    };
}

TEST_CASE( "wl_seat announces its name and capabilities", "[wayland_seat]" )
{
    SeatTest test;
    WaylandTestClient client{ test.server };

    static const wl_seat_listener s_listener =
    {
        .capabilities = []( void *data, wl_seat *, uint32_t capabilities ) { Log( data, "capabilities %u", capabilities ); },
        .name = []( void *data, wl_seat *, const char *name ) { Log( data, "name %s", name ); },
    };

    EventLog events;
    wl_seat *seat = client.Bind<wl_seat>( &wl_seat_interface, WlSeat::Version );
    wl_seat_add_listener( seat, &s_listener, &events );
    REQUIRE( client.Roundtrip() >= 0 );

    char capabilities[32];
    snprintf( capabilities, sizeof( capabilities ), "capabilities %u", Seat::Capabilities );
    REQUIRE( events == EventLog{ "name seat0", capabilities } );

    wl_seat_release( seat );
    REQUIRE( client.Roundtrip() >= 0 );
}

TEST_CASE( "Seat sends pointer events to the focused client", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };
    SeatTestClient b{ test };

    test.server.Run( [&]
    {
        test.seat->PointerMotion( 1, 5, 5 );
        test.seat->PointerButton( 1, BTN_LEFT, true );
        test.seat->PointerButton( 1, BTN_LEFT, false );
        test.seat->PointerFrame();
    } );
    REQUIRE( a.TakePointerEvents().empty() );

    uint32_t uSerial = 0;
    test.server.Run( [&]
    {
        test.seat->PointerEnter( a.serverSurface.get(), 10, 20 );
        test.seat->PointerEnter( a.serverSurface.get(), 11, 21 );
        test.seat->PointerMotion( 2, 10, 20 );
        test.seat->PointerMotion( 3, 12.5, 20 );
        uSerial = test.seat->PointerButton( 4, BTN_LEFT, true );
        test.seat->PointerFrame();
    } );
    REQUIRE( uSerial != 0 );
    REQUIRE( a.TakePointerEvents() == EventLog{ "enter surface 10 20", "frame", "motion 3 12.5 20", "button 4 272 1", "frame" } );
    REQUIRE( b.TakePointerEvents().empty() );

    // A warp moves the pointer silently, so the motion back to it is dropped.
    test.server.Run( [&]
    {
        test.seat->PointerWarp( 50, 50 );
        test.seat->PointerMotion( 5, 50, 50 );
        test.seat->PointerMotion( 6, 51, 50 );
    } );
    REQUIRE( a.TakePointerEvents() == EventLog{ "motion 6 51 50" } );

    test.server.Run( [&]
    {
        test.seat->PointerEnter( b.serverSurface.get(), 1, 2 );
        uSerial = test.seat->PointerButton( 7, BTN_LEFT, false );
        test.seat->PointerMotion( 8, 3, 4 );
        test.seat->PointerFrame();
    } );
    REQUIRE( uSerial == 0 );
    REQUIRE( a.TakePointerEvents() == EventLog{ "leave surface", "frame" } );
    REQUIRE( b.TakePointerEvents() == EventLog{ "enter surface 1 2", "frame", "motion 8 3 4", "frame" } );

    test.server.Run( [&]
    {
        test.seat->PointerClearFocus();
        test.seat->PointerMotion( 9, 30, 30 );
    } );
    REQUIRE( b.TakePointerEvents() == EventLog{ "leave surface", "frame" } );

    bool bFocus = true;
    test.server.Run( [&] { bFocus = test.seat->GetPointerFocus() != nullptr; } );
    REQUIRE( !bFocus );
}

TEST_CASE( "Seat sends a button held on two devices once", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };

    test.server.Run( [&]
    {
        test.seat->PointerEnter( a.serverSurface.get(), 0, 0 );
        test.seat->PointerButton( 1, BTN_LEFT, true );
        test.seat->PointerButton( 2, BTN_LEFT, true );
        test.seat->PointerButton( 3, BTN_RIGHT, true );
        test.seat->PointerButton( 4, BTN_LEFT, false );
        test.seat->PointerButton( 5, BTN_LEFT, false );
        test.seat->PointerButton( 6, BTN_RIGHT, false );
        test.seat->PointerButton( 7, BTN_MIDDLE, false );
    } );
    REQUIRE( a.TakePointerEvents() == EventLog{ "enter surface 0 0", "frame", "button 1 272 1", "button 3 273 1", "button 5 272 0", "button 6 273 0" } );
}

TEST_CASE( "Seat sends to every pointer its focused client holds", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };

    EventLog second;
    wl_pointer *pointer = wl_seat_get_pointer( a.seat );
    wl_pointer_add_listener( pointer, &s_pointerListener, &second );
    REQUIRE( a.client.Roundtrip() >= 0 );

    test.server.Run( [&]
    {
        test.seat->PointerEnter( a.serverSurface.get(), 1, 2 );
        test.seat->PointerMotion( 1, 3, 4 );
        test.seat->PointerFrame();
    } );
    EventLog expected{ "enter surface 1 2", "frame", "motion 1 3 4", "frame" };
    REQUIRE( a.TakePointerEvents() == expected );
    REQUIRE( second == expected );

    second.clear();
    wl_pointer_release( pointer );
    REQUIRE( a.client.Roundtrip() >= 0 );
    test.server.Run( [&] { test.seat->PointerMotion( 2, 5, 6 ); } );
    REQUIRE( a.TakePointerEvents() == EventLog{ "motion 2 5 6" } );
    REQUIRE( second.empty() );
}

TEST_CASE( "Seat reaches a client that binds wl_seat after it was focused", "[wayland_seat]" )
{
    SeatTest test;
    WaylandTestClient client{ test.server };

    wl_compositor *compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
    wl_surface *surface = wl_compositor_create_surface( compositor );
    lilypad::Rc<WlSurface> serverSurface = client.ServerObject<WlSurface>( surface );

    test.server.Run( [&] { test.seat->PointerEnter( serverSurface.get(), 4, 5 ); } );

    EventLog events;
    wl_seat *seat = client.Bind<wl_seat>( &wl_seat_interface, WlSeat::Version );
    wl_pointer *pointer = wl_seat_get_pointer( seat );
    wl_pointer_add_listener( pointer, &s_pointerListener, &events );
    REQUIRE( client.Roundtrip() >= 0 );
    REQUIRE( events == EventLog{ "enter surface 4 5", "frame" } );

    test.server.Run( [&] { test.seat->PointerMotion( 1, 6, 7 ); } );
    REQUIRE( client.Roundtrip() >= 0 );
    REQUIRE( events.back() == "motion 1 6 7" );
}

TEST_CASE( "Seat tells a pointer made under the focus where it is", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test, WlSeat::Version, false };

    test.server.Run( [&]
    {
        test.seat->PointerEnter( a.serverSurface.get(), 7, 8 );
        test.seat->PointerWarp( 9, 10 );
    } );

    a.AddPointer();
    REQUIRE( a.TakePointerEvents() == EventLog{ "enter surface 9 10", "frame" } );

    uint32_t uId = wl_proxy_get_id( reinterpret_cast<wl_proxy *>( a.pointer ) );
    wl_pointer_release( a.pointer );
    REQUIRE( a.client.Roundtrip() >= 0 );

    bool bLives = true;
    test.server.Run( [&]
    {
        bLives = wl_client_get_object( a.client.serverClient, uId ) != nullptr;
        test.seat->PointerMotion( 1, 20, 20 );
    } );
    REQUIRE( !bLives );
    REQUIRE( a.TakePointerEvents().empty() );
}

TEST_CASE( "Seat sends scrolling as each pointer version takes it", "[wayland_seat]" )
{
    SeatTest test;

    auto scroll = [&]( uint32_t time, double value, int32_t value120 )
    {
        test.server.Run( [&, time, value, value120]
        {
            test.seat->PointerAxis( time, WL_POINTER_AXIS_HORIZONTAL_SCROLL, 0.0, 0, WL_POINTER_AXIS_SOURCE_WHEEL, WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL );
            test.seat->PointerAxis( time, WL_POINTER_AXIS_VERTICAL_SCROLL, value, value120, WL_POINTER_AXIS_SOURCE_WHEEL, WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL );
            test.seat->PointerFrame();
        } );
    };

    SECTION( "version 9" )
    {
        SeatTestClient a{ test };
        test.server.Run( [&] { test.seat->PointerEnter( a.serverSurface.get(), 0, 0 ); } );
        a.TakePointerEvents();

        scroll( 1, 7.5, 60 );
        REQUIRE( a.TakePointerEvents() == EventLog{ "axis_source 0", "axis_stop 1 1", "axis_relative_direction 0 0", "axis_value120 0 60", "axis 1 0 7.5", "frame" } );

        scroll( 2, 3.0, 0 );
        REQUIRE( a.TakePointerEvents() == EventLog{ "axis_source 0", "axis_stop 2 1", "axis_relative_direction 0 0", "axis 2 0 3", "frame" } );
    }

    SECTION( "version 7 gets whole clicks" )
    {
        SeatTestClient a{ test, 7 };
        test.server.Run( [&] { test.seat->PointerEnter( a.serverSurface.get(), 0, 0 ); } );
        a.TakePointerEvents();

        scroll( 1, 7.5, 60 );
        REQUIRE( a.TakePointerEvents() == EventLog{ "axis_source 0", "axis_stop 1 1", "frame" } );

        scroll( 2, 7.5, 60 );
        REQUIRE( a.TakePointerEvents() == EventLog{ "axis_source 0", "axis_stop 2 1", "axis_discrete 0 1", "axis 2 0 15", "frame" } );

        // Reversing scroll direction resets the accumulator.
        scroll( 3, 7.5, 60 );
        scroll( 4, -7.5, -60 );
        scroll( 5, -7.5, -60 );
        EventLog events = a.TakePointerEvents();
        REQUIRE( events.size() == 11 );
        REQUIRE( events[8] == "axis_discrete 0 -1" );
        REQUIRE( events[9] == "axis 5 0 -15" );
    }

    SECTION( "version 4 gets no frames" )
    {
        SeatTestClient a{ test, 4 };
        test.server.Run( [&] { test.seat->PointerEnter( a.serverSurface.get(), 0, 0 ); } );
        REQUIRE( a.TakePointerEvents() == EventLog{ "enter surface 0 0" } );

        scroll( 1, 15.0, 120 );
        REQUIRE( a.TakePointerEvents() == EventLog{ "axis 1 0 15" } );
    }
}

TEST_CASE( "Seat drops its pointer focus with the surface", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };

    test.server.Run( [&] { test.seat->PointerEnter( a.serverSurface.get(), 0, 0 ); } );
    a.TakePointerEvents();

    wl_surface_destroy( a.surface );
    // The surface is gone on the client by the time the leave arrives.
    REQUIRE( a.TakePointerEvents() == EventLog{ "leave null", "frame" } );

    bool bFocus = true;
    test.server.Run( [&]
    {
        bFocus = test.seat->GetPointerFocus() != nullptr;
        test.seat->PointerMotion( 1, 5, 5 );
        test.seat->PointerFrame();
    } );
    REQUIRE( !bFocus );
    REQUIRE( a.TakePointerEvents().empty() );
}

TEST_CASE( "Seat survives a focused client disconnecting", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };

    {
        SeatTestClient b{ test };
        test.server.Run( [&] { test.seat->PointerEnter( b.serverSurface.get(), 0, 0 ); } );
        b.TakePointerEvents();
        b.serverSurface = nullptr;
    }

    bool bFocus = true;
    test.server.Run( [&]
    {
        bFocus = test.seat->GetPointerFocus() != nullptr;
        test.seat->PointerEnter( a.serverSurface.get(), 3, 3 );
    } );
    REQUIRE( !bFocus );
    REQUIRE( a.TakePointerEvents() == EventLog{ "enter surface 3 3", "frame" } );
}

TEST_CASE( "Seat hands cursor requests to its handler", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test, WlSeat::Version, false };

    uint32_t enterSerial = 0;
    const wl_pointer_listener serialListener =
    {
        .enter = []( void *data, wl_pointer *, uint32_t serial, wl_surface *, wl_fixed_t, wl_fixed_t )
        {
            *static_cast<uint32_t *>( data ) = serial;
        },
        .leave = []( void *, wl_pointer *, uint32_t, wl_surface * ) {},
        .motion = []( void *, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t ) {},
        .button = []( void *, wl_pointer *, uint32_t, uint32_t, uint32_t, uint32_t ) {},
        .axis = []( void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t ) {},
        .frame = []( void *, wl_pointer * ) {},
        .axis_source = []( void *, wl_pointer *, uint32_t ) {},
        .axis_stop = []( void *, wl_pointer *, uint32_t, uint32_t ) {},
        .axis_discrete = []( void *, wl_pointer *, uint32_t, int32_t ) {},
        .axis_value120 = []( void *, wl_pointer *, uint32_t, int32_t ) {},
        .axis_relative_direction = []( void *, wl_pointer *, uint32_t, uint32_t ) {},
    };
    a.pointer = wl_seat_get_pointer( a.seat );
    wl_pointer_add_listener( a.pointer, &serialListener, &enterSerial );
    REQUIRE( a.client.Roundtrip() >= 0 );

    wl_surface *cursor = wl_compositor_create_surface( a.compositor );
    lilypad::Rc<WlSurface> serverCursor = a.client.ServerObject<WlSurface>( cursor );

    std::vector<SeatCursorRequest> requests;
    test.server.Run( [&]
    {
        test.seat->SetCursorRequestHandler( [&]( const SeatCursorRequest &request ) { requests.push_back( request ); } );
        test.seat->PointerEnter( a.serverSurface.get(), 0, 0 );
    } );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( enterSerial != 0 );

    wl_pointer_set_cursor( a.pointer, enterSerial + 1, cursor, 9, 9 );
    wl_pointer_set_cursor( a.pointer, enterSerial, cursor, 3, 4 );
    wl_pointer_set_cursor( a.pointer, enterSerial, nullptr, 0, 0 );
    REQUIRE( a.client.Roundtrip() >= 0 );

    REQUIRE( requests.size() == 2 );
    REQUIRE( requests[0].client == a.client.serverClient );
    REQUIRE( requests[0].serial == enterSerial );
    REQUIRE( requests[0].surface == serverCursor.get() );
    REQUIRE( requests[0].hotspotX == 3 );
    REQUIRE( requests[0].hotspotY == 4 );
    REQUIRE( requests[1].surface == nullptr );
}

TEST_CASE( "SeatKeyboard tracks its keys and modifiers", "[wayland_seat]" )
{
    SeatKeyboard keyboard;
    REQUIRE( keyboard.GetKeymap() == nullptr );
    REQUIRE( !keyboard.UpdateKey( KEY_LEFTSHIFT, true ) );

    xkb_keymap *keymap = MakeKeymap( "one" );
    REQUIRE( keymap != nullptr );
    REQUIRE( keyboard.SetKeymap( keymap ) );
    xkb_keymap_unref( keymap );

    REQUIRE( keyboard.GetModifiers() == KeyboardModifiers{ .depressed = 1 } );
    REQUIRE( keyboard.GetPressedKeys().size() == 1 );

    REQUIRE( !keyboard.UpdateKey( KEY_A, true ) );
    REQUIRE( !keyboard.UpdateKey( KEY_A, true ) );
    REQUIRE( keyboard.GetPressedKeys().size() == 2 );
    REQUIRE( keyboard.UpdateKey( KEY_LEFTSHIFT, false ) );
    REQUIRE( keyboard.GetModifiers() == KeyboardModifiers{} );
    REQUIRE( !keyboard.UpdateKey( KEY_LEFTSHIFT, false ) );
    REQUIRE( keyboard.GetPressedKeys().size() == 1 );

    keyboard.SetModifiers( KeyboardModifiers{ .locked = 2 } );
    REQUIRE( keyboard.GetModifiers() == KeyboardModifiers{ .locked = 2 } );

    REQUIRE( keyboard.SetKeymap( nullptr ) );
    REQUIRE( keyboard.GetKeymap() == nullptr );
    REQUIRE( keyboard.GetXkbState() == nullptr );
    REQUIRE( !keyboard.UpdateKey( KEY_LEFTSHIFT, true ) );
}

TEST_CASE( "Seat sends keys to the client with the keyboard focus", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };
    SeatTestClient b{ test };

    xkb_keymap *keymap = MakeKeymap( "one" );
    SeatKeyboard keyboard;
    test.server.Run( [&]
    {
        keyboard.SetKeymap( keymap );
        test.seat->SetKeyboard( &keyboard );
        test.seat->KeyboardKey( 1, KEY_A, true );
    } );

    a.AddKeyboard();
    b.AddKeyboard();
    REQUIRE( a.TakeKeyboardEvents() == EventLog{ "keymap one", "repeat_info 25 600" } );
    REQUIRE( b.TakeKeyboardEvents() == EventLog{ "keymap one", "repeat_info 25 600" } );

    test.server.Run( [&]
    {
        keyboard.UpdateKey( KEY_LEFTSHIFT, true );
        test.seat->KeyboardEnter( a.serverSurface.get() );
        test.seat->KeyboardEnter( a.serverSurface.get() );
        test.seat->KeyboardKey( 2, KEY_A, true );
        test.seat->KeyboardKey( 3, KEY_A, false );
        keyboard.UpdateKey( KEY_LEFTSHIFT, false );
        test.seat->KeyboardSendModifiers( keyboard.GetModifiers() );
    } );
    REQUIRE( a.TakeKeyboardEvents() == EventLog{ "enter surface [ 42 ]", "modifiers 1 0 0 0", "key 2 30 1", "key 3 30 0", "modifiers 0 0 0 0" } );
    REQUIRE( b.TakeKeyboardEvents().empty() );

    test.server.Run( [&]
    {
        test.seat->KeyboardEnter( b.serverSurface.get() );
        test.seat->KeyboardKey( 4, KEY_A, true );
        test.seat->KeyboardClearFocus();
        test.seat->KeyboardKey( 5, KEY_A, false );
    } );
    REQUIRE( a.TakeKeyboardEvents() == EventLog{ "leave surface" } );
    REQUIRE( b.TakeKeyboardEvents() == EventLog{ "enter surface [ ]", "modifiers 0 0 0 0", "key 4 30 1", "leave surface" } );

    bool bFocus = true;
    test.server.Run( [&]
    {
        bFocus = test.seat->GetKeyboardFocus() != nullptr;
        test.seat->SetKeyboard( nullptr );
    } );
    REQUIRE( !bFocus );
    xkb_keymap_unref( keymap );
}

TEST_CASE( "Seat only sends a keymap again when it differs", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };

    xkb_keymap *one = MakeKeymap( "one" );
    xkb_keymap *two = MakeKeymap( "two" );
    {
        SeatKeyboard physical, virtualKeyboard, bare;
        auto pOther = std::make_unique<SeatKeyboard>();
        SeatKeyboard &other = *pOther;
        test.server.Run( [&]
        {
            physical.SetKeymap( one );
            physical.SetRepeatInfo( 40, 300 );
            virtualKeyboard.SetKeymap( one );
            virtualKeyboard.SetModifiers( KeyboardModifiers{ .locked = 2 } );
            other.SetKeymap( two );
            test.seat->SetKeyboard( &physical );
            test.seat->KeyboardEnter( a.serverSurface.get() );
        } );

        a.AddKeyboard();
        REQUIRE( a.TakeKeyboardEvents() == EventLog{ "keymap one", "repeat_info 40 300", "enter surface [ ]", "modifiers 0 0 0 0" } );

        test.server.Run( [&] { test.seat->SetKeyboard( &virtualKeyboard ); } );
        REQUIRE( a.TakeKeyboardEvents() == EventLog{ "repeat_info 25 600", "modifiers 0 0 2 0" } );

        test.server.Run( [&] { test.seat->SetKeyboard( &other ); } );
        REQUIRE( a.TakeKeyboardEvents() == EventLog{ "keymap two", "repeat_info 25 600", "modifiers 0 0 0 0" } );

        xkb_keymap *oneCopy = MakeKeymap( "one" );
        REQUIRE( oneCopy != nullptr );
        test.server.Run( [&]
        {
            other.SetKeymap( one );
            other.SetRepeatInfo( 30, 500 );
            other.SetRepeatInfo( 30, 500 );
            physical.SetKeymap( two );
            physical.SetRepeatInfo( 1, 1 );
        } );
        REQUIRE( a.TakeKeyboardEvents() == EventLog{ "keymap one", "modifiers 0 0 0 0", "repeat_info 30 500" } );

        // Setting a keymap with identical contents is a no-op and preserves state.
        KeyboardModifiers modsAfter;
        test.server.Run( [&]
        {
            other.SetModifiers( KeyboardModifiers{ .locked = 2 } );
            REQUIRE( other.SetKeymap( oneCopy ) );
            modsAfter = other.GetModifiers();
            other.SetModifiers( KeyboardModifiers{} );
        } );
        REQUIRE( modsAfter == KeyboardModifiers{ .locked = 2 } );
        REQUIRE( a.TakeKeyboardEvents() == EventLog{} );
        xkb_keymap_unref( oneCopy );

        test.server.Run( [&] { test.seat->SetKeyboard( &bare ); } );
        REQUIRE( a.TakeKeyboardEvents() == EventLog{ "keymap none", "repeat_info 25 600", "modifiers 0 0 0 0" } );

        test.server.Run( [&]
        {
            test.seat->SetKeyboard( &other );
            other.SetKeymap( nullptr );
        } );
        REQUIRE( a.TakeKeyboardEvents() == EventLog{ "keymap one", "repeat_info 30 500", "modifiers 0 0 0 0", "keymap none", "modifiers 0 0 0 0" } );

        bool bKeyboard = true;
        test.server.Run( [&]
        {
            test.seat->SetKeyboard( &other );
            pOther = nullptr;
            bKeyboard = test.seat->GetKeyboard() != nullptr;
        } );
        REQUIRE( !bKeyboard );
        a.TakeKeyboardEvents();
    }

    xkb_keymap_unref( one );
    xkb_keymap_unref( two );
}

TEST_CASE( "Seat leaves out what an old wl_keyboard does not take", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test, 3 };

    xkb_keymap *keymap = MakeKeymap( "one" );
    SeatKeyboard keyboard;
    test.server.Run( [&]
    {
        keyboard.SetKeymap( keymap );
        keyboard.SetRepeatInfo( 25, 600 );
        test.seat->SetKeyboard( &keyboard );
    } );

    a.AddKeyboard();
    REQUIRE( a.TakeKeyboardEvents() == EventLog{ "keymap one" } );

    test.server.Run( [&] { test.seat->SetKeyboard( nullptr ); } );
    xkb_keymap_unref( keymap );
}

TEST_CASE( "Seat drops its keyboard focus with the surface", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };
    a.AddKeyboard();

    test.server.Run( [&] { test.seat->KeyboardEnter( a.serverSurface.get() ); } );
    REQUIRE( a.TakeKeyboardEvents() == EventLog{ "keymap none", "enter surface [ ]", "modifiers 0 0 0 0" } );

    wl_surface_destroy( a.surface );
    REQUIRE( a.TakeKeyboardEvents() == EventLog{ "leave null" } );

    bool bFocus = true;
    test.server.Run( [&]
    {
        bFocus = test.seat->GetKeyboardFocus() != nullptr;
        test.seat->KeyboardKey( 1, KEY_A, true );
    } );
    REQUIRE( !bFocus );
    REQUIRE( a.TakeKeyboardEvents().empty() );
}

TEST_CASE( "Seat sends each touch to the client it went down on", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };
    SeatTestClient b{ test };
    SeatTestClient c{ test };
    a.AddTouch();
    b.AddTouch();

    uint32_t uDownA = 0, uDownB = 0, uDownC = 0;
    bool bSurfaceA = false, bSurfaceNone = true;
    test.server.Run( [&]
    {
        uDownA = test.seat->TouchDown( a.serverSurface.get(), 1, 0, 10, 20 );
        uDownB = test.seat->TouchDown( b.serverSurface.get(), 1, 1, 30, 40 );
        uDownC = test.seat->TouchDown( c.serverSurface.get(), 1, 2, 0, 0 );
        test.seat->TouchFrame();
        bSurfaceA = test.seat->GetTouchSurface( 0 ) == a.serverSurface.get();
        bSurfaceNone = test.seat->GetTouchSurface( 2 ) != nullptr;
    } );
    REQUIRE( uDownA != 0 );
    REQUIRE( uDownB != 0 );
    REQUIRE( uDownC == 0 );
    REQUIRE( bSurfaceA );
    REQUIRE( !bSurfaceNone );
    REQUIRE( a.TakeTouchEvents() == EventLog{ "down 1 surface 0 10 20", "frame" } );
    REQUIRE( b.TakeTouchEvents() == EventLog{ "down 1 surface 1 30 40", "frame" } );

    // Only the client with something to group gets the frame.
    uint32_t uUpA = 0, uUpUnknown = 1;
    test.server.Run( [&]
    {
        test.seat->TouchMotion( 2, 0, 11, 21 );
        test.seat->TouchMotion( 2, 5, 1, 1 );
        test.seat->TouchFrame();
        uUpA = test.seat->TouchUp( 3, 0 );
        uUpUnknown = test.seat->TouchUp( 3, 2 );
        test.seat->TouchFrame();
        test.seat->TouchMotion( 4, 0, 12, 22 );
        test.seat->TouchFrame();
    } );
    REQUIRE( uUpA != 0 );
    REQUIRE( uUpUnknown == 0 );
    REQUIRE( a.TakeTouchEvents() == EventLog{ "motion 2 0 11 21", "frame", "up 3 0", "frame" } );
    REQUIRE( b.TakeTouchEvents().empty() );
}

TEST_CASE( "Seat finishes a touch whose surface went away", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };
    a.AddTouch();

    test.server.Run( [&]
    {
        test.seat->TouchDown( a.serverSurface.get(), 1, 0, 10, 20 );
        test.seat->TouchFrame();
    } );
    a.TakeTouchEvents();

    wl_surface_destroy( a.surface );
    REQUIRE( a.client.Roundtrip() >= 0 );

    uint32_t uUp = 0, uAgain = 1;
    bool bSurface = true;
    test.server.Run( [&]
    {
        bSurface = test.seat->GetTouchSurface( 0 ) != nullptr;
        test.seat->TouchMotion( 2, 0, 11, 21 );
        uUp = test.seat->TouchUp( 3, 0 );
        uAgain = test.seat->TouchUp( 4, 0 );
        test.seat->TouchFrame();
    } );
    REQUIRE( !bSurface );
    REQUIRE( uUp != 0 );
    REQUIRE( uAgain == 0 );
    REQUIRE( a.TakeTouchEvents() == EventLog{ "motion 2 0 11 21", "up 3 0", "frame" } );
}

TEST_CASE( "Seat keeps a touch whose id is put down again where it cannot go", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };
    SeatTestClient b{ test };
    SeatTestClient c{ test };
    a.AddTouch();
    b.AddTouch();

    uint32_t uFailed = 1;
    test.server.Run( [&]
    {
        test.seat->TouchDown( a.serverSurface.get(), 1, 0, 1, 1 );
        // This client takes no touches, so the first one stands.
        uFailed = test.seat->TouchDown( c.serverSurface.get(), 2, 0, 2, 2 );
        test.seat->TouchMotion( 3, 0, 3, 3 );
        test.seat->TouchDown( b.serverSurface.get(), 4, 0, 4, 4 );
        test.seat->TouchMotion( 5, 0, 5, 5 );
        test.seat->TouchFrame();
    } );
    REQUIRE( uFailed == 0 );
    REQUIRE( a.TakeTouchEvents() == EventLog{ "down 1 surface 0 1 1", "motion 3 0 3 3", "frame" } );
    REQUIRE( b.TakeTouchEvents() == EventLog{ "down 4 surface 0 4 4", "motion 5 0 5 5", "frame" } );
}

TEST_CASE( "Seat forgets the touches of a client that disconnects", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };

    {
        SeatTestClient b{ test };
        b.AddTouch();
        test.server.Run( [&] { test.seat->TouchDown( b.serverSurface.get(), 1, 0, 1, 1 ); } );
        b.TakeTouchEvents();
        b.serverSurface = nullptr;
    }

    uint32_t uUp = 1;
    test.server.Run( [&]
    {
        uUp = test.seat->TouchUp( 2, 0 );
        test.seat->TouchFrame();
    } );
    REQUIRE( uUp == 0 );
}

TEST_CASE( "wl_seat objects go inert when the seat is destroyed", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };
    a.AddKeyboard();

    SeatKeyboard keyboard;
    test.server.Run( [&]
    {
        test.seat->SetKeyboard( &keyboard );
        test.seat->KeyboardEnter( a.serverSurface.get() );
        test.seat->PointerEnter( a.serverSurface.get(), 0, 0 );
        test.seat = nullptr;
        keyboard.SetRepeatInfo( 1, 2 );
    } );
    REQUIRE( a.TakeKeyboardEvents() == EventLog{ "keymap none", "repeat_info 25 600", "enter surface [ ]", "modifiers 0 0 0 0" } );
    a.TakePointerEvents();

    wl_pointer_set_cursor( a.pointer, 1, nullptr, 0, 0 );
    wl_pointer *late = wl_seat_get_pointer( a.seat );
    wl_pointer_release( late );
    wl_touch_release( wl_seat_get_touch( a.seat ) );
    wl_keyboard_release( wl_seat_get_keyboard( a.seat ) );
    wl_pointer_release( a.pointer );
    wl_surface_destroy( a.surface );
    wl_seat_release( a.seat );
    REQUIRE( a.client.Roundtrip() >= 0 );
}

TEST_CASE( "Seat validates per-client event serials across pointer, keyboard, and touch", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };
    SeatTestClient b{ test };
    a.AddKeyboard();
    a.AddTouch();
    b.AddKeyboard();

    SeatKeyboard keyboard;
    uint32_t btnSerial = 0;
    uint32_t touchDownSerial = 0;
    uint32_t touchUpSerial = 0;
    bool aValidBtn = false, bValidBtn = true;
    bool aValidKey = false, bValidKey = true;
    bool aValidTouch = false, aValidUp = false;
    bool bogusRejected = true;

    test.server.Run( [&]
    {
        test.seat->SetKeyboard( &keyboard );
        test.seat->PointerEnter( a.serverSurface.get(), 1, 1 );
        btnSerial = test.seat->PointerButton( 10, BTN_LEFT, true );
        test.seat->PointerButton( 11, BTN_LEFT, false );
        test.seat->PointerFrame();

        test.seat->KeyboardEnter( a.serverSurface.get() );
        test.seat->KeyboardKey( 12, KEY_A, true );

        touchDownSerial = test.seat->TouchDown( a.serverSurface.get(), 13, 0, 2, 2 );
        touchUpSerial = test.seat->TouchUp( 14, 0 );
        test.seat->TouchFrame();

        wl_client *aClient = a.client.serverClient;
        wl_client *bClient = b.client.serverClient;
        uint32_t keySerial = wl_display_get_serial( test.server.display.GetWlDisplay() );

        aValidBtn = test.seat->ValidateEventSerial( aClient, btnSerial );
        bValidBtn = test.seat->ValidateEventSerial( bClient, btnSerial );
        aValidKey = test.seat->ValidateEventSerial( aClient, keySerial );
        bValidKey = test.seat->ValidateEventSerial( bClient, keySerial );
        aValidTouch = test.seat->ValidateEventSerial( aClient, touchDownSerial );
        aValidUp = test.seat->ValidateEventSerial( aClient, touchUpSerial );
        bogusRejected = !test.seat->ValidateEventSerial( aClient, 0 ) &&
                        !test.seat->ValidateEventSerial( aClient, btnSerial + 50000 );
    } );

    REQUIRE( aValidBtn );
    REQUIRE( !bValidBtn );
    REQUIRE( aValidKey );
    REQUIRE( !bValidKey );
    REQUIRE( aValidTouch );
    REQUIRE( aValidUp );
    REQUIRE( bogusRejected );
}

TEST_CASE( "Seat notifies ISeatObserver on cross-client focus changes and destruction", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };
    SeatTestClient b{ test };

    wl_surface *aExtra = wl_compositor_create_surface( a.compositor );
    Rc<WlSurface> aExtraObj = a.client.ServerObject<WlSurface>( aExtra );

    struct TrackingObserver final : public ISeatObserver
    {
        void OnPointerFocusChanged( Seat &, wl_client *oldClient, wl_client *newClient ) override
        {
            pointerTransitions.emplace_back( oldClient, newClient );
        }
        void OnKeyboardFocusChanged( Seat &, wl_client *oldClient, wl_client *newClient ) override
        {
            keyboardTransitions.emplace_back( oldClient, newClient );
        }
        void OnSeatDestroyed( Seat & ) override
        {
            ++destroyed;
        }

        std::vector<std::pair<wl_client *, wl_client *>> pointerTransitions;
        std::vector<std::pair<wl_client *, wl_client *>> keyboardTransitions;
        int destroyed = 0;
    } observer;

    test.server.Run( [&]
    {
        test.seat->AddObserver( &observer );

        test.seat->PointerEnter( a.serverSurface.get(), 0, 0 );
        test.seat->KeyboardEnter( a.serverSurface.get() );

        test.seat->PointerEnter( aExtraObj.get(), 5, 5 );
        test.seat->KeyboardEnter( aExtraObj.get() );

        test.seat->PointerEnter( b.serverSurface.get(), 1, 1 );
        test.seat->KeyboardEnter( b.serverSurface.get() );

        test.seat->PointerClearFocus();
        test.seat->KeyboardClearFocus();

        aExtraObj = nullptr;
        test.seat.reset();
    } );

    wl_client *cA = a.client.serverClient;
    wl_client *cB = b.client.serverClient;
    REQUIRE( observer.pointerTransitions == std::vector<std::pair<wl_client *, wl_client *>>{
        { nullptr, cA },
        { cA, cB },
        { cB, nullptr },
    } );
    REQUIRE( observer.keyboardTransitions == std::vector<std::pair<wl_client *, wl_client *>>{
        { nullptr, cA },
        { cA, cB },
        { cB, nullptr },
    } );
    REQUIRE( observer.destroyed == 1 );
}

TEST_CASE( "Seat PointerClearFocus resets coordinates before notifying observers", "[wayland_seat]" )
{
    SeatTest test;
    SeatTestClient a{ test };
    SeatTestClient b{ test };
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( b.client.Roundtrip() >= 0 );

    struct ReentrantFocusObserver final : public ISeatObserver
    {
        Seat *seat = nullptr;
        WlSurface *target = nullptr;
        void OnPointerFocusChanged( Seat &, wl_client *, wl_client *newClient ) override
        {
            if ( !newClient && target )
            {
                WlSurface *next = target;
                target = nullptr;
                seat->PointerEnter( next, 12.0, 34.0 );
            }
        }
    } observer;
    observer.seat = test.seat.get();
    observer.target = b.serverSurface.get();

    test.server.Run( [&]
    {
        test.seat->AddObserver( &observer );
        test.seat->PointerEnter( a.serverSurface.get(), 1.0, 2.0 );
        test.seat->PointerClearFocus();
        test.seat->PointerMotion( 50, 12.0, 34.0 );
        test.seat->RemoveObserver( &observer );
    } );

    REQUIRE( b.client.Roundtrip() >= 0 );
    REQUIRE( std::ranges::contains( b.pointerEvents, "enter surface 12 34" ) );
    REQUIRE( !std::ranges::contains( b.pointerEvents, "motion 50 12 34" ) );
}

TEST_CASE( "wl_pointer set_cursor enforces stateless cursor role", "[wayland_seat]" )
{
    SECTION( "cursor role allows reuse and blocks subsurface" )
    {
        SeatTest test;
        Rc<WaylandGlobal> subGlobal;
        test.server.Run( [&]
        {
            subGlobal = WaylandGlobal::Create<WlSubcompositor>( test.server.display.GetWlDisplay() );
        } );

        SeatTestClient a{ test, WlSeat::Version, false };
        uint32_t enterSerial = 0;
        const wl_pointer_listener serialListener =
        {
            .enter = []( void *data, wl_pointer *, uint32_t serial, wl_surface *, wl_fixed_t, wl_fixed_t )
            {
                *static_cast<uint32_t *>( data ) = serial;
            },
            .leave = []( void *, wl_pointer *, uint32_t, wl_surface * ) {},
            .motion = []( void *, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t ) {},
            .button = []( void *, wl_pointer *, uint32_t, uint32_t, uint32_t, uint32_t ) {},
            .axis = []( void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t ) {},
            .frame = []( void *, wl_pointer * ) {},
            .axis_source = []( void *, wl_pointer *, uint32_t ) {},
            .axis_stop = []( void *, wl_pointer *, uint32_t, uint32_t ) {},
            .axis_discrete = []( void *, wl_pointer *, uint32_t, int32_t ) {},
            .axis_value120 = []( void *, wl_pointer *, uint32_t, int32_t ) {},
            .axis_relative_direction = []( void *, wl_pointer *, uint32_t, uint32_t ) {},
        };
        a.pointer = wl_seat_get_pointer( a.seat );
        wl_pointer_add_listener( a.pointer, &serialListener, &enterSerial );
        REQUIRE( a.client.Roundtrip() >= 0 );

        wl_subcompositor *subcomp = a.client.Bind<wl_subcompositor>( &wl_subcompositor_interface, 1 );
        wl_surface *cursorSurf = wl_compositor_create_surface( a.compositor );
        int cursorRequests = 0;
        test.server.Run( [&]
        {
            test.seat->SetCursorRequestHandler( [&]( const SeatCursorRequest & ) { ++cursorRequests; } );
            test.seat->PointerEnter( a.serverSurface.get(), 0, 0 );
        } );
        REQUIRE( a.client.Roundtrip() >= 0 );
        REQUIRE( enterSerial != 0 );

        wl_pointer_set_cursor( a.pointer, enterSerial, cursorSurf, 2, 3 );
        wl_pointer_set_cursor( a.pointer, enterSerial, cursorSurf, 4, 5 );
        REQUIRE( a.client.Roundtrip() >= 0 );
        REQUIRE( cursorRequests == 2 );

        wl_subcompositor_get_subsurface( subcomp, cursorSurf, a.surface );
        REQUIRE( a.client.ProtocolError() == WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE );

        wl_subcompositor_destroy( subcomp );
        test.server.Run( [&] { subGlobal = nullptr; } );
    }

    SECTION( "set_cursor rejects surface with another role" )
    {
        SeatTest test;
        Rc<WaylandGlobal> subGlobal;
        test.server.Run( [&]
        {
            subGlobal = WaylandGlobal::Create<WlSubcompositor>( test.server.display.GetWlDisplay() );
        } );

        SeatTestClient a{ test };
        wl_subcompositor *subcomp = a.client.Bind<wl_subcompositor>( &wl_subcompositor_interface, 1 );
        wl_surface *child = wl_compositor_create_surface( a.compositor );
        wl_subcompositor_get_subsurface( subcomp, child, a.surface );

        wl_pointer_set_cursor( a.pointer, 1, child, 0, 0 );
        REQUIRE( a.client.ProtocolError() == WL_POINTER_ERROR_ROLE );

        wl_subcompositor_destroy( subcomp );
        test.server.Run( [&] { subGlobal = nullptr; } );
    }
}
