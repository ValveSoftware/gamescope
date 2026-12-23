#pragma once

#include <Lilypad/Utils/ObserverList.h>
#include <Lilypad/Wayland/Utils/WaylandDisplay.h>
#include <Lilypad/Wayland/Utils/WaylandListener.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>
#include <Lilypad/Wayland/Core/wl_surface.h>

#include <cmath>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

namespace lilypad
{

    class Seat;

    class ISeatObserver
    {
    public:
        virtual ~ISeatObserver() = default;
        virtual void OnPointerFocusChanged( Seat &, wl_client *, wl_client * ) {}
        virtual void OnKeyboardFocusChanged( Seat &, wl_client *, wl_client * ) {}
        virtual void OnSeatDestroyed( Seat & ) {}
    };

    class WlPointer : public WaylandResource
    {
    public:
        static constexpr const char *k_CursorRoleName = "wl_pointer-cursor";
        WL_PROTO_DEFINE( wl_pointer, 9 );

        WlPointer( WaylandResourceDesc desc, Seat *seat )
            : WaylandResource{ desc }
            , m_seat{ seat }
        {
        }

        static WlPointer *TryFromResource( wl_resource *resource )
        {
            return WaylandResource::TryFromWlResource<WlPointer>( resource );
        }

        Seat *GetSeat() const { return m_seat; }

        void OnResourceDestroyed() override;

        void wire_set_cursor( uint32_t serial, wl_resource *surface, int32_t hotspotX, int32_t hotspotY );

        void SendFrame()
        {
            m_sentAxisSource = false;
            if ( m_version >= WL_POINTER_FRAME_SINCE_VERSION )
                wl_pointer_send_frame( m_resource );
        }

    private:
        friend class Seat;

        Seat *m_seat = nullptr;
        uint32_t m_enterSerial = 0;
        bool m_hasEnterSerial = false;
        bool m_sentAxisSource = false;
    };

    class WlKeyboard : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_keyboard, 9 );

        WlKeyboard( WaylandResourceDesc desc, Seat *seat )
            : WaylandResource{ desc }
            , m_seat{ seat }
        {
        }

        void OnResourceDestroyed() override;

    private:
        friend class Seat;

        Seat *m_seat = nullptr;
    };

    class WlTouch : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_touch, 9 );

        WlTouch( WaylandResourceDesc desc, Seat *seat )
            : WaylandResource{ desc }
            , m_seat{ seat }
        {
        }

        void OnResourceDestroyed() override;

    private:
        friend class Seat;

        Seat *m_seat = nullptr;
    };

    class WlSeat : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_seat, 9 );

        WlSeat( WaylandResourceDesc desc, Seat *seat );

        static WlSeat *TryFromResource( wl_resource *resource )
        {
            return WaylandResource::TryFromWlResource<WlSeat>( resource );
        }

        Seat *GetSeat() const { return m_seat; }

        void OnResourceDestroyed() override;

        void wire_get_pointer( uint32_t id );
        void wire_get_keyboard( uint32_t id );
        void wire_get_touch( uint32_t id );

    private:
        friend class Seat;

        Seat *m_seat = nullptr;
    };

    struct KeyboardModifiers
    {
        uint32_t depressed = 0;
        uint32_t latched = 0;
        uint32_t locked = 0;
        uint32_t group = 0;

        bool operator == ( const KeyboardModifiers & ) const = default;
    };

    class SeatKeyboard
    {
    public:
        SeatKeyboard() = default;
        ~SeatKeyboard();

        SeatKeyboard( const SeatKeyboard & ) = delete;
        SeatKeyboard &operator = ( const SeatKeyboard & ) = delete;

        // Passing null clears the keymap. Fails without replacing the current one if sharing fails.
        bool SetKeymap( xkb_keymap *keymap );
        void SetRepeatInfo( int32_t rate, int32_t delay );

        // Updates pressed keys and returns true if modifiers changed. Call after sending the key event.
        bool UpdateKey( uint32_t key, bool pressed );

        // Overrides modifier state directly without updating xkb state.
        void SetModifiers( const KeyboardModifiers &modifiers ) { m_modifiers = modifiers; }

        xkb_keymap *GetKeymap() const { return m_keymap; }
        xkb_state *GetXkbState() const { return m_state; }
        const KeyboardModifiers &GetModifiers() const { return m_modifiers; }
        std::span<const uint32_t> GetPressedKeys() const { return m_pressedKeys; }

    private:
        friend class Seat;

        bool ReadModifiers();
        static int CreateReadOnlyFile( const char *data, size_t size );

        Seat *m_seat = nullptr;

        xkb_keymap *m_keymap = nullptr;
        xkb_state *m_state = nullptr;
        std::string m_keymapText;
        int m_keymapFd = -1;
        uint32_t m_keymapSize = 0;

        int32_t m_repeatRate = 25;
        int32_t m_repeatDelay = 600;

        KeyboardModifiers m_modifiers;
        std::vector<uint32_t> m_pressedKeys;
    };

    struct SeatCursorRequest
    {
        wl_client *client = nullptr;
        uint32_t serial = 0;
        WlSurface *surface = nullptr;
        int32_t hotspotX = 0;
        int32_t hotspotY = 0;
    };

    class Seat
    {
    public:
        static constexpr uint32_t Capabilities = WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_TOUCH;

        Seat( WaylandDisplay *display, std::string name );
        ~Seat();

        Seat( const Seat & ) = delete;
        Seat &operator = ( const Seat & ) = delete;

        void AddObserver( ISeatObserver *observer );
        void RemoveObserver( ISeatObserver *observer );

        WaylandDisplay *GetDisplay() const { return m_display; }

        bool ValidateEventSerial( wl_client *wlClient, uint32_t serial ) const;

        //
        // Pointer
        //

        void PointerEnter( WlSurface *surface, double sx, double sy );
        void PointerClearFocus();

        // Updates pointer coordinates without sending a motion event.
        void PointerWarp( double sx, double sy );
        void PointerMotion( uint32_t time, double sx, double sy );

        uint32_t PointerButton( uint32_t time, uint32_t button, bool pressed );

        // value120 is 0 for continuous scrolling, and a value of 0 ends the axis.
        void PointerAxis( uint32_t time, wl_pointer_axis orientation, double value, int32_t value120,
            wl_pointer_axis_source source, wl_pointer_axis_relative_direction direction );
        void PointerFrame();

        WlSurface *GetPointerFocus() const { return m_pointer.focus; }
        wl_client *GetPointerFocusClient() const { return m_pointer.focus ? m_pointer.focus->GetClient() : nullptr; }
        double GetPointerX() const { return m_pointer.sx; }
        double GetPointerY() const { return m_pointer.sy; }
        size_t GetPointerButtonCount() const { return m_pointer.buttons.size(); }

        void SetCursorRequestHandler( std::function<void( const SeatCursorRequest & )> handler )
        {
            m_cursorRequestHandler = std::move( handler );
        }

        //
        // Keyboard
        //

        void SetKeyboard( SeatKeyboard *keyboard );

        void KeyboardEnter( WlSurface *surface );
        void KeyboardClearFocus();
        void KeyboardKey( uint32_t time, uint32_t key, bool pressed );
        void KeyboardSendModifiers( const KeyboardModifiers &modifiers );

        SeatKeyboard *GetKeyboard() const { return m_keyboard.device; }
        WlSurface *GetKeyboardFocus() const { return m_keyboard.focus; }
        wl_client *GetKeyboardFocusClient() const { return m_keyboard.focus ? m_keyboard.focus->GetClient() : nullptr; }

        //
        // Touch
        //

        uint32_t TouchDown( WlSurface *surface, uint32_t time, int32_t id, double sx, double sy );
        uint32_t TouchUp( uint32_t time, int32_t id );
        void TouchMotion( uint32_t time, int32_t id, double sx, double sy );
        void TouchFrame();

        WlSurface *GetTouchSurface( int32_t id );

        const std::string &GetName() const { return m_name; }

    private:
        friend class WlSeat;
        friend class WlPointer;
        friend class WlKeyboard;
        friend class WlTouch;
        friend class SeatKeyboard;

        struct AxisAccumulator
        {
            int32_t value120 = 0;
            int32_t last120 = 0;
            double value = 0.0;
        };

        struct SerialRing
        {
            static constexpr size_t Capacity = 128;

            struct Range
            {
                uint32_t minIncl = 0;
                uint32_t maxIncl = 0;
            };

            Range data[Capacity]{};
            size_t count = 0;
            size_t end = 0;

            void Record( uint32_t serial );
            bool Contains( uint32_t serial, uint32_t currentDisplaySerial ) const;
        };

        struct Client
        {
            std::vector<WlSeat *> seats;
            std::vector<WlPointer *> pointers;
            std::vector<WlKeyboard *> keyboards;
            std::vector<WlTouch *> touches;

            AxisAccumulator axis[2];
            bool needsTouchFrame = false;
            SerialRing serials;

            bool IsEmpty() const
            {
                return seats.empty() && pointers.empty() && keyboards.empty() && touches.empty();
            }
        };

        // Kept until TouchUp since the client still needs the up event even if the surface is destroyed.
        struct TouchPoint
        {
            int32_t id = 0;
            wl_client *client = nullptr;
            Rc<WlSurface> surface;
        };

        struct PressedButton
        {
            uint32_t button = 0;
            uint32_t count = 0;
        };

        static void Unlink( WaylandListener &listener );

        Client *FindClient( wl_client *client );
        const Client *FindClient( wl_client *client ) const;
        Client *GetPointerClient();
        Client *GetKeyboardClient();

        void SendKeymap( WlKeyboard *resource );
        void SendRepeatInfo( WlKeyboard *resource );
        void SendKeyboardEnter( WlKeyboard *resource, uint32_t serial );
        void KeyboardLeaveInternal( bool notify );

        void NotifyPointerFocusChanged( wl_client *oldClient, wl_client *newClient );
        void NotifyKeyboardFocusChanged( wl_client *oldClient, wl_client *newClient );

        void OnTouchCreated( WlTouch *touch );
        void OnKeyboardCreated( WlKeyboard *resource );
        void OnKeymapChanged();
        void OnRepeatInfoChanged();

        TouchPoint *FindTouchPoint( int32_t id );
        Client *GetTouchClient( int32_t id );

        template <typename T>
        void Remove( wl_client *wlClient, std::vector<T *> Client::*list, T *object )
        {
            auto iter = m_clients.find( wlClient );
            if ( iter == m_clients.end() )
                return;

            std::erase( iter->second.*list, object );
            if ( !iter->second.IsEmpty() )
                return;

            m_clients.erase( iter );
            // Clear stale touch points so a newly allocated wl_client at the same address can't inherit them.
            std::erase_if( m_touchPoints, [wlClient]( const TouchPoint &point ) { return point.client == wlClient; } );
        }

        uint32_t NextSerial();
        uint32_t NextSerial( Client &client );

        void SendPointerEnter( WlPointer *pointer, uint32_t serial, WlSurface *surface, double sx, double sy );
        void PointerLeaveInternal( bool notify );

        void OnSeatBound( WlSeat *seat );
        void OnPointerCreated( WlPointer *pointer );

        WaylandDisplay *m_display = nullptr;
        std::string m_name;
        Rc<WaylandGlobal> m_global;

        std::unordered_map<wl_client *, Client> m_clients;

        struct
        {
            WlSurface *focus = nullptr;
            double sx = NAN;
            double sy = NAN;
            std::vector<PressedButton> buttons;
        } m_pointer;
        WaylandListener m_pointerFocusDestroyed;

        struct
        {
            SeatKeyboard *device = nullptr;
            WlSurface *focus = nullptr;
        } m_keyboard;
        WaylandListener m_keyboardFocusDestroyed;

        std::vector<TouchPoint> m_touchPoints;
        ObserverList<ISeatObserver> m_observers;

        std::function<void( const SeatCursorRequest & )> m_cursorRequestHandler;
    };

    inline const struct wl_pointer_interface WlPointer::Implementation =
    {
        WL_PROTO_WIRE( WlPointer, set_cursor ),
        WL_PROTO_DESTROY( release ),
    };

    inline const struct wl_keyboard_interface WlKeyboard::Implementation =
    {
        WL_PROTO_DESTROY( release ),
    };

    inline const struct wl_touch_interface WlTouch::Implementation =
    {
        WL_PROTO_DESTROY( release ),
    };

    inline const struct wl_seat_interface WlSeat::Implementation =
    {
        WL_PROTO_WIRE( WlSeat, get_pointer ),
        WL_PROTO_WIRE( WlSeat, get_keyboard ),
        WL_PROTO_WIRE( WlSeat, get_touch ),
        WL_PROTO_DESTROY( release ),
    };

}
