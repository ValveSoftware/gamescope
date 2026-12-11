#pragma once

// wp_drm_lease_device_v1 support, so VR runtimes (SteamVR, Monado) can drive a
// head-mounted display in direct mode while gamescope is the DRM master.
//
// Split in two halves:
//  - The Wayland side (DrmLease.cpp) runs on the wlserver thread. Everything in
//    gamescope::DrmLease must be called with the wlserver lock held.
//  - The KMS side lives in the DRM backend and runs on the steamcompmgr thread,
//    where all atomic commits happen. The Wayland side talks to it through the
//    thread-safe drm_lease_* queue functions below.

#include <cstdint>
#include <string>
#include <vector>

struct wl_display;

namespace gamescope::DrmLease
{
	struct ConnectorInfo
	{
		uint32_t uConnectorId = 0;
		std::string sName;
		std::string sDescription;

		bool operator==( const ConnectorInfo & ) const = default;
	};

	// Creates the wp_drm_lease_device_v1 global.
	void ServerInit( wl_display *pDisplay );

	// Replaces the set of connectors offered for lease. Connectors that are
	// gone are withdrawn from every client, new ones are advertised.
	void SetAvailableConnectors( std::vector<ConnectorInfo> connectors );

	// The backend finished a lease request. Takes ownership of nLeaseFd.
	// nLeaseFd < 0 means the lease could not be created.
	void OnLeaseCreated( uint64_t ulLeaseId, int nLeaseFd );

	// The lease ended without the client asking (lessee closed its fd, the
	// connector went away, gamescope is shutting down...).
	void OnLeaseFinished( uint64_t ulLeaseId );
}

// Implemented by the DRM backend. Safe to call from any thread.

// Opens a new, non-master fd on gamescope's KMS device for a client. -1 on failure.
int drm_lease_open_client_fd();

// Queues creation of a lease over the given connectors (each gets a free CRTC
// and primary plane). The result comes back through DrmLease::OnLeaseCreated.
void drm_lease_queue_create( uint64_t ulLeaseId, std::vector<uint32_t> connectorIds );

// Queues revocation of a lease. No-op if the lease does not exist (anymore).
void drm_lease_queue_revoke( uint64_t ulLeaseId );
