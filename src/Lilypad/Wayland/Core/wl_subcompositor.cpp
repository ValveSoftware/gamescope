#include <Lilypad/Wayland/Core/wl_subcompositor.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>

namespace lilypad
{

    namespace
    {

        void ClearCachedCommit( std::optional<WlSurfacePendingState> &cached )
        {
            if ( !cached )
                return;

            WlSurface::DestroyFrameCallbacks( cached->frameCallbacks );
            WlSurface::DiscardPresentationFeedbacks( cached->presentationFeedbacks );
            cached->cachedBuffer = nullptr;
            cached->pendingBuffer = nullptr;
            cached.reset();
        }

        void MergeCachedCommit( WlSurfacePendingState &dst, WlSurfacePendingState &&src )
        {
            bool geometryInvalidated =
                dst.state.scale != src.state.scale ||
                dst.state.transform != src.state.transform;

            if ( src.newBuffer )
            {
                auto bufferWidth = []( const WlSurfacePendingState &s ) -> u32
                {
                    if ( s.cachedBuffer )
                        return s.cachedBuffer->TextureRef().GetWidth();
                    if ( s.pendingBuffer )
                        return s.pendingBuffer->TextureRef().GetWidth();
                    return 0;
                };
                auto bufferHeight = []( const WlSurfacePendingState &s ) -> u32
                {
                    if ( s.cachedBuffer )
                        return s.cachedBuffer->TextureRef().GetHeight();
                    if ( s.pendingBuffer )
                        return s.pendingBuffer->TextureRef().GetHeight();
                    return 0;
                };

                if ( dst.newBuffer &&
                     ( bufferWidth( dst ) != bufferWidth( src ) || bufferHeight( dst ) != bufferHeight( src ) ) )
                {
                    geometryInvalidated = true;
                }

                WlSurface::DiscardPresentationFeedbacks( dst.presentationFeedbacks );
                dst.cachedBuffer = std::move( src.cachedBuffer );
                dst.pendingBuffer = std::move( src.pendingBuffer );
                dst.state.buffer = std::move( src.state.buffer );
                dst.newBuffer = true;
            }

            dst.state.dx = ClampI32( i64( dst.state.dx ) + i64( src.state.dx ) );
            dst.state.dy = ClampI32( i64( dst.state.dy ) + i64( src.state.dy ) );

            if ( geometryInvalidated )
            {
                dst.state.surfaceDamage = Region::Max;
                dst.state.bufferDamage = Region::Max;
            }
            else
            {
                dst.state.surfaceDamage.Union( src.state.surfaceDamage );
                dst.state.bufferDamage.Union( src.state.bufferDamage );
            }

            dst.state.opaqueRegion = std::move( src.state.opaqueRegion );
            dst.state.inputRegion = std::move( src.state.inputRegion );
            dst.state.scale = src.state.scale;
            dst.state.transform = src.state.transform;

            for ( Rc<WlCallback> &cb : src.frameCallbacks )
                dst.frameCallbacks.emplace_back( std::move( cb ) );
            src.frameCallbacks.clear();

            for ( Rc<WpPresentationFeedback> &fb : src.presentationFeedbacks )
                dst.presentationFeedbacks.emplace_back( std::move( fb ) );
            src.presentationFeedbacks.clear();

            if ( src.newBuffer && !dst.cachedBuffer && !dst.pendingBuffer )
                WlSurface::DiscardPresentationFeedbacks( dst.presentationFeedbacks );

            dst.subsurfacesBelow = std::move( src.subsurfacesBelow );
            dst.subsurfacesAbove = std::move( src.subsurfacesAbove );
        }

        void ForEachSurfaceAt( WlSurface *surface, i64 ox, i64 oy, const std::function<void( WlSurface *, i32, i32 )> &fn )
        {
            if ( !surface || !surface->HasBuffer() )
                return;

            for ( WlSubsurface *sub : surface->GetCurrentSubsurfacesBelow() )
            {
                if ( sub->IsLinkedTo( surface ) )
                    ForEachSurfaceAt( sub->GetSurface(), ox + sub->GetX(), oy + sub->GetY(), fn );
            }

            fn( surface, ClampI32( ox ), ClampI32( oy ) );

            for ( WlSubsurface *sub : surface->GetCurrentSubsurfacesAbove() )
            {
                if ( sub->IsLinkedTo( surface ) )
                    ForEachSurfaceAt( sub->GetSurface(), ox + sub->GetX(), oy + sub->GetY(), fn );
            }
        }

        void AccumulateExtents( const WlSurface *surface, i64 ox, i64 oy, bool &hasBounds, i64 &minX, i64 &minY, i64 &maxX, i64 &maxY )
        {
            if ( !surface || !surface->HasBuffer() )
                return;

            {
                i64 width = surface->GetWidth();
                i64 height = surface->GetHeight();
                if ( width > 0 && height > 0 )
                {
                    if ( !hasBounds )
                    {
                        minX = ox;
                        minY = oy;
                        maxX = ox + width;
                        maxY = oy + height;
                        hasBounds = true;
                    }
                    else
                    {
                        minX = std::min( minX, ox );
                        minY = std::min( minY, oy );
                        maxX = std::max( maxX, ox + width );
                        maxY = std::max( maxY, oy + height );
                    }
                }
            }

            for ( const WlSubsurface *sub : surface->GetCurrentSubsurfacesBelow() )
            {
                if ( sub->IsLinkedTo( surface ) )
                    AccumulateExtents( sub->GetSurface(), ox + sub->GetX(), oy + sub->GetY(), hasBounds, minX, minY, maxX, maxY );
            }
            for ( const WlSubsurface *sub : surface->GetCurrentSubsurfacesAbove() )
            {
                if ( sub->IsLinkedTo( surface ) )
                    AccumulateExtents( sub->GetSurface(), ox + sub->GetX(), oy + sub->GetY(), hasBounds, minX, minY, maxX, maxY );
            }
        }

    }

    WlSurface *WlSurface::GetRootSurface()
    {
        WlSurface *cur = this;
        while ( WlSubsurface *sub = WlSubsurface::TryFromSurface( cur ) )
        {
            if ( !sub->GetParent() )
                break;
            cur = sub->GetParent();
        }
        return cur;
    }

    const WlSurface *WlSurface::GetRootSurface() const
    {
        const WlSurface *cur = this;
        while ( const WlSubsurface *sub = WlSubsurface::TryFromSurface( cur ) )
        {
            if ( !sub->GetParent() )
                break;
            cur = sub->GetParent();
        }
        return cur;
    }

    void WlSurface::ForEachSurface( const std::function<void( WlSurface *, i32, i32 )> &fn )
    {
        ForEachSurfaceAt( this, 0, 0, fn );
    }

    WlSurface *WlSurface::SurfaceAt( double sx, double sy, double *subX, double *subY )
    {
        if ( !HasBuffer() )
            return nullptr;

        for ( auto it = m_currentSubsurfacesAbove.rbegin(); it != m_currentSubsurfacesAbove.rend(); ++it )
        {
            WlSubsurface *sub = *it;
            if ( !sub->IsLinkedTo( this ) )
                continue;

            if ( WlSurface *hit = sub->GetSurface()->SurfaceAt( sx - sub->GetX(), sy - sub->GetY(), subX, subY ) )
                return hit;
        }

        if ( HasBuffer() && sx >= 0.0 && sy >= 0.0 && sx < GetWidth() && sy < GetHeight() )
        {
            i32 ix = static_cast<i32>( std::floor( sx ) );
            i32 iy = static_cast<i32>( std::floor( sy ) );
            if ( m_current.inputRegion.ContainsPoint( ix, iy ) )
            {
                if ( subX )
                    *subX = sx;
                if ( subY )
                    *subY = sy;
                return this;
            }
        }

        for ( auto it = m_currentSubsurfacesBelow.rbegin(); it != m_currentSubsurfacesBelow.rend(); ++it )
        {
            WlSubsurface *sub = *it;
            if ( !sub->IsLinkedTo( this ) )
                continue;

            if ( WlSurface *hit = sub->GetSurface()->SurfaceAt( sx - sub->GetX(), sy - sub->GetY(), subX, subY ) )
                return hit;
        }

        return nullptr;
    }

    SurfaceBox WlSurface::GetExtents() const
    {
        bool hasBounds = false;
        i64 minX = 0;
        i64 minY = 0;
        i64 maxX = 0;
        i64 maxY = 0;
        AccumulateExtents( this, 0, 0, hasBounds, minX, minY, maxX, maxY );
        if ( !hasBounds )
            return {};

        constexpr i64 k_minI32 = std::numeric_limits<i32>::min();
        constexpr i64 k_maxI32 = std::numeric_limits<i32>::max();
        return {
            static_cast<i32>( std::clamp( minX, k_minI32, k_maxI32 ) ),
            static_cast<i32>( std::clamp( minY, k_minI32, k_maxI32 ) ),
            static_cast<i32>( std::clamp<i64>( maxX - minX, 0, k_maxI32 ) ),
            static_cast<i32>( std::clamp<i64>( maxY - minY, 0, k_maxI32 ) ),
        };
    }

    void WlSurface::SnapshotSubsurfaces( WlSurfacePendingState &commit )
    {
        commit.subsurfacesBelow.reserve( m_pendingSubsurfacesBelow.size() );
        for ( WlSubsurface *sub : m_pendingSubsurfacesBelow )
            commit.subsurfacesBelow.push_back( { PrivateRc<WaylandResource>{ sub }, sub, sub->GetPendingX(), sub->GetPendingY() } );

        commit.subsurfacesAbove.reserve( m_pendingSubsurfacesAbove.size() );
        for ( WlSubsurface *sub : m_pendingSubsurfacesAbove )
            commit.subsurfacesAbove.push_back( { PrivateRc<WaylandResource>{ sub }, sub, sub->GetPendingX(), sub->GetPendingY() } );
    }

    void WlSurface::ApplySubsurfaces( WlSurfacePendingState &commit )
    {
        m_currentSubsurfacesBelow.clear();
        m_currentSubsurfacesAbove.clear();

        std::vector<PrivateRc<WaylandResource>> committedChildren;
        auto applyList = [&]( std::vector<WlSubsurfaceEntry> &entries, std::vector<WlSubsurface *> &dest )
        {
            for ( WlSubsurfaceEntry &entry : entries )
            {
                if ( !entry.subsurface || !entry.subsurface->IsLinkedTo( this ) )
                    continue;

                entry.subsurface->SetCurrentPosition( entry.x, entry.y );
                dest.push_back( entry.subsurface );
                committedChildren.push_back( std::move( entry.ref ) );
            }
            entries.clear();
        };

        applyList( commit.subsurfacesBelow, m_currentSubsurfacesBelow );
        applyList( commit.subsurfacesAbove, m_currentSubsurfacesAbove );

        for ( PrivateRc<WaylandResource> &ref : committedChildren )
        {
            WlSubsurface *sub = static_cast<WlSubsurface *>( ref.get() );
            if ( sub->IsLinkedTo( this ) )
                sub->OnParentCommit();
        }
    }


    WlSubsurface::WlSubsurface( WaylandResourceDesc desc, WlSurface *surface, WlSurface *parent )
        : WaylandResource{ desc }
        , IWaylandSurfaceRole{ surface, k_RoleName }
        , m_surface{ surface }
        , m_parent{ parent }
    {
        m_parent->AddObserver( this );
        m_parent->m_pendingSubsurfacesAbove.push_back( this );
    }

    WlSubsurface::~WlSubsurface()
    {
        Unlink();
    }

    WlSubsurface *WlSubsurface::TryFromSurface( WlSurface *surface )
    {
        return const_cast<WlSubsurface *>( TryFromSurface( static_cast<const WlSurface *>( surface ) ) );
    }

    const WlSubsurface *WlSubsurface::TryFromSurface( const WlSurface *surface )
    {
        return surface ? surface->TryGetRole<WlSubsurface>() : nullptr;
    }

    void WlSubsurface::OnResourceDestroyed()
    {
        Unlink();
    }

    bool WlSubsurface::OnClientCommit()
    {
        if ( !IsLinked() )
            return false;

        if ( IsEffectivelySynchronized() )
        {
            WlSurfacePendingState pending = m_surface->TakePending( true );
            if ( m_cachedCommit )
                MergeCachedCommit( *m_cachedCommit, std::move( pending ) );
            else
                m_cachedCommit.emplace( std::move( pending ) );
            return true;
        }

        if ( m_cachedCommit )
        {
            WlSurfacePendingState combined = std::move( *m_cachedCommit );
            m_cachedCommit.reset();
            MergeCachedCommit( combined, m_surface->TakePending( false ) );
            m_surface->ApplyState( std::move( combined ) );
            return true;
        }

        return false;
    }

    void WlSubsurface::OnSurfaceDestroyed()
    {
        Unlink();
    }

    void WlSubsurface::OnSurfaceDestroyed( WlSurface & )
    {
        UnlinkParent();
    }

    void WlSubsurface::wire_set_position( i32 x, i32 y )
    {
        if ( !IsLinked() )
            return;

        m_pendingX = x;
        m_pendingY = y;
    }

    void WlSubsurface::wire_place_above( wl_resource *sibling_resource )
    {
        if ( !PlaceRelative( sibling_resource, true ) )
        {
            wl_resource_post_error( m_resource, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                "place_above: wl_surface@%u is not a parent or sibling",
                wl_resource_get_id( sibling_resource ) );
        }
    }

    void WlSubsurface::wire_place_below( wl_resource *sibling_resource )
    {
        if ( !PlaceRelative( sibling_resource, false ) )
        {
            wl_resource_post_error( m_resource, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                "place_below: wl_surface@%u is not a parent or sibling",
                wl_resource_get_id( sibling_resource ) );
        }
    }

    void WlSubsurface::wire_set_sync()
    {
        if ( !IsLinked() )
            return;

        m_synchronized = true;
    }

    void WlSubsurface::wire_set_desync()
    {
        if ( !IsLinked() || !m_synchronized )
            return;

        m_synchronized = false;
        if ( !IsEffectivelySynchronized() )
        {
            FlushCachedCommits();
            FlushDesyncedChildren();
        }
    }

    bool WlSubsurface::IsEffectivelySynchronized() const
    {
        const WlSubsurface *cur = this;
        while ( cur )
        {
            if ( cur->m_synchronized )
                return true;

            cur = cur->m_parent ? TryFromSurface( cur->m_parent ) : nullptr;
        }
        return false;
    }

    void WlSubsurface::OnParentCommit()
    {
        if ( !IsLinked() )
            return;

        FlushCachedCommits();
        FlushDesyncedChildren();
    }

    void WlSubsurface::UnlinkParent()
    {
        if ( m_parent )
        {
            std::erase( m_parent->m_pendingSubsurfacesBelow, this );
            std::erase( m_parent->m_pendingSubsurfacesAbove, this );
            std::erase( m_parent->m_currentSubsurfacesBelow, this );
            std::erase( m_parent->m_currentSubsurfacesAbove, this );
            m_parent->RemoveObserver( this );
            m_parent = nullptr;
        }

        ClearCachedCommit( m_cachedCommit );
    }

    void WlSubsurface::Unlink()
    {
        UnlinkParent();
        DetachRole();
        m_surface = nullptr;
    }

    void WlSubsurface::FlushCachedCommits()
    {
        if ( !m_cachedCommit || !IsLinked() )
            return;

        PrivateRc<WlSubsurface> self = this;
        WlSurfacePendingState commit = std::move( *m_cachedCommit );
        m_cachedCommit.reset();

        m_surface->ApplyState( std::move( commit ) );
    }

    void WlSubsurface::FlushDesyncedChildren()
    {
        if ( !IsLinked() )
            return;

        PrivateRc<WlSubsurface> self = this;
        std::vector<PrivateRc<WaylandResource>> refs;
        auto collect = [&]( const std::vector<WlSubsurface *> &children )
        {
            for ( WlSubsurface *child : children )
            {
                if ( !std::ranges::contains( refs, static_cast<WaylandResource *>( child ), &PrivateRc<WaylandResource>::get ) )
                    refs.emplace_back( child );
            }
        };

        collect( m_surface->m_currentSubsurfacesBelow );
        collect( m_surface->m_currentSubsurfacesAbove );
        collect( m_surface->m_pendingSubsurfacesBelow );
        collect( m_surface->m_pendingSubsurfacesAbove );

        for ( const PrivateRc<WaylandResource> &ref : refs )
        {
            WlSubsurface *child = static_cast<WlSubsurface *>( ref.get() );
            if ( IsLinked() && child->IsLinkedTo( m_surface ) && !child->IsSynchronized() )
            {
                child->FlushCachedCommits();
                child->FlushDesyncedChildren();
            }
        }
    }

    bool WlSubsurface::PlaceRelative( wl_resource *sibling_resource, bool above )
    {
        if ( !IsLinked() )
            return true;

        WlSurface *siblingSurface = WaylandResource::FromWlResource<WlSurface>( sibling_resource );
        if ( !siblingSurface )
            return false;

        std::vector<WlSubsurface *> *targetList = nullptr;
        std::vector<WlSubsurface *>::iterator insertPos;

        if ( siblingSurface == m_parent )
        {
            if ( above )
            {
                std::erase( m_parent->m_pendingSubsurfacesBelow, this );
                std::erase( m_parent->m_pendingSubsurfacesAbove, this );
                targetList = &m_parent->m_pendingSubsurfacesAbove;
                insertPos = targetList->begin();
            }
            else
            {
                std::erase( m_parent->m_pendingSubsurfacesBelow, this );
                std::erase( m_parent->m_pendingSubsurfacesAbove, this );
                targetList = &m_parent->m_pendingSubsurfacesBelow;
                insertPos = targetList->end();
            }
        }
        else
        {
            auto findIn = [&]( std::vector<WlSubsurface *> &list ) -> std::vector<WlSubsurface *>::iterator
            {
                return std::ranges::find_if( list, [&]( WlSubsurface *candidate )
                {
                    return candidate != this && candidate->m_surface == siblingSurface;
                } );
            };

            auto it = findIn( m_parent->m_pendingSubsurfacesBelow );
            if ( it != m_parent->m_pendingSubsurfacesBelow.end() )
            {
                targetList = &m_parent->m_pendingSubsurfacesBelow;
            }
            else
            {
                it = findIn( m_parent->m_pendingSubsurfacesAbove );
                if ( it == m_parent->m_pendingSubsurfacesAbove.end() )
                    return false;
                targetList = &m_parent->m_pendingSubsurfacesAbove;
            }

            // Re-find sibling after erasing since erasing from targetList invalidates it.
            WlSubsurface *sibling = *it;
            std::erase( m_parent->m_pendingSubsurfacesBelow, this );
            std::erase( m_parent->m_pendingSubsurfacesAbove, this );
            insertPos = std::ranges::find( *targetList, sibling );
            if ( above )
                ++insertPos;
        }

        targetList->insert( insertPos, this );
        return true;
    }


    void WlSubcompositor::wire_get_subsurface( u32 id, wl_resource *surface_resource, wl_resource *parent_resource )
    {
        WlSurface *surface = WaylandResource::FromWlResource<WlSurface>( surface_resource );
        WlSurface *parent = WaylandResource::FromWlResource<WlSurface>( parent_resource );

        if ( !surface || !surface->CanSetRole( WlSubsurface::k_RoleName ) )
        {
            wl_resource_post_error( m_resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                "wl_surface@%u already has a role", wl_resource_get_id( surface_resource ) );
            return;
        }

        if ( !parent )
        {
            wl_resource_post_error( m_resource, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                "wl_subsurface parent surface is already destroyed" );
            return;
        }

        for ( WlSurface *ancestor = parent; ancestor; )
        {
            if ( ancestor == surface )
            {
                wl_resource_post_error( m_resource, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                    "wl_subsurface cannot be a parent of itself or its ancestor" );
                return;
            }

            WlSubsurface *sub = WlSubsurface::TryFromSurface( ancestor );
            ancestor = sub ? sub->GetParent() : nullptr;
        }

        WaylandResource::Create<WlSubsurface>( GetClient(), m_version, id, surface, parent );
    }

}
