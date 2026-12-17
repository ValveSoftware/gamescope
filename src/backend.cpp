#include "backend.h"
#include "Backends/DeferredBackend.h"
#include "vblankmanager.hpp"
#include "convar.h"
#include "wlserver.hpp"

#include <Lilypad/Wayland/Core/wl_buffer.h>

extern void sleep_until_nanos(uint64_t nanos);
extern bool env_to_bool(const char *env);

extern bool g_bAllowDeferredBackend;

namespace gamescope
{
    ConVar<std::string> cv_backend( "backend", "auto", "Override the backend selection (auto-detected or specified on the command line)." );

    ConVar<VirtualConnectorStrategy> cv_backend_virtual_connector_strategy( "backend_virtual_connector_strategy", VirtualConnectorStrategies::SingleApplication );

    /////////////
    // IBackend
    /////////////

    static IBackend *s_pBackend = nullptr;

    IBackend *IBackend::Get()
    {
        return s_pBackend;
    }

    bool IBackend::Set( IBackend *pBackend )
    {
        if ( s_pBackend )
        {
            delete s_pBackend;
            s_pBackend = nullptr;
        }

        if ( pBackend )
        {
            s_pBackend = pBackend;
            if ( !s_pBackend->Init() )
            {
                if ( g_bAllowDeferredBackend )
                {
                    s_pBackend = new CDeferredBackend( pBackend );
                    if ( !s_pBackend->Init() )
                    {
                        delete s_pBackend;
                        s_pBackend = nullptr;
                        return false;
                    }
                }
                else
                {
                    delete s_pBackend;
                    s_pBackend = nullptr;
                    return false;
                }
            }
        }

        return true;
    }

    /////////////////
    // CBaseBackendFb
    /////////////////

    CBaseBackendFb::CBaseBackendFb() = default;

    CBaseBackendFb::~CBaseBackendFb() = default;

    uint32_t CBaseBackendFb::AddRef()
    {
        std::lock_guard<std::mutex> lock( m_mutBufferLock );
        uint32_t uRefCount = RcObjectOverridable::AddRef();
        if ( !uRefCount && m_pClientBuffer && !m_pReleasePoint )
        {
            m_pClientBufferLock = m_pClientBuffer.get();
        }

        return uRefCount;
    }
    uint32_t CBaseBackendFb::Release()
    {
        // The last public ref drops the private one it took, which can delete this.
        PrivateRc<CBaseBackendFb> pThis = this;
        lilypad::Rc<lilypad::WlBuffer> pDroppedLock;
        std::shared_ptr<CReleaseTimelinePoint> pDroppedRelease;
        uint32_t uRefCount = 0;
        {
            std::lock_guard<std::mutex> lock( m_mutBufferLock );
            uRefCount = RcObjectOverridable::Release();
            if ( !uRefCount )
            {
                pDroppedRelease = std::move( m_pReleasePoint );
                pDroppedLock = std::move( m_pClientBufferLock );
            }
        }

        return uRefCount;
    }

    void CBaseBackendFb::SetBuffer( lilypad::WlBuffer *pClientBuffer )
    {
        lilypad::Rc<lilypad::WlBuffer> pOldLock;
        std::shared_ptr<CReleaseTimelinePoint> pOldRelease;
        {
            std::lock_guard<std::mutex> lock( m_mutBufferLock );
            if ( m_pClientBuffer.get() == pClientBuffer )
            {
                pOldRelease = std::move( m_pReleasePoint );
                if ( GetRefCount() && m_pClientBuffer && !m_pClientBufferLock )
                    m_pClientBufferLock = m_pClientBuffer.get();
                return;
            }

            assert( m_pClientBuffer == nullptr );
            m_pClientBuffer = pClientBuffer;
            if ( GetRefCount() && m_pClientBuffer )
            {
                pOldLock = std::move( m_pClientBufferLock );
                m_pClientBufferLock = m_pClientBuffer.get();
            }

            pOldRelease = std::move( m_pReleasePoint );
        }
    }

    void CBaseBackendFb::SetReleasePoint( std::shared_ptr<CReleaseTimelinePoint> pReleasePoint )
    {
        lilypad::Rc<lilypad::WlBuffer> pOldLock;
        lilypad::PrivateRc<lilypad::WlBuffer> pOldBuffer;
        std::shared_ptr<CReleaseTimelinePoint> pOldRelease;
        {
            std::lock_guard<std::mutex> lock( m_mutBufferLock );
            if ( m_pReleasePoint == pReleasePoint )
                return;

            pOldRelease = std::move( m_pReleasePoint );
            m_pReleasePoint = std::move( pReleasePoint );

            if ( m_pReleasePoint && m_pClientBuffer )
            {
                pOldLock = std::move( m_pClientBufferLock );
                pOldBuffer = std::move( m_pClientBuffer );
            }
        }
    }

    /////////////////////////
    // CBaseBackendConnector
    /////////////////////////

    VBlankScheduleTime CBaseBackendConnector::FrameSync()
    {
        VBlankScheduleTime schedule = GetVBlankTimer().CalcNextWakeupTime( false );
        sleep_until_nanos( schedule.ulScheduledWakeupPoint );
        return schedule;
    }

    /////////////////
    // CBaseBackend
    /////////////////

    bool CBaseBackend::NeedsFrameSync() const
    {
        const bool bForceTimerFd = env_to_bool( getenv( "GAMESCOPE_DISABLE_TIMERFD" ) );
        return bForceTimerFd;
    }

    ConVar<bool> cv_touch_external_display_trackpad( "touch_external_display_trackpad", false, "If we are using an external display, should we treat the internal display's touch as a trackpad insteaad?" );
    ConVar<TouchClickMode> cv_touch_click_mode( "touch_click_mode", TouchClickModes::Left, "The default action to perform on touch." );
    TouchClickMode CBaseBackend::GetTouchClickMode()
    {
        if ( cv_touch_external_display_trackpad && this->GetCurrentConnector() )
        {
            gamescope::GamescopeScreenType screenType = this->GetCurrentConnector()->GetScreenType();
            if ( screenType == gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL && cv_touch_click_mode == TouchClickMode::Passthrough )
                return TouchClickMode::Trackpad;
        }

        return cv_touch_click_mode;
    }

    void CBaseBackend::DumpDebugInfo()
    {
        console_log.infof( "Uses Modifiers: %s", this->UsesModifiers() ? "true" : "false" );
        console_log.infof( "Supports Plane Hardware Cursor: %s (not relevant for nested backends)", this->SupportsPlaneHardwareCursor() ? "true" : "false" );
        console_log.infof( "Supports Tearing: %s", this->SupportsTearing() ? "true" : "false" );
        console_log.infof( "Uses Vulkan Swapchain: %s", this->UsesVulkanSwapchain() ? "true" : "false" );
        console_log.infof( "Is Session Based: %s", this->IsSessionBased() ? "true" : "false" );
        console_log.infof( "Supports Explicit Sync: %s", this->SupportsExplicitSync() ? "true" : "false" );
        console_log.infof( "Current Screen Type: %s", this->GetScreenType() == GAMESCOPE_SCREEN_TYPE_INTERNAL ? "Internal" : "External" );
        console_log.infof( "Is Visible: %s", this->IsVisible() ? "true" : "false" );
        console_log.infof( "Is Paused: %s", this->IsPaused() ? "true" : "false" );
        console_log.infof( "Needs Frame Sync: %s", this->NeedsFrameSync() ? "true" : "false" );
        console_log.infof( "VRR Active: %s", this->GetCurrentConnector()->IsVRRActive() ? "true" : "false" );
        console_log.infof( "Total Presents Queued: %lu", this->GetCurrentConnector()->PresentationFeedback().TotalPresentsQueued() );
        console_log.infof( "Total Presents Completed: %lu", this->GetCurrentConnector()->PresentationFeedback().TotalPresentsCompleted() );
        console_log.infof( "Current Presents In Flight: %lu", this->GetCurrentConnector()->PresentationFeedback().CurrentPresentsInFlight() );
    }

    bool CBaseBackend::UsesVirtualConnectors()
    {
        return false;
    }
    std::shared_ptr<IBackendConnector> CBaseBackend::CreateVirtualConnector( uint64_t ulVirtualConnectorKey )
    {
        assert( false );
        return nullptr;
    }

    ConCommand cc_backend_info( "backend_info", "Dump debug info about the backend state",
    []( std::span<std::string_view> svArgs )
    {
        if ( !GetBackend() )
            return;

        GetBackend()->DumpDebugInfo();
    });

    ConCommand cc_backend_set_dirty( "backend_set_dirty", "Dirty the backend state and re-poll",
    []( std::span<std::string_view> svArgs )
    {
        if ( !GetBackend() )
            return;

        GetBackend()->DirtyState( true, true );
    });

}
