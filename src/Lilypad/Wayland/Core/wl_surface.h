#pragma once

#include <Lilypad/Wayland/Core/wl_buffer.h>
#include <Lilypad/Wayland/Core/wl_callback.h>
#include <Lilypad/Wayland/Core/wl_region.h>
#include <Lilypad/Wayland/Utils/WaylandRole.h>
#include <Lilypad/Wayland/WP/wp_presentation.h>
#include <Lilypad/Utils/ObserverList.h>
#include <Lilypad/Utils/Region.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <utility>
#include <vector>
#include <wayland-server-protocol.h>

namespace lilypad
{

    class WlSurface;
    class WlSubsurface;

    struct SurfaceBox
    {
        i32 x = 0;
        i32 y = 0;
        i32 width = 0;
        i32 height = 0;

        bool operator==( const SurfaceBox & ) const = default;
        bool IsEmpty() const { return width <= 0 || height <= 0; }
    };

    struct WlSubsurfaceEntry
    {
        PrivateRc<WaylandResource> ref;
        WlSubsurface *subsurface = nullptr;
        i32 x = 0;
        i32 y = 0;
    };

    class IWlSurfaceObserver
    {
    public:
        virtual ~IWlSurfaceObserver() = default;
        virtual void OnSyncCommit( WlSurface & ) {}
        virtual void OnCommit( WlSurface & ) {}
        virtual void OnSurfaceDestroyed( WlSurface & ) {}
    };

    struct WlSurfaceState
    {
        Rc<WlBuffer> buffer;
        int32_t dx = 0;
        int32_t dy = 0;

        Region surfaceDamage;
        Region bufferDamage;

        Region opaqueRegion;
        Region inputRegion = Region::Max;

        int32_t scale = 1;
        int32_t transform = WL_OUTPUT_TRANSFORM_NORMAL;

        std::vector<Rc<WpPresentationFeedback>> presentationFeedbacks;
    };

    struct WlSurfacePendingState
    {
        WlSurfaceState state;
        PrivateRc<WlBuffer> pendingBuffer;
        Rc<WlBuffer> cachedBuffer;
        bool newBuffer = false;
        std::vector<Rc<WlCallback>> frameCallbacks;
        std::vector<Rc<WpPresentationFeedback>> presentationFeedbacks;
        std::vector<WlSubsurfaceEntry> subsurfacesBelow;
        std::vector<WlSubsurfaceEntry> subsurfacesAbove;
    };

    class WlSurface : public WaylandResource, public WaylandRoleHaver
    {
    public:
        WL_PROTO_DEFINE( wl_surface, 6 );
        WL_PROTO_DEFAULT_CONSTRUCTOR();

        static WlSurface *TryFromResource( wl_resource *resource )
        {
            return WaylandResource::TryFromWlResource<WlSurface>( resource );
        }

        void SetUserData( void *data ) { m_userData = data; }
        void *GetUserData() const { return m_userData; }

        void OnResourceDestroyed() override
        {
            if ( m_role )
                m_role->OnSurfaceDestroyed();

            m_observers.Notify( [&]( IWlSurfaceObserver &observer )
            {
                observer.OnSurfaceDestroyed( *this );
            } );

            DestroyFrameCallbacks( m_pendingFrameCallbacks );
            DestroyFrameCallbacks( m_frameCallbacks );
            DiscardPresentationFeedbacks( m_pendingPresentationFeedbacks );
            DiscardPresentationFeedbacks( m_current.presentationFeedbacks );

            // Release buffers now since the C++ object can outlive its wl_resource.
            m_pendingBuffer = nullptr;
            m_newBuffer = false;
            m_pendingSubsurfacesBelow.clear();
            m_pendingSubsurfacesAbove.clear();
            m_currentSubsurfacesBelow.clear();
            m_currentSubsurfacesAbove.clear();
            m_pending = {};
            m_current = {};
        }

        void AddObserver( IWlSurfaceObserver *observer )
        {
            m_observers.Add( observer );
        }

        void RemoveObserver( IWlSurfaceObserver *observer )
        {
            m_observers.Remove( observer );
        }

        void wire_attach( wl_resource *buffer, int32_t x, int32_t y )
        {
            if ( m_version >= WL_SURFACE_OFFSET_SINCE_VERSION )
            {
                if ( x != 0 || y != 0 )
                {
                    wl_resource_post_error( m_resource, WL_SURFACE_ERROR_INVALID_OFFSET, "attach offset must be zero, use wl_surface.offset" );
                    return;
                }
            }
            else
            {
                m_pending.dx = x;
                m_pending.dy = y;
            }

            assert( !buffer || wl_resource_instance_of( buffer, &wl_buffer_interface, &WlBuffer::Implementation ) );
            m_pendingBuffer = WaylandResource::FromWlResource<WlBuffer>( buffer );
            m_newBuffer = true;
        }

        void wire_damage( int32_t x, int32_t y, int32_t width, int32_t height )
        {
            if ( width <= 0 || height <= 0 )
                return;

            m_pending.surfaceDamage.Union( Region{ x, y, static_cast<uint32_t>( width ), static_cast<uint32_t>( height ) } );
        }

        void wire_frame( uint32_t callback )
        {
            if ( WlCallback *object = WaylandResource::Create<WlCallback>( GetClient(), 1u, callback ) )
                m_pendingFrameCallbacks.emplace_back( object );
        }

        void wire_set_opaque_region( wl_resource *region )
        {
            WlRegion *object = WaylandResource::FromWlResource<WlRegion>( region );
            m_pending.opaqueRegion = object ? object->GetRegion() : Region{};
        }

        void wire_set_input_region( wl_resource *region )
        {
            WlRegion *object = WaylandResource::FromWlResource<WlRegion>( region );
            m_pending.inputRegion = object ? object->GetRegion() : Region::Max;
        }

        WlSurfacePendingState TakePending( bool cache = false )
        {
            WlSurfacePendingState commit;
            commit.newBuffer = std::exchange( m_newBuffer, false );
            if ( commit.newBuffer )
            {
                if ( cache )
                    commit.cachedBuffer = std::exchange( m_pendingBuffer, nullptr ).get();
                else
                    commit.pendingBuffer = std::exchange( m_pendingBuffer, nullptr );
            }

            commit.state.dx = std::exchange( m_pending.dx, 0 );
            commit.state.dy = std::exchange( m_pending.dy, 0 );
            commit.state.surfaceDamage = std::exchange( m_pending.surfaceDamage, Region{} );
            commit.state.bufferDamage = std::exchange( m_pending.bufferDamage, Region{} );

            commit.state.opaqueRegion = m_pending.opaqueRegion;
            commit.state.inputRegion = m_pending.inputRegion;
            commit.state.scale = m_pending.scale;
            commit.state.transform = m_pending.transform;

            commit.frameCallbacks = std::move( m_pendingFrameCallbacks );
            m_pendingFrameCallbacks.clear();

            commit.presentationFeedbacks = std::move( m_pendingPresentationFeedbacks );
            m_pendingPresentationFeedbacks.clear();

            SnapshotSubsurfaces( commit );
            return commit;
        }

        void ApplyState( WlSurfacePendingState &&commit )
        {
            PrivateRc<WlSurface> self{ this };

            if ( commit.newBuffer )
            {
                DiscardPresentationFeedbacks( m_current.presentationFeedbacks );
                m_current.buffer = commit.cachedBuffer
                    ? std::move( commit.cachedBuffer )
                    : Rc<WlBuffer>{ std::exchange( commit.pendingBuffer, nullptr ).get() };
            }

            m_current.dx = commit.state.dx;
            m_current.dy = commit.state.dy;
            m_current.surfaceDamage = std::move( commit.state.surfaceDamage );
            m_current.bufferDamage = std::move( commit.state.bufferDamage );

            m_current.opaqueRegion = commit.state.opaqueRegion;
            m_current.inputRegion = commit.state.inputRegion;
            m_current.scale = commit.state.scale;
            m_current.transform = commit.state.transform;

            for ( Rc<WlCallback> &callback : commit.frameCallbacks )
                m_frameCallbacks.emplace_back( std::move( callback ) );
            commit.frameCallbacks.clear();

            for ( Rc<WpPresentationFeedback> &feedback : commit.presentationFeedbacks )
                m_current.presentationFeedbacks.emplace_back( std::move( feedback ) );
            commit.presentationFeedbacks.clear();

            if ( commit.newBuffer && !m_current.buffer )
                DiscardPresentationFeedbacks( m_current.presentationFeedbacks );

            ApplySubsurfaces( commit );

            if ( m_role && IsAlive() )
                m_role->OnCommit();

            if ( !IsAlive() )
                return;

            // Update surface-synced protocol state before OnCommit consumers inspect it.
            auto isAlive = [this] { return IsAlive(); };
            m_observers.NotifyWhile( isAlive, [&]( IWlSurfaceObserver &observer )
            {
                observer.OnSyncCommit( *this );
            } );
            m_observers.NotifyWhile( isAlive, [&]( IWlSurfaceObserver &observer )
            {
                observer.OnCommit( *this );
            } );
        }

        void wire_commit()
        {
            if ( m_role && m_role->OnClientCommit() )
                return;

            ApplyState( TakePending( false ) );
        }

        void wire_set_buffer_transform( int32_t transform )
        {
            if ( transform < WL_OUTPUT_TRANSFORM_NORMAL || transform > WL_OUTPUT_TRANSFORM_FLIPPED_270 )
            {
                wl_resource_post_error( m_resource, WL_SURFACE_ERROR_INVALID_TRANSFORM, "invalid buffer transform %d", transform );
                return;
            }

            m_pending.transform = transform;
        }

        void wire_set_buffer_scale( int32_t scale )
        {
            if ( scale <= 0 )
            {
                wl_resource_post_error( m_resource, WL_SURFACE_ERROR_INVALID_SCALE, "invalid buffer scale %d", scale );
                return;
            }

            m_pending.scale = scale;
        }

        void wire_damage_buffer( int32_t x, int32_t y, int32_t width, int32_t height )
        {
            if ( width <= 0 || height <= 0 )
                return;

            m_pending.bufferDamage.Union( Region{ x, y, static_cast<uint32_t>( width ), static_cast<uint32_t>( height ) } );
        }

        void wire_offset( int32_t x, int32_t y )
        {
            m_pending.dx = x;
            m_pending.dy = y;
        }

        void SendFrameDone( uint32_t time )
        {
            // Move out first since SendDone destroys each callback.
            std::vector<Rc<WlCallback>> callbacks = std::move( m_frameCallbacks );
            m_frameCallbacks.clear();

            for ( const Rc<WlCallback> &callback : callbacks )
            {
                if ( callback->IsAlive() )
                    callback->SendDone( time );
            }
        }

        void AddPendingPresentationFeedback( WpPresentationFeedback *feedback )
        {
            m_pendingPresentationFeedbacks.emplace_back( feedback );
        }

        std::vector<Rc<WpPresentationFeedback>> TakePresentationFeedbacks()
        {
            std::vector<Rc<WpPresentationFeedback>> feedbacks = std::move( m_current.presentationFeedbacks );
            m_current.presentationFeedbacks.clear();
            return feedbacks;
        }

        const WlSurfaceState &GetCurrent() const { return m_current; }
        const std::vector<WlSubsurface *> &GetCurrentSubsurfacesBelow() const { return m_currentSubsurfacesBelow; }
        const std::vector<WlSubsurface *> &GetCurrentSubsurfacesAbove() const { return m_currentSubsurfacesAbove; }

        bool HasBuffer() const { return m_current.buffer != nullptr; }
        bool HasPendingBuffer() const { return m_newBuffer && m_pendingBuffer != nullptr; }
        bool HasPendingOrCommittedBuffer() const
        {
            return m_current.buffer != nullptr || ( m_newBuffer && m_pendingBuffer != nullptr );
        }
        bool WillHaveBufferOnCommit() const
        {
            return m_newBuffer ? ( m_pendingBuffer != nullptr ) : ( m_current.buffer != nullptr );
        }

        i32 GetBufferWidth() const
        {
            return m_current.buffer ? static_cast<i32>( m_current.buffer->TextureRef().GetWidth() ) : 0;
        }

        i32 GetBufferHeight() const
        {
            return m_current.buffer ? static_cast<i32>( m_current.buffer->TextureRef().GetHeight() ) : 0;
        }

        i32 GetWidth() const
        {
            if ( !m_current.buffer )
                return 0;

            bool swapped = m_current.transform == WL_OUTPUT_TRANSFORM_90 ||
                           m_current.transform == WL_OUTPUT_TRANSFORM_270 ||
                           m_current.transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 ||
                           m_current.transform == WL_OUTPUT_TRANSFORM_FLIPPED_270;
            i32 width = swapped ? GetBufferHeight() : GetBufferWidth();
            return width / m_current.scale;
        }

        i32 GetHeight() const
        {
            if ( !m_current.buffer )
                return 0;

            bool swapped = m_current.transform == WL_OUTPUT_TRANSFORM_90 ||
                           m_current.transform == WL_OUTPUT_TRANSFORM_270 ||
                           m_current.transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 ||
                           m_current.transform == WL_OUTPUT_TRANSFORM_FLIPPED_270;
            i32 height = swapped ? GetBufferWidth() : GetBufferHeight();
            return height / m_current.scale;
        }

        WlSurface *GetRootSurface();
        const WlSurface *GetRootSurface() const;
        void ForEachSurface( const std::function<void( WlSurface *, i32, i32 )> &fn );
        WlSurface *SurfaceAt( double sx, double sy, double *subX, double *subY );
        SurfaceBox GetExtents() const;
        Region GetEffectiveInputRegion() const
        {
            if ( !HasBuffer() || GetWidth() <= 0 || GetHeight() <= 0 )
                return {};

            return Region::Intersect(
                m_current.inputRegion,
                Region{ 0, 0, static_cast<u32>( GetWidth() ), static_cast<u32>( GetHeight() ) } );
        }

        Region GetEffectiveBufferDamage() const
        {
            if ( !m_current.buffer )
                return {};

            i32 bufW = GetBufferWidth();
            i32 bufH = GetBufferHeight();
            if ( bufW <= 0 || bufH <= 0 )
                return {};

            Region damage = m_current.bufferDamage;
            if ( !m_current.surfaceDamage.IsEmpty() )
            {
                Region clippedSurface = Region::Intersect(
                    m_current.surfaceDamage,
                    Region{ 0, 0, static_cast<u32>( std::max( GetWidth(), 0 ) ), static_cast<u32>( std::max( GetHeight(), 0 ) ) } );

                i64 scale = std::max( m_current.scale, 1 );
                bool swapped = m_current.transform == WL_OUTPUT_TRANSFORM_90 ||
                               m_current.transform == WL_OUTPUT_TRANSFORM_270 ||
                               m_current.transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 ||
                               m_current.transform == WL_OUTPUT_TRANSFORM_FLIPPED_270;
                i64 sw = swapped ? bufH : bufW;
                i64 sh = swapped ? bufW : bufH;

                auto clampI32 = []( i64 v ) -> i32
                {
                    return static_cast<i32>( std::clamp<i64>(
                        v,
                        std::numeric_limits<i32>::min(),
                        std::numeric_limits<i32>::max() ) );
                };

                int nRects = 0;
                const Box *rects = pixman_region32_rectangles( clippedSurface.Raw(), &nRects );
                std::vector<Box> transformed;
                transformed.reserve( static_cast<size_t>( nRects ) );

                for ( int i = 0; i < nRects; ++i )
                {
                    i64 sx1 = static_cast<i64>( rects[i].x1 ) * scale;
                    i64 sy1 = static_cast<i64>( rects[i].y1 ) * scale;
                    i64 sx2 = static_cast<i64>( rects[i].x2 ) * scale;
                    i64 sy2 = static_cast<i64>( rects[i].y2 ) * scale;

                    i64 bx1 = sx1, by1 = sy1, bx2 = sx2, by2 = sy2;
                    switch ( m_current.transform )
                    {
                    case WL_OUTPUT_TRANSFORM_90:
                        bx1 = sy1;
                        by1 = sw - sx2;
                        bx2 = sy2;
                        by2 = sw - sx1;
                        break;
                    case WL_OUTPUT_TRANSFORM_180:
                        bx1 = sw - sx2;
                        by1 = sh - sy2;
                        bx2 = sw - sx1;
                        by2 = sh - sy1;
                        break;
                    case WL_OUTPUT_TRANSFORM_270:
                        bx1 = sh - sy2;
                        by1 = sx1;
                        bx2 = sh - sy1;
                        by2 = sx2;
                        break;
                    case WL_OUTPUT_TRANSFORM_FLIPPED:
                        bx1 = sw - sx2;
                        by1 = sy1;
                        bx2 = sw - sx1;
                        by2 = sy2;
                        break;
                    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
                        bx1 = sy1;
                        by1 = sx1;
                        bx2 = sy2;
                        by2 = sx2;
                        break;
                    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
                        bx1 = sx1;
                        by1 = sh - sy2;
                        bx2 = sx2;
                        by2 = sh - sy1;
                        break;
                    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
                        bx1 = sh - sy2;
                        by1 = sw - sx2;
                        bx2 = sh - sy1;
                        by2 = sw - sx1;
                        break;
                    case WL_OUTPUT_TRANSFORM_NORMAL:
                    default:
                        break;
                    }

                    transformed.push_back( Box{
                        clampI32( bx1 ),
                        clampI32( by1 ),
                        clampI32( bx2 ),
                        clampI32( by2 ),
                    } );
                }

                if ( !transformed.empty() )
                    damage.Union( Region{ std::span<Box>{ transformed } } );
            }

            damage.Intersect( Region{ 0, 0, static_cast<u32>( bufW ), static_cast<u32>( bufH ) } );
            return damage;
        }

        static void DestroyFrameCallbacks( std::vector<Rc<WlCallback>> &callbacks )
        {
            for ( const Rc<WlCallback> &callback : callbacks )
            {
                if ( callback->IsAlive() )
                    callback->DestroyResource();
            }
            callbacks.clear();
        }

        static void DiscardPresentationFeedbacks( std::vector<Rc<WpPresentationFeedback>> &feedbacks )
        {
            for ( const Rc<WpPresentationFeedback> &feedback : feedbacks )
                feedback->SendDiscarded();
            feedbacks.clear();
        }

    private:
        friend class WlSubsurface;
        void SnapshotSubsurfaces( WlSurfacePendingState &commit );
        void ApplySubsurfaces( WlSurfacePendingState &commit );

        WlSurfaceState m_pending;
        WlSurfaceState m_current;
        // PrivateRc so replacing a pending buffer before commit doesn't send wl_buffer.release.
        PrivateRc<WlBuffer> m_pendingBuffer;
        bool m_newBuffer = false;

        std::vector<Rc<WlCallback>> m_pendingFrameCallbacks;
        std::vector<Rc<WlCallback>> m_frameCallbacks;
        std::vector<Rc<WpPresentationFeedback>> m_pendingPresentationFeedbacks;
        std::vector<WlSubsurface *> m_pendingSubsurfacesBelow;
        std::vector<WlSubsurface *> m_pendingSubsurfacesAbove;
        std::vector<WlSubsurface *> m_currentSubsurfacesBelow;
        std::vector<WlSubsurface *> m_currentSubsurfacesAbove;
        ObserverList<IWlSurfaceObserver> m_observers;
        void *m_userData = nullptr;
    };

    inline const struct wl_surface_interface WlSurface::Implementation =
    {
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( WlSurface, attach ),
        WL_PROTO_WIRE( WlSurface, damage ),
        WL_PROTO_WIRE( WlSurface, frame ),
        WL_PROTO_WIRE( WlSurface, set_opaque_region ),
        WL_PROTO_WIRE( WlSurface, set_input_region ),
        WL_PROTO_WIRE( WlSurface, commit ),
        WL_PROTO_WIRE( WlSurface, set_buffer_transform ),
        WL_PROTO_WIRE( WlSurface, set_buffer_scale ),
        WL_PROTO_WIRE( WlSurface, damage_buffer ),
        WL_PROTO_WIRE( WlSurface, offset ),
    };

}
