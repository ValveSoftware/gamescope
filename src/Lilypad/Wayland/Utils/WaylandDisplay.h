#pragma once

#include <Lilypad/Wayland/Utils/WaylandInclude.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>
#include <Lilypad/Wayland/Utils/WaylandClient.h>
#include <Lilypad/Wayland/Utils/WaylandListener.h>

#include <Lilypad/DRM/DrmModifierProvider.h>
#include <Lilypad/DRM/ShmFormatProvider.h>

#include <Lilypad/Utils/Waitable.h>
#include <Lilypad/Utils/CommandThread.h>
#include <Lilypad/Utils/DeletePtr.h>
#include <Lilypad/Utils/Rc.h>
#include <Lilypad/Utils/Registry.h>
#include <Lilypad/Core/Log.h>

#include <atomic>
#include <cassert>
#include <memory>
#include <unordered_set>

namespace lilypad
{
    class WaylandDisplay : public IWaitable
    {
    public:
        WaylandDisplay()
            : m_display{ wl_display_create() }
            , m_eventLoop{ wl_display_get_event_loop(m_display) }
            , m_fd{ wl_event_loop_get_fd(m_eventLoop) }
            , m_thread{ [this](){ this->OnService(); } }
            , m_listenerClientCreated{ [this](void *data)
            {
                OnClientCreated(reinterpret_cast<wl_client *>(data));
            } }
        {
            wl_display_add_client_created_listener(m_display, m_listenerClientCreated.Get());

            wl_display_set_global_filter(m_display, [](const wl_client* client, const wl_global* global, void* data) -> bool
            {
                WaylandDisplay* display = reinterpret_cast<WaylandDisplay*>(data);
                return display->GlobalFilter(client, global);
            }, this);
        }

        ~WaylandDisplay()
        {
            m_destructing = true;
            m_alive->store(false, std::memory_order_release);
        }

        std::shared_ptr<std::atomic<bool>> GetAliveToken() const { return m_alive; }

        virtual int GetFD()
        {
            return m_fd;
        }

        virtual void OnPollIn()
        {
            // Service this on the main Wayland display thread
            // such that we don't have the overhead of
            // pipes for everything that wants to push to it.
            //
            // Wait for the poll to be done before continuing...
            // Otherwise we will just hit pollin again.
            m_thread.EmitAndWait([this]()
            {
                if (!m_display)
                    return;

                int ret = wl_event_loop_dispatch(m_eventLoop, 0);
                if (ret < 0)
                {
                    // Oh no.
                    return;
                }
                wl_display_flush_clients(m_display);
            });
        }

        void Emit(std::function<void()> func)
        {
            m_thread.Emit(std::move(func));
        }

        void EmitAndWait(std::function<void()> func)
        {
            // Queued behind the command that is running, it would never run.
            if (IsCommandThread())
                func();
            else
                m_thread.EmitAndWait(std::move(func));
        }

        void OnService()
        {
            if (m_display)
                wl_display_flush_clients(m_display);
        }

        // Commands still run after the display is destroyed.
        void Destroy()
        {
            assert(IsCommandThread());

            wl_display_destroy_clients(m_display);
            // A global cannot outlive its wl_display.
            m_protocols.clear();
            m_display = nullptr;
            m_eventLoop = nullptr;
        }

        wl_display *GetWlDisplay() const { return m_display; }
        wl_event_loop *GetEventLoop() const { return m_eventLoop; }

        bool MakeAvailable(const char *prefix = "lilypad")
        {
            // Find an available socket slot and make it.
            for (int i = 0; i < 128; i++)
            {
                snprintf(m_socketName, sizeof(m_socketName), "%s-%d", prefix, i);
                int ret = wl_display_add_socket(m_display, m_socketName);
                if (ret == 0)
                {
                    log_info(wayland, "Opened Wayland socket on: {}", m_socketName);
                    m_available = true;
                    return true;
                }
            }

            return false;
        }

        template <typename T>
        void AddProtocol()
        {
            m_protocols.emplace_back(std::make_unique<T>(m_display));
        }

        template <typename T>
        void AddGlobal()
        {
            WaylandGlobal::Create<T>(m_display);
        }

        bool GlobalFilter(const wl_client *client, const wl_global *global)
        {
            if ( m_destructing )
                return false;

            //const wl_interface *interface = wl_global_get_interface(global);
            return true;
        }

        u32 NextSerial()
        {
            return wl_display_next_serial(m_display);
        }

        void OnClientCreated(wl_client *client)
        {
            new WaylandClient{ this, client };
        }

        void LinkDrmModifierProvider(Rc<IDrmModifierProvider> provider, dev_t device)
        {
            m_modifierProvider = std::move(provider);
            m_drmDevice = device;
        }

        const Rc<IDrmModifierProvider> &GetDrmModifierProvider() const { return m_modifierProvider; }
        dev_t GetDrmDevice() const { return m_drmDevice; }

        void LinkShmFormatProvider(Rc<IShmFormatProvider> provider)
        {
            m_shmFormatProvider = std::move(provider);
        }

        const Rc<IShmFormatProvider> &GetShmFormatProvider() const { return m_shmFormatProvider; }

        bool IsCommandThread()
        {
            return pthread_self() == m_thread.GetThreadHandle();
        }

        template <typename T>
        void RegisterObject( T* pObject ) { m_objects.Register( pObject ); }

        template <typename T>
        void UnregisterObject( T* pObject ) { m_objects.Unregister( pObject ); }

        template <typename T>
        std::vector<Rc<T>> GetObjects() { return m_objects.GetObjects<T>(); }

    private:
        DeletePtr<wl_display, wl_display_destroy> m_display;
        wl_event_loop *m_eventLoop = nullptr;
        int m_fd = -1; // not owned.
        std::vector<std::unique_ptr<IWaylandProtocol>> m_protocols;

        bool m_destructing = false;
        std::shared_ptr<std::atomic<bool>> m_alive = std::make_shared<std::atomic<bool>>(true);

        Rc<IDrmModifierProvider> m_modifierProvider;
        dev_t m_drmDevice = 0;
        Rc<IShmFormatProvider> m_shmFormatProvider;

        bool m_available = false;
        char m_socketName[32]{};

        CommandThread m_thread;

        WaylandListener m_listenerClientCreated;

        Registry m_objects;
    };

}
