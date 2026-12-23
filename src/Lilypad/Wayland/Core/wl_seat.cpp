#include <Lilypad/Wayland/Core/wl_seat.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <utility>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lilypad
{

    void Seat::SerialRing::Record( uint32_t serial )
    {
        if ( count == 0 )
        {
            data[0] = { serial, serial };
            count = 1;
            end = 0;
            return;
        }

        if ( data[end].maxIncl + 1 == serial )
        {
            data[end].maxIncl = serial;
            return;
        }

        if ( count < Capacity )
            ++count;
        end = ( end + 1 ) % Capacity;
        data[end] = { serial, serial };
    }

    bool Seat::SerialRing::Contains( uint32_t serial, uint32_t currentDisplaySerial ) const
    {
        if ( count == 0 || ( currentDisplaySerial - serial ) > ( std::numeric_limits<uint32_t>::max() / 2 ) )
            return false;

        for ( size_t i = 0; i < count; ++i )
        {
            size_t idx = ( end + Capacity - i ) % Capacity;
            if ( ( serial - data[idx].minIncl ) <= ( data[idx].maxIncl - data[idx].minIncl ) )
                return true;
        }
        return false;
    }

    SeatKeyboard::~SeatKeyboard()
    {
        if ( m_seat )
            m_seat->SetKeyboard( nullptr );

        xkb_state_unref( m_state );
        xkb_keymap_unref( m_keymap );
        if ( m_keymapFd >= 0 )
            close( m_keymapFd );
    }

    bool SeatKeyboard::UpdateKey( uint32_t key, bool pressed )
    {
        auto iter = std::ranges::find( m_pressedKeys, key );
        if ( pressed == ( iter != m_pressedKeys.end() ) )
            return false;

        if ( pressed )
            m_pressedKeys.push_back( key );
        else
            m_pressedKeys.erase( iter );

        if ( !m_state )
            return false;

        xkb_state_update_key( m_state, key + 8, pressed ? XKB_KEY_DOWN : XKB_KEY_UP );
        return ReadModifiers();
    }

    bool SeatKeyboard::ReadModifiers()
    {
        KeyboardModifiers modifiers =
        {
            .depressed = xkb_state_serialize_mods( m_state, XKB_STATE_MODS_DEPRESSED ),
            .latched = xkb_state_serialize_mods( m_state, XKB_STATE_MODS_LATCHED ),
            .locked = xkb_state_serialize_mods( m_state, XKB_STATE_MODS_LOCKED ),
            .group = xkb_state_serialize_layout( m_state, XKB_STATE_LAYOUT_EFFECTIVE ),
        };
        return std::exchange( m_modifiers, modifiers ) != modifiers;
    }

    // Return a read-only fd that still allows MAP_SHARED, which sealed memfds reject on older kernels.
    int SeatKeyboard::CreateReadOnlyFile( const char *data, size_t size )
    {
        std::random_device random;

        for ( int i = 0; i < 100; i++ )
        {
            char name[64];
            snprintf( name, sizeof( name ), "/gamescope-keymap-%08x%08x", random(), random() );

            int fd = shm_open( name, O_RDWR | O_CREAT | O_EXCL, 0600 );
            if ( fd < 0 )
            {
                if ( errno == EEXIST )
                    continue;
                return -1;
            }

            int readOnlyFd = shm_open( name, O_RDONLY, 0 );
            shm_unlink( name );

            // Strip permissions so the client can't re-open it writable via /proc/self/fd.
            bool ok = readOnlyFd >= 0 && fchmod( fd, 0 ) == 0;
            if ( ok )
            {
                int ret;
                do
                {
                    ret = ftruncate( fd, size );
                } while ( ret < 0 && errno == EINTR );
                ok = ret == 0;
            }
            if ( ok )
            {
                void *map = mmap( nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
                ok = map != MAP_FAILED;
                if ( ok )
                {
                    memcpy( map, data, size );
                    munmap( map, size );
                }
            }

            close( fd );
            if ( !ok && readOnlyFd >= 0 )
            {
                close( readOnlyFd );
                readOnlyFd = -1;
            }
            return readOnlyFd;
        }

        return -1;
    }

    bool SeatKeyboard::SetKeymap( xkb_keymap *keymap )
    {
        if ( !keymap )
        {
            if ( !m_keymap )
                return true;

            xkb_state_unref( m_state );
            xkb_keymap_unref( m_keymap );
            if ( m_keymapFd >= 0 )
                close( m_keymapFd );

            m_keymap = nullptr;
            m_state = nullptr;
            m_keymapText.clear();
            m_keymapFd = -1;
            m_keymapSize = 0;
            m_modifiers = {};

            if ( m_seat )
                m_seat->OnKeymapChanged();
            return true;
        }

        char *text = xkb_keymap_get_as_string( keymap, XKB_KEYMAP_FORMAT_TEXT_V1 );
        if ( !text )
            return false;

        std::string newText( text );
        free( text );

        if ( m_keymap && m_state && m_keymapText == newText )
            return true;

        xkb_state *state = xkb_state_new( keymap );
        size_t size = newText.size() + 1;
        int fd = state ? CreateReadOnlyFile( newText.c_str(), size ) : -1;
        if ( fd < 0 )
        {
            xkb_state_unref( state );
            return false;
        }

        xkb_state_unref( m_state );
        xkb_keymap_unref( m_keymap );
        if ( m_keymapFd >= 0 )
            close( m_keymapFd );

        m_keymap = xkb_keymap_ref( keymap );
        m_state = state;
        m_keymapText = std::move( newText );
        m_keymapFd = fd;
        m_keymapSize = size;

        // Replay held keys into the new keymap, or preserve externally set modifiers if no keys are tracked.
        if ( !m_pressedKeys.empty() )
        {
            for ( uint32_t key : m_pressedKeys )
                xkb_state_update_key( m_state, key + 8, XKB_KEY_DOWN );
            ReadModifiers();
        }
        else
        {
            uint32_t numLayouts = xkb_keymap_num_layouts( keymap );
            if ( numLayouts == 0 || m_modifiers.group >= numLayouts )
                m_modifiers.group = 0;
            xkb_state_update_mask( m_state, m_modifiers.depressed, m_modifiers.latched, m_modifiers.locked, 0, 0, m_modifiers.group );
        }

        if ( m_seat )
            m_seat->OnKeymapChanged();
        return true;
    }

    void SeatKeyboard::SetRepeatInfo( int32_t rate, int32_t delay )
    {
        if ( m_repeatRate == rate && m_repeatDelay == delay )
            return;

        m_repeatRate = rate;
        m_repeatDelay = delay;

        if ( m_seat )
            m_seat->OnRepeatInfoChanged();
    }

    Seat::Seat( WaylandDisplay *display, std::string name )
        : m_display{ display }
        , m_name{ std::move( name ) }
        , m_pointerFocusDestroyed{ [this]( void * ) { PointerClearFocus(); } }
        , m_keyboardFocusDestroyed{ [this]( void * ) { KeyboardClearFocus(); } }
    {
        wl_list_init( &m_pointerFocusDestroyed.Get()->link );
        wl_list_init( &m_keyboardFocusDestroyed.Get()->link );
        m_global = WaylandGlobal::Create<WlSeat>( display->GetWlDisplay(), this );
    }

    Seat::~Seat()
    {
        m_observers.Notify( [&]( ISeatObserver &observer )
        {
            observer.OnSeatDestroyed( *this );
        } );

        Unlink( m_pointerFocusDestroyed );
        Unlink( m_keyboardFocusDestroyed );

        if ( m_keyboard.device )
            m_keyboard.device->m_seat = nullptr;

        for ( auto &[ wlClient, client ] : m_clients )
        {
            for ( WlSeat *seat : client.seats )
                seat->m_seat = nullptr;
            for ( WlPointer *pointer : client.pointers )
                pointer->m_seat = nullptr;
            for ( WlKeyboard *keyboard : client.keyboards )
                keyboard->m_seat = nullptr;
            for ( WlTouch *touch : client.touches )
                touch->m_seat = nullptr;
        }
    }

    void Seat::AddObserver( ISeatObserver *observer )
    {
        m_observers.Add( observer );
    }

    void Seat::RemoveObserver( ISeatObserver *observer )
    {
        m_observers.Remove( observer );
    }

    bool Seat::ValidateEventSerial( wl_client *wlClient, uint32_t serial ) const
    {
        if ( !wlClient || serial == 0 || !m_display || !m_display->GetWlDisplay() )
            return false;

        const Client *client = FindClient( wlClient );
        if ( !client )
            return false;

        return client->serials.Contains( serial, wl_display_get_serial( m_display->GetWlDisplay() ) );
    }

    void Seat::PointerEnter( WlSurface *surface, double sx, double sy )
    {
        assert( surface && surface->IsAlive() );

        if ( m_pointer.focus == surface )
            return;

        wl_client *oldClient = GetPointerFocusClient();
        PointerLeaveInternal( false );

        if ( Client *client = FindClient( surface->GetClient() ) )
        {
            if ( !client->pointers.empty() )
            {
                uint32_t serial = NextSerial( *client );
                for ( WlPointer *pointer : client->pointers )
                    SendPointerEnter( pointer, serial, surface, sx, sy );
            }
        }

        m_pointer.focus = surface;
        wl_resource_add_destroy_listener( surface->GetResource(), m_pointerFocusDestroyed.Get() );
        PointerWarp( sx, sy );
        // Don't carry held button state across focus changes.
        m_pointer.buttons.clear();

        if ( oldClient != surface->GetClient() )
            NotifyPointerFocusChanged( oldClient, surface->GetClient() );
    }

    void Seat::PointerClearFocus()
    {
        PointerLeaveInternal( true );
    }

    void Seat::PointerWarp( double sx, double sy )
    {
        m_pointer.sx = sx;
        m_pointer.sy = sy;
    }

    void Seat::PointerMotion( uint32_t time, double sx, double sy )
    {
        Client *client = GetPointerClient();
        if ( !client )
            return;

        // Compare in wl_fixed precision since that's what the client sees.
        wl_fixed_t fixedX = wl_fixed_from_double( sx );
        wl_fixed_t fixedY = wl_fixed_from_double( sy );
        if ( wl_fixed_from_double( m_pointer.sx ) != fixedX || wl_fixed_from_double( m_pointer.sy ) != fixedY )
        {
            for ( WlPointer *pointer : client->pointers )
                wl_pointer_send_motion( pointer->GetResource(), time, fixedX, fixedY );
        }

        PointerWarp( sx, sy );
    }

    uint32_t Seat::PointerButton( uint32_t time, uint32_t button, bool pressed )
    {
        // Refcount buttons so holding the same button on two devices only sends one press.
        auto iter = std::ranges::find( m_pointer.buttons, button, &PressedButton::button );
        if ( pressed )
        {
            if ( iter != m_pointer.buttons.end() )
            {
                iter->count++;
                return 0;
            }

            m_pointer.buttons.push_back( PressedButton{ button, 1 } );
        }
        else
        {
            if ( iter == m_pointer.buttons.end() || --iter->count > 0 )
                return 0;

            m_pointer.buttons.erase( iter );
        }

        Client *client = GetPointerClient();
        if ( !client || client->pointers.empty() )
            return 0;

        uint32_t serial = NextSerial( *client );
        for ( WlPointer *pointer : client->pointers )
            wl_pointer_send_button( pointer->GetResource(), serial, time, button, pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED );
        return serial;
    }

    void Seat::PointerAxis( uint32_t time, wl_pointer_axis orientation, double value, int32_t value120,
        wl_pointer_axis_source source, wl_pointer_axis_relative_direction direction )
    {
        Client *client = GetPointerClient();
        if ( !client )
            return;

        // Accumulate fractional wheel ticks for older clients that only understand whole discrete steps.
        double lowResValue = 0.0;
        int32_t lowResDiscrete = 0;
        if ( value120 != 0 )
        {
            AxisAccumulator &acc = client->axis[ orientation ];
            if ( acc.last120 == 0 || ( value120 < 0 ) != ( acc.last120 < 0 ) )
                acc = {};

            acc.value120 += value120;
            acc.last120 = value120;
            acc.value += value;

            lowResDiscrete = acc.value120 / 120;
            if ( lowResDiscrete != 0 )
            {
                acc.value120 -= lowResDiscrete * 120;
                lowResValue = std::exchange( acc.value, 0.0 );
            }
        }

        for ( WlPointer *pointer : client->pointers )
        {
            wl_resource *resource = pointer->GetResource();
            uint32_t version = pointer->GetVersion();

            if ( version < WL_POINTER_AXIS_VALUE120_SINCE_VERSION && value120 != 0 && lowResDiscrete == 0 )
                continue;

            if ( !pointer->m_sentAxisSource && version >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION )
            {
                pointer->m_sentAxisSource = true;
                wl_pointer_axis_source wireSource = source;
                if ( wireSource == WL_POINTER_AXIS_SOURCE_WHEEL_TILT && version < WL_POINTER_AXIS_SOURCE_WHEEL_TILT_SINCE_VERSION )
                    wireSource = WL_POINTER_AXIS_SOURCE_WHEEL;
                wl_pointer_send_axis_source( resource, wireSource );
            }

            if ( value == 0.0 )
            {
                if ( version >= WL_POINTER_AXIS_STOP_SINCE_VERSION )
                    wl_pointer_send_axis_stop( resource, time, orientation );
                continue;
            }

            if ( version >= WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION )
                wl_pointer_send_axis_relative_direction( resource, orientation, direction );

            if ( value120 == 0 )
            {
                wl_pointer_send_axis( resource, time, orientation, wl_fixed_from_double( value ) );
            }
            else if ( version >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION )
            {
                wl_pointer_send_axis_value120( resource, orientation, value120 );
                wl_pointer_send_axis( resource, time, orientation, wl_fixed_from_double( value ) );
            }
            else
            {
                if ( version >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION )
                    wl_pointer_send_axis_discrete( resource, orientation, lowResDiscrete );
                wl_pointer_send_axis( resource, time, orientation, wl_fixed_from_double( lowResValue ) );
            }
        }
    }

    void Seat::PointerFrame()
    {
        Client *client = GetPointerClient();
        if ( !client )
            return;

        for ( WlPointer *pointer : client->pointers )
            pointer->SendFrame();
    }

    void Seat::SetKeyboard( SeatKeyboard *keyboard )
    {
        SeatKeyboard *old = m_keyboard.device;
        if ( old == keyboard )
            return;

        assert( !keyboard || !keyboard->m_seat || keyboard->m_seat == this );

        // Avoid resending the keymap when switching between keyboards that share one.
        xkb_keymap *oldKeymap = old ? old->GetKeymap() : nullptr;
        xkb_keymap *newKeymap = keyboard ? keyboard->GetKeymap() : nullptr;
        bool keymapChanged = oldKeymap != newKeymap;

        if ( old )
            old->m_seat = nullptr;
        m_keyboard.device = keyboard;
        if ( !keyboard )
            return;

        keyboard->m_seat = this;

        for ( auto &[ wlClient, client ] : m_clients )
        {
            for ( WlKeyboard *resource : client.keyboards )
            {
                if ( keymapChanged )
                    SendKeymap( resource );
                SendRepeatInfo( resource );
            }
        }

        KeyboardSendModifiers( keyboard->GetModifiers() );
    }

    void Seat::KeyboardEnter( WlSurface *surface )
    {
        assert( surface && surface->IsAlive() );

        if ( m_keyboard.focus == surface )
            return;

        wl_client *oldClient = GetKeyboardFocusClient();
        KeyboardLeaveInternal( false );

        m_keyboard.focus = surface;
        wl_resource_add_destroy_listener( surface->GetResource(), m_keyboardFocusDestroyed.Get() );

        // Send selection before keyboard enter per wl_data_device.selection.
        if ( oldClient != surface->GetClient() )
            NotifyKeyboardFocusChanged( oldClient, surface->GetClient() );

        if ( m_keyboard.focus != surface )
            return;

        if ( Client *client = GetKeyboardClient() )
        {
            if ( !client->keyboards.empty() )
            {
                uint32_t serial = NextSerial( *client );
                for ( WlKeyboard *resource : client->keyboards )
                    SendKeyboardEnter( resource, serial );

                KeyboardSendModifiers( m_keyboard.device ? m_keyboard.device->GetModifiers() : KeyboardModifiers{} );
            }
        }
    }

    void Seat::KeyboardClearFocus()
    {
        KeyboardLeaveInternal( true );
    }

    void Seat::KeyboardKey( uint32_t time, uint32_t key, bool pressed )
    {
        Client *client = GetKeyboardClient();
        if ( !client || client->keyboards.empty() )
            return;

        uint32_t serial = NextSerial( *client );
        for ( WlKeyboard *resource : client->keyboards )
            wl_keyboard_send_key( resource->GetResource(), serial, time, key, pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED );
    }

    void Seat::KeyboardSendModifiers( const KeyboardModifiers &modifiers )
    {
        Client *client = GetKeyboardClient();
        if ( !client || client->keyboards.empty() )
            return;

        uint32_t serial = NextSerial( *client );
        for ( WlKeyboard *resource : client->keyboards )
            wl_keyboard_send_modifiers( resource->GetResource(), serial, modifiers.depressed, modifiers.latched, modifiers.locked, modifiers.group );
    }

    uint32_t Seat::TouchDown( WlSurface *surface, uint32_t time, int32_t id, double sx, double sy )
    {
        assert( surface && surface->IsAlive() );

        Client *client = FindClient( surface->GetClient() );
        if ( !client || client->touches.empty() )
            return 0;

        std::erase_if( m_touchPoints, [id]( const TouchPoint &point ) { return point.id == id; } );
        m_touchPoints.push_back( TouchPoint{ id, surface->GetClient(), surface } );

        uint32_t serial = NextSerial( *client );
        for ( WlTouch *touch : client->touches )
            wl_touch_send_down( touch->GetResource(), serial, time, surface->GetResource(), id, wl_fixed_from_double( sx ), wl_fixed_from_double( sy ) );
        client->needsTouchFrame = true;
        return serial;
    }

    uint32_t Seat::TouchUp( uint32_t time, int32_t id )
    {
        Client *client = GetTouchClient( id );
        std::erase_if( m_touchPoints, [id]( const TouchPoint &point ) { return point.id == id; } );
        if ( !client || client->touches.empty() )
            return 0;

        uint32_t serial = NextSerial( *client );
        for ( WlTouch *touch : client->touches )
            wl_touch_send_up( touch->GetResource(), serial, time, id );
        client->needsTouchFrame = true;
        return serial;
    }

    void Seat::TouchMotion( uint32_t time, int32_t id, double sx, double sy )
    {
        Client *client = GetTouchClient( id );
        if ( !client )
            return;

        for ( WlTouch *touch : client->touches )
            wl_touch_send_motion( touch->GetResource(), time, id, wl_fixed_from_double( sx ), wl_fixed_from_double( sy ) );
        client->needsTouchFrame = true;
    }

    void Seat::TouchFrame()
    {
        for ( auto &[ wlClient, client ] : m_clients )
        {
            if ( !std::exchange( client.needsTouchFrame, false ) )
                continue;

            for ( WlTouch *touch : client.touches )
                wl_touch_send_frame( touch->GetResource() );
        }
    }

    WlSurface *Seat::GetTouchSurface( int32_t id )
    {
        TouchPoint *point = FindTouchPoint( id );
        return point && point->surface->IsAlive() ? point->surface.get() : nullptr;
    }

    void Seat::Unlink( WaylandListener &listener )
    {
        wl_list_remove( &listener.Get()->link );
        wl_list_init( &listener.Get()->link );
    }

    Seat::Client *Seat::FindClient( wl_client *client )
    {
        auto iter = m_clients.find( client );
        return iter != m_clients.end() ? &iter->second : nullptr;
    }

    const Seat::Client *Seat::FindClient( wl_client *client ) const
    {
        auto iter = m_clients.find( client );
        return iter != m_clients.end() ? &iter->second : nullptr;
    }

    Seat::Client *Seat::GetPointerClient()
    {
        return m_pointer.focus ? FindClient( m_pointer.focus->GetClient() ) : nullptr;
    }

    Seat::Client *Seat::GetKeyboardClient()
    {
        return m_keyboard.focus ? FindClient( m_keyboard.focus->GetClient() ) : nullptr;
    }

    void Seat::SendKeymap( WlKeyboard *resource )
    {
        SeatKeyboard *keyboard = m_keyboard.device;
        if ( keyboard && keyboard->m_keymap )
        {
            wl_keyboard_send_keymap( resource->GetResource(), WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, keyboard->m_keymapFd, keyboard->m_keymapSize );
            return;
        }

        int fd = open( "/dev/null", O_RDONLY | O_CLOEXEC );
        if ( fd < 0 )
            return;

        wl_keyboard_send_keymap( resource->GetResource(), WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP, fd, 0 );
        close( fd );
    }

    void Seat::SendRepeatInfo( WlKeyboard *resource )
    {
        if ( !m_keyboard.device )
            return;

        if ( resource->GetVersion() >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION )
            wl_keyboard_send_repeat_info( resource->GetResource(), m_keyboard.device->m_repeatRate, m_keyboard.device->m_repeatDelay );
    }

    void Seat::SendKeyboardEnter( WlKeyboard *resource, uint32_t serial )
    {
        std::span<const uint32_t> pressed = m_keyboard.device ? m_keyboard.device->GetPressedKeys() : std::span<const uint32_t>{};
        wl_array keys =
        {
            .size = pressed.size_bytes(),
            .alloc = 0,
            .data = const_cast<uint32_t *>( pressed.data() ),
        };
        wl_keyboard_send_enter( resource->GetResource(), serial, m_keyboard.focus->GetResource(), &keys );
    }

    void Seat::KeyboardLeaveInternal( bool notify )
    {
        if ( !m_keyboard.focus )
            return;

        wl_client *oldClient = m_keyboard.focus->GetClient();
        if ( Client *client = GetKeyboardClient() )
        {
            if ( !client->keyboards.empty() )
            {
                uint32_t serial = NextSerial( *client );
                for ( WlKeyboard *resource : client->keyboards )
                    wl_keyboard_send_leave( resource->GetResource(), serial, m_keyboard.focus->GetResource() );
            }
        }

        Unlink( m_keyboardFocusDestroyed );
        m_keyboard.focus = nullptr;

        if ( notify && oldClient )
            NotifyKeyboardFocusChanged( oldClient, nullptr );
    }

    void Seat::NotifyPointerFocusChanged( wl_client *oldClient, wl_client *newClient )
    {
        m_observers.Notify( [&]( ISeatObserver &observer )
        {
            observer.OnPointerFocusChanged( *this, oldClient, newClient );
        } );
    }

    void Seat::NotifyKeyboardFocusChanged( wl_client *oldClient, wl_client *newClient )
    {
        m_observers.Notify( [&]( ISeatObserver &observer )
        {
            observer.OnKeyboardFocusChanged( *this, oldClient, newClient );
        } );
    }

    void Seat::OnTouchCreated( WlTouch *touch )
    {
        m_clients[ touch->GetClient() ].touches.push_back( touch );
    }

    void Seat::OnKeyboardCreated( WlKeyboard *resource )
    {
        Client &client = m_clients[ resource->GetClient() ];
        client.keyboards.push_back( resource );

        SendKeymap( resource );
        SendRepeatInfo( resource );

        if ( m_keyboard.focus && m_keyboard.focus->GetClient() == resource->GetClient() )
        {
            const KeyboardModifiers modifiers = m_keyboard.device ? m_keyboard.device->GetModifiers() : KeyboardModifiers{};
            SendKeyboardEnter( resource, NextSerial( client ) );
            wl_keyboard_send_modifiers( resource->GetResource(), NextSerial( client ), modifiers.depressed, modifiers.latched, modifiers.locked, modifiers.group );
        }
    }

    void Seat::OnKeymapChanged()
    {
        for ( auto &[ wlClient, client ] : m_clients )
        {
            for ( WlKeyboard *resource : client.keyboards )
                SendKeymap( resource );
        }

        KeyboardSendModifiers( m_keyboard.device ? m_keyboard.device->GetModifiers() : KeyboardModifiers{} );
    }

    void Seat::OnRepeatInfoChanged()
    {
        for ( auto &[ wlClient, client ] : m_clients )
        {
            for ( WlKeyboard *resource : client.keyboards )
                SendRepeatInfo( resource );
        }
    }

    Seat::TouchPoint *Seat::FindTouchPoint( int32_t id )
    {
        auto iter = std::ranges::find( m_touchPoints, id, &TouchPoint::id );
        return iter != m_touchPoints.end() ? &*iter : nullptr;
    }

    Seat::Client *Seat::GetTouchClient( int32_t id )
    {
        TouchPoint *point = FindTouchPoint( id );
        return point ? FindClient( point->client ) : nullptr;
    }

    uint32_t Seat::NextSerial()
    {
        uint32_t serial = wl_display_next_serial( m_display->GetWlDisplay() );
        // Skip 0 since callers treat it as "no serial".
        if ( serial == 0 )
            serial = wl_display_next_serial( m_display->GetWlDisplay() );
        return serial;
    }

    uint32_t Seat::NextSerial( Client &client )
    {
        uint32_t serial = NextSerial();
        client.serials.Record( serial );
        return serial;
    }

    void Seat::SendPointerEnter( WlPointer *pointer, uint32_t serial, WlSurface *surface, double sx, double sy )
    {
        pointer->m_enterSerial = serial;
        pointer->m_hasEnterSerial = true;
        wl_pointer_send_enter( pointer->GetResource(), serial, surface->GetResource(), wl_fixed_from_double( sx ), wl_fixed_from_double( sy ) );
        pointer->SendFrame();
    }

    void Seat::PointerLeaveInternal( bool notify )
    {
        if ( !m_pointer.focus )
            return;

        wl_client *oldClient = m_pointer.focus->GetClient();
        if ( Client *client = GetPointerClient() )
        {
            if ( !client->pointers.empty() )
            {
                uint32_t serial = NextSerial( *client );
                for ( WlPointer *pointer : client->pointers )
                {
                    pointer->m_hasEnterSerial = false;
                    pointer->m_enterSerial = 0;
                    wl_pointer_send_leave( pointer->GetResource(), serial, m_pointer.focus->GetResource() );
                    pointer->SendFrame();
                }
            }
        }

        Unlink( m_pointerFocusDestroyed );
        m_pointer.focus = nullptr;
        PointerWarp( NAN, NAN );
        m_pointer.buttons.clear();

        if ( notify && oldClient )
            NotifyPointerFocusChanged( oldClient, nullptr );
    }

    void Seat::OnSeatBound( WlSeat *seat )
    {
        m_clients[ seat->GetClient() ].seats.push_back( seat );

        if ( seat->GetVersion() >= WL_SEAT_NAME_SINCE_VERSION )
            wl_seat_send_name( seat->GetResource(), m_name.c_str() );
        wl_seat_send_capabilities( seat->GetResource(), Capabilities );
    }

    void Seat::OnPointerCreated( WlPointer *pointer )
    {
        Client &client = m_clients[ pointer->GetClient() ];
        client.pointers.push_back( pointer );

        if ( m_pointer.focus && m_pointer.focus->GetClient() == pointer->GetClient() )
            SendPointerEnter( pointer, NextSerial( client ), m_pointer.focus, m_pointer.sx, m_pointer.sy );
    }

    void WlPointer::OnResourceDestroyed()
    {
        if ( m_seat )
            m_seat->Remove( GetClient(), &Seat::Client::pointers, this );
    }

    void WlPointer::wire_set_cursor( uint32_t serial, wl_resource *surfaceResource, int32_t hotspotX, int32_t hotspotY )
    {
        if ( !m_seat )
            return;

        WlSurface *surface = surfaceResource ? WaylandResource::FromWlResource<WlSurface>( surfaceResource ) : nullptr;
        if ( surface && !surface->SetStatelessRole( k_CursorRoleName ) )
        {
            wl_resource_post_error( m_resource, WL_POINTER_ERROR_ROLE,
                "wl_surface@%u already has another role", wl_resource_get_id( surfaceResource ) );
            return;
        }

        if ( !m_hasEnterSerial || serial != m_enterSerial )
            return;

        if ( !m_seat->m_cursorRequestHandler )
            return;

        m_seat->m_cursorRequestHandler( SeatCursorRequest
        {
            .client = GetClient(),
            .serial = serial,
            .surface = surface,
            .hotspotX = hotspotX,
            .hotspotY = hotspotY,
        } );
    }

    void WlKeyboard::OnResourceDestroyed()
    {
        if ( m_seat )
            m_seat->Remove( GetClient(), &Seat::Client::keyboards, this );
    }

    void WlTouch::OnResourceDestroyed()
    {
        if ( m_seat )
            m_seat->Remove( GetClient(), &Seat::Client::touches, this );
    }

    WlSeat::WlSeat( WaylandResourceDesc desc, Seat *seat )
        : WaylandResource{ desc }
        , m_seat{ seat }
    {
        m_seat->OnSeatBound( this );
    }

    void WlSeat::OnResourceDestroyed()
    {
        if ( m_seat )
            m_seat->Remove( GetClient(), &Seat::Client::seats, this );
    }

    void WlSeat::wire_get_pointer( uint32_t id )
    {
        WlPointer *pointer = WaylandResource::Create<WlPointer>( GetClient(), m_version, id, m_seat );
        if ( pointer && m_seat )
            m_seat->OnPointerCreated( pointer );
    }

    void WlSeat::wire_get_keyboard( uint32_t id )
    {
        WlKeyboard *keyboard = WaylandResource::Create<WlKeyboard>( GetClient(), m_version, id, m_seat );
        if ( keyboard && m_seat )
            m_seat->OnKeyboardCreated( keyboard );
    }

    void WlSeat::wire_get_touch( uint32_t id )
    {
        WlTouch *touch = WaylandResource::Create<WlTouch>( GetClient(), m_version, id, m_seat );
        if ( touch && m_seat )
            m_seat->OnTouchCreated( touch );
    }

}
