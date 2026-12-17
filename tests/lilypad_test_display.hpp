#pragma once

#include <catch2/catch_test_macros.hpp>

#include <Lilypad/Core/Pch.h>
#include <Lilypad/Wayland/Utils/WaylandDisplay.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <wayland-client.h>

struct WaylandTestDisplay;

struct WaylandTestClient
{
    WaylandTestDisplay &server;
    // Cleared on the Wayland thread when the server destroys the client.
    wl_client *serverClient = nullptr;
    wl_listener serverClientDestroyed = {};
    wl_display *display = nullptr;

    WaylandTestClient( WaylandTestDisplay &server );
    ~WaylandTestClient();

    int Roundtrip()
    {
        return wl_display_roundtrip( display );
    }

    template <typename T>
    T *Bind( const wl_interface *interface, uint32_t version )
    {
        struct Lookup
        {
            const wl_interface *interface;
            uint32_t name = 0;
            uint32_t version = 0;
        } lookup{ interface };

        static const wl_registry_listener s_listener =
        {
            .global = []( void *data, wl_registry *, uint32_t name, const char *interface, uint32_t version )
            {
                Lookup *lookup = static_cast<Lookup *>( data );
                if ( !strcmp( interface, lookup->interface->name ) )
                {
                    lookup->name = name;
                    lookup->version = version;
                }
            },
            .global_remove = []( void *, wl_registry *, uint32_t ) {},
        };

        wl_registry *registry = wl_display_get_registry( display );
        wl_registry_add_listener( registry, &s_listener, &lookup );
        REQUIRE( Roundtrip() >= 0 );
        REQUIRE( lookup.name != 0 );
        REQUIRE( lookup.version >= version );

        T *proxy = static_cast<T *>( wl_registry_bind( registry, lookup.name, interface, version ) );
        wl_registry_destroy( registry );
        REQUIRE( proxy != nullptr );
        return proxy;
    }

    template <typename T, typename Proxy>
    lilypad::Rc<T> ServerObject( Proxy *proxy );

    int ProtocolError()
    {
        if ( Roundtrip() >= 0 )
            return -1;

        return static_cast<int>( wl_display_get_protocol_error( display, nullptr, nullptr ) );
    }
};

struct WaylandTestDisplay
{
    lilypad::WaylandDisplay display;
    lilypad::Waiter<> waiter;
    std::atomic<bool> running = { true };
    std::thread pollThread;

    WaylandTestDisplay()
    {
        waiter.AddWaitable( &display );
        pollThread = std::thread{ [this]
        {
            while ( running )
                waiter.PollEvents();
        } };
    }

    ~WaylandTestDisplay()
    {
        running = false;
        waiter.Nudge();
        pollThread.join();
        waiter.RemoveWaitable( &display );

        display.EmitAndWait( [this] { display.Destroy(); } );
    }

    // Runs on the Wayland thread, so don't call Catch2 REQUIRE inside func.
    void Run( std::function<void()> func )
    {
        display.EmitAndWait( std::move( func ) );
    }
};

inline WaylandTestClient::WaylandTestClient( WaylandTestDisplay &server )
    : server{ server }
{
    int fds[2];
    REQUIRE( socketpair( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds ) == 0 );

    serverClientDestroyed.notify = []( wl_listener *listener, void * )
    {
        WaylandTestClient *self = wl_container_of( listener, self, serverClientDestroyed );
        self->serverClient = nullptr;
    };
    server.Run( [&]
    {
        serverClient = wl_client_create( server.display.GetWlDisplay(), fds[0] );
        if ( serverClient )
            wl_client_add_destroy_listener( serverClient, &serverClientDestroyed );
    } );
    bool bCreated = false;
    server.Run( [&] { bCreated = serverClient != nullptr; } );
    REQUIRE( bCreated );

    display = wl_display_connect_to_fd( fds[1] );
    REQUIRE( display != nullptr );
}

inline WaylandTestClient::~WaylandTestClient()
{
    wl_display_disconnect( display );

    // Wait for the poll thread to observe the disconnect and tear down the client.
    bool bGone = false;
    while ( !bGone )
    {
        server.Run( [&] { bGone = serverClient == nullptr; } );
        if ( !bGone )
            std::this_thread::yield();
    }
}

template <typename T, typename Proxy>
lilypad::Rc<T> WaylandTestClient::ServerObject( Proxy *proxy )
{
    REQUIRE( Roundtrip() >= 0 );

    lilypad::Rc<T> object;
    server.Run( [&]
    {
        wl_resource *resource = wl_client_get_object( serverClient, wl_proxy_get_id( reinterpret_cast<wl_proxy *>( proxy ) ) );
        object = lilypad::WaylandResource::FromWlResource<T>( resource );
    } );
    REQUIRE( object != nullptr );
    return object;
}
