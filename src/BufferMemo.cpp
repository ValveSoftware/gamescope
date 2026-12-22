#include "BufferMemo.h"

#include "wlserver.hpp"

namespace gamescope
{
    static LogScope memo_log{ "BufferMemo" };

    /////////////////
    // CBufferMemo
    /////////////////

    CBufferMemo::CBufferMemo( CBufferMemoizer *pMemoizer, wlr_buffer *pBuffer, PrivateRc<CVulkanTexture> pTexture )
        : m_pMemoizer{ pMemoizer }
        , m_pBuffer{ pBuffer }
        , m_pVulkanTexture{ std::move( pTexture ) }
    {
    }

    CBufferMemo::~CBufferMemo()
    {
        wl_list_remove( &m_DeleteListener.link );
    }

    void CBufferMemo::Finalize()
    {
        wlserver_emit_and_wait( [&] { wl_signal_add( &m_pBuffer->events.destroy, &m_DeleteListener ); } );
    }

    void CBufferMemo::OnBufferDestroyed( void *pUserData )
    {
        // A pending render command buffer can still reference the texture and keep it alive, so just drop our private reference here.
        if ( m_pVulkanTexture->GetRefCount() != 0 )
            memo_log.debugf( "Buffer destroyed with %u live texture references, unmemoizing anyway", m_pVulkanTexture->GetRefCount() );

        m_pMemoizer->UnmemoizeBuffer( m_pBuffer );
    }

    ///////////////////
    // CBufferMemoizer
    ///////////////////

    PrivateRc<CVulkanTexture> CBufferMemoizer::LookupVulkanTexture( wlr_buffer *pBuffer ) const
    {
        std::scoped_lock lock{ m_mutBufferMemos };
        auto iter = m_BufferMemos.find( pBuffer );
        if ( iter == m_BufferMemos.end() )
            return nullptr;

        return iter->second.GetVulkanTexture();
    }

    void CBufferMemoizer::MemoizeBuffer( wlr_buffer *pBuffer, PrivateRc<CVulkanTexture> pTexture )
    {
        memo_log.debugf( "Memoizing new buffer: wlr_buffer %p -> texture: %p", pBuffer, pTexture.get() );

        // Can't hold m_mutBufferMemos while we finalize link from pMemo to buffer
        // as the Wayland thread takes it when the buffer is destroyed, and we
        // wait on that thread to add the wl_signal.
        //
        // This is fine as the lookups only happen on one thread at a time, that calls this
        // or LookupVulkanTexture.
        CBufferMemo *pMemo = nullptr;
        {
            std::scoped_lock lock{ m_mutBufferMemos };
            auto [ iter, bSuccess ] = m_BufferMemos.emplace( std::piecewise_construct,
                std::forward_as_tuple( pBuffer ),
                std::forward_as_tuple( this, pBuffer, std::move( pTexture ) ) );

            assert( bSuccess );
            pMemo = &iter->second;
        }
        pMemo->Finalize();
    }

    void CBufferMemoizer::UnmemoizeBuffer( wlr_buffer *pBuffer )
    {
        memo_log.debugf( "Unmemoizing buffer: wlr_buffer %p", pBuffer );

        std::scoped_lock lock{ m_mutBufferMemos };
        auto iter = m_BufferMemos.find( pBuffer );
        assert( iter != m_BufferMemos.end() );
        m_BufferMemos.erase( iter );
    }
}
