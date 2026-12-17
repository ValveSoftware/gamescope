#pragma once

#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/NonCopyable.h>
#include <Lilypad/Utils/ObserverList.h>
#include <Lilypad/Wayland/Core/wl_output.h>
#include <Lilypad/Wayland/Core/wl_surface.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>
#include <Lilypad/Wayland/Utils/WaylandRole.h>

#include <functional>
#include <string>
#include <vector>
#include <xdg-shell-protocol.h>

namespace lilypad
{

    class XdgWmBase;
    class XdgPositioner;
    class XdgSurface;
    class XdgToplevel;
    class XdgPopup;
    class XdgShell;

    using XdgBox = SurfaceBox;

    enum XdgToplevelWmCapability : u32
    {
        XdgWmCapabilityWindowMenu = 1u << 0,
        XdgWmCapabilityMaximize   = 1u << 1,
        XdgWmCapabilityFullscreen = 1u << 2,
        XdgWmCapabilityMinimize   = 1u << 3,
        XdgWmCapabilityAll        = XdgWmCapabilityWindowMenu | XdgWmCapabilityMaximize |
                                    XdgWmCapabilityFullscreen | XdgWmCapabilityMinimize,
    };

    enum XdgToplevelTiledEdge : u32
    {
        XdgTiledLeft   = 1u << 0,
        XdgTiledRight  = 1u << 1,
        XdgTiledTop    = 1u << 2,
        XdgTiledBottom = 1u << 3,
    };

    class IXdgPopupParent
    {
    public:
        virtual ~IXdgPopupParent() = default;
        virtual WlSurface *GetPopupParentSurface() const = 0;
        virtual XdgBox GetPopupParentGeometry() const = 0;
        virtual void AddPopup( XdgPopup *popup ) = 0;
        virtual void RemovePopup( XdgPopup *popup ) = 0;
        virtual XdgPopup *GetTopmostPopup() const = 0;
    };

    struct XdgPositionerRules
    {
        i32 width = 0;
        i32 height = 0;
        XdgBox anchorRect;
        u32 anchor = XDG_POSITIONER_ANCHOR_NONE;
        u32 gravity = XDG_POSITIONER_GRAVITY_NONE;
        u32 constraintAdjustment = XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_NONE;
        i32 offsetX = 0;
        i32 offsetY = 0;
        bool reactive = false;
        bool hasSize = false;
        bool hasAnchorRect = false;
        i32 parentWidth = 0;
        i32 parentHeight = 0;
        bool hasParentConfigureSerial = false;
        u32 parentConfigureSerial = 0;

        bool IsComplete() const { return hasSize && hasAnchorRect; }
        XdgBox GetGeometry() const;
    };

    class XdgPositioner final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( xdg_positioner, 6 );
        WL_PROTO_DEFAULT_CONSTRUCTOR();

        static XdgPositioner *TryFromResource( wl_resource *resource );

        const XdgPositionerRules &GetRules() const { return m_rules; }

        void wire_set_size( i32 width, i32 height );
        void wire_set_anchor_rect( i32 x, i32 y, i32 width, i32 height );
        void wire_set_anchor( u32 anchor );
        void wire_set_gravity( u32 gravity );
        void wire_set_constraint_adjustment( u32 adjustment );
        void wire_set_offset( i32 x, i32 y );
        void wire_set_reactive();
        void wire_set_parent_size( i32 width, i32 height );
        void wire_set_parent_configure( u32 serial );

    private:
        XdgPositionerRules m_rules;
    };

    inline const struct xdg_positioner_interface XdgPositioner::Implementation =
    {
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( XdgPositioner, set_size ),
        WL_PROTO_WIRE( XdgPositioner, set_anchor_rect ),
        WL_PROTO_WIRE( XdgPositioner, set_anchor ),
        WL_PROTO_WIRE( XdgPositioner, set_gravity ),
        WL_PROTO_WIRE( XdgPositioner, set_constraint_adjustment ),
        WL_PROTO_WIRE( XdgPositioner, set_offset ),
        WL_PROTO_WIRE( XdgPositioner, set_reactive ),
        WL_PROTO_WIRE( XdgPositioner, set_parent_size ),
        WL_PROTO_WIRE( XdgPositioner, set_parent_configure ),
    };

    struct XdgToplevelConfigureState
    {
        i32 width = 0;
        i32 height = 0;
        bool maximized = false;
        bool fullscreen = false;
        bool resizing = false;
        bool activated = false;
        bool suspended = false;
        u32 tiled = 0;
        i32 boundsWidth = 0;
        i32 boundsHeight = 0;
        bool hasBounds = false;
        u32 wmCapabilities = 0;
        bool hasWmCapabilities = false;
    };

    struct XdgToplevelRequested
    {
        bool maximized = false;
        bool fullscreen = false;
        bool minimized = false;
        WaylandOutput *fullscreenOutput = nullptr;
    };

    struct XdgToplevelSizeLimits
    {
        i32 minWidth = 0;
        i32 minHeight = 0;
        i32 maxWidth = 0;
        i32 maxHeight = 0;
    };

    class IXdgToplevelObserver
    {
    public:
        virtual ~IXdgToplevelObserver() = default;
        virtual void OnRequestMaximize( XdgToplevel & ) {}
        virtual void OnRequestFullscreen( XdgToplevel & ) {}
        virtual void OnRequestMinimize( XdgToplevel & ) {}
        virtual void OnRequestMove( XdgToplevel &, wl_resource *, u32 ) {}
        virtual void OnRequestResize( XdgToplevel &, wl_resource *, u32, u32 ) {}
        virtual void OnRequestShowWindowMenu( XdgToplevel &, wl_resource *, u32, i32, i32 ) {}
        virtual void OnSetTitle( XdgToplevel & ) {}
        virtual void OnSetAppId( XdgToplevel & ) {}
        virtual void OnSetParent( XdgToplevel & ) {}
        virtual void OnDestroy( XdgToplevel & ) {}
    };

    class IXdgPopupObserver
    {
    public:
        virtual ~IXdgPopupObserver() = default;
        virtual void OnReposition( XdgPopup & ) {}
        virtual void OnRequestGrab( XdgPopup &, wl_resource *, u32 ) {}
        virtual void OnDestroy( XdgPopup & ) {}
    };

    class IXdgSurfaceObserver
    {
    public:
        virtual ~IXdgSurfaceObserver() = default;
        virtual void OnMap( XdgSurface & ) {}
        virtual void OnUnmap( XdgSurface & ) {}
        virtual void OnCommit( XdgSurface & ) {}
        virtual void OnDestroy( XdgSurface & ) {}
    };

    class IXdgShellObserver
    {
    public:
        virtual ~IXdgShellObserver() = default;
        virtual void OnNewToplevel( XdgToplevel & ) {}
        virtual void OnNewPopup( XdgPopup & ) {}
        virtual void OnPong( XdgWmBase &, u32 ) {}
    };

    class XdgToplevel final : public WaylandResource, public IWaylandOutputObserver
    {
    public:
        WL_PROTO_DEFINE( xdg_toplevel, 6 );

        XdgToplevel( WaylandResourceDesc desc, XdgSurface *base );
        ~XdgToplevel() override;

        static XdgToplevel *TryFromResource( wl_resource *resource );
        static XdgToplevel *TryFromSurface( WlSurface *surface );

        void OnResourceDestroyed() override;
        void OnOutputDestroyed( WaylandOutput &output ) override;

        void AddObserver( IXdgToplevelObserver *observer );
        void RemoveObserver( IXdgToplevelObserver *observer );

        void wire_destroy();
        void wire_set_parent( wl_resource *parentResource );
        void wire_set_title( const char *title );
        void wire_set_app_id( const char *appId );
        void wire_show_window_menu( wl_resource *seatResource, u32 serial, i32 x, i32 y );
        void wire_move( wl_resource *seatResource, u32 serial );
        void wire_resize( wl_resource *seatResource, u32 serial, u32 edges );
        void wire_set_max_size( i32 width, i32 height );
        void wire_set_min_size( i32 width, i32 height );
        void wire_set_maximized();
        void wire_unset_maximized();
        void wire_set_fullscreen( wl_resource *outputResource );
        void wire_unset_fullscreen();
        void wire_set_minimized();

        u32 SetSize( i32 width, i32 height );
        u32 SetMaximized( bool maximized );
        u32 SetFullscreen( bool fullscreen );
        u32 SetResizing( bool resizing );
        u32 SetActivated( bool activated );
        u32 SetTiled( u32 tiled );
        u32 SetSuspended( bool suspended );
        u32 SetBounds( i32 width, i32 height );
        u32 SetWmCapabilities( u32 capabilities );
        void SendClose();

        XdgSurface *GetBase() const { return m_base; }
        XdgToplevel *GetParent() const { return m_parent; }
        const std::vector<XdgToplevel *> &GetChildren() const { return m_children; }
        const std::string &GetTitle() const { return m_title; }
        const std::string &GetAppId() const { return m_appId; }
        const XdgToplevelRequested &GetRequested() const { return m_requested; }
        const XdgToplevelSizeLimits &GetPendingSizeLimits() const { return m_pendingLimits; }
        const XdgToplevelSizeLimits &GetCurrentSizeLimits() const { return m_currentLimits; }
        XdgToplevelConfigureState &GetScheduled() { return m_scheduled; }
        const XdgToplevelConfigureState &GetScheduled() const { return m_scheduled; }
        const XdgToplevelConfigureState &GetCurrentConfigure() const { return m_currentConfigure; }

    private:
        friend class XdgSurface;

        bool ValidateCommit();
        void CommitPendingState();
        void ApplyAckedConfigure( const XdgToplevelConfigureState &state );
        XdgToplevelConfigureState SendConfigureEvents();
        void StoreFullscreenRequested( bool fullscreen, WaylandOutput *output );
        void SetParentInternal( XdgToplevel *parent );
        void ClearChildren();
        void Reset();
        void UnlinkFromBase();

        XdgSurface *m_base = nullptr;
        XdgToplevel *m_parent = nullptr;
        std::vector<XdgToplevel *> m_children;
        std::string m_title;
        std::string m_appId;

        XdgToplevelRequested m_requested;
        XdgToplevelSizeLimits m_pendingLimits;
        XdgToplevelSizeLimits m_currentLimits;
        XdgToplevelConfigureState m_scheduled;
        XdgToplevelConfigureState m_currentConfigure;
        ObserverList<IXdgToplevelObserver> m_observers;
    };

    inline const struct xdg_toplevel_interface XdgToplevel::Implementation =
    {
        WL_PROTO_WIRE( XdgToplevel, destroy ),
        WL_PROTO_WIRE( XdgToplevel, set_parent ),
        WL_PROTO_WIRE( XdgToplevel, set_title ),
        WL_PROTO_WIRE( XdgToplevel, set_app_id ),
        WL_PROTO_WIRE( XdgToplevel, show_window_menu ),
        WL_PROTO_WIRE( XdgToplevel, move ),
        WL_PROTO_WIRE( XdgToplevel, resize ),
        WL_PROTO_WIRE( XdgToplevel, set_max_size ),
        WL_PROTO_WIRE( XdgToplevel, set_min_size ),
        WL_PROTO_WIRE( XdgToplevel, set_maximized ),
        WL_PROTO_WIRE( XdgToplevel, unset_maximized ),
        WL_PROTO_WIRE( XdgToplevel, set_fullscreen ),
        WL_PROTO_WIRE( XdgToplevel, unset_fullscreen ),
        WL_PROTO_WIRE( XdgToplevel, set_minimized ),
    };

    class XdgPopup final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( xdg_popup, 6 );

        XdgPopup( WaylandResourceDesc desc, XdgSurface *base, IXdgPopupParent *parent, const XdgPositionerRules &rules );
        ~XdgPopup() override;

        static XdgPopup *TryFromResource( wl_resource *resource );
        static XdgPopup *TryFromSurface( WlSurface *surface );

        void OnResourceDestroyed() override;

        void AddObserver( IXdgPopupObserver *observer );
        void RemoveObserver( IXdgPopupObserver *observer );

        bool SetParent( IXdgPopupParent *parent );
        void ClearParent();
        IXdgPopupParent *GetParent() const { return m_parent; }
        WlSurface *GetParentSurface() const { return m_parent ? m_parent->GetPopupParentSurface() : nullptr; }

        void wire_destroy();
        void wire_grab( wl_resource *seatResource, u32 serial );
        void wire_reposition( wl_resource *positionerResource, u32 token );

        void SendPopupDone();
        void GetPosition( double *sx, double *sy ) const;

        XdgSurface *GetBase() const { return m_base; }
        const XdgPositionerRules &GetRules() const { return m_rules; }
        const XdgBox &GetScheduledGeometry() const { return m_scheduledGeometry; }
        const XdgBox &GetCurrentGeometry() const { return m_currentGeometry; }
        bool GetCurrentReactive() const { return m_currentReactive; }
        bool WasGrabRequested() const { return m_grabRequested; }
        bool IsDismissed() const { return m_sentPopupDone; }

    private:
        friend class XdgSurface;

        struct ConfigureState
        {
            XdgBox geometry;
            bool reactive = false;
        };

        bool ValidateCommit();
        bool IsTopmostForGrab() const;
        void ApplyAckedConfigure( const ConfigureState &state );
        ConfigureState SendConfigureEvents();
        void Reset();
        void DismissChildren();
        void UnlinkFromBase();

        XdgSurface *m_base = nullptr;
        IXdgPopupParent *m_parent = nullptr;
        XdgPositionerRules m_rules;
        XdgBox m_scheduledGeometry;
        XdgBox m_currentGeometry;
        bool m_currentReactive = false;
        u32 m_repositionToken = 0;
        bool m_hasRepositionToken = false;
        bool m_grabRequested = false;
        bool m_sentPopupDone = false;
        ObserverList<IXdgPopupObserver> m_observers;
    };

    inline const struct xdg_popup_interface XdgPopup::Implementation =
    {
        WL_PROTO_WIRE( XdgPopup, destroy ),
        WL_PROTO_WIRE( XdgPopup, grab ),
        WL_PROTO_WIRE( XdgPopup, reposition ),
    };

    class XdgSurface final : public WaylandResource, public IWaylandSurfaceRole, public IXdgPopupParent
    {
    public:
        static constexpr const char *k_RoleName = "xdg_surface";
        WL_PROTO_DEFINE( xdg_surface, 6 );

        enum class Role
        {
            None,
            Toplevel,
            Popup,
        };

        XdgSurface( WaylandResourceDesc desc, XdgWmBase *wmBase, WlSurface *surface );
        ~XdgSurface() override;

        static XdgSurface *TryFromResource( wl_resource *resource );
        static XdgSurface *TryFromSurface( WlSurface *surface );

        void OnResourceDestroyed() override;
        bool OnClientCommit() override;
        void OnCommit() override;
        void OnSurfaceDestroyed() override;

        WlSurface *GetPopupParentSurface() const override { return m_surface; }
        XdgBox GetPopupParentGeometry() const override { return GetGeometry(); }
        void AddPopup( XdgPopup *popup ) override;
        void RemovePopup( XdgPopup *popup ) override;
        XdgPopup *GetTopmostPopup() const override;

        void AddObserver( IXdgSurfaceObserver *observer );
        void RemoveObserver( IXdgSurfaceObserver *observer );

        void wire_destroy();
        void wire_get_toplevel( u32 id );
        void wire_get_popup( u32 id, wl_resource *parentResource, wl_resource *positionerResource );
        void wire_set_window_geometry( i32 x, i32 y, i32 width, i32 height );
        void wire_ack_configure( u32 serial );

        u32 ScheduleConfigure();
        u32 SendConfigure();

        XdgWmBase *GetWmBase() const { return m_wmBase; }
        WlSurface *GetSurface() const { return m_surface; }
        Role GetRoleType() const { return m_roleType; }
        XdgToplevel *GetToplevel() const { return m_toplevel; }
        XdgPopup *GetPopup() const { return m_popup; }
        const std::vector<XdgPopup *> &GetPopups() const { return m_popups; }

        bool IsInitialized() const { return m_initialized; }
        bool IsInitialCommit() const { return m_initialCommit; }
        bool IsConfigured() const { return m_configured; }
        bool IsMapped() const { return m_mapped; }
        u32 GetConfigureSerial() const { return m_currentConfigure.serial; }
        XdgBox GetGeometry() const;

        void ForEachPopupSurface( const std::function<void( WlSurface *, i32, i32 )> &fn ) const;
        WlSurface *PopupSurfaceAt( double sx, double sy, double *subX, double *subY ) const;
        WlSurface *SurfaceAt( double sx, double sy, double *subX, double *subY ) const;

    private:
        friend class XdgWmBase;
        friend class XdgToplevel;
        friend class XdgPopup;

        struct Configure
        {
            u32 serial = 0;
            XdgToplevelConfigureState toplevel;
            XdgPopup::ConfigureState popup;
        };

        static void OnIdleConfigure( void *data );
        void CancelIdleConfigure();
        void DismissPopups();
        void UpdateGeometry();
        void Unmap();
        void CleanupSurface();
        wl_resource *GetWmBaseResource() const;

        void ForEachPopupSurfaceAt( i64 ox, i64 oy, const std::function<void( WlSurface *, i32, i32 )> &fn ) const;

        XdgWmBase *m_wmBase = nullptr;
        WlSurface *m_surface = nullptr;
        Role m_roleType = Role::None;
        XdgToplevel *m_toplevel = nullptr;
        XdgPopup *m_popup = nullptr;

        bool m_initialized = false;
        bool m_initialCommit = false;
        bool m_configured = false;
        bool m_mapped = false;
        bool m_cleanedUp = false;

        bool m_hasPendingGeometry = false;
        bool m_hasCurrentGeometry = false;
        XdgBox m_pendingGeometry;
        XdgBox m_currentGeometry;
        XdgBox m_geometry;

        wl_event_source *m_idleSource = nullptr;
        u32 m_scheduledSerial = 0;
        std::vector<Configure> m_configureList;
        Configure m_pendingConfigure;
        Configure m_currentConfigure;
        bool m_hasPendingConfigure = false;

        std::vector<XdgPopup *> m_popups;
        ObserverList<IXdgSurfaceObserver> m_observers;
    };

    inline const struct xdg_surface_interface XdgSurface::Implementation =
    {
        WL_PROTO_WIRE( XdgSurface, destroy ),
        WL_PROTO_WIRE( XdgSurface, get_toplevel ),
        WL_PROTO_WIRE( XdgSurface, get_popup ),
        WL_PROTO_WIRE( XdgSurface, set_window_geometry ),
        WL_PROTO_WIRE( XdgSurface, ack_configure ),
    };

    class XdgWmBase final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( xdg_wm_base, 6 );

        XdgWmBase( WaylandResourceDesc desc, XdgShell *shell = nullptr );
        ~XdgWmBase() override;

        static XdgWmBase *TryFromResource( wl_resource *resource );

        void OnResourceDestroyed() override;

        void wire_destroy();
        void wire_create_positioner( u32 id );
        void wire_get_xdg_surface( u32 id, wl_resource *surfaceResource );
        void wire_pong( u32 serial );

        u32 SendPing();
        XdgShell *GetShell() const { return m_shell; }
        const std::vector<XdgSurface *> &GetSurfaces() const { return m_surfaces; }

    private:
        friend class XdgShell;
        friend class XdgSurface;

        XdgShell *m_shell = nullptr;
        std::vector<XdgSurface *> m_surfaces;
    };

    inline const struct xdg_wm_base_interface XdgWmBase::Implementation =
    {
        WL_PROTO_WIRE( XdgWmBase, destroy ),
        WL_PROTO_WIRE( XdgWmBase, create_positioner ),
        WL_PROTO_WIRE( XdgWmBase, get_xdg_surface ),
        WL_PROTO_WIRE( XdgWmBase, pong ),
    };

    class XdgShell : public NonCopyable
    {
    public:
        explicit XdgShell( WaylandDisplay *display );
        ~XdgShell();

        void AddObserver( IXdgShellObserver *observer );
        void RemoveObserver( IXdgShellObserver *observer );

        WaylandGlobal *GetGlobal() const { return m_global.get(); }
        const std::vector<XdgWmBase *> &GetClients() const { return m_clients; }

    private:
        friend class XdgWmBase;
        friend class XdgSurface;

        void NotifyNewToplevel( XdgToplevel &toplevel );
        void NotifyNewPopup( XdgPopup &popup );
        void NotifyPong( XdgWmBase &wmBase, u32 serial );

        std::vector<XdgWmBase *> m_clients;
        ObserverList<IXdgShellObserver> m_observers;
        Rc<WaylandGlobal> m_global;
    };

}
