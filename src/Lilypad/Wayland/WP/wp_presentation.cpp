#include <Lilypad/Wayland/WP/wp_presentation.h>
#include <Lilypad/Wayland/Core/wl_surface.h>

namespace lilypad
{

    void WpPresentation::wire_feedback( wl_resource *surface_resource, u32 id )
    {
        WlSurface *surface = WaylandResource::FromWlResource<WlSurface>( surface_resource );
        if ( !surface )
            return;

        if ( WpPresentationFeedback *feedback = WaylandResource::Create<WpPresentationFeedback>( GetClient(), m_version, id ) )
            surface->AddPendingPresentationFeedback( feedback );
    }

}
