// Wayland side of wp_drm_lease_device_v1 (staging/drm-lease/drm-lease-v1.xml).
// See DrmLease.h for the threading model.

#include "DrmLease.h"

#include <algorithm>
#include <unordered_map>
#include <unistd.h>

#include <wayland-server-core.h>

#include "drm-lease-v1-protocol.h"
#include "log.hpp"

static LogScope lease_log( "drm_lease" );

namespace gamescope::DrmLease
{
	struct Device;

	struct Connector
	{
		wl_resource *pResource = nullptr;
		Device *pDevice = nullptr;
		uint32_t uConnectorId = 0;
		bool bWithdrawn = false;
	};

	struct Request
	{
		wl_resource *pResource = nullptr;
		Device *pDevice = nullptr;
		std::vector<uint32_t> connectorIds;
		bool bHasWithdrawnConnector = false;
	};

	struct Device
	{
		wl_resource *pResource = nullptr;
		std::vector<Connector *> connectors;
		std::vector<Request *> requests;
	};

	struct Lease
	{
		wl_resource *pResource = nullptr;
		uint64_t ulId = 0;
	};

	static std::vector<ConnectorInfo> s_AvailableConnectors;
	static std::vector<Device *> s_Devices;
	// Leases the backend knows about (pending or active), by id.
	static std::unordered_map<uint64_t, Lease *> s_Leases;
	static uint64_t s_ulNextLeaseId = 1;

	/////////////////////////
	// wp_drm_lease_v1
	/////////////////////////

	static void LeaseHandleDestroy( wl_client *pClient, wl_resource *pResource )
	{
		wl_resource_destroy( pResource );
	}

	static const struct wp_drm_lease_v1_interface s_LeaseImpl =
	{
		.destroy = LeaseHandleDestroy,
	};

	static void LeaseResourceDestroy( wl_resource *pResource )
	{
		Lease *pLease = reinterpret_cast<Lease *>( wl_resource_get_user_data( pResource ) );

		auto iter = s_Leases.find( pLease->ulId );
		if ( iter != s_Leases.end() && iter->second == pLease )
		{
			s_Leases.erase( iter );
			drm_lease_queue_revoke( pLease->ulId );
		}

		delete pLease;
	}

	/////////////////////////
	// wp_drm_lease_connector_v1
	/////////////////////////

	static void ConnectorHandleDestroy( wl_client *pClient, wl_resource *pResource )
	{
		wl_resource_destroy( pResource );
	}

	static const struct wp_drm_lease_connector_v1_interface s_ConnectorImpl =
	{
		.destroy = ConnectorHandleDestroy,
	};

	static void ConnectorResourceDestroy( wl_resource *pResource )
	{
		Connector *pConnector = reinterpret_cast<Connector *>( wl_resource_get_user_data( pResource ) );
		if ( pConnector->pDevice )
			std::erase( pConnector->pDevice->connectors, pConnector );
		delete pConnector;
	}

	static void AdvertiseConnector( Device *pDevice, const ConnectorInfo &info )
	{
		wl_client *pClient = wl_resource_get_client( pDevice->pResource );
		wl_resource *pResource = wl_resource_create( pClient, &wp_drm_lease_connector_v1_interface, wl_resource_get_version( pDevice->pResource ), 0 );
		if ( !pResource )
		{
			wl_client_post_no_memory( pClient );
			return;
		}

		Connector *pConnector = new Connector
		{
			.pResource = pResource,
			.pDevice = pDevice,
			.uConnectorId = info.uConnectorId,
		};
		wl_resource_set_implementation( pResource, &s_ConnectorImpl, pConnector, ConnectorResourceDestroy );
		pDevice->connectors.push_back( pConnector );

		wp_drm_lease_device_v1_send_connector( pDevice->pResource, pResource );
		wp_drm_lease_connector_v1_send_name( pResource, info.sName.c_str() );
		wp_drm_lease_connector_v1_send_description( pResource, info.sDescription.c_str() );
		wp_drm_lease_connector_v1_send_connector_id( pResource, info.uConnectorId );
		wp_drm_lease_connector_v1_send_done( pResource );
	}

	/////////////////////////
	// wp_drm_lease_request_v1
	/////////////////////////

	static void RequestHandleRequestConnector( wl_client *pClient, wl_resource *pResource, wl_resource *pConnectorResource )
	{
		Request *pRequest = reinterpret_cast<Request *>( wl_resource_get_user_data( pResource ) );
		Connector *pConnector = reinterpret_cast<Connector *>( wl_resource_get_user_data( pConnectorResource ) );

		if ( !pRequest->pDevice || pConnector->pDevice != pRequest->pDevice )
		{
			wl_resource_post_error( pResource, WP_DRM_LEASE_REQUEST_V1_ERROR_WRONG_DEVICE,
				"connector was not advertised by the device this request was created from" );
			return;
		}

		if ( std::find( pRequest->connectorIds.begin(), pRequest->connectorIds.end(), pConnector->uConnectorId ) != pRequest->connectorIds.end() )
		{
			wl_resource_post_error( pResource, WP_DRM_LEASE_REQUEST_V1_ERROR_DUPLICATE_CONNECTOR,
				"connector requested twice" );
			return;
		}

		// Per spec, requesting a withdrawn connector is not an error, but the
		// lease will be finished straight away.
		if ( pConnector->bWithdrawn )
			pRequest->bHasWithdrawnConnector = true;

		pRequest->connectorIds.push_back( pConnector->uConnectorId );
	}

	static void RequestHandleSubmit( wl_client *pClient, wl_resource *pResource, uint32_t uId )
	{
		Request *pRequest = reinterpret_cast<Request *>( wl_resource_get_user_data( pResource ) );

		if ( pRequest->connectorIds.empty() )
		{
			wl_resource_post_error( pResource, WP_DRM_LEASE_REQUEST_V1_ERROR_EMPTY_LEASE,
				"lease request has no connectors" );
			return;
		}

		wl_resource *pLeaseResource = wl_resource_create( pClient, &wp_drm_lease_v1_interface, wl_resource_get_version( pResource ), uId );
		if ( !pLeaseResource )
		{
			wl_client_post_no_memory( pClient );
			return;
		}

		Lease *pLease = new Lease
		{
			.pResource = pLeaseResource,
			.ulId = s_ulNextLeaseId++,
		};
		wl_resource_set_implementation( pLeaseResource, &s_LeaseImpl, pLease, LeaseResourceDestroy );

		if ( pRequest->bHasWithdrawnConnector || !pRequest->pDevice )
		{
			lease_log.infof( "Lease %lu requested a withdrawn connector, finishing it", (unsigned long)pLease->ulId );
			wp_drm_lease_v1_send_finished( pLeaseResource );
		}
		else
		{
			lease_log.infof( "Lease %lu requested for %zu connector(s)", (unsigned long)pLease->ulId, pRequest->connectorIds.size() );
			s_Leases[ pLease->ulId ] = pLease;
			drm_lease_queue_create( pLease->ulId, pRequest->connectorIds );
		}

		// submit is a destructor request.
		wl_resource_destroy( pResource );
	}

	static const struct wp_drm_lease_request_v1_interface s_RequestImpl =
	{
		.request_connector = RequestHandleRequestConnector,
		.submit = RequestHandleSubmit,
	};

	static void RequestResourceDestroy( wl_resource *pResource )
	{
		Request *pRequest = reinterpret_cast<Request *>( wl_resource_get_user_data( pResource ) );
		if ( pRequest->pDevice )
			std::erase( pRequest->pDevice->requests, pRequest );
		delete pRequest;
	}

	/////////////////////////
	// wp_drm_lease_device_v1
	/////////////////////////

	static void DeviceHandleCreateLeaseRequest( wl_client *pClient, wl_resource *pResource, uint32_t uId )
	{
		Device *pDevice = reinterpret_cast<Device *>( wl_resource_get_user_data( pResource ) );

		wl_resource *pRequestResource = wl_resource_create( pClient, &wp_drm_lease_request_v1_interface, wl_resource_get_version( pResource ), uId );
		if ( !pRequestResource )
		{
			wl_client_post_no_memory( pClient );
			return;
		}

		Request *pRequest = new Request
		{
			.pResource = pRequestResource,
			.pDevice = pDevice,
		};
		wl_resource_set_implementation( pRequestResource, &s_RequestImpl, pRequest, RequestResourceDestroy );
		pDevice->requests.push_back( pRequest );
	}

	static void DeviceHandleRelease( wl_client *pClient, wl_resource *pResource )
	{
		wp_drm_lease_device_v1_send_released( pResource );
		wl_resource_destroy( pResource );
	}

	static const struct wp_drm_lease_device_v1_interface s_DeviceImpl =
	{
		.create_lease_request = DeviceHandleCreateLeaseRequest,
		.release = DeviceHandleRelease,
	};

	static void DeviceResourceDestroy( wl_resource *pResource )
	{
		Device *pDevice = reinterpret_cast<Device *>( wl_resource_get_user_data( pResource ) );

		for ( Connector *pConnector : pDevice->connectors )
			pConnector->pDevice = nullptr;
		for ( Request *pRequest : pDevice->requests )
			pRequest->pDevice = nullptr;

		std::erase( s_Devices, pDevice );
		delete pDevice;
	}

	static void DeviceBind( wl_client *pClient, void *pData, uint32_t uVersion, uint32_t uId )
	{
		wl_resource *pResource = wl_resource_create( pClient, &wp_drm_lease_device_v1_interface, uVersion, uId );
		if ( !pResource )
		{
			wl_client_post_no_memory( pClient );
			return;
		}

		Device *pDevice = new Device{ .pResource = pResource };
		wl_resource_set_implementation( pResource, &s_DeviceImpl, pDevice, DeviceResourceDestroy );
		s_Devices.push_back( pDevice );

		int nFd = drm_lease_open_client_fd();
		if ( nFd >= 0 )
		{
			// libwayland dups the fd when marshalling.
			wp_drm_lease_device_v1_send_drm_fd( pResource, nFd );
			close( nFd );
		}
		else
		{
			lease_log.errorf( "Failed to open a non-master DRM fd for a lease client" );
		}

		for ( const ConnectorInfo &info : s_AvailableConnectors )
			AdvertiseConnector( pDevice, info );

		wp_drm_lease_device_v1_send_done( pResource );
	}

	/////////////////////////
	// Public
	/////////////////////////

	void ServerInit( wl_display *pDisplay )
	{
		wl_global_create( pDisplay, &wp_drm_lease_device_v1_interface, 1, nullptr, DeviceBind );
		lease_log.infof( "wp_drm_lease_device_v1 enabled" );
	}

	void SetAvailableConnectors( std::vector<ConnectorInfo> connectors )
	{
		for ( const ConnectorInfo &info : connectors )
			lease_log.infof( "Offering connector %s (%s, id %u) for lease", info.sName.c_str(), info.sDescription.c_str(), info.uConnectorId );

		s_AvailableConnectors = std::move( connectors );

		for ( Device *pDevice : s_Devices )
		{
			bool bChanged = false;

			for ( Connector *pConnector : pDevice->connectors )
			{
				if ( pConnector->bWithdrawn )
					continue;

				const bool bStillAvailable = std::any_of( s_AvailableConnectors.begin(), s_AvailableConnectors.end(),
					[&]( const ConnectorInfo &info ) { return info.uConnectorId == pConnector->uConnectorId; } );

				if ( !bStillAvailable )
				{
					wp_drm_lease_connector_v1_send_withdrawn( pConnector->pResource );
					pConnector->bWithdrawn = true;
					bChanged = true;
				}
			}

			for ( const ConnectorInfo &info : s_AvailableConnectors )
			{
				const bool bAdvertised = std::any_of( pDevice->connectors.begin(), pDevice->connectors.end(),
					[&]( const Connector *pConnector ) { return !pConnector->bWithdrawn && pConnector->uConnectorId == info.uConnectorId; } );

				if ( !bAdvertised )
				{
					AdvertiseConnector( pDevice, info );
					bChanged = true;
				}
			}

			if ( bChanged )
				wp_drm_lease_device_v1_send_done( pDevice->pResource );
		}
	}

	void OnLeaseCreated( uint64_t ulLeaseId, int nLeaseFd )
	{
		auto iter = s_Leases.find( ulLeaseId );
		if ( iter == s_Leases.end() )
		{
			// The client destroyed the lease before it was granted. Its revoke
			// is already queued behind the create.
			if ( nLeaseFd >= 0 )
				close( nLeaseFd );
			return;
		}

		Lease *pLease = iter->second;
		if ( nLeaseFd < 0 )
		{
			lease_log.errorf( "Lease %lu could not be created", (unsigned long)ulLeaseId );
			s_Leases.erase( iter );
			wp_drm_lease_v1_send_finished( pLease->pResource );
			return;
		}

		lease_log.infof( "Lease %lu granted", (unsigned long)ulLeaseId );
		wp_drm_lease_v1_send_lease_fd( pLease->pResource, nLeaseFd );
		close( nLeaseFd );
	}

	void OnLeaseFinished( uint64_t ulLeaseId )
	{
		auto iter = s_Leases.find( ulLeaseId );
		if ( iter == s_Leases.end() )
			return;

		lease_log.infof( "Lease %lu finished", (unsigned long)ulLeaseId );
		Lease *pLease = iter->second;
		s_Leases.erase( iter );
		wp_drm_lease_v1_send_finished( pLease->pResource );
	}
}
