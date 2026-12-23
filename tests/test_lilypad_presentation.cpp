#include <catch2/catch_test_macros.hpp>

#include "lilypad_test_display.hpp"

#include <Lilypad/Wayland/Core/wl_compositor.h>
#include <Lilypad/Wayland/Core/wl_subcompositor.h>
#include <Lilypad/Wayland/WP/wp_presentation.h>

#include "presentation-time-client-protocol.h"

using namespace lilypad;

namespace
{
    struct FeedbackState
    {
        bool presented = false;
        bool discarded = false;
        uint64_t tvSec = 0;
        uint32_t tvNsec = 0;
        uint32_t refresh = 0;
        uint64_t seq = 0;
        uint32_t flags = 0;
    };

    const wp_presentation_feedback_listener s_FeedbackListener =
    {
        .sync_output = []( void *, struct wp_presentation_feedback *, wl_output * ) {},
        .presented = []( void *data, struct wp_presentation_feedback *, uint32_t tv_sec_hi, uint32_t tv_sec_lo,
                         uint32_t tv_nsec, uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo, uint32_t flags )
        {
            FeedbackState *state = static_cast<FeedbackState *>( data );
            state->presented = true;
            state->tvSec = ( uint64_t( tv_sec_hi ) << 32 ) | tv_sec_lo;
            state->tvNsec = tv_nsec;
            state->refresh = refresh;
            state->seq = ( uint64_t( seq_hi ) << 32 ) | seq_lo;
            state->flags = flags;
        },
        .discarded = []( void *data, struct wp_presentation_feedback * )
        {
            static_cast<FeedbackState *>( data )->discarded = true;
        },
    };

    struct PresentationTest
    {
        WaylandTestDisplay server;
        lilypad::Rc<WaylandGlobal> compositorGlobal;
        lilypad::Rc<WaylandGlobal> subcompositorGlobal;
        lilypad::Rc<WaylandGlobal> presentationGlobal;
        WaylandTestClient client{ server };
        wl_compositor *compositor = nullptr;
        wl_subcompositor *subcompositor = nullptr;
        wp_presentation *presentation = nullptr;
        uint32_t clockId = 0xffffffffu;

        PresentationTest()
        {
            server.Run( [this]
            {
                compositorGlobal = WaylandGlobal::Create<WlCompositor>( server.display.GetWlDisplay() );
                subcompositorGlobal = WaylandGlobal::Create<WlSubcompositor>( server.display.GetWlDisplay() );
                presentationGlobal = WaylandGlobal::Create<WpPresentation>( server.display.GetWlDisplay() );
            } );
            compositor = client.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
            subcompositor = client.Bind<wl_subcompositor>( &wl_subcompositor_interface, WlSubcompositor::Version );
            presentation = client.Bind<wp_presentation>( &wp_presentation_interface, WpPresentation::Version );

            static const wp_presentation_listener s_PresListener =
            {
                .clock_id = []( void *data, wp_presentation *, uint32_t clk_id )
                {
                    *static_cast<uint32_t *>( data ) = clk_id;
                },
            };
            wp_presentation_add_listener( presentation, &s_PresListener, &clockId );
            REQUIRE( client.Roundtrip() >= 0 );
        }

        ~PresentationTest()
        {
            server.Run( [this]
            {
                compositorGlobal = nullptr;
                subcompositorGlobal = nullptr;
                presentationGlobal = nullptr;
            } );
        }
    };
}

TEST_CASE( "wp_presentation advertises its clock and delivers presented or discarded", "[wayland_presentation]" )
{
    PresentationTest test;
    REQUIRE( test.clockId == uint32_t( CLOCK_MONOTONIC ) );

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    lilypad::Rc<WlSurface> surfaceObj = test.client.ServerObject<WlSurface>( surface );

    struct wp_presentation_feedback *fb1 = wp_presentation_feedback( test.presentation, surface );
    FeedbackState state1;
    wp_presentation_feedback_add_listener( fb1, &s_FeedbackListener, &state1 );
    wl_surface_commit( surface );

    struct wp_presentation_feedback *fb2 = wp_presentation_feedback( test.presentation, surface );
    FeedbackState state2;
    wp_presentation_feedback_add_listener( fb2, &s_FeedbackListener, &state2 );
    wl_surface_commit( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );

    std::vector<Rc<WpPresentationFeedback>> feedbacks;
    test.server.Run( [&] { feedbacks = surfaceObj->TakePresentationFeedbacks(); } );
    REQUIRE( feedbacks.size() == 2 );
    REQUIRE( !state1.presented );
    REQUIRE( !state2.discarded );

    constexpr uint64_t k_tvSec = 0x100000042ull;
    constexpr uint32_t k_tvNsec = 123456789u;
    constexpr uint32_t k_refresh = 16666666u;
    constexpr uint64_t k_seq = 0x200000007ull;
    constexpr uint32_t k_flags = WP_PRESENTATION_FEEDBACK_KIND_VSYNC | WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK;

    test.server.Run( [&]
    {
        feedbacks[0]->SendPresented( k_tvSec, k_tvNsec, k_refresh, k_seq, k_flags );
        // Second delivery after destruction must be a safe no-op.
        feedbacks[0]->SendDiscarded();
        feedbacks[1]->SendDiscarded();
        feedbacks.clear();
        surfaceObj = nullptr;
    } );
    REQUIRE( test.client.Roundtrip() >= 0 );

    REQUIRE( state1.presented );
    REQUIRE( !state1.discarded );
    REQUIRE( state1.tvSec == k_tvSec );
    REQUIRE( state1.tvNsec == k_tvNsec );
    REQUIRE( state1.refresh == k_refresh );
    REQUIRE( state1.seq == k_seq );
    REQUIRE( state1.flags == k_flags );

    REQUIRE( !state2.presented );
    REQUIRE( state2.discarded );
}

TEST_CASE( "wp_presentation_feedback discards on surface destroy and ignores dead clients", "[wayland_presentation]" )
{
    PresentationTest test;

    wl_surface *surface = wl_compositor_create_surface( test.compositor );
    struct wp_presentation_feedback *pending = wp_presentation_feedback( test.presentation, surface );
    FeedbackState pendingState;
    wp_presentation_feedback_add_listener( pending, &s_FeedbackListener, &pendingState );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( !pendingState.discarded );

    wl_surface_destroy( surface );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( pendingState.discarded );

    // A feedback object whose client disconnects before SendPresented is a safe no-op.
    std::vector<Rc<WpPresentationFeedback>> detached;
    {
        WaylandTestClient transientClient{ test.server };
        wl_compositor *comp = transientClient.Bind<wl_compositor>( &wl_compositor_interface, WlCompositor::Version );
        wp_presentation *pres = transientClient.Bind<wp_presentation>( &wp_presentation_interface, WpPresentation::Version );
        wl_surface *surf = wl_compositor_create_surface( comp );
        lilypad::Rc<WlSurface> surfObj = transientClient.ServerObject<WlSurface>( surf );
        wp_presentation_feedback( pres, surf );
        wl_surface_commit( surf );
        REQUIRE( transientClient.Roundtrip() >= 0 );

        test.server.Run( [&]
        {
            detached = surfObj->TakePresentationFeedbacks();
            surfObj = nullptr;
        } );
        REQUIRE( detached.size() == 1 );
    }

    bool bAlive = true;
    test.server.Run( [&]
    {
        bAlive = detached[0]->IsAlive();
        detached[0]->SendPresented( 1, 2, 3, 4, 0 );
        detached.clear();
    } );
    REQUIRE( !bAlive );
}

TEST_CASE( "synchronized wl_subsurface carries wp_presentation_feedback with cached commits", "[wayland_presentation]" )
{
    PresentationTest test;

    wl_surface *parent = wl_compositor_create_surface( test.compositor );
    wl_surface *child = wl_compositor_create_surface( test.compositor );
    wl_subsurface *sub = wl_subcompositor_get_subsurface( test.subcompositor, child, parent );

    lilypad::Rc<WlSurface> childObj = test.client.ServerObject<WlSurface>( child );

    struct wp_presentation_feedback *fb = wp_presentation_feedback( test.presentation, child );
    FeedbackState state;
    wp_presentation_feedback_add_listener( fb, &s_FeedbackListener, &state );
    wl_surface_commit( child );
    REQUIRE( test.client.Roundtrip() >= 0 );

    std::vector<Rc<WpPresentationFeedback>> taken;
    test.server.Run( [&] { taken = childObj->TakePresentationFeedbacks(); } );
    REQUIRE( taken.empty() );

    wl_surface_commit( parent );
    REQUIRE( test.client.Roundtrip() >= 0 );

    test.server.Run( [&] { taken = childObj->TakePresentationFeedbacks(); } );
    REQUIRE( taken.size() == 1 );
    test.server.Run( [&]
    {
        taken[0]->SendPresented( 10, 20, 30, 40, 0 );
        taken.clear();
    } );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( state.presented );
    REQUIRE( state.tvSec == 10 );

    struct wp_presentation_feedback *cachedFb = wp_presentation_feedback( test.presentation, child );
    FeedbackState cachedState;
    wp_presentation_feedback_add_listener( cachedFb, &s_FeedbackListener, &cachedState );
    wl_surface_commit( child );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( !cachedState.discarded );

    wl_surface_destroy( parent );
    REQUIRE( test.client.Roundtrip() >= 0 );
    REQUIRE( cachedState.discarded );

    wl_subsurface_destroy( sub );
    wl_surface_destroy( child );
    test.server.Run( [&] { childObj = nullptr; } );
}
