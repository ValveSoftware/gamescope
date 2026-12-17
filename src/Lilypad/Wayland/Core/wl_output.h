#pragma once

#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/NonCopyable.h>
#include <Lilypad/Utils/ObserverList.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>

#include <algorithm>
#include <string>
#include <vector>
#include <wayland-server-protocol.h>

namespace lilypad
{

    class WaylandOutput;

    struct WaylandOutputMode
    {
        i32 width = 0;
        i32 height = 0;
        i32 refreshmHz = 0;

        bool operator==( const WaylandOutputMode & ) const = default;
    };

    class IWaylandOutputObserver
    {
    public:
        virtual ~IWaylandOutputObserver() = default;
        virtual void OnOutputDestroyed( WaylandOutput & ) {}
    };

    class WlOutput final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_output, 4 );

        WlOutput( WaylandResourceDesc desc, WaylandOutput *output );

        static WlOutput *TryFromResource( wl_resource *resource )
        {
            return WaylandResource::TryFromWlResource<WlOutput>( resource );
        }

        WaylandOutput *GetOutput() const { return m_output; }

        void SendGeometry();
        void SendMode();
        void SendScale();
        void SendName();
        bool SendDescription( bool allowEmpty = false );
        void SendDone();

        void OnResourceDestroyed() override;

    private:
        friend class WaylandOutput;

        WaylandOutput *m_output = nullptr;
    };

    inline const struct wl_output_interface WlOutput::Implementation =
    {
        WL_PROTO_DESTROY( release ),
    };

    class WaylandOutput : public NonCopyable
    {
    public:
        WaylandOutput( wl_display *display, std::string name, WaylandOutputMode mode )
            : m_name{ std::move( name ) }
            , m_mode{ mode }
            , m_global{ WaylandGlobal::Create<WlOutput>( display, this ) }
        {
        }

        ~WaylandOutput()
        {
            m_observers.Notify( [&]( IWaylandOutputObserver &observer )
            {
                observer.OnOutputDestroyed( *this );
            } );

            for ( WlOutput *resource : m_resources )
                resource->m_output = nullptr;
        }

        void AddObserver( IWaylandOutputObserver *observer )
        {
            m_observers.Add( observer );
        }

        void RemoveObserver( IWaylandOutputObserver *observer )
        {
            m_observers.Remove( observer );
        }

        WaylandGlobal *GetGlobal() const { return m_global.get(); }
        const std::string &GetName() const { return m_name; }
        const std::string &GetDescription() const { return m_description; }
        const WaylandOutputMode &GetMode() const { return m_mode; }
        i32 GetPhysWidth() const { return m_physWidth; }
        i32 GetPhysHeight() const { return m_physHeight; }

        void SetMode( WaylandOutputMode mode )
        {
            if ( m_mode == mode )
                return;

            m_mode = mode;
            for ( WlOutput *resource : m_resources )
            {
                resource->SendMode();
                resource->SendDone();
            }
        }

        void SetInfo( std::string description, i32 physWidth, i32 physHeight )
        {
            bool geometryChanged = m_physWidth != physWidth || m_physHeight != physHeight;
            bool descriptionChanged = m_description != description;
            if ( !geometryChanged && !descriptionChanged )
                return;

            m_physWidth = physWidth;
            m_physHeight = physHeight;
            m_description = std::move( description );
            for ( WlOutput *resource : m_resources )
            {
                bool sent = false;
                if ( geometryChanged )
                {
                    resource->SendGeometry();
                    sent = true;
                }
                if ( descriptionChanged && resource->SendDescription( true ) )
                    sent = true;
                if ( sent )
                    resource->SendDone();
            }
        }

    private:
        friend class WlOutput;

        std::string m_name;
        std::string m_description;
        WaylandOutputMode m_mode;
        i32 m_physWidth = 0;
        i32 m_physHeight = 0;

        std::vector<WlOutput *> m_resources;
        ObserverList<IWaylandOutputObserver> m_observers;
        Rc<WaylandGlobal> m_global;
    };

    inline WlOutput::WlOutput( WaylandResourceDesc desc, WaylandOutput *output )
        : WaylandResource{ desc }
        , m_output{ output }
    {
        m_output->m_resources.push_back( this );

        SendGeometry();
        SendMode();
        SendScale();
        SendName();
        SendDescription();
        SendDone();
    }

    inline void WlOutput::SendGeometry()
    {
        if ( !m_output || !IsAlive() )
            return;

        wl_output_send_geometry(
            m_resource,
            0,
            0,
            m_output->m_physWidth,
            m_output->m_physHeight,
            WL_OUTPUT_SUBPIXEL_UNKNOWN,
            "Unknown",
            "Unknown",
            WL_OUTPUT_TRANSFORM_NORMAL );
    }

    inline void WlOutput::SendMode()
    {
        if ( !m_output || !IsAlive() )
            return;

        wl_output_send_mode(
            m_resource,
            WL_OUTPUT_MODE_CURRENT,
            m_output->m_mode.width,
            m_output->m_mode.height,
            m_output->m_mode.refreshmHz );
    }

    inline void WlOutput::SendScale()
    {
        if ( !IsAlive() )
            return;

        if ( m_version >= WL_OUTPUT_SCALE_SINCE_VERSION )
            wl_output_send_scale( m_resource, 1 );
    }

    inline void WlOutput::SendName()
    {
        if ( !m_output || !IsAlive() )
            return;

        if ( m_version >= WL_OUTPUT_NAME_SINCE_VERSION )
            wl_output_send_name( m_resource, m_output->m_name.c_str() );
    }

    inline bool WlOutput::SendDescription( bool allowEmpty )
    {
        if ( !m_output || !IsAlive() )
            return false;

        if ( m_version >= WL_OUTPUT_DESCRIPTION_SINCE_VERSION && ( allowEmpty || !m_output->m_description.empty() ) )
        {
            wl_output_send_description( m_resource, m_output->m_description.c_str() );
            return true;
        }
        return false;
    }

    inline void WlOutput::SendDone()
    {
        if ( !IsAlive() )
            return;

        if ( m_version >= WL_OUTPUT_DONE_SINCE_VERSION )
            wl_output_send_done( m_resource );
    }

    inline void WlOutput::OnResourceDestroyed()
    {
        if ( m_output )
        {
            std::erase( m_output->m_resources, this );
            m_output = nullptr;
        }
    }

}
