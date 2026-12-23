#pragma once

#include <Lilypad/Import/TextureImport.h>
#include <Lilypad/Utils/ObserverList.h>
#include <Lilypad/Utils/SmallVector.h>
#include <Lilypad/Wayland/Utils/WaylandDisplay.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>

namespace lilypad
{

    class WlBuffer;

    class IWlBufferObserver
    {
    public:
        virtual ~IWlBufferObserver() = default;
        virtual void OnBufferDestroyed( WlBuffer & ) {}
    };

    class WlBuffer final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_buffer, 1 );

        template <typename T>
        WlBuffer( WaylandResourceDesc desc, T attributes )
            : WaylandResource(desc)
            , m_texture{ this, std::move( attributes ) }
            , m_display{ GetDisplay() }
            , m_displayAlive{ m_display ? m_display->GetAliveToken() : nullptr }
        {
        }

        ~WlBuffer() override
        {
            NotifyDestroyed();
        }

        void OnResourceDestroyed() override
        {
            PrivateRc<WlBuffer> keepAlive{ this };
            NotifyDestroyed();
        }

        void AddObserver( IWlBufferObserver *observer )
        {
            m_observers.Add( observer );
        }

        void RemoveObserver( IWlBufferObserver *observer )
        {
            m_observers.Remove( observer );
        }

        u32 Release() override
        {
            // Mark release owed before dropping the refcount so we can't race with an already-sent release.
            m_releaseOwed = true;

            // Claim a private ref to forward to release
            // to avoid a race here.
            PrivateRc<WlBuffer> buffer = this;
            u32 refCount = WaylandResource::Release();
            if (!refCount)
            {
                EmitRelease( std::move( buffer ) );
            }
            return refCount;
        }

        Rc<TextureImport> Texture()
        {
            return &m_texture;
        }

        const TextureImport &TextureRef() const
        {
            return m_texture;
        }

        TextureImport &TextureRef()
        {
            return m_texture;
        }

    private:
        void EmitRelease( PrivateRc<WlBuffer> buffer )
        {
            if ( !m_displayAlive || !m_displayAlive->load( std::memory_order_acquire ) )
                return;

            // Resource teardown happens on the command thread, so hop over before sending release.
            if ( m_display->IsCommandThread() )
            {
                SendRelease();
            }
            else
            {
                m_display->Emit([ cBuffer = std::move( buffer ) ]()
                {
                    cBuffer->SendRelease();
                });
            }
        }

        void SendRelease()
        {
            // Skip if another reference was taken in the meantime, it will send release when dropped.
            if ( !IsAlive() || m_notifiedDestroyed || GetRefCount() != 0 )
                return;

            if ( m_releaseOwed.exchange( false ) )
            {
                log_debug(wayland, "Released buffer!" );
                wl_buffer_send_release( m_resource );
            }
        }

        void NotifyDestroyed()
        {
            if ( m_notifiedDestroyed )
                return;
            m_notifiedDestroyed = true;

            m_observers.Notify( [&]( IWlBufferObserver &observer )
            {
                observer.OnBufferDestroyed( *this );
            } );
            m_observers.Clear();
        }

        TextureImport m_texture;
        WaylandDisplay *m_display = nullptr;
        std::shared_ptr<std::atomic<bool>> m_displayAlive;
        std::atomic<bool> m_releaseOwed = false;
        ObserverList<IWlBufferObserver> m_observers;
        bool m_notifiedDestroyed = false;
    };

	inline const struct wl_buffer_interface WlBuffer::Implementation =
	{
        WL_PROTO_DESTROY(destroy),
	};

}
