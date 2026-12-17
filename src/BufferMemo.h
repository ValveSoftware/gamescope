#pragma once

#include "rc.h"
#include "rendervulkan.hpp"

#include <Lilypad/Wayland/Core/wl_buffer.h>

#include <unordered_map>
#include <mutex>

namespace gamescope
{
    class CBufferMemoizer;
    class CBufferMemo;

    class CBufferMemo final : public lilypad::IWlBufferObserver
    {
    public:
        CBufferMemo( CBufferMemoizer *pMemoizer, lilypad::WlBuffer *pBuffer, PrivateRc<CVulkanTexture> pTexture );
        ~CBufferMemo() override;

        void Finalize();

        CBufferMemoizer *GetMemoizer() const { return m_pMemoizer; }

        const PrivateRc<CVulkanTexture> &GetVulkanTexture() const { return m_pVulkanTexture; }

        void OnBufferDestroyed( lilypad::WlBuffer &buffer ) override;
    private:
        CBufferMemoizer *m_pMemoizer = nullptr;
        lilypad::PrivateRc<lilypad::WlBuffer> m_pBuffer;

        // Private, as public references decide when the buffer goes back to the app.
        PrivateRc<CVulkanTexture> m_pVulkanTexture;
    };

    class CBufferMemoizer
    {
    public:
        // Must return a PrivateRc for the locking to make sense and not deadlock.
        PrivateRc<CVulkanTexture> LookupVulkanTexture( lilypad::WlBuffer *pBuffer ) const;

        void MemoizeBuffer( lilypad::WlBuffer *pBuffer, PrivateRc<CVulkanTexture> pTexture );
        void UnmemoizeBuffer( lilypad::WlBuffer *pBuffer );
    private:
        mutable std::mutex m_mutBufferMemos;
        std::unordered_map<lilypad::WlBuffer *, CBufferMemo> m_BufferMemos;
    };

}
