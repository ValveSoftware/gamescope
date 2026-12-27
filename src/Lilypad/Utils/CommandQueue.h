#pragma once

#include <Lilypad/Utils/Waitable.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <vector>

namespace lilypad
{

    class CommandQueue
    {
    public:
        void Emit( std::function<void()> func )
        {
            {
                std::unique_lock lock{ m_mutex };
                m_pending.push_back( std::move( func ) );
            }
            m_cond.notify_one();
        }

        template <typename Self>
        void EmitAndWait( this Self &self, std::function<void()> func )
        {
            std::mutex mutex;
            std::condition_variable cond;
            bool done = false;
            self.Emit( [&]
            {
                func();
                // Notified under the lock, which the waiter needs before it can return and destroy these.
                std::unique_lock lock{ mutex };
                done = true;
                cond.notify_one();
            } );
            std::unique_lock lock{ mutex };
            cond.wait( lock, [&done] { return done; } );
        }

        void Wait()
        {
            std::unique_lock lock{ m_mutex };
            m_cond.wait( lock, [this] { return !m_pending.empty(); } );
        }

        bool Dispatch()
        {
            {
                std::unique_lock lock{ m_mutex };
                m_active.swap( m_pending );
            }

            if ( m_active.empty() )
                return false;

            for ( auto &func : m_active )
                func();

            m_active.clear();
            return true;
        }

    private:
        std::mutex m_mutex;
        std::condition_variable m_cond;
        std::vector<std::function<void()>> m_pending;
        std::vector<std::function<void()>> m_active;
    };

    class PollableCommandQueue final : public CommandQueue, public IWaitable
    {
    public:
        void Emit( std::function<void()> func )
        {
            CommandQueue::Emit( std::move( func ) );
            m_nudge.Nudge();
        }

        int GetFD() override
        {
            return m_nudge.GetFD();
        }

        void OnPollIn() override
        {
            m_nudge.Drain();
        }

    private:
        NudgeWaitable m_nudge;
    };

}
