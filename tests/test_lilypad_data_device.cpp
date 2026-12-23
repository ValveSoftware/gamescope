#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/Core/wl_data_device.h>
#include <Lilypad/Wayland/Core/wl_seat.h>

#include <cerrno>
#include <fcntl.h>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace lilypad;

namespace
{

    std::string ReadPipeAndClose( int fd )
    {
        std::string result;
        char buf[256];
        for ( ;; )
        {
            ssize_t n = read( fd, buf, sizeof( buf ) );
            if ( n > 0 )
            {
                result.append( buf, static_cast<size_t>( n ) );
            }
            else if ( n == 0 )
            {
                break;
            }
            else if ( errno != EINTR )
            {
                break;
            }
        }
        close( fd );
        return result;
    }

    struct ClientSourceTracker
    {
        std::string payload;
        std::vector<std::string> requestedMimes;
        int sendCount = 0;
        int cancelledCount = 0;
        std::string acceptedMime;
        bool hasAccepted = false;
    };

    const wl_data_source_listener s_DataSourceListener =
    {
        .target = []( void *data, wl_data_source *, const char *mimeType )
        {
            auto *tracker = static_cast<ClientSourceTracker *>( data );
            tracker->hasAccepted = true;
            tracker->acceptedMime = mimeType ? mimeType : "";
        },
        .send = []( void *data, wl_data_source *, const char *mimeType, int32_t fd )
        {
            auto *tracker = static_cast<ClientSourceTracker *>( data );
            tracker->requestedMimes.emplace_back( mimeType ? mimeType : "" );
            ++tracker->sendCount;

            size_t offset = 0;
            while ( offset < tracker->payload.size() )
            {
                ssize_t n = write(
                    fd,
                    tracker->payload.data() + offset,
                    tracker->payload.size() - offset );
                if ( n > 0 )
                {
                    offset += static_cast<size_t>( n );
                }
                else if ( errno != EINTR )
                {
                    break;
                }
            }
            close( fd );
        },
        .cancelled = []( void *data, wl_data_source * )
        {
            auto *tracker = static_cast<ClientSourceTracker *>( data );
            ++tracker->cancelledCount;
        },
        .dnd_drop_performed = []( void *, wl_data_source * ) {},
        .dnd_finished = []( void *, wl_data_source * ) {},
        .action = []( void *, wl_data_source *, uint32_t ) {},
    };

    struct ClientOfferTracker
    {
        wl_data_offer *proxy = nullptr;
        std::vector<std::string> mimeTypes;
    };

    const wl_data_offer_listener s_DataOfferListener =
    {
        .offer = []( void *data, wl_data_offer *, const char *mimeType )
        {
            auto *offer = static_cast<ClientOfferTracker *>( data );
            if ( mimeType )
                offer->mimeTypes.emplace_back( mimeType );
        },
        .source_actions = []( void *, wl_data_offer *, uint32_t ) {},
        .action = []( void *, wl_data_offer *, uint32_t ) {},
    };

    struct ClientDeviceTracker
    {
        std::vector<std::unique_ptr<ClientOfferTracker>> offers;
        std::vector<wl_data_offer *> selections;

        ~ClientDeviceTracker()
        {
            for ( const std::unique_ptr<ClientOfferTracker> &offer : offers )
            {
                if ( offer->proxy )
                    wl_data_offer_destroy( offer->proxy );
            }
        }

        ClientOfferTracker *FindOffer( wl_data_offer *proxy ) const
        {
            for ( const std::unique_ptr<ClientOfferTracker> &offer : offers )
            {
                if ( offer->proxy == proxy )
                    return offer.get();
            }
            return nullptr;
        }
    };

    const wl_data_device_listener s_DataDeviceListener =
    {
        .data_offer = []( void *data, wl_data_device *, wl_data_offer *id )
        {
            auto *tracker = static_cast<ClientDeviceTracker *>( data );
            auto entry = std::make_unique<ClientOfferTracker>();
            entry->proxy = id;
            wl_data_offer_add_listener( id, &s_DataOfferListener, entry.get() );
            tracker->offers.push_back( std::move( entry ) );
        },
        .enter = []( void *, wl_data_device *, uint32_t, wl_surface *, wl_fixed_t, wl_fixed_t, wl_data_offer * ) {},
        .leave = []( void *, wl_data_device * ) {},
        .motion = []( void *, wl_data_device *, uint32_t, wl_fixed_t, wl_fixed_t ) {},
        .drop = []( void *, wl_data_device * ) {},
        .selection = []( void *data, wl_data_device *, wl_data_offer *id )
        {
            auto *tracker = static_cast<ClientDeviceTracker *>( data );
            tracker->selections.push_back( id );
        },
    };

    const wl_keyboard_listener s_KeyboardSerialListener =
    {
        .keymap = []( void *, wl_keyboard *, uint32_t, int32_t fd, uint32_t )
        {
            if ( fd >= 0 )
                close( fd );
        },
        .enter = []( void *data, wl_keyboard *, uint32_t serial, wl_surface *, wl_array * )
        {
            *static_cast<uint32_t *>( data ) = serial;
        },
        .leave = []( void *, wl_keyboard *, uint32_t, wl_surface * ) {},
        .key = []( void *data, wl_keyboard *, uint32_t serial, uint32_t, uint32_t, uint32_t )
        {
            *static_cast<uint32_t *>( data ) = serial;
        },
        .modifiers = []( void *data, wl_keyboard *, uint32_t serial, uint32_t, uint32_t, uint32_t, uint32_t )
        {
            *static_cast<uint32_t *>( data ) = serial;
        },
        .repeat_info = []( void *, wl_keyboard *, int32_t, int32_t ) {},
    };

    struct CustomCompositorDataSource final : public DataSource
    {
        std::string payload;
        std::vector<std::string> requestedMimes;
        int acceptCalls = 0;
        std::string lastAcceptedMime;
        int cancelCalls = 0;

        void Accept( u32 serial, const char *mimeType ) override
        {
            DataSource::Accept( serial, mimeType );
            ++acceptCalls;
            lastAcceptedMime = mimeType ? mimeType : "";
        }

        void Send( const char *mimeType, int32_t fd ) override
        {
            requestedMimes.emplace_back( mimeType ? mimeType : "" );
            if ( fd >= 0 )
            {
                size_t offset = 0;
                while ( offset < payload.size() )
                {
                    ssize_t n = write(
                        fd,
                        payload.data() + offset,
                        payload.size() - offset );
                    if ( n > 0 )
                        offset += static_cast<size_t>( n );
                    else if ( errno != EINTR )
                        break;
                }
                close( fd );
            }
        }

        void Cancel() override
        {
            ++cancelCalls;
        }
    };

    struct DataDeviceTestFixture
    {
        WaylandTestDisplay server;
        lilypad::Rc<WaylandGlobal> compositorGlobal;
        std::unique_ptr<Seat> seat;
        std::unique_ptr<DataDeviceManager> manager;

        DataDeviceTestFixture()
        {
            server.Run( [this]
            {
                compositorGlobal = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
                seat = std::make_unique<Seat>( &server.display, "seat0" );
                manager = std::make_unique<DataDeviceManager>( &server.display );
            } );
        }

        ~DataDeviceTestFixture()
        {
            server.Run( [this]
            {
                manager.reset();
                seat.reset();
                compositorGlobal = nullptr;
            } );
        }
    };

    struct DataDeviceClient
    {
        WaylandTestClient client;
        wl_compositor *compositor = nullptr;
        wl_seat *seat = nullptr;
        wl_keyboard *keyboard = nullptr;
        wl_pointer *pointer = nullptr;
        wl_data_device_manager *ddm = nullptr;
        wl_data_device *dataDevice = nullptr;
        wl_surface *surface = nullptr;
        Rc<WlSurface> serverSurface;
        uint32_t lastSerial = 0;
        ClientDeviceTracker deviceTracker;

        DataDeviceClient( DataDeviceTestFixture &test, bool bindDevice = true )
            : client{ test.server }
        {
            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
            seat = client.Bind<wl_seat>( &wl_seat_interface, WlSeat::Version );
            keyboard = wl_seat_get_keyboard( seat );
            wl_keyboard_add_listener( keyboard, &s_KeyboardSerialListener, &lastSerial );
            pointer = wl_seat_get_pointer( seat );
            ddm = client.Bind<wl_data_device_manager>(
                &wl_data_device_manager_interface, WlDataDeviceManager::Version );
            if ( bindDevice )
            {
                dataDevice = wl_data_device_manager_get_data_device( ddm, seat );
                wl_data_device_add_listener( dataDevice, &s_DataDeviceListener, &deviceTracker );
            }
            surface = wl_compositor_create_surface( compositor );
            serverSurface = client.ServerObject<WlSurface>( surface );
        }

        ~DataDeviceClient()
        {
            if ( dataDevice )
                wl_data_device_release( dataDevice );
            if ( ddm )
                wl_data_device_manager_destroy( ddm );
        }
    };

}

TEST_CASE( "wl_data_device_manager transfers clipboard selection across clients", "[wayland_data_device]" )
{
    DataDeviceTestFixture test;
    DataDeviceClient a{ test };
    DataDeviceClient b{ test, false };
    REQUIRE( a.client.Roundtrip() >= 0 );

    test.server.Run( [&] { test.seat->KeyboardEnter( a.serverSurface.get() ); } );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( a.lastSerial != 0 );

    ClientSourceTracker srcTrackerA;
    srcTrackerA.payload = "lilypad-clipboard-data";
    wl_data_source *srcA = wl_data_device_manager_create_data_source( a.ddm );
    wl_data_source_add_listener( srcA, &s_DataSourceListener, &srcTrackerA );
    wl_data_source_offer( srcA, "text/plain;charset=utf-8" );
    wl_data_source_offer( srcA, "text/plain" );
    wl_data_source_offer( srcA, "text/plain" );
    wl_data_device_set_selection( a.dataDevice, srcA, a.lastSerial );
    REQUIRE( a.client.Roundtrip() >= 0 );

    test.server.Run( [&] { test.seat->KeyboardEnter( b.serverSurface.get() ); } );
    b.dataDevice = wl_data_device_manager_get_data_device( b.ddm, b.seat );
    wl_data_device_add_listener( b.dataDevice, &s_DataDeviceListener, &b.deviceTracker );
    REQUIRE( b.client.Roundtrip() >= 0 );

    REQUIRE( b.deviceTracker.selections.size() == 1 );
    wl_data_offer *offerProxy = b.deviceTracker.selections.back();
    REQUIRE( offerProxy != nullptr );
    ClientOfferTracker *offer = b.deviceTracker.FindOffer( offerProxy );
    REQUIRE( offer != nullptr );
    REQUIRE( offer->mimeTypes == std::vector<std::string>{ "text/plain;charset=utf-8", "text/plain" } );

    int pipeFds[2]{ -1, -1 };
    REQUIRE( pipe2( pipeFds, O_CLOEXEC ) == 0 );
    wl_data_offer_receive( offerProxy, "text/plain", pipeFds[1] );
    close( pipeFds[1] );
    REQUIRE( b.client.Roundtrip() >= 0 );
    REQUIRE( a.client.Roundtrip() >= 0 );

    std::string received = ReadPipeAndClose( pipeFds[0] );
    REQUIRE( received == "lilypad-clipboard-data" );
    REQUIRE( srcTrackerA.sendCount == 1 );
    REQUIRE( srcTrackerA.requestedMimes == std::vector<std::string>{ "text/plain" } );
    REQUIRE( srcTrackerA.cancelledCount == 0 );

    wl_data_source_destroy( srcA );
}

TEST_CASE( "wl_data_device validates serials and replaces or clears selections", "[wayland_data_device]" )
{
    DataDeviceTestFixture test;
    DataDeviceClient a{ test };
    DataDeviceClient b{ test };
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( b.client.Roundtrip() >= 0 );

    test.server.Run( [&] { test.seat->KeyboardEnter( a.serverSurface.get() ); } );
    REQUIRE( a.client.Roundtrip() >= 0 );
    uint32_t serialA1 = a.lastSerial;

    test.server.Run( [&] { test.seat->KeyboardEnter( b.serverSurface.get() ); } );
    REQUIRE( b.client.Roundtrip() >= 0 );
    uint32_t serialB = b.lastSerial;
    REQUIRE( serialA1 < serialB );

    ClientSourceTracker trackerB;
    trackerB.payload = "from-b";
    wl_data_source *srcB = wl_data_device_manager_create_data_source( b.ddm );
    wl_data_source_add_listener( srcB, &s_DataSourceListener, &trackerB );
    wl_data_source_offer( srcB, "text/plain" );
    wl_data_device_set_selection( b.dataDevice, srcB, serialB );
    REQUIRE( b.client.Roundtrip() >= 0 );
    REQUIRE( b.deviceTracker.selections.size() == 2 );
    wl_data_offer *offerB = b.deviceTracker.selections.back();
    REQUIRE( offerB != nullptr );

    ClientSourceTracker trackerBad;
    wl_data_source *srcBad = wl_data_device_manager_create_data_source( a.ddm );
    wl_data_source_add_listener( srcBad, &s_DataSourceListener, &trackerBad );
    wl_data_source_offer( srcBad, "text/plain" );
    wl_data_device_set_selection( a.dataDevice, srcBad, serialB + 100 );
    REQUIRE( a.client.Roundtrip() >= 0 );

    // Valid but superseded serialA1 (< serialB) is ignored too.
    wl_data_device_set_selection( a.dataDevice, srcBad, serialA1 );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( b.client.Roundtrip() >= 0 );
    REQUIRE( trackerB.cancelledCount == 0 );
    REQUIRE( b.deviceTracker.selections.size() == 2 );

    test.server.Run( [&] { test.seat->KeyboardEnter( a.serverSurface.get() ); } );
    REQUIRE( a.client.Roundtrip() >= 0 );
    uint32_t serialA2 = a.lastSerial;

    ClientSourceTracker trackerA;
    trackerA.payload = "from-a";
    wl_data_source *srcA = wl_data_device_manager_create_data_source( a.ddm );
    wl_data_source_add_listener( srcA, &s_DataSourceListener, &trackerA );
    wl_data_source_offer( srcA, "text/plain" );
    wl_data_device_set_selection( a.dataDevice, srcA, serialA2 );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( b.client.Roundtrip() >= 0 );
    REQUIRE( trackerB.cancelledCount == 1 );

    int inertPipe[2]{ -1, -1 };
    REQUIRE( pipe2( inertPipe, O_CLOEXEC ) == 0 );
    wl_data_offer_receive( offerB, "text/plain", inertPipe[1] );
    close( inertPipe[1] );
    REQUIRE( b.client.Roundtrip() >= 0 );
    REQUIRE( ReadPipeAndClose( inertPipe[0] ).empty() );
    REQUIRE( trackerB.sendCount == 0 );

    size_t prevSelections = a.deviceTracker.selections.size();
    wl_data_source_destroy( srcA );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( a.deviceTracker.selections.size() == prevSelections + 1 );
    REQUIRE( a.deviceTracker.selections.back() == nullptr );

    wl_data_source_destroy( srcBad );
    wl_data_source_destroy( srcB );
}

TEST_CASE( "DataDeviceManager supports compositor DataSource subclasses", "[wayland_data_device]" )
{
    DataDeviceTestFixture test;
    DataDeviceClient a{ test };
    REQUIRE( a.client.Roundtrip() >= 0 );

    Rc<CustomCompositorDataSource> custom = new CustomCompositorDataSource();
    custom->AddMimeType( "application/x-test" );
    custom->payload = "compositor-owned-payload";

    test.server.Run( [&]
    {
        test.seat->KeyboardEnter( a.serverSurface.get() );
        test.manager->SetSelection( test.seat.get(), custom.get() );
    } );

    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( a.deviceTracker.selections.size() == 2 );
    wl_data_offer *offer = a.deviceTracker.selections.back();
    REQUIRE( offer != nullptr );
    ClientOfferTracker *tracker = a.deviceTracker.FindOffer( offer );
    REQUIRE( tracker != nullptr );
    REQUIRE( tracker->mimeTypes == std::vector<std::string>{ "application/x-test" } );

    wl_data_offer_accept( offer, 1, "application/x-test" );
    int pipeFds[2]{ -1, -1 };
    REQUIRE( pipe2( pipeFds, O_CLOEXEC ) == 0 );
    wl_data_offer_receive( offer, "application/x-test", pipeFds[1] );
    close( pipeFds[1] );
    REQUIRE( a.client.Roundtrip() >= 0 );

    REQUIRE( ReadPipeAndClose( pipeFds[0] ) == "compositor-owned-payload" );
    REQUIRE( custom->acceptCalls == 1 );
    REQUIRE( custom->lastAcceptedMime == "application/x-test" );
    REQUIRE( custom->requestedMimes == std::vector<std::string>{ "application/x-test" } );

    DataSource *activeBeforeClear = nullptr;
    DataSource *activeAfterClear = nullptr;
    test.server.Run( [&]
    {
        activeBeforeClear = test.manager->GetSelection( test.seat.get() );
        test.manager->SetSelection( test.seat.get(), nullptr );
        activeAfterClear = test.manager->GetSelection( test.seat.get() );
    } );
    REQUIRE( activeBeforeClear == custom.get() );
    REQUIRE( activeAfterClear == nullptr );
    REQUIRE( custom->cancelCalls == 1 );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( a.deviceTracker.selections.back() == nullptr );
}

TEST_CASE( "wl_data_device protocol errors reject invalid requests and roles", "[wayland_data_device]" )
{
    SECTION( "wl_data_source.set_actions invalid mask and duplicate call" )
    {
        DataDeviceTestFixture test;
        DataDeviceClient a{ test };
        wl_data_source *src = wl_data_device_manager_create_data_source( a.ddm );
        wl_data_source_set_actions( src, 0x80u );
        REQUIRE( a.client.ProtocolError() == WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK );
        wl_data_source_destroy( src );

        DataDeviceTestFixture test2;
        DataDeviceClient b{ test2 };
        wl_data_source *src2 = wl_data_device_manager_create_data_source( b.ddm );
        wl_data_source_set_actions( src2, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY );
        wl_data_source_set_actions( src2, WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE );
        REQUIRE( b.client.ProtocolError() == WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK );
        wl_data_source_destroy( src2 );
    }

    SECTION( "selection offer rejects finish and set_actions" )
    {
        DataDeviceTestFixture test;
        DataDeviceClient a{ test };
        Rc<CustomCompositorDataSource> custom = new CustomCompositorDataSource();
        custom->AddMimeType( "text/plain" );

        test.server.Run( [&]
        {
            test.seat->KeyboardEnter( a.serverSurface.get() );
            test.manager->SetSelection( test.seat.get(), custom.get() );
        } );
        REQUIRE( a.client.Roundtrip() >= 0 );
        wl_data_offer *offer = a.deviceTracker.selections.back();
        REQUIRE( offer != nullptr );

        wl_data_offer_finish( offer );
        REQUIRE( a.client.ProtocolError() == WL_DATA_OFFER_ERROR_INVALID_FINISH );

        DataDeviceTestFixture test2;
        DataDeviceClient b{ test2 };
        test2.server.Run( [&]
        {
            test2.seat->KeyboardEnter( b.serverSurface.get() );
            test2.manager->SetSelection( test2.seat.get(), custom.get() );
        } );
        REQUIRE( b.client.Roundtrip() >= 0 );
        wl_data_offer *offer2 = b.deviceTracker.selections.back();
        REQUIRE( offer2 != nullptr );

        wl_data_offer_set_actions(
            offer2,
            WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
            WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY );
        REQUIRE( b.client.ProtocolError() == WL_DATA_OFFER_ERROR_INVALID_OFFER );
    }

    SECTION( "start_drag rejects surface with cursor role and prevents reuse" )
    {
        DataDeviceTestFixture test;
        DataDeviceClient a{ test };
        wl_surface *cursorSurf = wl_compositor_create_surface( a.compositor );
        wl_pointer_set_cursor( a.pointer, 1, cursorSurf, 0, 0 );
        REQUIRE( a.client.Roundtrip() >= 0 );

        wl_data_device_start_drag( a.dataDevice, nullptr, a.surface, cursorSurf, 1 );
        REQUIRE( a.client.ProtocolError() == WL_DATA_DEVICE_ERROR_ROLE );
        wl_surface_destroy( cursorSurf );
    }

    SECTION( "start_drag with invalid serial does not poison drag icon role" )
    {
        DataDeviceTestFixture test;
        DataDeviceClient a{ test };
        wl_surface *iconSurf = wl_compositor_create_surface( a.compositor );
        wl_data_device_start_drag( a.dataDevice, nullptr, a.surface, iconSurf, 99999 );
        REQUIRE( a.client.Roundtrip() >= 0 );

        // Unused icon surface may still receive cursor role afterward.
        wl_pointer_set_cursor( a.pointer, 1, iconSurf, 0, 0 );
        REQUIRE( a.client.Roundtrip() >= 0 );
        wl_surface_destroy( iconSurf );
    }

    SECTION( "set_selection rejects previously used wl_data_source" )
    {
        DataDeviceTestFixture test;
        DataDeviceClient a{ test };
        test.server.Run( [&] { test.seat->KeyboardEnter( a.serverSurface.get() ); } );
        REQUIRE( a.client.Roundtrip() >= 0 );

        ClientSourceTracker tracker1;
        wl_data_source *src1 = wl_data_device_manager_create_data_source( a.ddm );
        wl_data_source_add_listener( src1, &s_DataSourceListener, &tracker1 );
        wl_data_source_offer( src1, "text/plain" );
        wl_data_device_set_selection( a.dataDevice, src1, a.lastSerial );
        REQUIRE( a.client.Roundtrip() >= 0 );

        ClientSourceTracker tracker2;
        wl_data_source *src2 = wl_data_device_manager_create_data_source( a.ddm );
        wl_data_source_add_listener( src2, &s_DataSourceListener, &tracker2 );
        wl_data_source_offer( src2, "text/plain" );
        wl_data_device_set_selection( a.dataDevice, src2, a.lastSerial );
        REQUIRE( a.client.Roundtrip() >= 0 );

        wl_data_device_set_selection( a.dataDevice, src1, a.lastSerial );
        REQUIRE( a.client.ProtocolError() == WL_DATA_DEVICE_ERROR_USED_SOURCE );

        wl_data_source_destroy( src1 );
        wl_data_source_destroy( src2 );
    }
}

TEST_CASE( "wl_data_device cleans up safely across seat and manager teardown", "[wayland_data_device]" )
{
    DataDeviceTestFixture test;
    DataDeviceClient a{ test };
    Rc<CustomCompositorDataSource> custom = new CustomCompositorDataSource();
    custom->AddMimeType( "text/plain" );

    test.server.Run( [&]
    {
        test.seat->KeyboardEnter( a.serverSurface.get() );
        test.manager->SetSelection( test.seat.get(), custom.get() );
    } );
    REQUIRE( a.client.Roundtrip() >= 0 );

    test.server.Run( [&]
    {
        test.seat.reset();
        test.manager.reset();
    } );

    wl_data_source *lateSrc = wl_data_device_manager_create_data_source( a.ddm );
    wl_data_source_offer( lateSrc, "text/plain" );
    wl_data_device_set_selection( a.dataDevice, lateSrc, 1 );
    wl_data_source_destroy( lateSrc );
    REQUIRE( a.client.Roundtrip() >= 0 );
}

TEST_CASE( "DataDeviceManager keeps shared DataSource offers alive across seats", "[wayland_data_device]" )
{
    DataDeviceTestFixture test;
    std::unique_ptr<Seat> seat2;
    test.server.Run( [&] { seat2 = std::make_unique<Seat>( &test.server.display, "seat1" ); } );

    DataDeviceClient a{ test };
    WaylandTestClient clientB{ test.server };
    wl_compositor *compB = clientB.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
    wl_surface *surfB = wl_compositor_create_surface( compB );
    Rc<WlSurface> serverSurfB = clientB.ServerObject<WlSurface>( surfB );

    // Bind the second advertised wl_seat global directly from the registry.
    struct SeatLookup
    {
        wl_display *display = nullptr;
        uint32_t secondSeatName = 0;
        uint32_t seen = 0;
    } lookup;
    wl_registry *reg = wl_display_get_registry( clientB.display );
    const wl_registry_listener regListener =
    {
        .global = []( void *data, wl_registry *, uint32_t name, const char *iface, uint32_t )
        {
            if ( std::string_view{ iface } == "wl_seat" )
            {
                auto *s = static_cast<SeatLookup *>( data );
                if ( ++s->seen == 2 )
                    s->secondSeatName = name;
            }
        },
        .global_remove = []( void *, wl_registry *, uint32_t ) {},
    };
    wl_registry_add_listener( reg, &regListener, &lookup );
    REQUIRE( clientB.Roundtrip() >= 0 );
    REQUIRE( lookup.secondSeatName != 0 );

    auto *wlSeat2 = static_cast<wl_seat *>(
        wl_registry_bind( reg, lookup.secondSeatName, &wl_seat_interface, WlSeat::Version ) );
    wl_data_device_manager *ddmB = clientB.Bind<wl_data_device_manager>(
        &wl_data_device_manager_interface, WlDataDeviceManager::Version );
    wl_data_device *dev2 = wl_data_device_manager_get_data_device( ddmB, wlSeat2 );
    ClientDeviceTracker tracker2;
    wl_data_device_add_listener( dev2, &s_DataDeviceListener, &tracker2 );
    REQUIRE( clientB.Roundtrip() >= 0 );

    Rc<CustomCompositorDataSource> shared = new CustomCompositorDataSource();
    shared->AddMimeType( "text/plain" );
    shared->payload = "shared-multi-seat";

    test.server.Run( [&]
    {
        test.seat->KeyboardEnter( a.serverSurface.get() );
        seat2->KeyboardEnter( serverSurfB.get() );
        test.manager->SetSelection( test.seat.get(), shared.get() );
        test.manager->SetSelection( seat2.get(), shared.get() );
    } );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( clientB.Roundtrip() >= 0 );

    wl_data_offer *offerSeat2 = tracker2.selections.back();
    REQUIRE( offerSeat2 != nullptr );

    // Clearing seat1 shouldn't cancel the shared source or invalidate seat2's offer.
    test.server.Run( [&] { test.manager->SetSelection( test.seat.get(), nullptr ); } );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( shared->cancelCalls == 0 );

    int pipeFds[2]{ -1, -1 };
    REQUIRE( pipe2( pipeFds, O_CLOEXEC ) == 0 );
    wl_data_offer_receive( offerSeat2, "text/plain", pipeFds[1] );
    close( pipeFds[1] );
    REQUIRE( clientB.Roundtrip() >= 0 );
    REQUIRE( ReadPipeAndClose( pipeFds[0] ) == "shared-multi-seat" );

    test.server.Run( [&]
    {
        test.manager->SetSelection( seat2.get(), nullptr );
        serverSurfB = nullptr;
    } );
    REQUIRE( shared->cancelCalls == 1 );

    wl_data_device_release( dev2 );
    wl_data_device_manager_destroy( ddmB );
    wl_seat_destroy( wlSeat2 );
    wl_registry_destroy( reg );
    wl_surface_destroy( surfB );
    wl_compositor_destroy( compB );
    test.server.Run( [&] { seat2.reset(); } );
}

TEST_CASE( "DataDeviceManager notifies observers on selection changes", "[wayland_data_device]" )
{
    DataDeviceTestFixture test;
    DataDeviceClient a{ test };
    REQUIRE( a.client.Roundtrip() >= 0 );

    struct Observer final : public IDataDeviceManagerObserver
    {
        std::vector<std::pair<Seat *, DataSource *>> events;
        void OnSelectionChanged( Seat &seat, DataSource *source ) override
        {
            events.emplace_back( &seat, source );
        }
    } observer;

    test.server.Run( [&]
    {
        test.manager->AddObserver( &observer );
        test.seat->KeyboardEnter( a.serverSurface.get() );
    } );
    REQUIRE( a.client.Roundtrip() >= 0 );

    ClientSourceTracker srcTracker;
    wl_data_source *src = wl_data_device_manager_create_data_source( a.ddm );
    wl_data_source_add_listener( src, &s_DataSourceListener, &srcTracker );
    wl_data_source_offer( src, "text/plain" );
    wl_data_device_set_selection( a.dataDevice, src, a.lastSerial );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( observer.events.size() == 1 );
    REQUIRE( observer.events[0].first == test.seat.get() );
    REQUIRE( observer.events[0].second != nullptr );

    wl_data_source_destroy( src );
    REQUIRE( a.client.Roundtrip() >= 0 );
    REQUIRE( observer.events.size() == 2 );
    REQUIRE( observer.events[1] == std::pair<Seat *, DataSource *>{ test.seat.get(), nullptr } );

    Rc<CustomCompositorDataSource> custom = new CustomCompositorDataSource();
    custom->AddMimeType( "text/plain" );
    test.server.Run( [&]
    {
        test.manager->SetSelection( test.seat.get(), custom.get() );
        test.manager->SetSelection( test.seat.get(), nullptr );
        test.manager->RemoveObserver( &observer );
    } );
    REQUIRE( observer.events.size() == 4 );
    REQUIRE( observer.events[2] == std::pair<Seat *, DataSource *>{ test.seat.get(), custom.get() } );
    REQUIRE( observer.events[3] == std::pair<Seat *, DataSource *>{ test.seat.get(), nullptr } );
}
