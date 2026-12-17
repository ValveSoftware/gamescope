#pragma once

#include <Lilypad/Wayland/Core/wl_surface.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>
#include <Lilypad/Wayland/Utils/WaylandRole.h>

#include <optional>
#include <vector>

namespace lilypad
{

    class WlSubsurface final : public WaylandResource, public IWaylandSurfaceRole, public IWlSurfaceObserver
    {
    public:
        static constexpr const char *k_RoleName = "wl_subsurface";

        WL_PROTO_DEFINE( wl_subsurface, 1 );
        WlSubsurface( WaylandResourceDesc desc, WlSurface *surface, WlSurface *parent );
        ~WlSubsurface() override;

        static WlSubsurface *TryFromSurface( WlSurface *surface );
        static const WlSubsurface *TryFromSurface( const WlSurface *surface );

        void OnResourceDestroyed() override;
        bool OnClientCommit() override;
        void OnCommit() override {}
        void OnSurfaceDestroyed() override;
        void OnSurfaceDestroyed( WlSurface &surface ) override;

        void wire_set_position( i32 x, i32 y );
        void wire_place_above( wl_resource *sibling_resource );
        void wire_place_below( wl_resource *sibling_resource );
        void wire_set_sync();
        void wire_set_desync();

        WlSurface *GetSurface() const { return m_surface; }
        WlSurface *GetParent() const { return m_parent; }
        i32 GetX() const { return m_x; }
        i32 GetY() const { return m_y; }
        i32 GetPendingX() const { return m_pendingX; }
        i32 GetPendingY() const { return m_pendingY; }
        bool IsSynchronized() const { return m_synchronized; }
        bool IsEffectivelySynchronized() const;
        bool IsLinked() const { return m_surface != nullptr && m_parent != nullptr; }
        bool IsLinkedTo( const WlSurface *parent ) const { return m_surface != nullptr && m_parent == parent; }

        void SetCurrentPosition( i32 x, i32 y )
        {
            m_x = x;
            m_y = y;
        }

        void OnParentCommit();

    private:
        void UnlinkParent();
        void Unlink();
        void FlushCachedCommits();
        void FlushDesyncedChildren();
        bool PlaceRelative( wl_resource *sibling_resource, bool above );

        WlSurface *m_surface = nullptr;
        WlSurface *m_parent = nullptr;
        i32 m_pendingX = 0;
        i32 m_pendingY = 0;
        i32 m_x = 0;
        i32 m_y = 0;
        bool m_synchronized = true;
        std::optional<WlSurfacePendingState> m_cachedCommit;
    };

    inline const struct wl_subsurface_interface WlSubsurface::Implementation =
    {
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( WlSubsurface, set_position ),
        WL_PROTO_WIRE( WlSubsurface, place_above ),
        WL_PROTO_WIRE( WlSubsurface, place_below ),
        WL_PROTO_WIRE( WlSubsurface, set_sync ),
        WL_PROTO_WIRE( WlSubsurface, set_desync ),
    };


    class WlSubcompositor final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_subcompositor, 1 );
        WL_PROTO_DEFAULT_CONSTRUCTOR();

        void wire_get_subsurface( u32 id, wl_resource *surface_resource, wl_resource *parent_resource );
    };

    inline const struct wl_subcompositor_interface WlSubcompositor::Implementation =
    {
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( WlSubcompositor, get_subsurface ),
    };

}
