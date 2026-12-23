#pragma once

#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/NonCopyable.h>
#include <Lilypad/Utils/ObserverList.h>
#include <Lilypad/Utils/Rc.h>
#include <Lilypad/Wayland/Core/wl_seat.h>
#include <Lilypad/Wayland/Core/wl_surface.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace lilypad
{

    inline constexpr const char *k_DragIconRoleName = "wl_data_device-icon";
    inline constexpr u32 k_ValidDndActions =
        WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |
        WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE |
        WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;

    class DataSource;
    class DataDeviceManager;
    class WlDataSource;

    class IDataSourceObserver
    {
    public:
        virtual ~IDataSourceObserver() = default;

        virtual void OnDataSourceDestroyed( DataSource & ) {}
    };

    class IDataDeviceManagerObserver
    {
    public:
        virtual ~IDataDeviceManagerObserver() = default;

        virtual void OnSelectionChanged( Seat &, DataSource * ) {}
    };

    class DataSource : public RcObject
    {
    public:
        ~DataSource() override = default;

        void AddObserver( IDataSourceObserver *observer );
        void RemoveObserver( IDataSourceObserver *observer );

        const std::vector<std::string> &GetMimeTypes() const { return m_mimeTypes; }
        void AddMimeType( const char *mimeType );

        u32 GetActions() const { return m_actions; }
        bool HasActionsSet() const { return m_actionsSet; }
        void SetActions( u32 dndActions );

        bool IsAccepted() const { return m_accepted; }
        bool IsUsed() const { return m_used; }
        void MarkUsed() { m_used = true; }

        virtual void Accept( u32 serial, const char *mimeType );
        virtual void Send( const char *mimeType, int32_t fd ) = 0;
        virtual void Cancel() {}

    protected:
        void NotifyDestroyed();

        std::vector<std::string> m_mimeTypes;
        u32 m_actions = 0;
        bool m_actionsSet = false;
        bool m_accepted = false;
        bool m_used = false;
        ObserverList<IDataSourceObserver> m_observers;
    };

    class ClientDataSource final : public DataSource
    {
    public:
        explicit ClientDataSource( WlDataSource *resource );
        ~ClientDataSource() override = default;

        void Send( const char *mimeType, int32_t fd ) override;
        void Cancel() override;

        void DetachResource();

    private:
        WlDataSource *m_resource = nullptr;
    };

    enum class DataOfferType
    {
        Selection,
        DragAndDrop,
    };

    class WlDataOffer final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_data_offer, 3 );

        WlDataOffer(
            WaylandResourceDesc desc,
            DataDeviceManager *manager,
            DataSource *source,
            Seat *seat = nullptr,
            DataOfferType type = DataOfferType::Selection );
        ~WlDataOffer() override;

        void OnResourceDestroyed() override;

        void wire_accept( u32 serial, const char *mimeType );
        void wire_receive( const char *mimeType, i32 fd );
        void wire_finish();
        void wire_set_actions( u32 dndActions, u32 preferredAction );

        void MakeInert();
        bool IsInert() const { return m_inert; }
        DataSource *GetSource() const { return m_source.get(); }
        Seat *GetSeat() const { return m_seat; }

    private:
        DataDeviceManager *m_manager = nullptr;
        Rc<DataSource> m_source;
        Seat *m_seat = nullptr;
        DataOfferType m_type = DataOfferType::Selection;
        bool m_inert = false;
    };

    inline const struct wl_data_offer_interface WlDataOffer::Implementation =
    {
        WL_PROTO_WIRE( WlDataOffer, accept ),
        WL_PROTO_WIRE( WlDataOffer, receive ),
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( WlDataOffer, finish ),
        WL_PROTO_WIRE( WlDataOffer, set_actions ),
    };

    class WlDataSource final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_data_source, 3 );

        explicit WlDataSource( WaylandResourceDesc desc );
        ~WlDataSource() override;

        void OnResourceDestroyed() override;

        void wire_offer( const char *mimeType );
        void wire_set_actions( u32 dndActions );

        DataSource *GetSource() const { return m_source.get(); }

    private:
        void Cleanup();

        Rc<ClientDataSource> m_source;
    };

    inline const struct wl_data_source_interface WlDataSource::Implementation =
    {
        WL_PROTO_WIRE( WlDataSource, offer ),
        WL_PROTO_DESTROY( destroy ),
        WL_PROTO_WIRE( WlDataSource, set_actions ),
    };

    class WlDataDevice final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_data_device, 3 );

        WlDataDevice( WaylandResourceDesc desc, DataDeviceManager *manager, Seat *seat );
        ~WlDataDevice() override;

        void OnResourceDestroyed() override;

        void wire_start_drag(
            wl_resource *sourceResource,
            wl_resource *originResource,
            wl_resource *iconResource,
            u32 serial );
        void wire_set_selection( wl_resource *sourceResource, u32 serial );

        DataDeviceManager *GetManager() const { return m_manager; }
        Seat *GetSeat() const { return m_seat; }

    private:
        friend class DataDeviceManager;

        void Detach();

        DataDeviceManager *m_manager = nullptr;
        Seat *m_seat = nullptr;
    };

    inline const struct wl_data_device_interface WlDataDevice::Implementation =
    {
        WL_PROTO_WIRE( WlDataDevice, start_drag ),
        WL_PROTO_WIRE( WlDataDevice, set_selection ),
        WL_PROTO_DESTROY( release ),
    };

    class WlDataDeviceManager final : public WaylandResource
    {
    public:
        WL_PROTO_DEFINE( wl_data_device_manager, 3 );

        WlDataDeviceManager( WaylandResourceDesc desc, DataDeviceManager *manager = nullptr );
        ~WlDataDeviceManager() override;

        void OnResourceDestroyed() override;

        void wire_create_data_source( u32 id );
        void wire_get_data_device( u32 id, wl_resource *seatResource );

    private:
        friend class DataDeviceManager;

        DataDeviceManager *m_manager = nullptr;
    };

    inline const struct wl_data_device_manager_interface WlDataDeviceManager::Implementation =
    {
        WL_PROTO_WIRE( WlDataDeviceManager, create_data_source ),
        WL_PROTO_WIRE( WlDataDeviceManager, get_data_device ),
    };

    class DataDeviceManager
        : public NonCopyable
        , public ISeatObserver
        , public IDataSourceObserver
    {
    public:
        explicit DataDeviceManager( WaylandDisplay *display );
        ~DataDeviceManager() override;

        void SetSelection( Seat *seat, DataSource *source );
        DataSource *GetSelection( const Seat *seat ) const;

        void AddObserver( IDataDeviceManagerObserver *observer );
        void RemoveObserver( IDataDeviceManagerObserver *observer );

        void OnKeyboardFocusChanged( Seat &seat, wl_client *oldClient, wl_client *newClient ) override;
        void OnSeatDestroyed( Seat &seat ) override;
        void OnDataSourceDestroyed( DataSource &source ) override;

        WaylandGlobal *GetGlobal() const { return m_global.get(); }

    private:
        friend class WlDataOffer;
        friend class WlDataDevice;
        friend class WlDataDeviceManager;

        struct SeatState
        {
            Seat *seat = nullptr;
            Rc<DataSource> selection;
            u32 lastSelectionSerial = 0;
            bool hasSelectionSerial = false;
            std::vector<WlDataDevice *> devices;
        };

        SeatState *FindSeatState( const Seat *seat ) const;
        SeatState *GetOrCreateSeatState( Seat *seat );
        bool IsSourceActiveOnAnySeat( const DataSource *source ) const;

        void RegisterDevice( WlDataDevice *device );
        void UnregisterDevice( WlDataDevice *device );

        void SetClientSelection( Seat *seat, wl_client *client, DataSource *source, u32 serial );
        void ApplySelection( SeatState &state, DataSource *source );
        void InvalidateOffersForSource( const DataSource *source, const Seat *seat = nullptr );
        void SendSelectionToClient( SeatState &state, wl_client *client );
        void SendSelectionToDevice( WlDataDevice &device, DataSource *source );
        void NotifySelectionChanged( Seat &seat, DataSource *source );

        std::vector<WlDataDeviceManager *> m_clients;
        std::vector<WlDataOffer *> m_offers;
        std::vector<std::unique_ptr<SeatState>> m_seats;
        ObserverList<IDataDeviceManagerObserver> m_observers;
        Rc<WaylandGlobal> m_global;
    };

}
