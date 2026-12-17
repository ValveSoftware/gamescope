#pragma once

#include <wayland-server-core.h>
#include "WaylandDecls.h"
#include "SwapchainTiming.h"
#include "../Timeline.h"
#include <memory>
#include <optional>
#include <vector>
#include "vulkan_include.h"


#include <Lilypad/Core/Types.h>
#include <Lilypad/Utils/Rc.h>
#include <Lilypad/Wayland/WP/wp_presentation.h>

namespace lilypad
{
    class WlSurface;
}

namespace gamescope
{
    class BackendBlob;
}

using wlserver_presentation_feedback_ref = lilypad::Rc<lilypad::WpPresentationFeedback>;


struct wlserver_x11_surface_info;
struct wlserver_xdg_surface_info;

namespace gamescope
{
	struct PresentTiming
	{
		std::optional<uint64_t> serial;
		uint64_t target = 0;
		uint32_t flags = 0;
		bool legacy = false;
		std::shared_ptr<PresentTimingRoute> route;
	};
}

struct wlserver_vk_swapchain_feedback
{
	uint32_t image_count;
	VkFormat vk_format;
	VkColorSpaceKHR vk_colorspace;
	VkCompositeAlphaFlagBitsKHR vk_composite_alpha;
	VkSurfaceTransformFlagBitsKHR vk_pre_transform;
	VkBool32 vk_clipped;
	std::shared_ptr<std::string> vk_engine_name;

	std::shared_ptr<gamescope::BackendBlob> hdr_metadata_blob;
};


struct wlserver_wl_surface_info
{
	wlserver_x11_surface_info *x11_surface = nullptr;
	wlserver_xdg_surface_info *xdg_surface = nullptr;

	gamescope::WaylandServer::CLinuxDrmSyncobjSurface *pSyncobjSurface = nullptr;

	std::shared_ptr<gamescope::CAcquireTimelinePoint> pLastAcquirePoint = {};

	lilypad::WlSurface *surface = nullptr;
	void *pSurfaceObserver = nullptr;

	std::shared_ptr<wlserver_vk_swapchain_feedback> swapchain_feedback = {};
	std::optional<VkPresentModeKHR> oCurrentPresentMode;

	std::vector<struct wl_resource *> gamescope_swapchains;
	gamescope::PresentTiming present_timing;

	uint64_t last_refresh_cycle = 0;
	uint64_t last_refresh_interval = 0;
};

wlserver_wl_surface_info *get_wl_surface_info( lilypad::WlSurface *surf );
