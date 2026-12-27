#pragma once

#include "rc.h"
#include "rendervulkan.hpp"

#include <unordered_map>
#include <mutex>

struct wl_listener;
struct wlr_buffer;

// TODO: Move to common code when we want it more.
#define WAYLAND_LISTENER( member_listener, func ) \
    wl_listener { .notify = []( wl_listener *pListener, void *pUserData ) { decltype( this ) pObject = wl_container_of( pListener, pObject, member_listener ); pObject->func( pUserData ); } }

namespace gamescope
{
    class CBufferMemoizer;
    class CBufferMemo;

    class CBufferMemo
    {
    public:
        CBufferMemo( CBufferMemoizer *pMemoizer, wlr_buffer *pBuffer, PrivateRc<CVulkanTexture> pTexture );
        ~CBufferMemo();

        void Finalize();

        CBufferMemoizer *GetMemoizer() const { return m_pMemoizer; }

        const PrivateRc<CVulkanTexture> &GetVulkanTexture() const { return m_pVulkanTexture; }

        void OnBufferDestroyed( void *pUserData );
    private:
        CBufferMemoizer *m_pMemoizer = nullptr;
        wlr_buffer *m_pBuffer = nullptr;
        wl_listener m_DeleteListener = WAYLAND_LISTENER( m_DeleteListener, OnBufferDestroyed );

        // Private, as public references decide when the buffer goes back to the app.
        PrivateRc<CVulkanTexture> m_pVulkanTexture;
    };

    class CBufferMemoizer
    {
    public:
        // Must return a PrivateRc for the locking to make sense and not deadlock.
        PrivateRc<CVulkanTexture> LookupVulkanTexture( wlr_buffer *pBuffer ) const;

        void MemoizeBuffer( wlr_buffer *pBuffer, PrivateRc<CVulkanTexture> pTexture );
        void UnmemoizeBuffer( wlr_buffer *pBuffer );
    private:
        mutable std::mutex m_mutBufferMemos;
        std::unordered_map<wlr_buffer *, CBufferMemo> m_BufferMemos;
    };

}
