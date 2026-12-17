#pragma once

#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/NonCopyable.h>
#include <Lilypad/Utils/ObserverList.h>
#include <Lilypad/Wayland/Core/wl_output.h>
#include <Lilypad/Wayland/Core/wl_surface.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>
#include <Lilypad/Wayland/Utils/WaylandRole.h>
#include <Lilypad/Wayland/XDG/xdg_shell.h>

#include <functional>
#include <string>
#include <vector>
#define namespace _namespace
#include <wlr-layer-shell-unstable-v1-protocol.h>
#undef namespace

namespace lilypad
{

    class WlrLayerShellV1;
    class ZwlrLayerShellV1;
    class WlrLayerSurfaceV1;

    struct LayerSurfaceMargin
    {
        i32 top = 0;
        i32 right = 0;
        i32 bottom = 0;
        i32 left = 0;

        bool operator==( const LayerSurfaceMargin & ) const = default;
    };

    struct LayerSurfaceState
    {
        u32 anchor = 0;
        i32 exclusiveZone = 0;
        LayerSurfaceMargin margin;
        zwlr_layer_surface_v1_keyboard_interactivity keyboardInteractivity =
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
        u32 desiredWidth = 0;
        u32 desiredHeight = 0;
        zwlr_layer_shell_v1_layer layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
        u32 configureWidth = 0;
        u32 configureHeight = 0;
        u32 configureSerial = 0;
    };

    class IWlrLayerSurfaceV1Observer
    {
    public:
        virtual ~IWlrLayerSurfaceV1Observer() = default;
        virtual void OnMap( WlrLayerSurfaceV1 & ) {}
        virtual void OnUnmap( WlrLayerSurfaceV1 & ) {}
        virtual void OnCommit( WlrLayerSurfaceV1 & ) {}
        virtual void OnNewPopup( WlrLayerSurfaceV1 &, XdgPopup & ) {}
        virtual void OnDestroy( WlrLayerSurfaceV1 & ) {}
    };

    class IWlrLayerShellV1Observer
    {
    public:
        virtual ~IWlrLayerShellV1Observer() = default;
        virtual void OnNewLayerSurface( WlrLayerSurfaceV1 & ) {}
    };

    class WlrLayerSurfaceV1 final
        : public WaylandResource
        , public IWaylandSurfaceRole
        , public IWaylandOutputObserver
        , public IXdgPopupParent
    {
    public:
        static constexpr const char *k_RoleName = "zwlr_layer_surface_v1";
        WL_PROTO_DEFINE( zwlr_layer_surface_v1, 4 );

        WlrLayerSurfaceV1(
            WaylandResourceDesc desc,
            WlSurface *surface,
            WaylandOutput *output,
            zwlr_layer_shell_v1_layer layer,
            std::string ns );
        ~WlrLayerSurfaceV1() override;

        static WlrLayerSurfaceV1 *TryFromResource( wl_resource *resource );
        static WlrLayerSurfaceV1 *TryFromSurface( WlSurface *surface );

        void OnResourceDestroyed() override;
        bool OnClientCommit() override;
        void OnCommit() override;
        void OnSurfaceDestroyed() override;
        void OnOutputDestroyed( WaylandOutput &output ) override;

        WlSurface *GetPopupParentSurface() const override { return m_surface; }
        XdgBox GetPopupParentGeometry() const override;
        void AddPopup( XdgPopup *popup ) override;
        void RemovePopup( XdgPopup *popup ) override;
        XdgPopup *GetTopmostPopup() const override;

        void AddObserver( IWlrLayerSurfaceV1Observer *observer );
        void RemoveObserver( IWlrLayerSurfaceV1Observer *observer );

        void wire_set_size( u32 width, u32 height );
        void wire_set_anchor( u32 anchor );
        void wire_set_exclusive_zone( i32 zone );
        void wire_set_margin( i32 top, i32 right, i32 bottom, i32 left );
        void wire_set_keyboard_interactivity( u32 interactivity );
        void wire_get_popup( wl_resource *popupResource );
        void wire_ack_configure( u32 serial );
        void wire_set_layer( u32 layer );

        u32 Configure( u32 width, u32 height );
        void SendClosed();

        WlSurface *GetSurface() const { return m_surface; }
        WaylandOutput *GetOutput() const { return m_output; }
        const std::string &GetNamespace() const { return m_namespace; }
        const LayerSurfaceState &GetPending() const { return m_pending; }
        const LayerSurfaceState &GetCurrent() const { return m_current; }
        const std::vector<XdgPopup *> &GetPopups() const { return m_popups; }

        bool IsInitialized() const { return m_initialized; }
        bool IsInitialCommit() const { return m_initialCommit; }
        bool IsConfigured() const { return m_configured; }
        bool IsMapped() const { return m_mapped; }
        bool IsClosed() const { return m_closed; }

        void ForEachPopupSurface( const std::function<void( WlSurface *, i32, i32 )> &fn ) const;
        WlSurface *PopupSurfaceAt( double sx, double sy, double *subX, double *subY ) const;
        WlSurface *SurfaceAt( double sx, double sy, double *subX, double *subY ) const;

    private:
        struct ConfigureEntry
        {
            u32 serial = 0;
            u32 width = 0;
            u32 height = 0;
        };

        void DismissPopups();
        void Unmap();
        void CleanupSurface();

        WlSurface *m_surface = nullptr;
        WaylandOutput *m_output = nullptr;
        std::string m_namespace;

        LayerSurfaceState m_pending;
        LayerSurfaceState m_current;

        bool m_initialized = false;
        bool m_initialCommit = false;
        bool m_configured = false;
        bool m_mapped = false;
        bool m_closed = false;
        bool m_cleanedUp = false;

        std::vector<ConfigureEntry> m_configureList;
        ConfigureEntry m_pendingConfigure;
        bool m_hasPendingConfigure = false;

        std::vector<XdgPopup *> m_popups;
        ObserverList<IWlrLayerSurfaceV1Observer> m_observers;
    };

    inline const struct zwlr_layer_surface_v1_interface WlrLayerSurfaceV1::Implementation =
    {
        WL_PROTO_WIRE( WlrLayerSurfaceV1, set_size ),
        WL_PROTO_WIRE( WlrLayerSurfaceV1, set_anchor ),
        WL_PROTO_WIRE( WlrLayerSurfaceV1, set_exclusive_zone ),
        WL_PROTO_WIRE( WlrLayerSurfaceV1, set_margin ),
        WL_PROTO_WIRE( WlrLayerSurfaceV1, set_keyboard_interactivity ),
        WL_PROTO_WIRE( WlrLayerSurfaceV1, get_popup ),
        WL_PROTO_WIRE( WlrLayerSurfaceV1, ack_configure ),
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( WlrLayerSurfaceV1, set_layer ),
    };

    class ZwlrLayerShellV1 final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( zwlr_layer_shell_v1, 4 );

        ZwlrLayerShellV1( WaylandResourceDesc desc, WlrLayerShellV1 *shell = nullptr );
        ~ZwlrLayerShellV1() override;

        void OnResourceDestroyed() override;

        void wire_get_layer_surface(
            u32 id,
            wl_resource *surfaceResource,
            wl_resource *outputResource,
            u32 layer,
            const char *ns );

    private:
        friend class WlrLayerShellV1;

        WlrLayerShellV1 *m_shell = nullptr;
    };

    inline const struct zwlr_layer_shell_v1_interface ZwlrLayerShellV1::Implementation =
    {
        WL_PROTO_WIRE( ZwlrLayerShellV1, get_layer_surface ),
        WL_PROTO_DESTROY( destroy ),
    };

    class WlrLayerShellV1 : public NonCopyable
    {
    public:
        explicit WlrLayerShellV1( WaylandDisplay *display );
        ~WlrLayerShellV1();

        void AddObserver( IWlrLayerShellV1Observer *observer );
        void RemoveObserver( IWlrLayerShellV1Observer *observer );

        WaylandGlobal *GetGlobal() const { return m_global.get(); }

    private:
        friend class ZwlrLayerShellV1;

        void NotifyNewLayerSurface( WlrLayerSurfaceV1 &surface );

        std::vector<ZwlrLayerShellV1 *> m_clients;
        ObserverList<IWlrLayerShellV1Observer> m_observers;
        Rc<WaylandGlobal> m_global;
    };

}
