#pragma once

#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

#include <Lilypad/Utils/RawPointer.h>
#include <Lilypad/Utils/Time.h>

namespace lilypad
{
    class IWaitable
    {
    public:
        virtual ~IWaitable()
        {
        }

        virtual int GetFD()
        {
            return -1;
        }

        virtual void OnPollIn()
        {
        }
        virtual void OnPollOut()
        {
        }
        virtual void OnPollHangUp()
        {
            // g_WaitableLog.errorf("IWaitable hung up. Aborting.");
            abort();
        }

        void HandleEvents( u32 events )
        {
            if ( events & EPOLLIN )
                this->OnPollIn();
            if ( events & EPOLLOUT )
                this->OnPollOut();
            if ( events & EPOLLHUP )
                this->OnPollHangUp();
        }

        static void Drain( int fd )
        {
            if ( fd < 0 )
                return;

            char buf[1024];
            for ( ;; )
            {
                if ( read( fd, buf, sizeof( buf ) ) < 0 )
                {
                    if ( errno != EAGAIN )
                    {
                        // g_WaitableLog.errorf_errno("Failed to drain NudgeWaitable");
                    }
                    break;
                }
            }
        }
    };

    class NudgeWaitable final : public IWaitable
    {
    public:
        NudgeWaitable()
        {
            if ( pipe2( m_fds, O_CLOEXEC | O_NONBLOCK ) != 0 )
                Shutdown();
        }

        ~NudgeWaitable()
        {
            Shutdown();
        }

        void Shutdown()
        {
            for ( size_t i = 0; i < std::size( m_fds ); i++ )
            {
                if ( m_fds[i] >= 0 )
                {
                    close( m_fds[i] );
                    m_fds[i] = -1;
                }
            }
        }

        void Drain()
        {
            IWaitable::Drain( m_fds[0] );
        }

        void OnPollIn() final
        {
            Drain();
        }

        bool Nudge()
        {
            return write( m_fds[1], "\n", 1 ) >= 0;
        }

        int GetFD() final
        {
            return m_fds[0];
        }

    private:
        int m_fds[2] = { -1, -1 };
    };


    class CFunctionWaitable final : public IWaitable
    {
    public:
        CFunctionWaitable( int fd, std::function<void()> pollFunc = nullptr )
            : m_fd{ fd }
            , m_pollFunc{ pollFunc }
        {
        }

        void OnPollIn() final
        {
            if ( m_pollFunc )
                m_pollFunc();
        }

        void Drain()
        {
            IWaitable::Drain( m_fd );
        }

        int GetFD() final
        {
            return m_fd;
        }

    private:
        int m_fd;
        std::function<void()> m_pollFunc;
    };

    class ITimerWaitable : public IWaitable
    {
    public:
        ITimerWaitable()
        {
            m_fd = timerfd_create( CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC );
            if ( m_fd < 0 )
            {
                // g_WaitableLog.errorf_errno("Failed to create timerfd.");
                abort();
            }
        }

        ~ITimerWaitable()
        {
            Shutdown();
        }

        void Shutdown()
        {
            if ( m_fd >= 0 )
            {
                close( m_fd );
                m_fd = -1;
            }
        }

        void ArmTimer( Time wakeupTime, bool interval = false )
        {
            timespec wakeupTimeSpec = wakeupTime.ToTimespec();

            itimerspec timerspec =
            {
                .it_interval = interval ? wakeupTimeSpec : timespec{},
                .it_value = interval ? timespec{} : wakeupTimeSpec,
            };
            if ( timerfd_settime( m_fd, TFD_TIMER_ABSTIME, &timerspec, NULL ) < 0 )
            {
                // g_WaitableLog.errorf_errno("timerfd_settime failed!");
            }
        }

        void DisarmTimer()
        {
            ArmTimer( Time{}, false );
        }

        int GetFD()
        {
            return m_fd;
        }

    private:
        int m_fd = -1;
    };

    class CTimerFunction final : public ITimerWaitable
    {
    public:
        CTimerFunction( std::function<void()> pollFunc )
            : m_pollFunc{ pollFunc }
        {
        }

        void OnPollIn() final
        {
            m_pollFunc();
        }

    private:
        std::function<void()> m_pollFunc;
    };

    template <size_t MaxEvents = 1024>
    class Waiter
    {
    public:
        Waiter()
            : m_epollFd{ epoll_create1( EPOLL_CLOEXEC ) }
        {
            AddWaitable( &m_nudge );
        }

        ~Waiter()
        {
            Shutdown();
        }

        void Shutdown()
        {
            if ( !m_running )
                return;

            m_running = false;
            Nudge();

            if ( m_epollFd >= 0 )
            {
                close( m_epollFd );
                m_epollFd = -1;
            }
        }

        bool AddWaitable( IWaitable *waitable, u32 events = EPOLLIN | EPOLLHUP )
        {
            epoll_event event = {
                .events = events,
                .data =
                    {
                        .ptr = reinterpret_cast<void *>( waitable ),
                    },
            };

            if ( epoll_ctl( m_epollFd, EPOLL_CTL_ADD, waitable->GetFD(), &event ) != 0 )
            {
                // g_WaitableLog.errorf_errno("Failed to add waitable");
                return false;
            }

            return true;
        }

        void RemoveWaitable( IWaitable *waitable )
        {
            epoll_ctl( m_epollFd, EPOLL_CTL_DEL, waitable->GetFD(), nullptr );
        }

        int PollEvents( int nTimeOut = -1 )
        {
            epoll_event events[MaxEvents];

            for ( ;; )
            {
                int eventCount = epoll_wait( m_epollFd, events, MaxEvents, nTimeOut );

                if ( !m_running )
                    return 0;

                if ( eventCount < 0 )
                {
                    if ( errno == EAGAIN || errno == EINTR )
                        continue;

                    // g_WaitableLog.errorf_errno("Failed to epoll_wait in AsyncWaiter");
                    return eventCount;
                }

                for ( int i = 0; i < eventCount; i++ )
                {
                    epoll_event &event = events[i];

                    IWaitable *waitable = reinterpret_cast<IWaitable *>( event.data.ptr );
                    waitable->HandleEvents( event.events );
                }

                return eventCount;
            }
        }

        bool Nudge()
        {
            return m_nudge.Nudge();
        }

        bool IsRunning()
        {
            return m_running;
        }

    private:
        std::atomic<bool> m_running = { true };
        NudgeWaitable m_nudge;

        int m_epollFd = -1;
    };

    template <typename WaitableType = RawPointer<IWaitable>, size_t MaxEvents = 1024>
    class AsyncWaiter : private Waiter<MaxEvents>
    {
    public:
        AsyncWaiter( const char *threadName )
            : m_thread{ [cWaiter = this, cName = threadName]() { cWaiter->WaiterThreadFunc( cName ); } }
        {
            if constexpr ( UseTracking() )
            {
                m_added.reserve( 32 );
                m_removed.reserve( 32 );
            }
        }

        ~AsyncWaiter()
        {
            Shutdown();
        }

        void Shutdown()
        {
            Waiter<MaxEvents>::Shutdown();

            if ( m_thread.joinable() )
                m_thread.join();

            if constexpr ( UseTracking() )
            {
                {
                    std::unique_lock lock( m_addedMutex );
                    m_added.clear();
                }

                {
                    std::unique_lock lock( m_removedMutex );
                    m_removed.clear();
                }
            }
        }

        bool AddWaitable( WaitableType waitable, u32 events = EPOLLIN | EPOLLHUP )
        {
            if constexpr ( UseTracking() )
            {
                if ( !waitable->HasLiveReferences() )
                    return false;

                std::unique_lock lock( m_addedMutex );

                if ( !Waiter<MaxEvents>::AddWaitable( waitable.get(), events ) )
                    return false;

                m_added.emplace_back( waitable );
                return true;
            }
            else
            {
                return Waiter<MaxEvents>::AddWaitable( waitable.get(), events );
            }
        }

        void RemoveWaitable( WaitableType waitable )
        {
            if constexpr ( UseTracking() )
            {
                if ( !waitable->HasLiveReferences() )
                    return;

                std::unique_lock lock( m_removedMutex );
                m_removed.emplace_back( waitable.get() );
            }

            Waiter<MaxEvents>::RemoveWaitable( waitable.get() );
        }

        void WaiterThreadFunc( const char *threadName )
        {
            pthread_setname_np( pthread_self(), threadName );

            while ( this->IsRunning() )
            {
                Waiter<MaxEvents>::PollEvents();

                if constexpr ( UseTracking() )
                {
                    std::scoped_lock lock( m_addedMutex, m_removedMutex );
                    for ( auto &removed : m_removed )
                        std::erase( m_added, removed );
                    m_removed.clear();
                }
            }
        }

    private:
        static constexpr bool UseTracking()
        {
            return !std::is_same<WaitableType, RawPointer<IWaitable>>::value;
        }

        std::thread m_thread;

        // Avoids bubble in the waiter thread func where lifetimes
        // of objects (eg. shared_ptr) could be too short.
        // Eg. RemoveWaitable but still processing events, or about
        // to start processing events.
        std::mutex m_addedMutex;
        std::vector<WaitableType> m_added;

        std::mutex m_removedMutex;
        std::vector<WaitableType> m_removed;
    };


} // namespace lilypad
