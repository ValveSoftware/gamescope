#include <Lilypad/Wayland/Core/wl_data_device.h>

#include <algorithm>
#include <unistd.h>

namespace lilypad
{

    void DataSource::AddObserver( IDataSourceObserver *observer )
    {
        m_observers.Add( observer );
    }

    void DataSource::RemoveObserver( IDataSourceObserver *observer )
    {
        m_observers.Remove( observer );
    }

    void DataSource::AddMimeType( const char *mimeType )
    {
        if ( !mimeType )
            return;

        if ( !std::ranges::contains( m_mimeTypes, mimeType ) )
            m_mimeTypes.emplace_back( mimeType );
    }

    void DataSource::SetActions( u32 dndActions )
    {
        m_actions = dndActions;
        m_actionsSet = true;
    }

    void DataSource::Accept( u32, const char *mimeType )
    {
        m_accepted = ( mimeType != nullptr );
    }

    void DataSource::NotifyDestroyed()
    {
        Rc<DataSource> keepAlive{ this };
        m_observers.Notify( [&]( IDataSourceObserver &observer )
        {
            observer.OnDataSourceDestroyed( *this );
        } );
    }


    ClientDataSource::ClientDataSource( WlDataSource *resource )
        : m_resource{ resource }
    {
    }

    void ClientDataSource::Send( const char *mimeType, int32_t fd )
    {
        if ( m_resource && m_resource->IsAlive() && mimeType && fd >= 0 )
            wl_data_source_send_send( m_resource->GetResource(), mimeType, fd );

        if ( fd >= 0 )
            close( fd );
    }

    void ClientDataSource::Cancel()
    {
        if ( m_resource && m_resource->IsAlive() )
            wl_data_source_send_cancelled( m_resource->GetResource() );
    }

    void ClientDataSource::DetachResource()
    {
        m_resource = nullptr;
        NotifyDestroyed();
    }


    WlDataOffer::WlDataOffer(
        WaylandResourceDesc desc,
        DataDeviceManager *manager,
        DataSource *source,
        Seat *seat,
        DataOfferType type )
        : WaylandResource{ desc }
        , m_manager{ manager }
        , m_source{ source }
        , m_seat{ seat }
        , m_type{ type }
    {
        if ( !m_manager || !m_source )
        {
            m_inert = true;
            m_manager = nullptr;
            m_source = nullptr;
            m_seat = nullptr;
            return;
        }

        m_manager->m_offers.push_back( this );
    }

    WlDataOffer::~WlDataOffer()
    {
        MakeInert();
    }

    void WlDataOffer::OnResourceDestroyed()
    {
        MakeInert();
    }

    void WlDataOffer::wire_accept( u32 serial, const char *mimeType )
    {
        if ( m_inert || !m_source )
            return;

        m_source->Accept( serial, mimeType );
    }

    void WlDataOffer::wire_receive( const char *mimeType, i32 fd )
    {
        if ( m_inert || !m_source || !mimeType )
        {
            if ( fd >= 0 )
                close( fd );
            return;
        }

        m_source->Send( mimeType, fd );
    }

    void WlDataOffer::wire_finish()
    {
        if ( m_type != DataOfferType::DragAndDrop )
        {
            wl_resource_post_error(
                m_resource,
                WL_DATA_OFFER_ERROR_INVALID_FINISH,
                "finish called on selection data offer" );
            return;
        }

        if ( m_inert || !m_source || !m_source->IsAccepted() )
        {
            wl_resource_post_error(
                m_resource,
                WL_DATA_OFFER_ERROR_INVALID_FINISH,
                "finish called on invalid drag-and-drop offer" );
        }
    }

    void WlDataOffer::wire_set_actions( u32 dndActions, u32 preferredAction )
    {
        if ( m_type != DataOfferType::DragAndDrop )
        {
            wl_resource_post_error(
                m_resource,
                WL_DATA_OFFER_ERROR_INVALID_OFFER,
                "set_actions called on selection data offer" );
            return;
        }

        if ( dndActions & ~k_ValidDndActions )
        {
            wl_resource_post_error(
                m_resource,
                WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK,
                "invalid drag-and-drop action mask" );
            return;
        }

        if ( ( preferredAction & ( preferredAction - 1 ) ) != 0 || ( preferredAction & ~dndActions ) != 0 )
        {
            wl_resource_post_error(
                m_resource,
                WL_DATA_OFFER_ERROR_INVALID_ACTION,
                "invalid preferred drag-and-drop action" );
        }
    }

    void WlDataOffer::MakeInert()
    {
        if ( m_inert )
            return;
        m_inert = true;

        if ( m_manager )
        {
            std::erase( m_manager->m_offers, this );
            m_manager = nullptr;
        }

        m_source = nullptr;
        m_seat = nullptr;
    }


    WlDataSource::WlDataSource( WaylandResourceDesc desc )
        : WaylandResource{ desc }
        , m_source{ new ClientDataSource{ this } }
    {
    }

    WlDataSource::~WlDataSource()
    {
        Cleanup();
    }

    void WlDataSource::OnResourceDestroyed()
    {
        Cleanup();
    }

    void WlDataSource::wire_offer( const char *mimeType )
    {
        if ( m_source )
            m_source->AddMimeType( mimeType );
    }

    void WlDataSource::wire_set_actions( u32 dndActions )
    {
        if ( !m_source )
            return;

        if ( ( dndActions & ~k_ValidDndActions ) != 0 || m_source->HasActionsSet() )
        {
            wl_resource_post_error(
                m_resource,
                WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
                "invalid drag-and-drop action mask" );
            return;
        }

        m_source->SetActions( dndActions );
    }

    void WlDataSource::Cleanup()
    {
        if ( !m_source )
            return;

        Rc<ClientDataSource> source = std::move( m_source );
        source->DetachResource();
    }


    WlDataDevice::WlDataDevice( WaylandResourceDesc desc, DataDeviceManager *manager, Seat *seat )
        : WaylandResource{ desc }
        , m_manager{ manager }
        , m_seat{ seat }
    {
        if ( m_manager && m_seat )
            m_manager->RegisterDevice( this );
    }

    WlDataDevice::~WlDataDevice()
    {
        Detach();
    }

    void WlDataDevice::OnResourceDestroyed()
    {
        Detach();
    }

    void WlDataDevice::wire_start_drag(
        wl_resource *sourceResource,
        wl_resource *originResource,
        wl_resource *iconResource,
        u32 serial )
    {
        (void)originResource;

        if ( !m_manager || !m_seat )
            return;

        WlDataSource *wlSource = sourceResource ? WaylandResource::FromWlResource<WlDataSource>( sourceResource ) : nullptr;
        DataSource *source = wlSource ? wlSource->GetSource() : nullptr;
        WlSurface *iconSurface = iconResource ? WaylandResource::FromWlResource<WlSurface>( iconResource ) : nullptr;

        if ( iconSurface && !iconSurface->CanSetRole( k_DragIconRoleName ) )
        {
            wl_resource_post_error(
                m_resource,
                WL_DATA_DEVICE_ERROR_ROLE,
                "drag icon surface already has a role" );
            return;
        }

        if ( source && source->IsUsed() )
        {
            wl_resource_post_error(
                m_resource,
                WL_DATA_DEVICE_ERROR_USED_SOURCE,
                "data source was already used" );
            return;
        }

        if ( !m_seat->ValidateEventSerial( GetClient(), serial ) )
            return;

        if ( iconSurface )
            iconSurface->SetStatelessRole( k_DragIconRoleName );

        if ( source )
        {
            source->MarkUsed();
            source->Cancel();
        }
    }

    void WlDataDevice::wire_set_selection( wl_resource *sourceResource, u32 serial )
    {
        if ( !m_manager || !m_seat )
            return;

        WlDataSource *wlSource = sourceResource ? WaylandResource::FromWlResource<WlDataSource>( sourceResource ) : nullptr;
        DataSource *source = wlSource ? wlSource->GetSource() : nullptr;

        if ( source && source == m_manager->GetSelection( m_seat ) )
            return;

        if ( source && source->IsUsed() )
        {
            wl_resource_post_error(
                m_resource,
                WL_DATA_DEVICE_ERROR_USED_SOURCE,
                "data source was already used" );
            return;
        }

        m_manager->SetClientSelection( m_seat, GetClient(), source, serial );
    }

    void WlDataDevice::Detach()
    {
        if ( m_manager )
        {
            DataDeviceManager *manager = m_manager;
            m_manager = nullptr;
            manager->UnregisterDevice( this );
        }
        m_seat = nullptr;
    }


    WlDataDeviceManager::WlDataDeviceManager( WaylandResourceDesc desc, DataDeviceManager *manager )
        : WaylandResource{ desc }
        , m_manager{ manager }
    {
        if ( m_manager )
            m_manager->m_clients.push_back( this );
    }

    WlDataDeviceManager::~WlDataDeviceManager()
    {
        OnResourceDestroyed();
    }

    void WlDataDeviceManager::OnResourceDestroyed()
    {
        if ( m_manager )
        {
            std::erase( m_manager->m_clients, this );
            m_manager = nullptr;
        }
    }

    void WlDataDeviceManager::wire_create_data_source( u32 id )
    {
        WaylandResource::Create<WlDataSource>( GetClient(), m_version, id );
    }

    void WlDataDeviceManager::wire_get_data_device( u32 id, wl_resource *seatResource )
    {
        WlSeat *wlSeat = WlSeat::TryFromResource( seatResource );
        Seat *seat = wlSeat ? wlSeat->GetSeat() : nullptr;
        WaylandResource::Create<WlDataDevice>( GetClient(), m_version, id, m_manager, seat );
    }


    DataDeviceManager::DataDeviceManager( WaylandDisplay *display )
        : m_global{ WaylandGlobal::Create<WlDataDeviceManager>( display->GetWlDisplay(), this ) }
    {
    }

    DataDeviceManager::~DataDeviceManager()
    {
        for ( WlDataDeviceManager *client : m_clients )
            client->m_manager = nullptr;
        m_clients.clear();

        std::vector<PrivateRc<WlDataOffer>> offerSnapshot;
        offerSnapshot.reserve( m_offers.size() );
        for ( WlDataOffer *offer : m_offers )
            offerSnapshot.emplace_back( offer );
        for ( const PrivateRc<WlDataOffer> &offer : offerSnapshot )
            offer->MakeInert();
        m_offers.clear();

        auto seats = std::move( m_seats );
        m_seats.clear();

        for ( const std::unique_ptr<SeatState> &state : seats )
        {
            std::vector<PrivateRc<WlDataDevice>> devSnapshot;
            devSnapshot.reserve( state->devices.size() );
            for ( WlDataDevice *device : state->devices )
                devSnapshot.emplace_back( device );
            for ( const PrivateRc<WlDataDevice> &device : devSnapshot )
            {
                device->m_manager = nullptr;
                device->m_seat = nullptr;
            }
            state->devices.clear();

            if ( state->seat )
                state->seat->RemoveObserver( this );

            if ( state->selection )
            {
                state->selection->RemoveObserver( this );
                state->selection = nullptr;
            }
        }
    }

    void DataDeviceManager::SetSelection( Seat *seat, DataSource *source )
    {
        if ( !seat )
            return;

        SeatState *state = GetOrCreateSeatState( seat );
        if ( !state )
            return;

        if ( state->selection.get() == source )
            return;

        if ( WaylandDisplay *display = seat->GetDisplay() )
        {
            if ( wl_display *wlDisplay = display->GetWlDisplay() )
            {
                state->hasSelectionSerial = true;
                state->lastSelectionSerial = wl_display_next_serial( wlDisplay );
            }
        }

        ApplySelection( *state, source );
    }

    DataSource *DataDeviceManager::GetSelection( const Seat *seat ) const
    {
        SeatState *state = FindSeatState( seat );
        return state ? state->selection.get() : nullptr;
    }

    void DataDeviceManager::AddObserver( IDataDeviceManagerObserver *observer )
    {
        m_observers.Add( observer );
    }

    void DataDeviceManager::RemoveObserver( IDataDeviceManagerObserver *observer )
    {
        m_observers.Remove( observer );
    }

    void DataDeviceManager::OnKeyboardFocusChanged( Seat &seat, wl_client *, wl_client *newClient )
    {
        if ( !newClient )
            return;

        SeatState *state = FindSeatState( &seat );
        if ( !state )
            return;

        SendSelectionToClient( *state, newClient );
    }

    void DataDeviceManager::OnSeatDestroyed( Seat &seat )
    {
        auto it = std::ranges::find_if(
            m_seats,
            [&seat]( const std::unique_ptr<SeatState> &entry ) { return entry->seat == &seat; } );
        if ( it == m_seats.end() )
            return;

        std::unique_ptr<SeatState> state = std::move( *it );
        m_seats.erase( it );

        std::vector<PrivateRc<WlDataDevice>> devSnapshot;
        devSnapshot.reserve( state->devices.size() );
        for ( WlDataDevice *device : state->devices )
            devSnapshot.emplace_back( device );
        for ( const PrivateRc<WlDataDevice> &device : devSnapshot )
        {
            device->m_manager = nullptr;
            device->m_seat = nullptr;
        }
        state->devices.clear();

        if ( state->selection )
        {
            Rc<DataSource> oldSource = std::move( state->selection );
            InvalidateOffersForSource( oldSource.get(), &seat );
            if ( !IsSourceActiveOnAnySeat( oldSource.get() ) )
                oldSource->RemoveObserver( this );
        }
    }

    void DataDeviceManager::OnDataSourceDestroyed( DataSource &source )
    {
        Rc<DataSource> keepAlive{ &source };
        InvalidateOffersForSource( &source, nullptr );
        source.RemoveObserver( this );

        std::vector<Seat *> clearedSeats;
        for ( const std::unique_ptr<SeatState> &state : m_seats )
        {
            if ( state->selection.get() != &source )
                continue;

            state->selection = nullptr;
            if ( state->seat )
            {
                if ( wl_client *focusedClient = state->seat->GetKeyboardFocusClient() )
                    SendSelectionToClient( *state, focusedClient );
                clearedSeats.push_back( state->seat );
            }
        }

        for ( Seat *seat : clearedSeats )
        {
            if ( FindSeatState( seat ) )
                NotifySelectionChanged( *seat, nullptr );
        }
    }

    DataDeviceManager::SeatState *DataDeviceManager::FindSeatState( const Seat *seat ) const
    {
        for ( const std::unique_ptr<SeatState> &state : m_seats )
        {
            if ( state->seat == seat )
                return state.get();
        }
        return nullptr;
    }

    DataDeviceManager::SeatState *DataDeviceManager::GetOrCreateSeatState( Seat *seat )
    {
        if ( !seat )
            return nullptr;

        if ( SeatState *existing = FindSeatState( seat ) )
            return existing;

        auto state = std::make_unique<SeatState>();
        state->seat = seat;
        SeatState *ptr = state.get();
        m_seats.push_back( std::move( state ) );
        seat->AddObserver( this );
        return ptr;
    }

    bool DataDeviceManager::IsSourceActiveOnAnySeat( const DataSource *source ) const
    {
        for ( const std::unique_ptr<SeatState> &state : m_seats )
        {
            if ( state->selection.get() == source )
                return true;
        }
        return false;
    }

    void DataDeviceManager::RegisterDevice( WlDataDevice *device )
    {
        if ( !device || !device->GetSeat() )
            return;

        SeatState *state = GetOrCreateSeatState( device->GetSeat() );
        if ( !state )
            return;

        if ( !std::ranges::contains( state->devices, device ) )
            state->devices.push_back( device );

        if ( state->selection && state->seat->GetKeyboardFocusClient() == device->GetClient() )
            SendSelectionToDevice( *device, state->selection.get() );
    }

    void DataDeviceManager::UnregisterDevice( WlDataDevice *device )
    {
        if ( !device )
            return;

        for ( const std::unique_ptr<SeatState> &state : m_seats )
            std::erase( state->devices, device );
    }

    void DataDeviceManager::SetClientSelection( Seat *seat, wl_client *client, DataSource *source, u32 serial )
    {
        if ( !seat || !client )
            return;

        if ( !seat->ValidateEventSerial( client, serial ) )
            return;

        SeatState *state = GetOrCreateSeatState( seat );
        if ( !state )
            return;

        if ( state->hasSelectionSerial && static_cast<i32>( serial - state->lastSelectionSerial ) < 0 )
            return;

        state->hasSelectionSerial = true;
        state->lastSelectionSerial = serial;

        ApplySelection( *state, source );
    }

    void DataDeviceManager::ApplySelection( SeatState &state, DataSource *source )
    {
        Rc<DataSource> oldSource = std::move( state.selection );
        if ( oldSource )
        {
            InvalidateOffersForSource( oldSource.get(), state.seat );
            if ( !IsSourceActiveOnAnySeat( oldSource.get() ) )
                oldSource->RemoveObserver( this );
        }

        if ( source )
        {
            source->MarkUsed();
            source->AddObserver( this );
            state.selection = source;
        }

        bool cancelOld = oldSource && !IsSourceActiveOnAnySeat( oldSource.get() );

        if ( ( oldSource || source ) && state.seat )
        {
            if ( wl_client *focusedClient = state.seat->GetKeyboardFocusClient() )
                SendSelectionToClient( state, focusedClient );
            NotifySelectionChanged( *state.seat, state.selection.get() );
        }

        if ( cancelOld )
            oldSource->Cancel();
    }

    void DataDeviceManager::NotifySelectionChanged( Seat &seat, DataSource *source )
    {
        m_observers.Notify( [&]( IDataDeviceManagerObserver &observer )
        {
            observer.OnSelectionChanged( seat, source );
        } );
    }

    void DataDeviceManager::InvalidateOffersForSource( const DataSource *source, const Seat *seat )
    {
        if ( !source )
            return;

        std::vector<PrivateRc<WlDataOffer>> offerSnapshot;
        for ( WlDataOffer *offer : m_offers )
        {
            if ( offer->GetSource() == source && ( !seat || offer->GetSeat() == seat ) )
                offerSnapshot.emplace_back( offer );
        }

        for ( const PrivateRc<WlDataOffer> &offer : offerSnapshot )
            offer->MakeInert();
    }

    void DataDeviceManager::SendSelectionToClient( SeatState &state, wl_client *client )
    {
        if ( !client )
            return;

        std::vector<PrivateRc<WlDataDevice>> devSnapshot;
        for ( WlDataDevice *device : state.devices )
        {
            if ( device->GetClient() == client && device->IsAlive() )
                devSnapshot.emplace_back( device );
        }

        for ( const PrivateRc<WlDataDevice> &device : devSnapshot )
        {
            if ( !device->IsAlive() || device->GetManager() != this )
                continue;

            if ( state.selection )
                SendSelectionToDevice( *device, state.selection.get() );
            else
                wl_data_device_send_selection( device->GetResource(), nullptr );
        }
    }

    void DataDeviceManager::SendSelectionToDevice( WlDataDevice &device, DataSource *source )
    {
        if ( !source || !device.IsAlive() )
            return;

        WlDataOffer *offer = WaylandResource::Create<WlDataOffer>(
            device.GetClient(),
            device.GetVersion(),
            0,
            this,
            source,
            device.GetSeat(),
            DataOfferType::Selection );
        if ( !offer || !offer->IsAlive() )
            return;

        wl_data_device_send_data_offer( device.GetResource(), offer->GetResource() );
        for ( const std::string &mimeType : source->GetMimeTypes() )
            wl_data_offer_send_offer( offer->GetResource(), mimeType.c_str() );
        wl_data_device_send_selection( device.GetResource(), offer->GetResource() );
    }

}
