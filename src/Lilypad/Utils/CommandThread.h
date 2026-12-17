#pragma once

#include <Lilypad/Utils/CommandQueue.h>

#include <functional>
#include <thread>

namespace lilypad
{

    class CommandThread
    {
    public:
        CommandThread(std::function<void()> onService = nullptr)
            : m_onService{ std::move( onService ) }
            , m_thread{ [this]() { this->ServiceThread(); } }
        {
        }

        ~CommandThread()
        {
            Shutdown();
            m_thread.join();
        }

        void Shutdown()
        {
            if (!IsRunning())
                return;

            Emit([this]()
            {
                m_running = false;
            });
        }

        bool IsRunning()
        {
            return m_running;
        }

        void Emit(std::function<void()> func)
        {
            m_queue.Emit(std::move(func));
        }

        void EmitAndWait(std::function<void()> func)
        {
            m_queue.EmitAndWait(std::move(func));
        }

        void Sync()
        {
            EmitAndWait([](){});
        }

        pthread_t GetThreadHandle()
        {
            return m_thread.native_handle();
        }
    private:
        void ServiceThread()
        {
            do
            {
                m_queue.Wait();

                if ( m_queue.Dispatch() && m_onService )
                    m_onService();
            } while (m_running);
        }

        CommandQueue m_queue;

        std::function<void()> m_onService;

        std::atomic<bool> m_running = true;
        std::thread m_thread;
    };

}
