#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/Core/wl_seat.h>
#include <Lilypad/Wayland/Core/wl_shm.h>
#include <Lilypad/Wayland/WP/zwp_pointer_constraints_v1.h>

#include <pointer-constraints-unstable-v1-client-protocol.h>
#include <sys/mman.h>
#include <unistd.h>

using namespace lilypad;

namespace
{
    constexpr int32_t k_nPoolSize = 256 * 256 * 4;

    class ConstraintsTestShmFormats final : public RcObjectOverridable, public IShmFormatProvider
    {
    public:
        RC_FORWARD( RcObjectOverridable )

        const ShmFormatSet &GetSupportedShmFormats() const override
        {
            return m_formats;
        }

        ShmFormatSet m_formats = { DRM_FORMAT_ARGB8888 };
    };

    struct ConstraintEvents
    {
        int lockedCount = 0;
        int unlockedCount = 0;
        int confinedCount = 0;
        int unconfinedCount = 0;
    };

    const zwp_locked_pointer_v1_listener s_LockedListener =
    {
        .locked = []( void *data, zwp_locked_pointer_v1 * )
        {
            ++static_cast<ConstraintEvents *>( data )->lockedCount;
        },
        .unlocked = []( void *data, zwp_locked_pointer_v1 * )
        {
            ++static_cast<ConstraintEvents *>( data )->unlockedCount;
        },
    };

    const zwp_confined_pointer_v1_listener s_ConfinedListener =
    {
        .confined = []( void *data, zwp_confined_pointer_v1 * )
        {
            ++static_cast<ConstraintEvents *>( data )->confinedCount;
        },
        .unconfined = []( void *data, zwp_confined_pointer_v1 * )
        {
            ++static_cast<ConstraintEvents *>( data )->unconfinedCount;
        },
    };

    struct ConstraintsObserver final : public IPointerConstraintsV1Observer, public IPointerConstraintV1Observer
    {
        void OnNewConstraint( PointerConstraintV1 &constraint ) override
        {
            constraints.push_back( &constraint );
            constraint.AddObserver( this );
        }

        void OnSetRegion( PointerConstraintV1 & ) override { ++setRegionCount; }

        void OnDestroy( PointerConstraintV1 &constraint ) override
        {
            ++destroyCount;
            if ( deactivateInDestroy )
                constraint.SendDeactivated();
            if ( readHintInDestroy )
                hintAtDestroy = constraint.GetCurrent().cursorHint;
        }

        std::vector<PointerConstraintV1 *> constraints;
        int setRegionCount = 0;
        int destroyCount = 0;
        bool deactivateInDestroy = false;
        bool readHintInDestroy = false;
        PointerConstraintCursorHint hintAtDestroy;
    };

    struct PointerConstraintsTestFixture
    {
        WaylandTestDisplay server;
        lilypad::Rc<WaylandGlobal> compositorGlobal;
        lilypad::Rc<WaylandGlobal> shmGlobal;
        std::unique_ptr<Seat> seat;
        std::unique_ptr<PointerConstraintsV1> manager;
        ConstraintsObserver observer;

        WaylandTestClient client{ server };
        wl_compositor *compositor = nullptr;
        wl_shm *shm = nullptr;
        wl_seat *wlSeat = nullptr;
        wl_pointer *pointer = nullptr;
        zwp_pointer_constraints_v1 *constraints = nullptr;
        int nFd = -1;

        PointerConstraintsTestFixture()
        {
            server.Run( [this]
            {
                server.display.LinkShmFormatProvider( new ConstraintsTestShmFormats );
                compositorGlobal = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
                shmGlobal = WaylandGlobal::Create<WlShm>( server.display.GetWlDisplay() );
                seat = std::make_unique<Seat>( &server.display, "seat0" );
                manager = std::make_unique<PointerConstraintsV1>( &server.display );
                manager->AddObserver( &observer );
            } );

            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
            shm = client.Bind<wl_shm>( &wl_shm_interface, 1 );
            wlSeat = client.Bind<wl_seat>( &wl_seat_interface, WlSeat::Version );
            pointer = wl_seat_get_pointer( wlSeat );
            constraints = client.Bind<zwp_pointer_constraints_v1>( &zwp_pointer_constraints_v1_interface, 1 );

            nFd = memfd_create( "lilypad-test-constraints", MFD_CLOEXEC );
            REQUIRE( nFd >= 0 );
            REQUIRE( ftruncate( nFd, k_nPoolSize ) == 0 );
        }

        ~PointerConstraintsTestFixture()
        {
            close( nFd );
            server.Run( [this]
            {
                manager.reset();
                seat.reset();
                compositorGlobal = nullptr;
                shmGlobal = nullptr;
                server.display.LinkShmFormatProvider( nullptr );
            } );
        }

        wl_buffer *CreateShmBuffer( int32_t width, int32_t height )
        {
            wl_shm_pool *pool = wl_shm_create_pool( shm, nFd, k_nPoolSize );
            wl_buffer *buf = wl_shm_pool_create_buffer( pool, 0, width, height, width * 4, WL_SHM_FORMAT_ARGB8888 );
            wl_shm_pool_destroy( pool );
            return buf;
        }
    };
}

TEST_CASE( "zwp_pointer_constraints_v1 locks, confines, and intersects effective regions", "[wayland_pointer_constraints]" )
{
    PointerConstraintsTestFixture test;

    wl_surface *surf = wl_compositor_create_surface( test.compositor );
    wl_buffer *buf = test.CreateShmBuffer( 100, 80 );
    wl_region *inputReg = wl_compositor_create_region( test.compositor );
    wl_region_add( inputReg, 0, 0, 90, 70 );
    wl_surface_set_input_region( surf, inputReg );
    wl_surface_attach( surf, buf, 0, 0 );
    wl_surface_commit( surf );
    wl_region_destroy( inputReg );

    wl_region *cRegion = wl_compositor_create_region( test.compositor );
    wl_region_add( cRegion, 10, 20, 100, 100 );

    zwp_locked_pointer_v1 *locked = zwp_pointer_constraints_v1_lock_pointer(
        test.constraints,
        surf,
        test.pointer,
        cRegion,
        ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT );
    wl_region_destroy( cRegion );

    ConstraintEvents events;
    zwp_locked_pointer_v1_add_listener( locked, &s_LockedListener, &events );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( test.observer.constraints.size() == 1 );

    Rc<WlSurface> surfObj = test.client.ServerObject<WlSurface>( surf );
    Rc<ZwpLockedPointerV1> lockObj = test.client.ServerObject<ZwpLockedPointerV1>( locked );

    bool containsInside = false;
    bool containsClippedByInput = true;
    PointerConstraintV1 *lookup = nullptr;
    test.server.Run( [&]
    {
        lookup = test.manager->ConstraintForSurface( surfObj.get(), test.seat.get() );
        const Region &eff = lockObj->GetEffectiveRegion();
        containsInside = eff.ContainsPoint( 50, 50 );
        containsClippedByInput = eff.ContainsPoint( 95, 50 );
        lockObj->SendActivated();
        lockObj->SendActivated();
    } );
    REQUIRE( lookup == lockObj.get() );
    REQUIRE( containsInside );
    REQUIRE( !containsClippedByInput );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( events.lockedCount == 1 );
    REQUIRE( events.unlockedCount == 0 );

    // Explicitly empty wl_region yields an empty effective region until reset to null.
    wl_region *emptyReg = wl_compositor_create_region( test.compositor );
    zwp_locked_pointer_v1_set_region( locked, emptyReg );
    wl_region_destroy( emptyReg );
    wl_surface_commit( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    bool emptyRegionIsEmpty = false;
    test.server.Run( [&] { emptyRegionIsEmpty = lockObj->GetEffectiveRegion().IsEmpty(); } );
    REQUIRE( emptyRegionIsEmpty );

    zwp_locked_pointer_v1_set_region( locked, nullptr );
    wl_surface_commit( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    bool nullRegionRestoresInput = false;
    test.server.Run( [&] { nullRegionRestoresInput = lockObj->GetEffectiveRegion().ContainsPoint( 50, 50 ); } );
    REQUIRE( nullRegionRestoresInput );

    wl_region *newReg = wl_compositor_create_region( test.compositor );
    wl_region_add( newReg, 0, 0, 30, 30 );
    zwp_locked_pointer_v1_set_region( locked, newReg );
    zwp_locked_pointer_v1_set_cursor_position_hint( locked, wl_fixed_from_double( 12.5 ), wl_fixed_from_double( 24.25 ) );
    wl_region_destroy( newReg );
    REQUIRE( test.client.Roundtrip() >= 0 );

    PointerConstraintCursorHint hintBeforeCommit;
    test.server.Run( [&]
    {
        hintBeforeCommit = lockObj->GetCurrent().cursorHint;
        containsInside = lockObj->GetEffectiveRegion().ContainsPoint( 50, 50 );
    } );
    REQUIRE( !hintBeforeCommit.enabled );
    REQUIRE( containsInside );
    REQUIRE( test.observer.setRegionCount == 2 );

    wl_surface_commit( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );
    PointerConstraintCursorHint hintAfterCommit;
    test.server.Run( [&]
    {
        hintAfterCommit = lockObj->GetCurrent().cursorHint;
        containsInside = lockObj->GetEffectiveRegion().ContainsPoint( 50, 50 );
    } );
    REQUIRE( hintAfterCommit.enabled );
    REQUIRE( hintAfterCommit.x == 12.5 );
    REQUIRE( hintAfterCommit.y == 24.25 );
    REQUIRE( !containsInside );
    REQUIRE( test.observer.setRegionCount == 3 );

    test.server.Run( [&]
    {
        lockObj->SendDeactivated();
        lockObj->SendDeactivated();
    } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( events.unlockedCount == 1 );

    zwp_locked_pointer_v1_destroy( locked );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( test.observer.destroyCount == 1 );

    zwp_confined_pointer_v1 *confined = zwp_pointer_constraints_v1_confine_pointer(
        test.constraints,
        surf,
        test.pointer,
        nullptr,
        ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT );
    ConstraintEvents confinedEvents;
    zwp_confined_pointer_v1_add_listener( confined, &s_ConfinedListener, &confinedEvents );
    REQUIRE( test.client.Roundtrip() >= 0 );

    Rc<ZwpConfinedPointerV1> confObj = test.client.ServerObject<ZwpConfinedPointerV1>( confined );
    test.server.Run( [&]
    {
        confObj->SendActivated();
        confObj->SendDeactivated();
        confObj = nullptr;
        lockObj = nullptr;
        surfObj = nullptr;
    } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( confinedEvents.confinedCount == 1 );
    REQUIRE( confinedEvents.unconfinedCount == 1 );

    zwp_confined_pointer_v1_destroy( confined );
    wl_surface_destroy( surf );
    wl_buffer_destroy( buf );
}

TEST_CASE( "zwp_pointer_constraints_v1 enforces oneshot deactivation and already_constrained error", "[wayland_pointer_constraints]" )
{
    SECTION( "oneshot becomes inert on deactivation without re-entrant double destroy" )
    {
        PointerConstraintsTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        zwp_confined_pointer_v1 *confined = zwp_pointer_constraints_v1_confine_pointer(
            test.constraints,
            surf,
            test.pointer,
            nullptr,
            ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT );
        ConstraintEvents ev;
        zwp_confined_pointer_v1_add_listener( confined, &s_ConfinedListener, &ev );
        REQUIRE( test.client.Roundtrip() >= 0 );

        Rc<WlSurface> surfObj = test.client.ServerObject<WlSurface>( surf );
        Rc<ZwpConfinedPointerV1> confObj = test.client.ServerObject<ZwpConfinedPointerV1>( confined );

        test.server.Run( [&]
        {
            test.observer.deactivateInDestroy = true;
            confObj->SendActivated();
            confObj->SendDeactivated();
        } );
        REQUIRE( test.client.Roundtrip() >= 0 );
        REQUIRE( ev.confinedCount == 1 );
        REQUIRE( ev.unconfinedCount == 1 );
        REQUIRE( test.observer.destroyCount == 1 );

        bool inert = false;
        PointerConstraintV1 *lookup = nullptr;
        test.server.Run( [&]
        {
            inert = confObj->IsInert();
            lookup = test.manager->ConstraintForSurface( surfObj.get(), test.seat.get() );
            confObj = nullptr;
            surfObj = nullptr;
        } );
        REQUIRE( inert );
        REQUIRE( lookup == nullptr );

        zwp_locked_pointer_v1 *second = zwp_pointer_constraints_v1_lock_pointer(
            test.constraints, surf, test.pointer, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT );
        REQUIRE( test.client.Roundtrip() >= 0 );
        zwp_locked_pointer_v1_destroy( second );
        zwp_confined_pointer_v1_destroy( confined );
        wl_surface_destroy( surf );
    }

    SECTION( "duplicate constraint on same surface and seat fails" )
    {
        PointerConstraintsTestFixture test;
        wl_surface *surf = wl_compositor_create_surface( test.compositor );
        zwp_pointer_constraints_v1_lock_pointer(
            test.constraints, surf, test.pointer, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT );
        zwp_pointer_constraints_v1_confine_pointer(
            test.constraints, surf, test.pointer, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT );
        REQUIRE( test.client.ProtocolError() == ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED );
    }
}

TEST_CASE( "zwp_pointer_constraints_v1 cleans up across surface, seat, and manager teardown", "[wayland_pointer_constraints]" )
{
    PointerConstraintsTestFixture test;
    wl_surface *surf = wl_compositor_create_surface( test.compositor );
    zwp_locked_pointer_v1 *locked = zwp_pointer_constraints_v1_lock_pointer(
        test.constraints, surf, test.pointer, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT );
    zwp_locked_pointer_v1_set_cursor_position_hint( locked, wl_fixed_from_double( 7.0 ), wl_fixed_from_double( 9.0 ) );
    wl_surface_commit( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );

    Rc<ZwpLockedPointerV1> lockObj = test.client.ServerObject<ZwpLockedPointerV1>( locked );
    test.server.Run( [&] { test.observer.readHintInDestroy = true; } );

    wl_surface_destroy( surf );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( test.observer.destroyCount == 1 );
    REQUIRE( test.observer.hintAtDestroy.enabled );
    REQUIRE( test.observer.hintAtDestroy.x == 7.0 );
    REQUIRE( test.observer.hintAtDestroy.y == 9.0 );

    test.server.Run( [&] { lockObj = nullptr; } );
    zwp_locked_pointer_v1_destroy( locked );

    wl_surface *surf2 = wl_compositor_create_surface( test.compositor );
    zwp_confined_pointer_v1 *conf2 = zwp_pointer_constraints_v1_confine_pointer(
        test.constraints, surf2, test.pointer, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT );
    REQUIRE( test.client.Roundtrip() >= 0 );
    test.server.Run( [&]
    {
        test.seat.reset();
        test.manager.reset();
    } );
    REQUIRE( test.observer.destroyCount == 2 );
    zwp_confined_pointer_v1_destroy( conf2 );
    wl_surface_destroy( surf2 );
    REQUIRE( test.client.Roundtrip() >= 0 );
}
