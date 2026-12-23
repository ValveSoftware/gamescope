#pragma once

#include <Lilypad/Wayland/Utils/WaylandProtocol.h>

#include <time.h>
#include <presentation-time-protocol.h>

namespace lilypad
{

    class WpPresentationFeedback final : public WaylandResource
    {
    public:
        static constexpr uint32_t Version = 1;
        static constexpr const struct wl_interface *Interface = &wp_presentation_feedback_interface;
        WL_PROTO_DEFAULT_CONSTRUCTOR();

        void SendPresented( u64 tvSec, u32 tvNsec, u32 refreshNsec, u64 seq, u32 flags, wl_resource *syncOutput = nullptr )
        {
            if ( !IsAlive() )
                return;

            if ( syncOutput )
                wp_presentation_feedback_send_sync_output( m_resource, syncOutput );

            wp_presentation_feedback_send_presented(
                m_resource,
                static_cast<u32>( tvSec >> 32 ),
                static_cast<u32>( tvSec & 0xffffffffu ),
                tvNsec,
                refreshNsec,
                static_cast<u32>( seq >> 32 ),
                static_cast<u32>( seq & 0xffffffffu ),
                flags );
            DestroyResource();
        }

        void SendDiscarded()
        {
            if ( !IsAlive() )
                return;

            wp_presentation_feedback_send_discarded( m_resource );
            DestroyResource();
        }
    };


    class WpPresentation final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wp_presentation, 1 );

        WpPresentation( WaylandResourceDesc desc, clockid_t clockId = CLOCK_MONOTONIC )
            : WaylandResource{ desc }
        {
            wp_presentation_send_clock_id( m_resource, static_cast<u32>( clockId ) );
        }

        void wire_feedback( wl_resource *surface_resource, u32 id );
    };

    inline const struct wp_presentation_interface WpPresentation::Implementation =
    {
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( WpPresentation, feedback ),
    };

}
