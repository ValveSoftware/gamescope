#include <xkbcommon/xkbcommon-keysyms.h>
#define _GNU_SOURCE 1

#include <assert.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <poll.h>
#include <fcntl.h>
#include <xf86drm.h>
#include <sys/eventfd.h>

#include <linux/input-event-codes.h>

#include <X11/extensions/XTest.h>
#include <xkbcommon/xkbcommon.h>

#include "WaylandServer/WaylandResource.h"
#include "WaylandServer/WaylandProtocol.h"
#include "WaylandServer/LinuxDrmSyncobj.h"
#include "WaylandServer/Reshade.h"
#include "WaylandServer/GamescopeActionBinding.h"
#include "WaylandServer/GamescopeLimiter.h"

#include "wlr_begin.hpp"
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#if HAVE_DRM
#include <wlr/backend/libinput.h>
#endif
#include <wlr/backend/multi.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_drm.h>
#include <wlr/util/log.h>
#include <wlr/xwayland/server.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/util/region.h>
#include "wlr_end.hpp"

#include "gamescope-xwayland-protocol.h"
#include "gamescope-pipewire-protocol.h"
#include "gamescope-control-protocol.h"
#include "gamescope-private-protocol.h"
#include "gamescope-swapchain-protocol.h"
#include "presentation-time-protocol.h"

#include "wlserver.hpp"
#include "hdmi.h"
#include "main.hpp"
#include "steamcompmgr.hpp"
#include "color_helpers.h"
#include "log.hpp"
#include "ime.hpp"
#include "xwayland_ctx.hpp"
#include "refresh_rate.h"
#include "InputEmulation.h"
#include "commit.h"
#include "Timeline.h"
#include "Utils/Process.h"
#include "Utils/PresentTiming.h"

#if HAVE_PIPEWIRE
#include "pipewire.hpp"
#endif

#include "gpuvis_trace_utils.h"

#include <algorithm>
#include <cfloat>
#include <list>
#include <set>

static LogScope wl_log("wlserver");

using namespace std::literals;

extern gamescope::ConVar<bool> cv_drm_debug_disable_explicit_sync;

//#define GAMESCOPE_SWAPCHAIN_DEBUG

struct wlserver_t wlserver = {
	.touch_down_ids = {}
};

struct wlserver_content_override {
	gamescope_xwayland_server_t *server;
	struct wlr_surface *surface;
	uint32_t x11_window;
	struct wl_listener surface_destroy_listener;
	struct wl_resource *gamescope_swapchain;
};

std::mutex g_wlserver_xdg_shell_windows_lock;

static struct wl_list pending_surfaces = {0};

static std::atomic<bool> g_bShutdownWLServer{ false };

static void wlserver_x11_surface_info_set_wlr( struct wlserver_x11_surface_info *surf, struct wlr_surface *wlr_surf, bool override );
wlserver_wl_surface_info *get_wl_surface_info(struct wlr_surface *wlr_surf);

static void wlserver_update_cursor_constraint();
static void handle_pointer_constraint(struct wl_listener *listener, void *data);
static void wlserver_constrain_cursor( struct wlr_pointer_constraint_v1 *pNewConstraint, bool bWarpToHint = true );
static struct wlr_pointer_constraint_v1 *wlserver_kb_focus_constraint();
static void wlserver_refresh_pointer_target();
static bool wlserver_is_pointer_overlay( struct wlr_surface *pSurface );
static void wlserver_note_press( struct wlr_surface *pSurface );
static void wlserver_update_pointer_focus( struct wlr_surface *surface, double sx, double sy );
struct wlr_surface *wlserver_surface_to_main_surface( struct wlr_surface *pSurface );
bool wlserver_process_hotkeys( wlr_keyboard *keyboard, uint32_t key, bool press );

extern std::atomic<bool> hasRepaint;
extern std::atomic<bool> hasCursorRepaint;

std::vector<ResListEntry_t>& gamescope_xwayland_server_t::retrieve_commits()
{
	static std::vector<ResListEntry_t> commits;
	commits.clear();
	commits.reserve(16);

	{
		std::lock_guard<std::mutex> lock( wayland_commit_lock );
		commits.swap(wayland_commit_queue);
	}
	return commits;
}

gamescope::ConVar<bool> cv_drm_debug_syncobj_force_wait_on_commit( "drm_debug_syncobj_force_wait_on_commit", false, "Force a wait on DRM sync objects before committing buffers" );

// The resource owns its route independently of the surface lifetime.
static std::unordered_map<wl_resource *, std::shared_ptr<gamescope::PresentTimingRoute>> s_PresentTimingRoutes;

static std::shared_ptr<gamescope::PresentTimingRoute> present_timing_route( struct wl_resource *swapchain )
{
	auto route = s_PresentTimingRoutes.find( swapchain );
	return route != s_PresentTimingRoutes.end() ? route->second : nullptr;
}

ResListEntry_t PrepareCommit( struct wlr_surface *surf, struct wlr_buffer *buf )
{
	auto wl_surf = get_wl_surface_info( surf );

	const auto& pFeedback = wlserver_surface_swapchain_feedback(surf);

	bool bExplicitSync = wl_surf->pSyncobjSurface && wl_surf->pSyncobjSurface->HasExplicitSync();

	std::shared_ptr<gamescope::CAcquireTimelinePoint> pAcquirePoint;
	std::shared_ptr<gamescope::CReleaseTimelinePoint> pReleasePoint;
	if ( bExplicitSync )
	{
		pAcquirePoint = wl_surf->pSyncobjSurface->ExtractAcquireTimelinePoint();
		pReleasePoint = wl_surf->pSyncobjSurface->ExtractReleaseTimelinePoint();

		if ( cv_drm_debug_syncobj_force_wait_on_commit )
		{
			if ( !pAcquirePoint->Wait() )
				wl_log.errorf( "drmSyncobjWait failed!" );
		}
	}

	wl_surf->pLastAcquirePoint = pAcquirePoint;

	ResListEntry_t newEntry = ResListEntry_t {
		surf,
		buf,
		wlserver_surface_is_async(surf),
		wlserver_surface_is_fifo(surf),
		pFeedback,
		std::move(wl_surf->pending_presentation_feedbacks),
		std::move( wl_surf->present_timing ),
		std::move( pAcquirePoint ),
		std::move( pReleasePoint ),
	};
	newEntry.damageExtents = *pixman_region32_extents( &surf->buffer_damage );
	if ( wl_surf->x11_surface && wl_surf->x11_surface->override_surface && wl_surf->x11_surface->override_surface != surf )
	{
		int nDamageRects = 0;
		pixman_box32_t *pDamageRects = pixman_region32_rectangles( &surf->buffer_damage, &nDamageRects );
		newEntry.damage.assign( pDamageRects, pDamageRects + nDamageRects );
	}
	wl_surf->present_timing = {};
	wl_surf->pending_presentation_feedbacks.clear();
	wl_surf->oCurrentPresentMode = std::nullopt;
	// An untimed commit still advances its swapchain's relative anchor.
	if ( !newEntry.present_timing.route && !wl_surf->gamescope_swapchains.empty() )
		newEntry.present_timing.route = present_timing_route( wl_surf->gamescope_swapchains.back() );

	struct wlr_surface *pConstraintSurface = wlserver_surface_to_main_surface( surf );

	struct wlr_pointer_constraint_v1 *pConstraint = wlserver.GetCursorConstraint();
	if ( pConstraint && pConstraint->surface == pConstraintSurface )
		wlserver_update_cursor_constraint();

	return newEntry;
}

void gamescope_xwayland_server_t::wayland_commit( ResListEntry_t entry )
{
	{
		std::lock_guard<std::mutex> lock( wayland_commit_lock );
		wayland_commit_queue.emplace_back( std::move( entry ) );
	}

	nudge_steamcompmgr();
}

std::list<ResListEntry_t> g_PendingCommits;

void wlserver_xdg_commit( ResListEntry_t entry )
{
	{
		std::lock_guard<std::mutex> lock( wlserver.xdg_commit_lock );
		wlserver.xdg_commit_queue.push_back( std::move( entry ) );
	}

	nudge_steamcompmgr();
}

static void wlserver_place_layer_surface( wlserver_xdg_surface_info *pInfo )
{
	struct wlr_layer_surface_v1 *pLayerSurface = pInfo->layer_surface;
	auto [nSpaceWidth, nSpaceHeight] = wlserver_get_layer_space();
	const auto &state = pLayerSurface->current;
	uint32_t uWidth = state.desired_width ? state.desired_width : uint32_t( std::max<int32_t>( nSpaceWidth - state.margin.left - state.margin.right, 1 ) );
	uint32_t uHeight = state.desired_height ? state.desired_height : uint32_t( std::max<int32_t>( nSpaceHeight - state.margin.top - state.margin.bottom, 1 ) );
	// Unmapping resets the layer surface's configuration.
	if ( pLayerSurface->initialized && ( pLayerSurface->initial_commit ||
		 uWidth != pInfo->uLayerConfiguredWidth || uHeight != pInfo->uLayerConfiguredHeight ) )
	{
		wlr_layer_surface_v1_configure( pLayerSurface, uWidth, uHeight );
		pInfo->uLayerConfiguredWidth = uWidth;
		pInfo->uLayerConfiguredHeight = uHeight;
	}

	auto place = []( bool bStart, bool bEnd, int32_t nSpace, int32_t nSize, int32_t nMarginStart, int32_t nMarginEnd )
	{
		if ( bStart && !bEnd )
			return nMarginStart;
		if ( bEnd && !bStart )
			return nSpace - nSize - nMarginEnd;
		if ( bStart && bEnd )
			return nMarginStart + ( nSpace - nMarginStart - nMarginEnd - nSize ) / 2;
		return ( nSpace - nSize ) / 2;
	};
	pInfo->nLayerX = place( state.anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT, state.anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
		nSpaceWidth, pLayerSurface->surface->current.width, state.margin.left, state.margin.right );
	pInfo->nLayerY = place( state.anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP, state.anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
		nSpaceHeight, pLayerSurface->surface->current.height, state.margin.top, state.margin.bottom );
}

void xwayland_surface_commit(struct wlr_surface *wlr_surface) {
	wlr_surface->current.committed = 0;

	wlserver_x11_surface_info *wlserver_x11_surface_info = get_wl_surface_info(wlr_surface)->x11_surface;
	wlserver_xdg_surface_info *wlserver_xdg_surface_info = get_wl_surface_info(wlr_surface)->xdg_surface;

	if ( wlserver_xdg_surface_info )
	{
		wlserver_xdg_surface_info->nSurfaceWidth = wlr_surface->current.width;
		wlserver_xdg_surface_info->nSurfaceHeight = wlr_surface->current.height;
		wlserver_xdg_surface_info->nBufferWidth = wlr_surface->current.buffer_width;
		wlserver_xdg_surface_info->nBufferHeight = wlr_surface->current.buffer_height;

		if ( struct wlr_layer_surface_v1 *pLayerSurface = wlserver_xdg_surface_info->layer_surface )
		{
			wlserver_place_layer_surface( wlserver_xdg_surface_info );

			uint32_t uInputFocusMode = 0;
			if ( pLayerSurface->current.keyboard_interactive == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE )
				uInputFocusMode = 1;
			else if ( pLayerSurface->current.keyboard_interactive == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND )
				uInputFocusMode = 2;

			if ( wlserver_xdg_surface_info->uLayerInputFocusMode.exchange( uInputFocusMode ) != uInputFocusMode )
				MakeFocusDirty();
			// A later on-demand request needs a new click.
			if ( uInputFocusMode != 2 && wlserver.clicked_overlay == wlr_surface )
				wlserver.clicked_overlay = nullptr;

			// The input region may have moved under a still cursor.
			if ( wlserver_is_pointer_overlay( wlr_surface ) )
				wlserver_refresh_pointer_target();
		}
	}

	// Committing without buffer state is valid and commits the same buffer again.
	// Mutter and Weston have forward progress on the frame callback in this situation,
	// so let the commit go through. It will be duplication-eliminated later.

	// wlroots doesn't configure xdg surfaces again before a re-map.
	if ( struct wlr_xdg_surface *xdg_surface = wlr_xdg_surface_try_from_wlr_surface( wlr_surface ) )
	{
		if ( xdg_surface->initial_commit )
			wlr_xdg_surface_schedule_configure( xdg_surface );
	}

	VulkanWlrTexture_t *tex = (VulkanWlrTexture_t *) wlr_surface_get_texture( wlr_surface );
	if ( tex == NULL )
	{
		return;
	}

	struct wlr_buffer *buf = wlr_buffer_lock( tex->buf );

	gpuvis_trace_printf( "xwayland_surface_commit wlr_surface %p", wlr_surface );

	ResListEntry_t entry = PrepareCommit( wlr_surface, buf );

	if (wlserver_x11_surface_info)
	{
		assert(wlserver_x11_surface_info->xwayland_server);
		wlserver_x11_surface_info->xwayland_server->wayland_commit( std::move( entry ) );
	}
	else if (wlserver_xdg_surface_info)
	{
		wlserver_xdg_commit( std::move( entry ) );
	}
	else if ( wlr_subsurface_try_from_wlr_surface( wlr_surface ) ||
	          wlr_xdg_surface_try_from_wlr_surface( wlr_surface ) )
	{
		// Popups and subsurfaces need to import their buffer before the surface tree
		// can be painted. Save the commit in the queue for doing this later.
		{
			std::lock_guard<std::mutex> lock( wlserver.non_toplevel_commit_lock );
			wlserver.non_toplevel_commit_queue.push_back( std::move( entry ) );
		}
		nudge_steamcompmgr();
	}
	else
	{
		g_PendingCommits.emplace_back( std::move( entry ) );
	}
}

void gamescope_xwayland_server_t::on_xwayland_ready(void *data)
{
	xwayland_ready = true;

	if (!xwayland_server->options.no_touch_pointer_emulation)
		wl_log.infof("Xwayland doesn't support -noTouchPointerEmulation, touch events might get duplicated");

	dpy = XOpenDisplay( get_nested_display_name() );
}

void gamescope_xwayland_server_t::xwayland_ready_callback(struct wl_listener *listener, void *data)
{
	gamescope_xwayland_server_t *server = wl_container_of( listener, server, xwayland_ready_listener );
	server->on_xwayland_ready(data);
}

static void bump_input_counter()
{
	inputCounter++;
	nudge_steamcompmgr();
}

static void wlserver_handle_modifiers(struct wl_listener *listener, void *data)
{
	struct wlr_keyboard *keyboard = &wlserver.keyboard_group->keyboard;

	wlr_seat_set_keyboard( wlserver.wlr.seat, keyboard );
	wlr_seat_keyboard_notify_modifiers( wlserver.wlr.seat, &keyboard->modifiers );

	bump_input_counter();
}

static void wlserver_handle_key(struct wl_listener *listener, void *data)
{
	struct wlr_keyboard *keyboard = &wlserver.keyboard_group->keyboard;
	struct wlr_keyboard_key_event *event = (struct wlr_keyboard_key_event *) data;

	xkb_keycode_t keycode = event->keycode + 8;
	xkb_keysym_t keysym = xkb_state_key_get_one_sym(keyboard->xkb_state, keycode);

#if HAVE_SESSION
	if (wlserver.wlr.session && event->state == WL_KEYBOARD_KEY_STATE_PRESSED && keysym >= XKB_KEY_XF86Switch_VT_1 && keysym <= XKB_KEY_XF86Switch_VT_12) {
		unsigned vt = keysym - XKB_KEY_XF86Switch_VT_1 + 1;
		wlr_session_change_vt(wlserver.wlr.session, vt);
		return;
	}
#endif

	// TODO: Remove the below hack when Steam is shipping
	// `gamescope_action_binding_manager` in Steam Stable
	// as it can just use a keybind to grab these always.
	bool forbidden_key =
		keysym == XKB_KEY_XF86AudioLowerVolume ||
		keysym == XKB_KEY_XF86AudioRaiseVolume ||
		keysym == XKB_KEY_XF86PowerOff;
	if ( ( event->state == WL_KEYBOARD_KEY_STATE_PRESSED || event->state == WL_KEYBOARD_KEY_STATE_RELEASED ) && forbidden_key )
	{
		// Always send volume+/- to root server only, to avoid it reaching the game.
		struct wlr_surface *old_kb_surf = wlserver.kb_focus_surface;
		struct wlr_surface *new_kb_surf = steamcompmgr_get_server_input_surface( 0 );
		if ( new_kb_surf )
		{
			// This key skips hotkey processing, so drop any press we
			// recorded for it or the stale sym would wedge every binding.
			wlserver.mapPressedHotkeyKeys.erase( { keyboard, keycode } );

			wlserver_keyboardfocus( new_kb_surf, false );
			wlr_seat_set_keyboard( wlserver.wlr.seat, keyboard );
			wlr_seat_keyboard_notify_key( wlserver.wlr.seat, event->time_msec, event->keycode, event->state );
			wlserver_keyboardfocus( old_kb_surf, false );
			return;
		}
	}
	
	if ( !wlserver_process_hotkeys( keyboard, event->keycode, event->state == WL_KEYBOARD_KEY_STATE_PRESSED ) )
	{
		wlr_seat_set_keyboard( wlserver.wlr.seat, keyboard );
		wlr_seat_keyboard_notify_key( wlserver.wlr.seat, event->time_msec, event->keycode, event->state );
	}

	bump_input_counter();
}

static void wlserver_perform_rel_pointer_motion(double unaccel_dx, double unaccel_dy)
{
	assert( wlserver_is_lock_held() );

	wlr_relative_pointer_manager_v1_send_relative_motion( wlserver.relative_pointer_manager, wlserver.wlr.seat, 0, unaccel_dx, unaccel_dy, unaccel_dx, unaccel_dy );
}

static void wlserver_handle_pointer_motion(struct wl_listener *listener, void *data)
{
	struct wlr_pointer_motion_event *event = (struct wlr_pointer_motion_event *) data;

	wlserver.physical_cursor_move = true;

	wlserver_mousemotion(event->unaccel_dx, event->unaccel_dy, event->time_msec);
}

void wlserver_open_steam_menu( bool qam )
{
	gamescope_xwayland_server_t *server = wlserver_get_xwayland_server( 0 );
	if (!server)
		return;

	uint32_t keycode = qam ? XK_2 : XK_1;

	XTestFakeKeyEvent(server->get_xdisplay(), XKeysymToKeycode( server->get_xdisplay(), XK_Control_L ), True, CurrentTime);
	XTestFakeKeyEvent(server->get_xdisplay(), XKeysymToKeycode( server->get_xdisplay(), keycode ), True, CurrentTime);

	XTestFakeKeyEvent(server->get_xdisplay(), XKeysymToKeycode( server->get_xdisplay(), keycode ), False, CurrentTime);
	XTestFakeKeyEvent(server->get_xdisplay(), XKeysymToKeycode( server->get_xdisplay(), XK_Control_L ), False, CurrentTime);
}

static void wlserver_drag_anchor_release();
static void wlserver_drag_anchor_forget( struct wlr_surface *surface );

static void wlserver_handle_pointer_button(struct wl_listener *listener, void *data)
{
	struct wlserver_pointer *pointer = wl_container_of( listener, pointer, button );
	struct wlr_pointer_button_event *event = (struct wlr_pointer_button_event *) data;

	if ( event->state == WL_POINTER_BUTTON_STATE_PRESSED )
		wlserver_note_press( wlserver.wlr.seat->pointer_state.focused_surface );
	wlr_seat_pointer_notify_button( wlserver.wlr.seat, event->time_msec, event->button, event->state );
	wlserver_drag_anchor_release();
	if ( event->state == WL_POINTER_BUTTON_STATE_RELEASED )
		wlserver_refresh_pointer_target();
}

static void wlserver_handle_pointer_axis(struct wl_listener *listener, void *data)
{
	struct wlserver_pointer *pointer = wl_container_of( listener, pointer, axis );
	struct wlr_pointer_axis_event *event = (struct wlr_pointer_axis_event *) data;

	wlr_seat_pointer_notify_axis( wlserver.wlr.seat, event->time_msec, event->orientation, event->delta, event->delta_discrete, event->source, event->relative_direction );
}

static void wlserver_handle_pointer_frame(struct wl_listener *listener, void *data)
{
	wlr_seat_pointer_notify_frame( wlserver.wlr.seat );

	bump_input_counter();
}

static inline uint32_t TouchClickModeToLinuxButton( gamescope::TouchClickMode eTouchClickMode )
{
	switch ( eTouchClickMode )
	{
		default:
		case gamescope::TouchClickModes::Hover:
			return 0;
		case gamescope::TouchClickModes::Trackpad:
		case gamescope::TouchClickModes::Left:
			return BTN_LEFT;
		case gamescope::TouchClickModes::Right:
			return BTN_RIGHT;
		case gamescope::TouchClickModes::Middle:
			return BTN_MIDDLE;
	}
}

std::atomic<bool> g_bPendingTouchMovement = { false };

static void wlserver_touch_associate_connector(struct wlserver_touch *touch)
{
	if (touch->connector != nullptr) return;

	// Heuristic to associate a monitor to a touch input device:
	//  - if a touchscreen's bus is I²C or SPI, it can very likely be associated to an internal monitor.
	//  - if its bus is USB, it can be associated to an external monitor.
	// This isn't perfect, but we can't rely on the physical sizes reported by both devices,
	// because it's not uncommon for touchscreens to report wildly incorrect sizes.
	gamescope::IBackendConnector* connector = nullptr;
	struct libinput_device *lidev = wlr_libinput_get_device_handle(&touch->wlr->base);
	struct udev_device *dev = libinput_device_get_udev_device(lidev);
	auto *parent = dev;
	while (parent) {
		const char *subsystem = udev_device_get_subsystem(parent);
		if (subsystem) {
			if (strcmp( subsystem, "i2c" ) == 0 || strcmp( subsystem, "spi" ) == 0) {
				connector = GetBackend()->GetConnector(gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL);
				break;
			} else if (strcmp( subsystem, "usb" ) == 0) {
				connector = GetBackend()->GetConnector(gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL);
				break;
			}
		}
		parent = udev_device_get_parent(parent);
	}
	udev_device_unref(dev);
	if (connector != nullptr) {
		touch->connector = connector;
		wl_log.infof("associating connector %s (%s %s) with touch input device %s",
			connector->GetName(), connector->GetMake(), connector->GetModel(),
			libinput_device_get_name(lidev));
	}
}

static void wlserver_handle_touch_down(struct wl_listener *listener, void *data)
{
	struct wlserver_touch *touch = wl_container_of( listener, touch, down );
	struct wlr_touch_down_event *event = (struct wlr_touch_down_event *) data;

	wlserver_touch_associate_connector( touch );
	wlserver_touchdown( event->x, event->y, event->touch_id, event->time_msec, touch->connector );
}

static void wlserver_handle_touch_up(struct wl_listener *listener, void *data)
{
	struct wlserver_touch *touch = wl_container_of( listener, touch, up );
	struct wlr_touch_up_event *event = (struct wlr_touch_up_event *) data;

	wlserver_touchup( event->touch_id, event->time_msec );
}

static void wlserver_handle_touch_motion(struct wl_listener *listener, void *data)
{
	struct wlserver_touch *touch = wl_container_of( listener, touch, motion );
	struct wlr_touch_motion_event *event = (struct wlr_touch_motion_event *) data;

	wlserver_touch_associate_connector( touch );
	wlserver_touchmotion( event->x, event->y, event->touch_id, event->time_msec, false, touch->connector );
}

static void wlserver_handle_touch_frame(struct wl_listener *listener, void *data)
{
	wlserver_touchframe();
}

struct wlserver_keyboard {
	struct wlr_keyboard *wlr;

	struct wl_listener destroy;
};

// The keyboards in wlserver.keyboard_group, kept so a layout change can reach them.
// wlroots keeps keyboard_group_device private, so we cannot iterate group->devices.
static std::vector<struct wlserver_keyboard *> s_Keyboards;

static void wlserver_handle_keyboard_destroy(struct wl_listener *listener, void *data)
{
	struct wlserver_keyboard *keyboard = wl_container_of( listener, keyboard, destroy );

	std::erase( s_Keyboards, keyboard );
	wl_list_remove( &keyboard->destroy.link );
	free( keyboard );
}

static void wlserver_forget_libinput_pointer(struct wlr_input_device *device);

static void wlserver_handle_pointer_destroy(struct wl_listener *listener, void *data)
{
	struct wlserver_pointer *pointer = wl_container_of( listener, pointer, destroy );

	wlserver_forget_libinput_pointer( (struct wlr_input_device *)data );

	wl_list_remove( &pointer->motion.link );
	wl_list_remove( &pointer->button.link );
	wl_list_remove( &pointer->axis.link );
	wl_list_remove( &pointer->frame.link );
	wl_list_remove( &pointer->destroy.link );
	free( pointer );
}

static void wlserver_handle_touch_destroy(struct wl_listener *listener, void *data)
{
	struct wlserver_touch *touch = wl_container_of( listener, touch, destroy );

	wl_list_remove( &touch->down.link );
	wl_list_remove( &touch->up.link );
	wl_list_remove( &touch->motion.link );
	wl_list_remove( &touch->frame.link );
	wl_list_remove( &touch->destroy.link );
	free( touch );
}

namespace {

	enum class SelectedPointerType
	{
		NONE,
		TOUCHPAD,
		MOUSE,
		ALL,
	};

	SelectedPointerType ParseSelectedPointerType( std::string_view svValue )
	{
		if ( svValue == "all"sv )
			return SelectedPointerType::ALL;
		if ( svValue == "mouse"sv )
			return SelectedPointerType::MOUSE;
		if ( svValue == "touchpad"sv )
			return SelectedPointerType::TOUCHPAD;

		if ( svValue != "none"sv && !svValue.empty() )
		{
			wl_log.warnf( "Unknown pointer device selection \"%.*s\", expected none, touchpad, mouse or all. Using none.",
				(int)svValue.length(), svValue.data() );
		}

		return SelectedPointerType::NONE;
	}

	bool ParseFlatAccelProfile( std::string_view svValue )
	{
		if ( svValue == "flat"sv )
			return true;

		if ( svValue != "adaptive"sv && !svValue.empty() )
		{
			wl_log.warnf( "Unknown pointer acceleration profile \"%.*s\", expected adaptive or flat. Using adaptive.",
				(int)svValue.length(), svValue.data() );
		}

		return false;
	}

}

static void wlserver_update_libinput_pointers();

gamescope::ConVar<bool> cv_pointer_tap_to_click( "pointer_tap_to_click", false,
	"Enable tap-to-click on libinput pointer devices",
	[]( gamescope::ConVar<bool> & ){ wlserver_update_libinput_pointers(); } );
gamescope::ConVar<bool> cv_pointer_tap_and_drag( "pointer_tap_and_drag", false,
	"Enable tap-and-drag on libinput pointer devices",
	[]( gamescope::ConVar<bool> & ){ wlserver_update_libinput_pointers(); } );
gamescope::ConVar<bool> cv_pointer_drag_lock( "pointer_drag_lock", false,
	"Enable drag-lock on libinput pointer devices",
	[]( gamescope::ConVar<bool> & ){ wlserver_update_libinput_pointers(); } );
gamescope::ConVar<bool> cv_pointer_middle_emulation( "pointer_middle_emulation", false,
	"Enable middle button emulation on libinput pointer devices",
	[]( gamescope::ConVar<bool> & ){ wlserver_update_libinput_pointers(); } );
gamescope::ConVar<bool> cv_pointer_left_handed( "pointer_left_handed", false,
	"Enable left handed mode on libinput pointer devices",
	[]( gamescope::ConVar<bool> & ){ wlserver_update_libinput_pointers(); } );
gamescope::ConVar<bool> cv_pointer_disable_while_typing( "pointer_disable_while_typing", false,
	"Disable libinput pointer devices while typing",
	[]( gamescope::ConVar<bool> & ){ wlserver_update_libinput_pointers(); } );
gamescope::ConVar<bool> cv_pointer_disable_while_trackpointing( "pointer_disable_while_trackpointing", false,
	"Disable libinput pointer devices while trackpointing",
	[]( gamescope::ConVar<bool> & ){ wlserver_update_libinput_pointers(); } );
gamescope::ConVar<std::string> cv_pointer_natural_scrolling( "pointer_natural_scrolling", "none",
	"Which libinput pointer devices use natural scrolling: none, touchpad, mouse or all",
	[]( gamescope::ConVar<std::string> &cvar ){ ParseSelectedPointerType( cvar.Get() ); wlserver_update_libinput_pointers(); } );
gamescope::ConVar<std::string> cv_pointer_accel_profile( "pointer_accel_profile", "adaptive",
	"Acceleration profile for libinput pointer devices: adaptive or flat",
	[]( gamescope::ConVar<std::string> &cvar ){ ParseFlatAccelProfile( cvar.Get() ); wlserver_update_libinput_pointers(); } );
gamescope::ConVar<float> cv_pointer_accel_speed( "pointer_accel_speed", 0.0f,
	"Acceleration speed for libinput pointer devices, within [-1, 1]",
	[]( gamescope::ConVar<float> &cvar )
	{
		if ( cvar.Get() < -1.0f || cvar.Get() > 1.0f )
			wl_log.warnf( "Pointer acceleration speed %f is outside [-1, 1] and will be clamped.", cvar.Get() );
		wlserver_update_libinput_pointers();
	} );

#ifdef HAVE_DRM
// Every libinput pointer we have seen, so that a convar change can be applied
// to the devices that are already connected. Only touched on the wlserver thread.
static std::vector<struct wlr_input_device *> s_LibinputPointers;
#endif

static void wlserver_set_libinput_pointer(struct wlr_input_device *device)
{
#ifdef HAVE_DRM
	if (device->type != WLR_INPUT_DEVICE_POINTER || !wlr_input_device_is_libinput(device))
		return;

	struct libinput_device *pDevice = wlr_libinput_get_device_handle(device);
	const char *pszName = device->name ? device->name : "unnamed libinput pointer";

	libinput_device_config_tap_set_enabled(pDevice,
		cv_pointer_tap_to_click ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
	libinput_device_config_tap_set_drag_enabled(pDevice,
		cv_pointer_tap_and_drag ? LIBINPUT_CONFIG_DRAG_ENABLED : LIBINPUT_CONFIG_DRAG_DISABLED);
	libinput_device_config_tap_set_drag_lock_enabled(pDevice,
		cv_pointer_drag_lock ? LIBINPUT_CONFIG_DRAG_LOCK_ENABLED : LIBINPUT_CONFIG_DRAG_LOCK_DISABLED);

	if (libinput_device_config_middle_emulation_is_available(pDevice))
	{
		libinput_device_config_middle_emulation_set_enabled(pDevice,
			cv_pointer_middle_emulation ? LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED : LIBINPUT_CONFIG_MIDDLE_EMULATION_DISABLED);
	}
	else if (cv_pointer_middle_emulation)
	{
		wl_log.warnf("libinput pointer \"%s\": middle button emulation is not supported", pszName);
	}

	if (libinput_device_config_left_handed_is_available(pDevice))
	{
		libinput_device_config_left_handed_set(pDevice, cv_pointer_left_handed);
	}
	else if (cv_pointer_left_handed)
	{
		wl_log.warnf("libinput pointer \"%s\": left handed mode is not supported", pszName);
	}

	if (libinput_device_config_dwt_is_available(pDevice))
	{
		libinput_device_config_dwt_set_enabled(pDevice,
			cv_pointer_disable_while_typing ? LIBINPUT_CONFIG_DWT_ENABLED : LIBINPUT_CONFIG_DWT_DISABLED);
	}
	else if (cv_pointer_disable_while_typing)
	{
		wl_log.warnf("libinput pointer \"%s\": disable while typing is not supported", pszName);
	}

	if (libinput_device_config_dwtp_is_available(pDevice))
	{
		libinput_device_config_dwtp_set_enabled(pDevice,
			cv_pointer_disable_while_trackpointing ? LIBINPUT_CONFIG_DWTP_ENABLED : LIBINPUT_CONFIG_DWTP_DISABLED);
	}
	else if (cv_pointer_disable_while_trackpointing)
	{
		wl_log.warnf("libinput pointer \"%s\": disable while trackpointing is not supported", pszName);
	}

	const SelectedPointerType eNaturalScrolling = ParseSelectedPointerType( cv_pointer_natural_scrolling.Get() );
	if (libinput_device_config_scroll_has_natural_scroll(pDevice) != 0)
	{
		// libinput has no "is a touchpad" query, but only touchpads report a tap finger count.
		const bool bIsTouchpad = libinput_device_config_tap_get_finger_count(pDevice) != 0;
		const bool bNaturalScrolling =
			eNaturalScrolling == SelectedPointerType::ALL ||
			(eNaturalScrolling == SelectedPointerType::TOUCHPAD && bIsTouchpad) ||
			(eNaturalScrolling == SelectedPointerType::MOUSE && !bIsTouchpad);

		libinput_device_config_scroll_set_natural_scroll_enabled(pDevice, bNaturalScrolling);
	}
	else if (eNaturalScrolling != SelectedPointerType::NONE)
	{
		wl_log.warnf("libinput pointer \"%s\": natural scrolling is not supported", pszName);
	}

	if (libinput_device_config_accel_is_available(pDevice))
	{
		libinput_device_config_accel_set_profile(pDevice,
			ParseFlatAccelProfile( cv_pointer_accel_profile.Get() ) ? LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT : LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE);
		libinput_device_config_accel_set_speed(pDevice, std::clamp(cv_pointer_accel_speed.Get(), -1.0f, 1.0f));
	}
	else if (cv_pointer_accel_speed != 0.0f || ParseFlatAccelProfile( cv_pointer_accel_profile.Get() ))
	{
		wl_log.warnf("libinput pointer \"%s\": pointer acceleration is not supported", pszName);
	}
#endif
}

static void wlserver_forget_libinput_pointer(struct wlr_input_device *device)
{
#ifdef HAVE_DRM
	std::erase( s_LibinputPointers, device );
#endif
}

static void wlserver_update_libinput_pointers()
{
#ifdef HAVE_DRM
	for (struct wlr_input_device *device : s_LibinputPointers)
		wlserver_set_libinput_pointer(device);
#endif
}

static void wlserver_new_input(struct wl_listener *listener, void *data)
{
	struct wlr_input_device *device = (struct wlr_input_device *) data;

	switch ( device->type )
	{
		case WLR_INPUT_DEVICE_KEYBOARD:
		{
			struct wlr_keyboard *keyboard = wlr_keyboard_from_input_device(device);
			wlr_keyboard_set_keymap(keyboard, wlserver.keyboard_group->keyboard.keymap);
			if (!wlr_keyboard_group_add_keyboard(wlserver.keyboard_group, keyboard)) {
				wl_log.errorf("failed to add physical keyboard %s", device->name);
				break;
			}

			struct wlserver_keyboard *pKeyboard = (struct wlserver_keyboard *) calloc( 1, sizeof( struct wlserver_keyboard ) );
			pKeyboard->wlr = keyboard;
			pKeyboard->destroy.notify = wlserver_handle_keyboard_destroy;
			wl_signal_add( &device->events.destroy, &pKeyboard->destroy );
			s_Keyboards.push_back( pKeyboard );
			// Sync the state of the modifiers and the state of the LEDs
			struct wlr_keyboard_modifiers mods = wlserver.keyboard_group->keyboard.modifiers;
			if (mods.depressed != keyboard->modifiers.depressed ||
				mods.latched != keyboard->modifiers.latched ||
				mods.locked != keyboard->modifiers.locked ||
				mods.group != keyboard->modifiers.group) {
				wlr_keyboard_notify_modifiers(keyboard,
					mods.depressed, mods.latched, mods.locked, mods.group);
			}
		}
		break;
		case WLR_INPUT_DEVICE_POINTER:
		{
			struct wlserver_pointer *pointer = (struct wlserver_pointer *) calloc( 1, sizeof( struct wlserver_pointer ) );

			pointer->wlr = wlr_pointer_from_input_device( device );

			pointer->motion.notify = wlserver_handle_pointer_motion;
			wl_signal_add( &pointer->wlr->events.motion, &pointer->motion );
			pointer->button.notify = wlserver_handle_pointer_button;
			wl_signal_add( &pointer->wlr->events.button, &pointer->button );
			pointer->axis.notify = wlserver_handle_pointer_axis;
			wl_signal_add( &pointer->wlr->events.axis, &pointer->axis);
			pointer->frame.notify = wlserver_handle_pointer_frame;
			wl_signal_add( &pointer->wlr->events.frame, &pointer->frame);
			pointer->destroy.notify = wlserver_handle_pointer_destroy;
			wl_signal_add( &device->events.destroy, &pointer->destroy);

#ifdef HAVE_DRM
			if ( wlr_input_device_is_libinput( device ) )
				s_LibinputPointers.push_back( device );
#endif
			wlserver_set_libinput_pointer(device);
		}
		break;
		case WLR_INPUT_DEVICE_TOUCH:
		{
			struct wlserver_touch *touch = (struct wlserver_touch *) calloc( 1, sizeof( struct wlserver_touch ) );

			touch->wlr = wlr_touch_from_input_device( device );

			touch->down.notify = wlserver_handle_touch_down;
			wl_signal_add( &touch->wlr->events.down, &touch->down );
			touch->up.notify = wlserver_handle_touch_up;
			wl_signal_add( &touch->wlr->events.up, &touch->up );
			touch->motion.notify = wlserver_handle_touch_motion;
			wl_signal_add( &touch->wlr->events.motion, &touch->motion );
			touch->frame.notify = wlserver_handle_touch_frame;
			wl_signal_add( &touch->wlr->events.frame, &touch->frame );
			touch->destroy.notify = wlserver_handle_touch_destroy;
			wl_signal_add( &device->events.destroy, &touch->destroy);

			wlserver_touch_associate_connector( touch );
		}
		break;
		default:
			break;
	}
}

static struct wl_listener new_input_listener = { .notify = wlserver_new_input };

wlserver_wl_surface_info *get_wl_surface_info(struct wlr_surface *wlr_surf)
{
	if (!wlr_surf)
		return NULL;
	return reinterpret_cast<wlserver_wl_surface_info *>(wlr_surf->data);
}

static void handle_wl_surface_commit( struct wl_listener *l, void *data )
{
	wlserver_wl_surface_info *surf = wl_container_of( l, surf, commit );
	xwayland_surface_commit(surf->wlr);
}

static void xdg_toplevel_remove_listeners( wlserver_xdg_surface_info *info )
{
	if ( !info->bToplevelListeners )
		return;

	wl_list_remove( &info->request_maximize.link );
	wl_list_remove( &info->request_fullscreen.link );
	info->bToplevelListeners = false;
}

static void wlserver_xdg_surface_info_finish( struct wlserver_xdg_surface_info *info )
{
	{
		std::unique_lock lock( g_wlserver_xdg_shell_windows_lock );
		std::erase_if( wlserver.xdg_wins,
			[=]( auto win ) { return win.get() == info->win; } );
	}
	wlserver.xdg_dirty = true;
	info->win = nullptr;

	info->xdg_surface = nullptr;
	info->main_surface = nullptr;
	info->layer_surface = nullptr;
	info->mapped = false;

	wl_list_remove( &info->map.link );
	wl_list_remove( &info->unmap.link );
	wl_list_remove( &info->destroy.link );
	xdg_toplevel_remove_listeners( info );
}

static void handle_wl_surface_destroy( struct wl_listener *l, void *data )
{
	wlserver_wl_surface_info *surf = wl_container_of( l, surf, destroy );
	if (surf->x11_surface)
	{
		wlserver_x11_surface_info *x11_surface = surf->x11_surface;

		wlserver_x11_surface_info_finish(x11_surface);
		// Re-init it so it can be destroyed for good on the x11 side.
		// This just clears it out from the main wl surface mainly.
		//
		// wl_list_remove leaves stuff in a weird state, so we need to call
		// this to re-init the list to avoid a crash.
		wlserver_x11_surface_info_init(x11_surface, x11_surface->xwayland_server, x11_surface->x11_id);
	}

	if ( surf->xdg_surface )
	{
		wlserver_xdg_surface_info_finish( surf->xdg_surface );
		surf->xdg_surface = nullptr;
	}

	std::vector<ResListEntry_t> discarded_commits;
	{
		std::lock_guard<std::mutex> lock( wlserver.non_toplevel_commit_lock );
		std::erase_if( wlserver.non_toplevel_commit_queue,
			[surf = surf->wlr, &discarded_commits]( auto &entry ) {
				if ( entry.surf != surf )
					return false;
				discarded_commits.push_back( std::move( entry ) );
				return true;
			} );
	}
	for ( auto &entry : discarded_commits )
	{
		wlserver_presentation_feedback_discard( entry.presentation_feedbacks );
		if ( entry.buf )
			wlr_buffer_unlock( entry.buf );
	}

	{
		std::vector<NonToplevelCommit_t> &deferred = wlserver_non_toplevel_deferred_commits();
		for ( auto it = deferred.begin(); it != deferred.end(); )
		{
			if ( it->surf != surf->wlr )
			{
				++it;
				continue;
			}

			wlserver_presentation_feedback_discard( it->presentation_feedbacks );
			it = deferred.erase( it );
		}
	}

	if ( surf->wlr == wlserver.mouse_focus_surface )
		wlserver.mouse_focus_surface = nullptr;

	wlserver_drag_anchor_forget( surf->wlr );

	if ( surf->wlr == wlserver.kb_focus_surface )
		wlserver.kb_focus_surface = nullptr;

	wlserver.current_dropdown_surfaces.erase( surf->wlr );
	if ( std::erase( wlserver.pointer_overlays, surf->wlr ) )
		wlserver_refresh_pointer_target();
	if ( wlserver.clicked_overlay == surf->wlr )
		wlserver.clicked_overlay = nullptr;

	for (auto it = g_PendingCommits.begin(); it != g_PendingCommits.end();)
	{
		if (it->surf == surf->wlr)
		{
			ResListEntry_t pending = std::move( *it );

			wlserver_present_timing_discard( pending.present_timing );
			wlserver_presentation_feedback_discard( pending.presentation_feedbacks );

			// We owned the buffer lock, so unlock it here.
			wlr_buffer_unlock(pending.buf);
			it = g_PendingCommits.erase(it);
		}
		else
		{
			it++;
		}
	}

	wlserver_presentation_feedback_discard( surf->pending_presentation_feedbacks );
	wlserver_present_timing_discard( surf->present_timing );

	if ( surf->pSyncobjSurface )
	{
		surf->pSyncobjSurface->Detach();
		assert( surf->pSyncobjSurface == nullptr );
	}

	surf->wlr->data = nullptr;

	for ( wl_resource *pSwapchain : surf->gamescope_swapchains )
	{
		wl_resource_set_user_data( pSwapchain, nullptr );
	}

	wl_list_remove( &surf->commit.link );
	wl_list_remove( &surf->destroy.link );

	delete surf;
}

static void wlserver_new_surface(struct wl_listener *l, void *data)
{
	struct wlr_surface *wlr_surf = (struct wlr_surface *)data;
	uint32_t id = wl_resource_get_id(wlr_surf->resource);

	wlserver_wl_surface_info *wl_surface_info = new wlserver_wl_surface_info;
	wl_surface_info->wlr = wlr_surf;

	wl_surface_info->destroy.notify = handle_wl_surface_destroy;
	wl_signal_add( &wlr_surf->events.destroy, &wl_surface_info->destroy );

	wl_surface_info->commit.notify = handle_wl_surface_commit;
	wl_signal_add( &wlr_surf->events.commit, &wl_surface_info->commit );

	wlr_surf->data = wl_surface_info;

	struct wlserver_x11_surface_info *s, *tmp;
	wl_list_for_each_safe(s, tmp, &pending_surfaces, pending_link)
	{
		if (s->wl_id == id && s->main_surface == nullptr)
		{
			wlserver_x11_surface_info_set_wlr( s, wlr_surf, false );
		}
	}
}

static struct wl_listener new_surface_listener = { .notify = wlserver_new_surface };

void gamescope_xwayland_server_t::destroy_content_override( struct wlserver_content_override *co )
{
#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
	wl_log.infof( "destroy_content_override REAL: co: %p co->surface: %p co->x11_window: 0x%x co->gamescope_swapchain: %p", co, co->surface, co->x11_window, co->gamescope_swapchain );
#endif
	if ( co->surface )
	{
		wlserver_wl_surface_info *wl_surface_info = get_wl_surface_info( co->surface );
		if ( wl_surface_info )
		{
			wlserver_x11_surface_info *x11_surface = wl_surface_info->x11_surface;
			if ( x11_surface && x11_surface->xwayland_server == co->server && x11_surface->x11_id == co->x11_window )
			{
				if ( x11_surface->override_surface == co->surface )
					x11_surface->override_surface = nullptr;
				if ( x11_surface->main_surface != co->surface )
					wl_surface_info->x11_surface = nullptr;
			}
		}
	}

	if ( co->gamescope_swapchain )
	{
		gamescope_swapchain_send_retired(co->gamescope_swapchain);
	}
	wl_list_remove( &co->surface_destroy_listener.link );
	content_overrides.erase( co->x11_window );
	free( co );
}
void gamescope_xwayland_server_t::destroy_content_override( struct wlserver_x11_surface_info *x11_surface, struct wlr_surface *surf )
{
#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
	wl_log.infof( "destroy_content_override LOOKUP: x11_surface: %p x11_window: 0x%x surf: %p", x11_surface, x11_surface->x11_id, surf );
#endif
	if ( x11_surface->override_surface == surf )
		x11_surface->override_surface = nullptr;

	auto iter = content_overrides.find( x11_surface->x11_id );
	if (iter == content_overrides.end())
		return;

	struct wlserver_content_override *co = iter->second;

#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
	wl_log.infof( "destroy_content_override LOOKUP FOUND: x11_surface: %p x11_window: 0x%x surf: %p co: %p co->surface: %p", x11_surface, x11_surface->x11_id, surf, co, co->surface );
#endif

	if (co->surface == surf)
	{
		co->gamescope_swapchain = nullptr;
		destroy_content_override(iter->second);
	}
}

void gamescope_xwayland_server_t::clear_content_override_swapchain( struct wl_resource *gamescope_swapchain_resource )
{
	for ( auto &iter : content_overrides )
	{
		if ( iter.second->gamescope_swapchain == gamescope_swapchain_resource )
		{
#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
			wl_log.infof( "clear_content_override_swapchain swapchain: %p co: %p", gamescope_swapchain_resource, iter.second );
#endif
			iter.second->gamescope_swapchain = nullptr;
		}
	}
}

static void content_override_handle_surface_destroy( struct wl_listener *listener, void *data )
{
	struct wlserver_content_override *co = wl_container_of( listener, co, surface_destroy_listener );
	gamescope_xwayland_server_t *server = co->server;
	assert( server );
	server->destroy_content_override( co );
}

static void gamescope_swapchain_destroy_co( struct wl_resource *resource );

void gamescope_xwayland_server_t::handle_override_window_content( struct wl_client *client, struct wl_resource *gamescope_swapchain_resource, struct wlr_surface *surface, uint32_t x11_window )
{
	x11_window = x11_find_toplevel_for_xid( this->ctx->dpy, x11_window );

	wlserver_x11_surface_info *x11_surface = lookup_x11_surface_info_from_xid( this, x11_window );
	// If we found an x11_surface, go back up to our parent.
	if ( x11_surface )
		x11_window = x11_surface->x11_id;

#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
	wl_log.infof( "handle_override_window_content: (1) x11_window: 0x%x swapchain_resource: %p surface: %p", x11_window, gamescope_swapchain_resource, surface );
#endif

	if ( content_overrides.count( x11_window ) ) {
		if ( content_overrides[x11_window]->gamescope_swapchain == gamescope_swapchain_resource )
			return;
#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
		wl_log.infof( "handle_override_window_content: (2) DESTROYING x11_window: 0x%x old_swapchain: %p new_swapchain: %p", x11_window, content_overrides[x11_window]->gamescope_swapchain, gamescope_swapchain_resource );
#endif
		destroy_content_override( content_overrides[ x11_window ] );
	}

	if ( gamescope_swapchain_resource )
	{
		gamescope_swapchain_destroy_co( gamescope_swapchain_resource );
	}

	struct wlserver_content_override *co = (struct wlserver_content_override *)calloc(1, sizeof(*co));
	co->server = this;
	co->surface = surface;
	co->x11_window = x11_window;
	co->gamescope_swapchain = gamescope_swapchain_resource;
	co->surface_destroy_listener.notify = content_override_handle_surface_destroy;
	wl_signal_add( &surface->events.destroy, &co->surface_destroy_listener );
	content_overrides[ x11_window ] = co;

#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
	wl_log.infof( "handle_override_window_content: (3) x11_window: 0x%x swapchain_resource: %p surface: %p co: %p", x11_window, gamescope_swapchain_resource, surface, co );
#endif

	if ( x11_surface )
		wlserver_x11_surface_info_set_wlr( x11_surface, surface, true );

    if ( x11_surface )
    {
        for (auto it = g_PendingCommits.begin(); it != g_PendingCommits.end();)
        {
            if (it->surf == surface)
            {
				ResListEntry_t pending = std::move( *it );

                // Still have the buffer lock from before...
                assert(x11_surface);
                assert(x11_surface->xwayland_server);
                x11_surface->xwayland_server->wayland_commit( std::move( pending ) );

                it = g_PendingCommits.erase(it);
            }
            else
            {
                it++;
            }
        }
    }
}

struct wl_client *gamescope_xwayland_server_t::get_client()
{
	if (!xwayland_server)
		return nullptr;

	return xwayland_server->client;
}

struct wlr_output *gamescope_xwayland_server_t::get_output()
{
	return output;
}

struct wlr_output_state *gamescope_xwayland_server_t::get_output_state()
{
	return output_state;
}





static void gamescope_xwayland_handle_override_window_content( struct wl_client *client, struct wl_resource *resource, struct wl_resource *surface_resource, uint32_t x11_window )
{
	// This should ideally use the surface's xwayland, but we don't know it.
	// We probably need to change our override_window_content protocol to add a
	// xwayland socket name.
	//
	// Right now, the surface -> xwayland association comes from the
	// handle_wl_id stuff from steamcompmgr.
	// However, this surface has no associated X window, and won't recieve
	// wl_id stuff as it's meant to replace another window's surface
	// which we can't do without knowing the x11_window's xwayland server
	// here for it to do that override logic in the first place.
	//
	// So... Just assume it comes from server 0 for now.
	gamescope_xwayland_server_t *server = wlserver_get_xwayland_server( 0 );
	assert( server );
	struct wlr_surface *surface = wlr_surface_from_resource( surface_resource );
	server->handle_override_window_content(client, nullptr, surface, x11_window);
}

static void gamescope_xwayland_handle_destroy( struct wl_client *client, struct wl_resource *resource )
{
	wl_resource_destroy( resource );
}

static const struct gamescope_xwayland_interface gamescope_xwayland_impl = {
	.destroy = gamescope_xwayland_handle_destroy,
	.override_window_content = gamescope_xwayland_handle_override_window_content,
};

static void gamescope_xwayland_bind( struct wl_client *client, void *data, uint32_t version, uint32_t id )
{
	struct wl_resource *resource = wl_resource_create( client, &gamescope_xwayland_interface, version, id );
	wl_resource_set_implementation( resource, &gamescope_xwayland_impl, NULL, NULL );
}

static void create_gamescope_xwayland( void )
{
	uint32_t version = 1;
	wl_global_create( wlserver.display, &gamescope_xwayland_interface, version, NULL, gamescope_xwayland_bind );
}









static void gamescope_swapchain_destroy_co( struct wl_resource *resource )
{
#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
	wl_log.infof( "gamescope_swapchain_destroy_co swapchain: %p", resource );
#endif
	wlserver_wl_surface_info *wl_surface_info = (wlserver_wl_surface_info *)wl_resource_get_user_data( resource );
	if ( wl_surface_info )
	{
#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
		wl_log.infof( "gamescope_swapchain_destroy_co swapchain: %p GOT WAYLAND SURFACE", resource );
#endif
		wlserver_x11_surface_info *x11_surface = wl_surface_info->x11_surface;
		if (x11_surface)
		{
#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
			wl_log.infof( "gamescope_swapchain_destroy_co swapchain: %p GOT X11 SURFACE", resource );
#endif
			x11_surface->xwayland_server->destroy_content_override( x11_surface, wl_surface_info->wlr );
		}
	}
}

static_assert( gamescope::k_uPresentTimingRelative == GAMESCOPE_SWAPCHAIN_PRESENT_TIMING_FLAGS_RELATIVE );
static_assert( gamescope::k_uPresentTimingNearest == GAMESCOPE_SWAPCHAIN_PRESENT_TIMING_FLAGS_NEAREST_REFRESH_CYCLE );


static void gamescope_swapchain_handle_resource_destroy( struct wl_resource *resource )
{
#ifdef GAMESCOPE_SWAPCHAIN_DEBUG
	wl_log.infof( "gamescope_swapchain_handle_resource_destroy swapchain: %p", resource );
#endif
	auto route = s_PresentTimingRoutes.find( resource );
	if ( route != s_PresentTimingRoutes.end() )
	{
		route->second->resource = nullptr;
		s_PresentTimingRoutes.erase( route );
	}
	gamescope_xwayland_server_t *server = NULL;
	for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
		server->clear_content_override_swapchain( resource );

	wlserver_wl_surface_info *wl_surface_info = (wlserver_wl_surface_info *)wl_resource_get_user_data( resource );
	if ( wl_surface_info )
	{
		gamescope_swapchain_destroy_co( resource );
		std::erase(wl_surface_info->gamescope_swapchains, resource);
		// An armed request is surface state and must not pace the next swapchain.
		if ( wl_surface_info->present_timing.route && !wl_surface_info->present_timing.route->resource )
			wl_surface_info->present_timing = {};
	}
}

static void gamescope_swapchain_destroy( struct wl_client *client, struct wl_resource *resource )
{
	wl_resource_destroy( resource );
}

static void gamescope_swapchain_override_window_content( struct wl_client *client, struct wl_resource *resource, uint32_t server_id, uint32_t x11_window )
{
	wlserver_wl_surface_info *wl_surface_info = (wlserver_wl_surface_info *)wl_resource_get_user_data( resource );

	gamescope_xwayland_server_t *server = wlserver_get_xwayland_server( server_id );
	assert( server );
	server->handle_override_window_content(client, resource, wl_surface_info->wlr, x11_window);
}

static void gamescope_swapchain_swapchain_feedback( struct wl_client *client, struct wl_resource *resource,
	uint32_t image_count,
	uint32_t vk_format,
	uint32_t vk_colorspace,
	uint32_t vk_composite_alpha,
	uint32_t vk_pre_transform,
	uint32_t vk_clipped,
	const char *vk_engine_name)
{
	wlserver_wl_surface_info *wl_info = (wlserver_wl_surface_info *)wl_resource_get_user_data( resource );
	if ( wl_info )
	{
		wl_info->swapchain_feedback = std::make_unique<wlserver_vk_swapchain_feedback>(wlserver_vk_swapchain_feedback{
			.image_count = image_count,
			.vk_format = VkFormat(vk_format),
			.vk_colorspace = VkColorSpaceKHR(vk_colorspace),
			.vk_composite_alpha = VkCompositeAlphaFlagBitsKHR(vk_composite_alpha),
			.vk_pre_transform = VkSurfaceTransformFlagBitsKHR(vk_pre_transform),
			.vk_clipped = VkBool32(vk_clipped),
			.vk_engine_name = std::make_shared<std::string>(vk_engine_name),
			.hdr_metadata_blob = nullptr,
		});
	}
}

static void gamescope_swapchain_set_hdr_metadata( struct wl_client *client, struct wl_resource *resource,
	uint32_t display_primary_red_x,
	uint32_t display_primary_red_y,
	uint32_t display_primary_green_x,
	uint32_t display_primary_green_y,
	uint32_t display_primary_blue_x,
	uint32_t display_primary_blue_y,
	uint32_t white_point_x,
	uint32_t white_point_y,
	uint32_t max_display_mastering_luminance,
	uint32_t min_display_mastering_luminance,
	uint32_t max_cll,
	uint32_t max_fall)
{
	wlserver_wl_surface_info *wl_info = (wlserver_wl_surface_info *)wl_resource_get_user_data( resource );

	if ( wl_info )
	{
		if ( !wl_info->swapchain_feedback ) {
			wl_log.errorf("set_hdr_metadata with no swapchain_feedback.");
			return;
		}

		// Check validity of this metadata,
		// if it's garbage, just toss it...
		if (!max_cll || !max_fall || (!white_point_x && !white_point_y))
			return;

		hdr_output_metadata metadata = {};
		metadata.metadata_type = 0;

		hdr_metadata_infoframe& infoframe = metadata.hdmi_metadata_type1;
		infoframe.eotf = HDMI_EOTF_ST2084;
		infoframe.metadata_type = 0;
		infoframe.display_primaries[0].x = display_primary_red_x;
		infoframe.display_primaries[0].y = display_primary_red_y;
		infoframe.display_primaries[1].x = display_primary_green_x;
		infoframe.display_primaries[1].y = display_primary_green_y;
		infoframe.display_primaries[2].x = display_primary_blue_x;
		infoframe.display_primaries[2].y = display_primary_blue_y;
		infoframe.white_point.x = white_point_x;
		infoframe.white_point.y = white_point_y;
		infoframe.max_display_mastering_luminance = max_display_mastering_luminance;
		infoframe.min_display_mastering_luminance = min_display_mastering_luminance;
		infoframe.max_cll = max_cll;
		infoframe.max_fall = max_fall;

		wl_info->swapchain_feedback->hdr_metadata_blob = GetBackend()->CreateBackendBlob( metadata );
	}
}

static void gamescope_swapchain_set_present_time( struct wl_client *client, struct wl_resource *resource,
	uint32_t present_id,
	uint32_t desired_present_time_hi,
	uint32_t desired_present_time_lo)
{
	wlserver_wl_surface_info *wl_info = (wlserver_wl_surface_info *)wl_resource_get_user_data( resource );

	auto route = s_PresentTimingRoutes.find( resource );
	if ( wl_info && route != s_PresentTimingRoutes.end() )
	{
		wlserver_present_timing_discard( wl_info->present_timing );
		wl_info->present_timing = {
			.serial = present_id,
			.target = (uint64_t(desired_present_time_hi) << 32) | desired_present_time_lo,
			.legacy = true,
			.route = route->second,
		};
	}
}

static void gamescope_swapchain_set_present_timing( struct wl_client *client, struct wl_resource *resource,
	uint32_t serial_hi, uint32_t serial_lo, uint32_t target_hi, uint32_t target_lo, uint32_t flags )
{
	auto route = s_PresentTimingRoutes.find( resource );
	if ( route == s_PresentTimingRoutes.end() || !route->second->timing_events )
		return;
	auto *info = static_cast<wlserver_wl_surface_info *>( wl_resource_get_user_data( resource ) );
	if ( info )
	{
		wlserver_present_timing_discard( info->present_timing );
		info->present_timing = {};
	}
	// A zero serial only clears, whatever target it carries.
	if ( !serial_hi && !serial_lo )
		return;
	gamescope::PresentTiming timing{
		.serial = (uint64_t(serial_hi) << 32) | serial_lo,
		.target = (uint64_t(target_hi) << 32) | target_lo,
		.flags = flags,
		.route = route->second,
	};
	// The surface may already be gone while its swapchain resource lives on.
	if ( !info )
	{
		wlserver_present_timing_discard( timing );
		return;
	}
	info->present_timing = std::move( timing );
}

static void gamescope_swapchain_set_present_mode( struct wl_client *client, struct wl_resource *resource, uint32_t present_mode )
{
	wlserver_wl_surface_info *wl_info = (wlserver_wl_surface_info *)wl_resource_get_user_data( resource );

	if ( wl_info )
	{
		wl_info->oCurrentPresentMode = VkPresentModeKHR( present_mode );
	}
}

static const struct gamescope_swapchain_interface gamescope_swapchain_impl = {
	.destroy = gamescope_swapchain_destroy,
	.override_window_content = gamescope_swapchain_override_window_content,
	.swapchain_feedback = gamescope_swapchain_swapchain_feedback,
	.set_present_mode = gamescope_swapchain_set_present_mode,
	.set_hdr_metadata = gamescope_swapchain_set_hdr_metadata,
	.set_present_time = gamescope_swapchain_set_present_time,
	.set_present_timing = gamescope_swapchain_set_present_timing,
};

static void gamescope_swapchain_factory_v2_destroy( struct wl_client *client, struct wl_resource *resource )
{
	wl_resource_destroy( resource );
}

static void create_gamescope_swapchain( struct wl_client *client, struct wl_resource *resource, struct wl_resource *surface_resource, uint32_t id, bool timing_events )
{
	struct wlr_surface *surface = wlr_surface_from_resource( surface_resource );

	wlserver_wl_surface_info *wl_surface_info = get_wl_surface_info(surface);

	struct wl_resource *gamescope_swapchain_resource
		= wl_resource_create( client, &gamescope_swapchain_interface, wl_resource_get_version( resource ), id );
	wl_resource_set_implementation( gamescope_swapchain_resource, &gamescope_swapchain_impl, wl_surface_info, gamescope_swapchain_handle_resource_destroy );

	s_PresentTimingRoutes.emplace( gamescope_swapchain_resource,
		std::make_shared<gamescope::PresentTimingRoute>( gamescope::PresentTimingRoute{ .resource = gamescope_swapchain_resource, .timing_events = timing_events } ) );
	wl_surface_info->gamescope_swapchains.emplace_back( gamescope_swapchain_resource );
	// Resend the cycle on the next vblank so the new resource learns it.
	wl_surface_info->last_refresh_cycle = 0;
	wl_surface_info->last_refresh_interval = 0;
}

static void gamescope_swapchain_factory_v2_create_swapchain( struct wl_client *client, struct wl_resource *resource, struct wl_resource *surface_resource, uint32_t id )
{
	create_gamescope_swapchain( client, resource, surface_resource, id, false );
}

static void gamescope_swapchain_factory_v2_create_swapchain_with_timing( struct wl_client *client, struct wl_resource *resource, struct wl_resource *surface_resource, uint32_t id )
{
	create_gamescope_swapchain( client, resource, surface_resource, id, true );
}

static const struct gamescope_swapchain_factory_v2_interface gamescope_swapchain_factory_v2_impl = {
	.destroy = gamescope_swapchain_factory_v2_destroy,
	.create_swapchain = gamescope_swapchain_factory_v2_create_swapchain,
	.create_swapchain_with_timing = gamescope_swapchain_factory_v2_create_swapchain_with_timing,
};

static void gamescope_swapchain_factory_v2_bind( struct wl_client *client, void *data, uint32_t version, uint32_t id )
{
	struct wl_resource *resource = wl_resource_create( client, &gamescope_swapchain_factory_v2_interface, version, id );
	wl_resource_set_implementation( resource, &gamescope_swapchain_factory_v2_impl, NULL, NULL );
}

static void create_gamescope_swapchain_factory_v2( void )
{
	uint32_t version = 2;
	wl_global_create( wlserver.display, &gamescope_swapchain_factory_v2_interface, version, NULL, gamescope_swapchain_factory_v2_bind );
}

////////////////////////
// gamescope_limiter
////////////////////////

// Written from the steamcompmgr thread, sent from under the wlserver lock.
static std::atomic<uint32_t> s_uFrameLimiterState = { 0 };
static std::atomic<bool> s_bFrameLimiterStateDirty = { false };

void wlserver_set_frame_limiter_state( uint32_t uState )
{
	if ( s_uFrameLimiterState.exchange( uState ) != uState )
		s_bFrameLimiterStateDirty = true;
}

uint32_t wlserver_get_frame_limiter_state( void )
{
	return s_uFrameLimiterState;
}

void wlserver_flush_frame_limiter_state( void )
{
	using gamescope::WaylandServer::CGamescopeLimiter;

	if ( !s_bFrameLimiterStateDirty.exchange( false ) )
		return;

	wlserver_lock();
	uint32_t uState = s_uFrameLimiterState;
	for ( CGamescopeLimiter *pLimiter : CGamescopeLimiter::GetLimiters() )
	{
		pLimiter->SendState( uState );
	}
	wlserver_unlock();
}




#if HAVE_PIPEWIRE
static void gamescope_pipewire_handle_destroy( struct wl_client *client, struct wl_resource *resource )
{
	wl_resource_destroy( resource );
}

static const struct gamescope_pipewire_interface gamescope_pipewire_impl = {
	.destroy = gamescope_pipewire_handle_destroy,
};

static void gamescope_pipewire_bind( struct wl_client *client, void *data, uint32_t version, uint32_t id )
{
	struct wl_resource *resource = wl_resource_create( client, &gamescope_pipewire_interface, version, id );
	wl_resource_set_implementation( resource, &gamescope_pipewire_impl, NULL, NULL );

	gamescope_pipewire_send_stream_node( resource, get_pipewire_stream_node_id() );
}

static void create_gamescope_pipewire( void )
{
	uint32_t version = 1;
	wl_global_create( wlserver.display, &gamescope_pipewire_interface, version, NULL, gamescope_pipewire_bind );
}
#endif

//

static void gamescope_control_set_app_target_refresh_cycle( struct wl_client *client, struct wl_resource *resource, uint32_t fps, uint32_t flags )
{
	auto display_type = gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL;
	if ( flags & GAMESCOPE_CONTROL_TARGET_REFRESH_CYCLE_FLAG_INTERNAL_DISPLAY )
		display_type = gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL;

	steamcompmgr_set_app_refresh_cycle_override(
		display_type,
		fps,
		!!( flags & GAMESCOPE_CONTROL_TARGET_REFRESH_CYCLE_FLAG_ALLOW_REFRESH_SWITCHING ),
		!( flags & GAMESCOPE_CONTROL_TARGET_REFRESH_CYCLE_FLAG_ONLY_CHANGE_REFRESH_RATE ) );
}

static void gamescope_control_take_screenshot( struct wl_client *client, struct wl_resource *resource, const char *path, uint32_t type, uint32_t flags )
{
	gamescope::CScreenshotManager::Get().TakeScreenshot( gamescope::GamescopeScreenshotInfo
	{
		.szScreenshotPath = path,
		.eScreenshotType  = (gamescope_control_screenshot_type)type,
		.uScreenshotFlags = flags,
		.bWaylandRequested = true,
	} );
}

static void gamescope_control_display_sleep( struct wl_client *client, struct wl_resource *resource, uint32_t display_type_flags, uint32_t flags )
{
	if ( flags & ( GAMESCOPE_CONTROL_DISPLAY_SLEEP_FLAGS_SLEEP | GAMESCOPE_CONTROL_DISPLAY_SLEEP_FLAGS_WAKE ) )
	{
		const bool sleep = !!( flags & GAMESCOPE_CONTROL_DISPLAY_SLEEP_FLAGS_SLEEP );
		if ( display_type_flags & GAMESCOPE_CONTROL_DISPLAY_TYPE_FLAGS_EXTERNAL_DISPLAY )
			GetBackend()->SleepScreen( gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL, sleep );

		if ( display_type_flags & GAMESCOPE_CONTROL_DISPLAY_TYPE_FLAGS_INTERNAL_DISPLAY )
			GetBackend()->SleepScreen( gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL, sleep );
	}
}

extern gamescope::ConVar<bool> cv_overlay_unmultiplied_alpha;
extern std::atomic<std::shared_ptr<lut3d_t>> g_ColorMgmtLooks[EOTF_Count];

static gamescope::ConCommand cc_set_look("set_look", "Set a look for a specific EOTF. Eg. set_look mylook.cube (g22 only), set_look pq mylook.cube, set_look mylook_g22.cube mylook_pq.cube",
[]( std::span<std::string_view> args )
{
	if ( args.size() == 2 )
	{
		std::string arg1 = std::string{ args[1] };
		bool bRaisesBlackLevelFloor = false;
		g_ColorMgmtLooks[ EOTF_Gamma22 ] = LoadCubeLut( arg1.c_str(), bRaisesBlackLevelFloor );
		cv_overlay_unmultiplied_alpha = bRaisesBlackLevelFloor;
		g_ColorMgmt.pending.externalDirtyCtr++;
		hasRepaint = true;
	}
	else if ( args.size() == 3 )
	{
		std::string arg2 = std::string{ args[2] };

		bool bRaisesBlackLevelFloor = false;
		if ( args[1] == "g22" || args[1] == "G22")
		{
			g_ColorMgmtLooks[ EOTF_Gamma22 ] = LoadCubeLut( arg2.c_str(), bRaisesBlackLevelFloor );
		}
		else if ( args[1] == "pq" || args[1] == "PQ" )
		{
			g_ColorMgmtLooks[ EOTF_PQ ] = LoadCubeLut( arg2.c_str(), bRaisesBlackLevelFloor );
		}
		else
		{
			std::string arg1 = std::string{ args[1] };

			std::shared_ptr<lut3d_t> pG22LUT;
			std::shared_ptr<lut3d_t> pPQLUT;

			bool bDummy = false;
			pG22LUT = LoadCubeLut( arg1.c_str(), bRaisesBlackLevelFloor );
			pPQLUT = LoadCubeLut( arg2.c_str(), bDummy );

			g_ColorMgmtLooks[ EOTF_Gamma22 ] = pG22LUT;
			g_ColorMgmtLooks[ EOTF_PQ ] = pPQLUT;
		}
		cv_overlay_unmultiplied_alpha = bRaisesBlackLevelFloor;
		g_ColorMgmt.pending.externalDirtyCtr++;
		hasRepaint = true;
	}
	else
	{
		cv_overlay_unmultiplied_alpha = false;
		g_ColorMgmtLooks[ EOTF_Gamma22 ] = nullptr;
		g_ColorMgmtLooks[ EOTF_PQ ] = nullptr;
		g_ColorMgmt.pending.externalDirtyCtr++;
		hasRepaint = true;
	}
});

static void gamescope_control_set_look( struct wl_client *client, struct wl_resource *resource, int g22_fd, int pq_fd, uint32_t flags )
{
	std::shared_ptr<lut3d_t> pG22LUT;
	std::shared_ptr<lut3d_t> pPQLUT;
	bool bRaisesBlackLevelFloor = false;

	if ( g22_fd >= 0 )
	{
		// takes ownership of FD.
		FILE *pG22 = fdopen( g22_fd, "r" );
		if ( pG22 )
		{
			pG22LUT = LoadCubeLut( pG22, bRaisesBlackLevelFloor );
			fclose( pG22 );
		}
		else
		{
			wl_log.errorf_errno( "gamescope_control_set_look error opening g22 lut" );
			close( g22_fd );
		}
		g22_fd = -1;
	}

	if ( pq_fd >= 0 )
	{
		// takes ownership of FD.
		FILE *pPQ = fdopen( pq_fd, "r" );
		if ( pPQ )
		{
			bool bDummy = false;
			pPQLUT = LoadCubeLut( pPQ, bDummy );
			fclose( pPQ );
		}
		else
		{
			wl_log.errorf_errno( "gamescope_control_set_look error opening pq lut" );
			close( pq_fd );
		}
		pq_fd = -1;
	}

	cv_overlay_unmultiplied_alpha = bRaisesBlackLevelFloor;
	g_ColorMgmtLooks[ EOTF_Gamma22 ] = pG22LUT;
	g_ColorMgmtLooks[ EOTF_PQ ] = pPQLUT;
	g_ColorMgmt.pending.externalDirtyCtr++;
	hasRepaint = true;
}

static void gamescope_control_unset_look( struct wl_client *client, struct wl_resource *resource )
{
	cv_overlay_unmultiplied_alpha = false;
	g_ColorMgmtLooks[ EOTF_Gamma22 ] = nullptr;
	g_ColorMgmtLooks[ EOTF_PQ ] = nullptr;
	g_ColorMgmt.pending.externalDirtyCtr++;
	hasRepaint = true;
}

static void gamescope_control_handle_destroy( struct wl_client *client, struct wl_resource *resource )
{
	wl_resource_destroy( resource );
}

static void gamescope_control_request_app_performance_stats( struct wl_client *client, struct wl_resource *resource, uint32_t app_id )
{
	assert( wlserver_is_lock_held() );
	wlserver.app_perf_requests[ app_id ].push_back( resource );
}

void wlserver_app_presented( uint32_t app_id, uint64_t frametime_ns )
{
	assert( wlserver_is_lock_held() );

	auto it = wlserver.app_perf_requests.find( app_id );
	if ( it == wlserver.app_perf_requests.end() )
		return;

	// Fire the response to everyone that requested it
	for ( wl_resource *resource : it->second )
	{
		uint32_t frametime_hi = frametime_ns >> 32;
		uint32_t frametime_lo = frametime_ns & 0xffffffff;

		gamescope_control_send_app_performance_stats( resource, app_id, frametime_lo, frametime_hi );
	}

	// Event fired, clear the request until we get the next one
	wlserver.app_perf_requests.erase( it );
}

static void gamescope_control_set_keyboard_layout( struct wl_client *client, struct wl_resource *resource, const char *layout, const char *variant )
{
	// A variant with no layout is meaningless, let the empty layout reset through.
	std::string sLayout = layout;
	if ( !sLayout.empty() && variant[0] )
	{
		sLayout += ":";
		sLayout += variant;
	}

	wlserver_set_keyboard_layout( sLayout.c_str() );
}

static void gamescope_control_set_pointer_natural_scrolling( struct wl_client *client, struct wl_resource *resource, uint32_t pointer_type )
{
	switch ( pointer_type )
	{
		case GAMESCOPE_CONTROL_POINTER_TYPE_NONE:     cv_pointer_natural_scrolling = "none"; break;
		case GAMESCOPE_CONTROL_POINTER_TYPE_TOUCHPAD: cv_pointer_natural_scrolling = "touchpad"; break;
		case GAMESCOPE_CONTROL_POINTER_TYPE_MOUSE:    cv_pointer_natural_scrolling = "mouse"; break;
		case GAMESCOPE_CONTROL_POINTER_TYPE_ALL:      cv_pointer_natural_scrolling = "all"; break;
		default:
			wl_resource_post_error( resource, WL_DISPLAY_ERROR_INVALID_METHOD, "Unknown pointer type %u", pointer_type );
			break;
	}
}

static const struct gamescope_control_interface gamescope_control_impl = {
	.destroy = gamescope_control_handle_destroy,
	.set_app_target_refresh_cycle = gamescope_control_set_app_target_refresh_cycle,
	.take_screenshot = gamescope_control_take_screenshot,
	.display_sleep = gamescope_control_display_sleep,
	.set_look = gamescope_control_set_look,
	.unset_look = gamescope_control_unset_look,
	.request_app_performance_stats = gamescope_control_request_app_performance_stats,
	.set_keyboard_layout = gamescope_control_set_keyboard_layout,
	.set_pointer_natural_scrolling = gamescope_control_set_pointer_natural_scrolling,
};

static uint32_t get_conn_display_info_flags()
{
	gamescope::IBackendConnector *pConn = GetBackend()->GetCurrentConnector();

	if ( !pConn )
		return 0;

	uint32_t flags = 0;
	if ( pConn->GetScreenType() == gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL )
		flags |= GAMESCOPE_CONTROL_DISPLAY_FLAG_INTERNAL_DISPLAY;
	if ( pConn->SupportsVRR() )
		flags |= GAMESCOPE_CONTROL_DISPLAY_FLAG_SUPPORTS_VRR;
	if ( pConn->GetHDRInfo().bExposeHDRSupport )
		flags |= GAMESCOPE_CONTROL_DISPLAY_FLAG_SUPPORTS_HDR;

	return flags;
}

void wlserver_send_gamescope_control( wl_resource *control )
{
	assert( wlserver_is_lock_held() );

	gamescope::IBackendConnector *pConn = GetBackend()->GetCurrentConnector();
	if ( !pConn )
		return;

	uint32_t flags = get_conn_display_info_flags();

	struct wl_array display_rates;
	wl_array_init(&display_rates);
	if ( pConn->GetValidDynamicRefreshRates().size() )
	{
		for ( uint32_t uRateHz : pConn->GetValidDynamicRefreshRates() )
		{
			uint32_t *ptr = (uint32_t *)wl_array_add( &display_rates, sizeof( uint32_t ) );
			*ptr = uRateHz;
		}
	}
	else if ( g_nOutputRefresh > 0 )
	{
		uint32_t *ptr = (uint32_t *)wl_array_add( &display_rates, sizeof(uint32_t) );
		*ptr = (uint32_t)gamescope::ConvertmHzToHz( g_nOutputRefresh );
	}
	gamescope_control_send_active_display_info( control, pConn->GetName(), pConn->GetMake(), pConn->GetModel(), flags, &display_rates );
	wl_array_release(&display_rates);
}

static void gamescope_control_bind( struct wl_client *client, void *data, uint32_t version, uint32_t id )
{
	struct wl_resource *resource = wl_resource_create( client, &gamescope_control_interface, version, id );
	wl_resource_set_implementation( resource, &gamescope_control_impl, NULL,
	[](struct wl_resource *resource)
	{
		std::erase_if(wlserver.gamescope_controls, [=](struct wl_resource *control) { return control == resource; });
		for ( auto &[ app_id, resources] : wlserver.app_perf_requests )
		{
			std::erase_if( resources, [=]( struct wl_resource *control ) { return control == resource; } );
		}
	});

	// Send feature support
	gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_RESHADE_SHADERS, 1, 0 );
	gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_DISPLAY_INFO, 1, 0 );
	gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_PIXEL_FILTER, 1, 0 );
	gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_REFRESH_CYCLE_ONLY_CHANGE_REFRESH_RATE, 1, 0 );
	gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_MURA_CORRECTION, 1, 0 );
	gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_LOOK, 1, 0 );
	gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_PERF_QUERY, 1, 0 );
	gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_KEYBOARD_LAYOUT, 1, 0 );
	gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_SGSR_FILTER, 1, 0 );
#ifdef HAVE_DRM
	// Only a session driving libinput has pointer devices to configure.
	if ( wlserver.wlr.libinput_backend )
		gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_POINTER_SETTINGS, 1, 0 );
#endif
	gamescope_control_send_feature_support( resource, GAMESCOPE_CONTROL_FEATURE_DONE, 0, 0 );

	wlserver_send_gamescope_control( resource );

	wlserver.gamescope_controls.push_back(resource);
}

static void create_gamescope_control( void )
{
	wl_global_create( wlserver.display, &gamescope_control_interface, gamescope_control_interface.version, NULL, gamescope_control_bind );
}

////////////////////////
// gamescope_private
////////////////////////

static void gamescope_private_execute( struct wl_client *client, struct wl_resource *resource, const char *cvar_name, const char *value )
{
	std::vector<std::string_view> args;
	args.emplace_back( cvar_name );
	args.emplace_back( value );
	if ( gamescope::ConCommand::Exec( std::span<std::string_view>{ args } ) )
		gamescope_private_send_command_executed( resource );
}

static void gamescope_private_handle_destroy( struct wl_client *client, struct wl_resource *resource )
{
	wl_resource_destroy( resource );
}

static const struct gamescope_private_interface gamescope_private_impl = {
	.destroy = gamescope_private_handle_destroy,
	.execute = gamescope_private_execute,
};

static void gamescope_private_bind( struct wl_client *client, void *data, uint32_t version, uint32_t id )
{
	struct wl_resource *resource = wl_resource_create( client, &gamescope_private_interface, version, id );
	console_log.m_LoggingListeners[(uintptr_t)resource] = [ resource ]( LogPriority ePriority, std::string_view psvScope, std::string_view psvText )
	{
		if ( !wlserver_is_lock_held() )
			return;
		
		// Can't send a length with string on Wayland api currently... :(
		std::string sText = std::string{ psvText };
		gamescope_private_send_log( resource, sText.c_str() );
	};
	wl_resource_set_implementation( resource, &gamescope_private_impl, NULL,
		[](struct wl_resource *resource)
	{
		console_log.m_LoggingListeners.erase( (uintptr_t)resource );
	});

}

static void create_gamescope_private( void )
{
	uint32_t version = 1;
	wl_global_create( wlserver.display, &gamescope_private_interface, version, NULL, gamescope_private_bind );
}

static void create_explicit_sync()
{
	new gamescope::WaylandServer::CLinuxDrmSyncobj( wlserver.display );
}

static void create_reshade()
{
	new gamescope::WaylandServer::CReshade( wlserver.display );
}


////////////////////////
// presentation-time
////////////////////////

static void presentation_time_destroy( struct wl_client *client, struct wl_resource *resource )
{
	wl_resource_destroy( resource );
}

static void presentation_feedback_handle_resource_destroy( struct wl_resource *resource )
{
	auto *owner = static_cast<wlserver_presentation_feedback_ref *>( wl_resource_get_user_data( resource ) );
	(*owner)->resource = nullptr;
	delete owner;
}

static void presentation_time_feedback( struct wl_client *client, struct wl_resource *resource, struct wl_resource *surface_resource, uint32_t id )
{
	struct wlr_surface *surface = wlr_surface_from_resource( surface_resource );

	wlserver_wl_surface_info *wl_surface_info = get_wl_surface_info(surface);

	auto feedback = std::make_shared<wlserver_presentation_feedback>();
	feedback->resource = wl_resource_create( client, &wp_presentation_feedback_interface, wl_resource_get_version( resource ), id );
	// The resource holds its own reference so the destructor can null a handle no commit cites.
	wl_resource_set_implementation( feedback->resource, NULL, new wlserver_presentation_feedback_ref( feedback ), presentation_feedback_handle_resource_destroy );

	wl_surface_info->pending_presentation_feedbacks.emplace_back( std::move( feedback ) );
}

static const struct wp_presentation_interface presentation_time_impl = {
	.destroy = presentation_time_destroy,
	.feedback = presentation_time_feedback,
};

static void presentation_time_bind( struct wl_client *client, void *data, uint32_t version, uint32_t id )
{
	struct wl_resource *resource = wl_resource_create( client, &wp_presentation_interface, version, id );
	wl_resource_set_implementation( resource, &presentation_time_impl, NULL, NULL );

	wp_presentation_send_clock_id( resource, CLOCK_MONOTONIC );
}

static void create_presentation_time( void )
{
	uint32_t version = 1;
	wl_global_create( wlserver.display, &wp_presentation_interface, version, NULL, presentation_time_bind );
}

void wlserver_presentation_feedback_presented( std::vector<wlserver_presentation_feedback_ref>& presentation_feedbacks, uint64_t last_refresh_nsec, uint64_t refresh_cycle, uint64_t sequence )
{
	uint32_t flags = 0;

	// Don't know when we want to send this.
	// Not useful for an app to know.
	flags |= WP_PRESENTATION_FEEDBACK_KIND_VSYNC;

	// We set HW clock because it's based on the HW clock of the last page flip.
	flags |= WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK;

	// We don't set HW_COMPLETION because we actually kinda are using a timer here.
	// We want to signal this event at latest latch time, but with the info of the refresh
	// cadence we want to track.

	// Probably. Not delaying sending this to find out.
	// Not useful for an app to know.
	flags |= WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY;

	for (auto& feedback : presentation_feedbacks)
	{
		if ( !feedback->resource )
			continue;

		timespec last_refresh_ts;
		last_refresh_ts.tv_sec = time_t(last_refresh_nsec / 1'000'000'000ul);
		last_refresh_ts.tv_nsec = long(last_refresh_nsec % 1'000'000'000ul);

		wp_presentation_feedback_send_presented(
			feedback->resource,
			last_refresh_ts.tv_sec >> 32,
			last_refresh_ts.tv_sec & 0xffffffff,
			last_refresh_ts.tv_nsec,
			uint32_t(refresh_cycle),
			sequence >> 32,
			sequence & 0xffffffff,
			flags);
		wl_resource_destroy( feedback->resource );
	}

	presentation_feedbacks.clear();
}

// Takes no surface, the commit may outlive it in a queue nothing drains.
void wlserver_presentation_feedback_discard( std::vector<wlserver_presentation_feedback_ref>& presentation_feedbacks )
{
	for (auto& feedback : presentation_feedbacks)
	{
		if ( !feedback->resource )
			continue;

		wp_presentation_feedback_send_discarded( feedback->resource );
		wl_resource_destroy( feedback->resource );
	}
	presentation_feedbacks.clear();
}

///////////////////////


void wlserver_present_timing_report( gamescope::PresentTiming &timing, uint64_t queue_end, uint64_t dequeued, uint64_t pixel_out, uint64_t earliest_present_time, uint64_t earliest_latch_time )
{
	assert( wlserver_is_lock_held() );
	auto serial = std::exchange( timing.serial, std::nullopt );
	if ( !serial || !timing.route || !timing.route->resource )
		return;

	wl_resource *resource = timing.route->resource;
	if ( timing.legacy )
	{
		uint64_t margin = earliest_present_time > earliest_latch_time ? earliest_present_time - earliest_latch_time : 0;
		gamescope_swapchain_send_past_present_timing( resource, uint32_t(*serial),
			timing.target >> 32, uint32_t(timing.target), pixel_out >> 32, uint32_t(pixel_out),
			earliest_present_time >> 32, uint32_t(earliest_present_time), margin >> 32, uint32_t(margin) );
	}
	else if ( timing.route->SendPresentTiming( *serial, queue_end, dequeued, pixel_out ) )
	{
		present_timing_log.debugf( "report serial %lu: queued %lu, dequeued %lu, pixel out %lu", *serial, queue_end, dequeued, pixel_out );
	}
}

void wlserver_present_timing_discard( gamescope::PresentTiming &timing )
{
	// Version 1 never reported dropped frames, keep that behavior.
	if ( timing.legacy )
		timing.serial = std::nullopt;
	else
		wlserver_present_timing_report( timing, 0, 0, 0, 0, 0 );
}

void wlserver_refresh_cycle( struct wlr_surface *surface, uint64_t refresh_cycle, uint64_t refresh_interval )
{
	wlserver_wl_surface_info *wl_info = get_wl_surface_info( surface );
	if ( !wl_info )
		return;

	for (auto& swapchain : wl_info->gamescope_swapchains) {
		gamescope_swapchain_send_refresh_cycle( swapchain, refresh_cycle >> 32, uint32_t(refresh_cycle) );
		if ( auto route = present_timing_route( swapchain ) )
			route->SendTimingProperties( refresh_cycle, refresh_interval );
	}
}

///////////////////////

#if HAVE_SESSION
bool wlsession_active()
{
	return wlserver.wlr.session->active;
}

static void handle_session_active( struct wl_listener *listener, void *data )
{
	// Releases delivered while another VT owns input never reach us.
	if ( !wlserver.wlr.session->active )
		wlserver.mapPressedHotkeyKeys.clear();

	GetBackend()->DirtyState( wlserver.wlr.session->active, wlserver.wlr.session->active );
	wl_log.infof( "Session %s", wlserver.wlr.session->active ? "resumed" : "paused" );
}
#endif

static void handle_wlr_log(enum wlr_log_importance importance, const char *fmt, va_list args)
{
	enum LogPriority prio;
	switch (importance) {
	case WLR_ERROR:
		prio = LOG_ERROR;
		break;
	case WLR_INFO:
		prio = LOG_INFO;
		break;
	default:
		prio = LOG_DEBUG;
		break;
	}

	wl_log.vlogf(prio, fmt, args);
}

void wlserver_set_output_info( const wlserver_output_info *info )
{
	free(wlserver.output_info.description);
	wlserver.output_info.description = strdup(info->description);
	wlserver.output_info.phys_width = info->phys_width;
	wlserver.output_info.phys_height = info->phys_height;

	if (wlserver.wlr.xwayland_servers.empty())
		return;

	gamescope_xwayland_server_t *server = wlserver.wlr.xwayland_servers[0].get();
	server->update_output_info();
}

static bool filter_global(const struct wl_client *client, const struct wl_global *global, void *data)
{
	const struct wl_interface *iface = wl_global_get_interface(global);

	if ( cv_drm_debug_disable_explicit_sync && iface->name == "wp_linux_drm_syncobj_manager_v1"sv )
		return false;

	if (strcmp(iface->name, wl_output_interface.name) != 0)
		return true;

	struct wlr_output *output = (struct wlr_output *) wl_global_get_user_data(global);
	if (!output)
	{
		/* Can happen if the output has been destroyed, but the client hasn't
		 * received the wl_registry.global_remove event yet. */
		return false;
	}

	if (g_bShutdownWLServer)
		return false;

	/* We create one wl_output global per Xwayland server, to easily have
	 * per-server output configuration. Only expose the wl_output belonging to
	 * the server. */
	for (size_t i = 0; i < wlserver.wlr.xwayland_servers.size(); i++) {
		gamescope_xwayland_server_t *server = wlserver.wlr.xwayland_servers[i].get();
		if (server && server->get_client() == client)
			return server->get_output() == output;
	}

	if (wlserver.wlr.xwayland_servers.empty())
		return false;

	gamescope_xwayland_server_t *server = wlserver.wlr.xwayland_servers[0].get();
	/* If we aren't an xwayland server, then only expose the first wl_output
	 * that's associated with from server 0. */
	return server && server->get_output() == output;
}

bool wlsession_init( void ) {
	static bool s_bInitted = false;
	if ( s_bInitted )
		return true;

	wlr_log_init(WLR_DEBUG, handle_wlr_log);

	wlserver.display = wl_display_create();
	wlserver.event_loop = wl_display_get_event_loop( wlserver.display );
	wlserver.wlr.headless_backend = wlr_headless_backend_create( wlserver.event_loop );

	wl_display_set_global_filter(wlserver.display, filter_global, nullptr);

	const struct wlserver_output_info output_info = {
		.description = "Virtual gamescope output",
	};
	wlserver_set_output_info( &output_info );

#if HAVE_SESSION
	if ( !GetBackend()->IsSessionBased() )
	{
		s_bInitted = true;
		return true;
	}

	wlserver.wlr.session = wlr_session_create( wlserver.event_loop );
	if ( wlserver.wlr.session == nullptr )
	{
		wl_log.errorf( "Failed to create session" );
		return false;
	}

	wlserver.session_active.notify = handle_session_active;
	wl_signal_add( &wlserver.wlr.session->events.active, &wlserver.session_active );
#endif

	s_bInitted = true;

	return true;
}

#if HAVE_SESSION

static void kms_device_handle_change( struct wl_listener *listener, void *data )
{
	GetBackend()->DirtyState();
	wl_log.infof( "Got change event for KMS device" );

	nudge_steamcompmgr();
}

int wlsession_open_kms( const char *device_name ) {
	if ( device_name != nullptr )
	{
		wlserver.wlr.device = wlr_session_open_file( wlserver.wlr.session, device_name );
		if ( wlserver.wlr.device == nullptr )
			return -1;
	}
	else
	{
		ssize_t n = wlr_session_find_gpus( wlserver.wlr.session, 1, &wlserver.wlr.device );
		if ( n < 0 )
		{
			wl_log.errorf( "Failed to list GPUs" );
			return -1;
		}
		if ( n == 0 )
		{
			wl_log.errorf( "No GPU detected" );
			return -1;
		}
	}

	wlserver.wlr.device_change_listener.notify = kms_device_handle_change;
	wl_signal_add( &wlserver.wlr.device->events.change, &wlserver.wlr.device_change_listener );

	return wlserver.wlr.device->fd;
}

void wlsession_close_kms()
{
	// The session's libseat and udev events are dispatched under this lock.
	wlserver_lock();
	if ( wlserver.wlr.device )
	{
		wl_list_remove( &wlserver.wlr.device_change_listener.link );
	}
	wlr_session_close_file( wlserver.wlr.session, wlserver.wlr.device );
	wlserver.wlr.device = nullptr;
	wlserver_unlock();
}

#endif

gamescope_xwayland_server_t::gamescope_xwayland_server_t(wl_display *display, int nIndex)
{
	m_nIndex = nIndex;

	struct wlr_xwayland_server_options xwayland_options = {
		.lazy = false,
		.enable_wm = false,
		.no_touch_pointer_emulation = g_bNoTouchPointerEmulation,
		.force_xrandr_emulation = true,
	};
	xwayland_server = wlr_xwayland_server_create(display, &xwayland_options);
	if (!xwayland_server)
	{
		wl_log.errorf("Failed to create Xwayland server");
		exit(1);
	}
	wl_signal_add(&xwayland_server->events.ready, &xwayland_ready_listener);

	output = wlr_headless_add_output(wlserver.wlr.headless_backend, 1280, 720);
	output_state = new wlr_output_state;
	wlr_output_state_init(output_state);

	output->make = strdup("gamescope");  // freed by wlroots
	output->model = strdup("gamescope"); // freed by wlroots
	wlr_output_set_name(output, "gamescope");

	int refresh = g_nNestedRefresh;
	if (refresh == 0) {
		refresh = g_nOutputRefresh;
	}

	int width = g_nNestedWidth;
	int height = g_nNestedHeight;
	if ( g_nXWaylandCount > 1 && nIndex == 0 )
	{
		width = g_nOutputWidth;
		height = g_nOutputHeight;
	}

	wlr_output_state_set_enabled(output_state, true);
	wlr_output_state_set_custom_mode(output_state, width, height, refresh);
	if (!wlr_output_commit_state(output, output_state))
	{
		wl_log.errorf("Failed to commit headless output");
		abort();
	}

	update_output_info();

	wlr_output_create_global(output, wlserver.display);
}

gamescope_xwayland_server_t::~gamescope_xwayland_server_t()
{
	for ( auto &entry : wayland_commit_queue )
		wlserver_present_timing_discard( entry.present_timing );

	/* Clear content overrides */
	for (auto& co : content_overrides)
	{
		wl_list_remove( &co.second->surface_destroy_listener.link );
		free( co.second );
	}
	content_overrides.clear();

	wl_list_remove(&xwayland_ready_listener.link);

	wlr_xwayland_server_destroy(xwayland_server);
	xwayland_server = nullptr;

	wlr_output_destroy(output);
	delete output_state;	
}

void gamescope_xwayland_server_t::update_output_info()
{
	const auto *info = &wlserver.output_info;

	output->phys_width = info->phys_width;
	output->phys_height = info->phys_height;
	struct wl_resource *resource;
	wl_resource_for_each(resource, &output->resources) {
		wl_output_send_geometry(resource, 0, 0,
			output->phys_width, output->phys_height, output->subpixel,
			output->make, output->model, output->transform);
	}
	wlr_output_schedule_done(output);

	wlr_output_set_description(output, info->description);
}

static void xdg_surface_map(struct wl_listener *listener, void *data) {
	struct wlserver_xdg_surface_info* info =
		wl_container_of(listener, info, map);

	info->mapped = true;
	wlserver.xdg_dirty = true;
}

static void xdg_surface_unmap(struct wl_listener *listener, void *data) {
	struct wlserver_xdg_surface_info* info =
		wl_container_of(listener, info, unmap);

	info->mapped = false;
	wlserver.xdg_dirty = true;

	// The focus pass skips unmapped overlays and won't release their input.
	struct wlr_surface *pSurface = info->main_surface;
	if ( pSurface && pSurface == wlserver.kb_focus_surface )
		wlserver_release_layer_keyboard_focus();
	if ( pSurface && pSurface == wlserver.clicked_overlay )
		wlserver.clicked_overlay = nullptr;
	if ( pSurface && std::erase( wlserver.pointer_overlays, pSurface ) )
		wlserver_refresh_pointer_target();
}

static void waylandy_surface_destroy(struct wl_listener *listener, void *data) {
	struct wlserver_xdg_surface_info* info =
		wl_container_of(listener, info, destroy);

	wlserver_wl_surface_info *wlserver_surface = nullptr;

	if (info->main_surface) {
		if (wlserver.kb_focus_surface == info->main_surface)
			wlserver.kb_focus_surface = nullptr;
		if (wlserver.mouse_focus_surface == info->main_surface)
			wlserver.mouse_focus_surface = nullptr;
		wlserver_drag_anchor_forget( info->main_surface );
		wlserver_surface = get_wl_surface_info(info->main_surface);
	}

	wlserver_xdg_surface_info_finish( info );

	if (wlserver_surface)
		wlserver_surface->xdg_surface = nullptr;
}

wlserver_xdg_surface_info* waylandy_type_surface_new(struct wl_client *client, struct wlr_surface *surface)
{
	wlserver_wl_surface_info *wlserver_surface = get_wl_surface_info(surface);
	if (!wlserver_surface)
	{
		wl_log.infof("No base surface info. (new)");
		return nullptr;
	}

	auto window = std::make_shared<steamcompmgr_win_t>();
	{
		std::unique_lock lock(g_wlserver_xdg_shell_windows_lock);
		wlserver.xdg_wins.emplace_back(window);
	}

	window->seq = ++g_lastWinSeq;
	window->type = steamcompmgr_win_type_t::XDG;
	if ( client )
	{
		pid_t nPid = 0;
		wl_client_get_credentials( client, &nPid, nullptr, nullptr );
		window->appID = gamescope::Process::GetAppIdFromPid( nPid );
	}
	window->_window_types.emplace<steamcompmgr_xdg_win_t>();

	static uint32_t s_window_serial = 0;
	window->xdg().id = ++s_window_serial;

	wlserver_xdg_surface_info* xdg_surface_info = &window->xdg().surface;
	xdg_surface_info->main_surface = surface;
	xdg_surface_info->win = window.get();

	wlserver_surface->xdg_surface = xdg_surface_info;

	xdg_surface_info->map.notify = xdg_surface_map;
	wl_signal_add(&surface->events.map, &xdg_surface_info->map);
	xdg_surface_info->unmap.notify = xdg_surface_unmap;
	wl_signal_add(&surface->events.unmap, &xdg_surface_info->unmap);

	for (auto it = g_PendingCommits.begin(); it != g_PendingCommits.end();)
	{
		if (it->surf == surface)
		{
			ResListEntry_t pending = std::move( *it );

			wlserver_xdg_commit( std::move( pending ) );

			it = g_PendingCommits.erase(it);
		}
		else
		{
			it++;
		}
	}

	return xdg_surface_info;
}

static void xdg_toplevel_apply_state( struct wlr_xdg_toplevel *toplevel )
{
	const bool bMaximized = toplevel->requested.maximized;
	const bool bFullscreen = toplevel->requested.fullscreen;
	const bool bFill = ( bMaximized || bFullscreen ) && g_nNestedWidth > 0 && g_nNestedHeight > 0;
	const int nWidth = bFill ? g_nNestedWidth : 0;
	const int nHeight = bFill ? g_nNestedHeight : 0;

	if ( !toplevel->base->initialized )
	{
		toplevel->scheduled.maximized = bMaximized;
		toplevel->scheduled.fullscreen = bFullscreen;
		toplevel->scheduled.width = nWidth;
		toplevel->scheduled.height = nHeight;
		return;
	}

	wlr_xdg_toplevel_set_maximized( toplevel, bMaximized );
	wlr_xdg_toplevel_set_fullscreen( toplevel, bFullscreen );
	wlr_xdg_toplevel_set_size( toplevel, nWidth, nHeight );
}

static void xdg_toplevel_destroy( struct wl_listener *listener, void *data )
{
	wlserver_xdg_surface_info *info = wl_container_of( listener, info, toplevel_destroy );

	xdg_toplevel_remove_listeners( info );
	wl_list_remove( &info->toplevel_destroy.link );
}

static void xdg_toplevel_request_maximize( struct wl_listener *listener, void *data )
{
	wlserver_xdg_surface_info *info = wl_container_of( listener, info, request_maximize );
	if ( info->xdg_surface && info->xdg_surface->toplevel )
		xdg_toplevel_apply_state( info->xdg_surface->toplevel );
}

static void xdg_toplevel_request_fullscreen( struct wl_listener *listener, void *data )
{
	wlserver_xdg_surface_info *info = wl_container_of( listener, info, request_fullscreen );
	if ( info->xdg_surface && info->xdg_surface->toplevel )
		xdg_toplevel_apply_state( info->xdg_surface->toplevel );
}

void xdg_toplevel_new(struct wl_listener *listener, void *data)
{
	struct wlr_xdg_toplevel *toplevel = (struct wlr_xdg_toplevel *)data;
	struct wlr_xdg_surface *xdg_surface = toplevel->base;

	wlserver_xdg_surface_info *surface_info = waylandy_type_surface_new(xdg_surface->client->client, xdg_surface->surface);
	if (!surface_info)
		return;

	surface_info->destroy.notify = waylandy_surface_destroy;
	wl_signal_add(&xdg_surface->events.destroy, &surface_info->destroy);

	surface_info->xdg_surface = xdg_surface;

	surface_info->request_maximize.notify = xdg_toplevel_request_maximize;
	wl_signal_add(&toplevel->events.request_maximize, &surface_info->request_maximize);
	surface_info->request_fullscreen.notify = xdg_toplevel_request_fullscreen;
	wl_signal_add(&toplevel->events.request_fullscreen, &surface_info->request_fullscreen);
	surface_info->toplevel_destroy.notify = xdg_toplevel_destroy;
	wl_signal_add(&toplevel->events.destroy, &surface_info->toplevel_destroy);
	surface_info->bToplevelListeners = true;
}


void layer_shell_surface_new(struct wl_listener *listener, void *data)
{
	struct wlr_layer_surface_v1 *layer_surface = (struct wlr_layer_surface_v1 *)data;

	wlserver_xdg_surface_info *surface_info = waylandy_type_surface_new(nullptr, layer_surface->surface);
	if (!surface_info)
		return;

	surface_info->destroy.notify = waylandy_surface_destroy;
	wl_signal_add(&layer_surface->events.destroy, &surface_info->destroy);

	surface_info->layer_surface = layer_surface;

	surface_info->win->isExternalOverlay = true;
	wl_client_get_credentials( wl_resource_get_client( layer_surface->resource ), &surface_info->win->pid, nullptr, nullptr );
}

#if HAVE_LIBEIS
static gamescope::CAsyncWaiter g_LibEisWaiter( "gamescope-eis" );
// TODO: Move me into some ownership of eg. wlserver.
static std::unique_ptr<gamescope::GamescopeInputServer> g_InputServer;
#endif

static void wlserver_update_keymap();

// Steam pushes the user's keyboard layout in here, as nothing in the session
// exports it to us. See gamescope_control.set_keyboard_layout and
// GAMESCOPE_KEYBOARD_LAYOUT in steamcompmgr.
static gamescope::ConVar<std::string> cv_xkb_layout( "xkb_layout", "",
	"XKB layout[:variant] used for physical keyboards, eg. \"es\" or \"fr:bepo\". Empty follows XKB_DEFAULT_LAYOUT and XKB_DEFAULT_VARIANT.",
	[]( gamescope::ConVar<std::string> & ) { wlserver_update_keymap(); } );

static void wlserver_set_keyboard_keymap( struct wlr_keyboard *pKeyboard, struct xkb_keymap *pKeymap )
{
	if ( wlr_keyboard_keymaps_match( pKeyboard->keymap, pKeymap ) )
		return;

	// A keymap that fails to apply is left alone, wlroots keeps the old one.
	if ( !wlr_keyboard_set_keymap( pKeyboard, pKeymap ) )
		wl_log.errorf( "Failed to set the keymap on keyboard %s", pKeyboard->base.name ? pKeyboard->base.name : "(unnamed)" );
}

static void wlserver_update_keymap()
{
	// The layout can be set from the environment before the keyboard group exists.
	if ( !wlserver.keyboard_group )
		return;

	struct xkb_rule_names rules = { 0 };
	rules.rules = getenv("XKB_DEFAULT_RULES");
	rules.model = getenv("XKB_DEFAULT_MODEL");
	rules.layout = getenv("XKB_DEFAULT_LAYOUT");
	rules.variant = getenv("XKB_DEFAULT_VARIANT");
	rules.options = getenv("XKB_DEFAULT_OPTIONS");
	std::string strLayout = cv_xkb_layout.Get();
	std::string strVariant;
	if ( !strLayout.empty() )
	{
		size_t nVariant = strLayout.find( ':' );
		if ( nVariant != std::string::npos )
		{
			strVariant = strLayout.substr( nVariant + 1 );
			strLayout.resize( nVariant );
		}

		// The variant from the environment belongs to the layout it shipped with.
		rules.layout = strLayout.c_str();
		rules.variant = strVariant.c_str();
	}

	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);

	if ( keymap )
	{
		// A keyboard left on the old keymap keeps feeding its own modifier masks into
		// the group, so AltGr would still arrive as the layout it joined with. Each one
		// is checked on its own, so a keyboard we failed to update is retried next time.
		wlserver_set_keyboard_keymap( &wlserver.keyboard_group->keyboard, keymap );
		for ( struct wlserver_keyboard *pKeyboard : s_Keyboards )
			wlserver_set_keyboard_keymap( pKeyboard->wlr, keymap );
	}
	else
	{
		// Unsetting the keymap would leave the group without an xkb_state to translate keys with.
		wl_log.errorf( "Failed to compile keymap for layout \"%s\", keeping the current layout",
			rules.layout ? rules.layout : "" );
	}

	xkb_keymap_unref( keymap );
	xkb_context_unref( context );
}

void wlserver_set_keyboard_layout( const char *pszLayout )
{
	assert( wlserver_is_lock_held() );

	cv_xkb_layout = std::string{ pszLayout };
}

///////////////////////////
// Clipboard bridge
///////////////////////////

static const char *const s_pszClipboardTextMimeTypes[] =
{
	"text/plain;charset=utf-8",
	"UTF8_STRING",
	"text/plain",
	"TEXT",
	"STRING",
};

static constexpr size_t k_uMaxClipboardSize = 16 * 1024 * 1024;

// Text of the selection that is currently set on the seat, as far as we know.
// Protected by the wlserver lock.
static std::string s_sWaylandClipboard;

struct wlserver_clipboard_source : wlr_data_source
{
	std::shared_ptr<const std::string> pContents;
};

struct wlserver_clipboard_write
{
	int nFd = -1;
	struct wl_event_source *pEventSource = nullptr;
	std::shared_ptr<const std::string> pContents;
	size_t uOffset = 0;
};

// Returns true once the transfer is over, whether it succeeded or not.
static bool wlserver_clipboard_write_some( wlserver_clipboard_write *pWrite )
{
	// SIGPIPE is only ignored with --stats-path, and the reader can go away at any time.
	sigset_t sigPipe, sigOld;
	sigemptyset( &sigPipe );
	sigaddset( &sigPipe, SIGPIPE );
	pthread_sigmask( SIG_BLOCK, &sigPipe, &sigOld );

	bool bDone = true;
	while ( pWrite->uOffset < pWrite->pContents->size() )
	{
		ssize_t nWritten = write( pWrite->nFd, pWrite->pContents->data() + pWrite->uOffset, pWrite->pContents->size() - pWrite->uOffset );
		if ( nWritten >= 0 )
		{
			pWrite->uOffset += nWritten;
			continue;
		}
		if ( errno == EINTR )
			continue;

		bDone = errno != EAGAIN;
		if ( errno == EPIPE )
		{
			struct timespec zero = {};
			sigtimedwait( &sigPipe, nullptr, &zero );
		}
		break;
	}

	pthread_sigmask( SIG_SETMASK, &sigOld, nullptr );
	return bDone;
}

static void wlserver_clipboard_write_finish( wlserver_clipboard_write *pWrite )
{
	if ( pWrite->pEventSource )
		wl_event_source_remove( pWrite->pEventSource );
	close( pWrite->nFd );
	delete pWrite;
}

static int wlserver_clipboard_write_handle( int nFd, uint32_t uMask, void *pData )
{
	wlserver_clipboard_write *pWrite = (wlserver_clipboard_write *) pData;

	if ( ( uMask & ( WL_EVENT_HANGUP | WL_EVENT_ERROR ) ) || wlserver_clipboard_write_some( pWrite ) )
		wlserver_clipboard_write_finish( pWrite );
	return 0;
}

static void wlserver_clipboard_source_send( struct wlr_data_source *pWlrSource, const char *pszMimeType, int32_t nFd )
{
	wlserver_clipboard_source *pSource = static_cast<wlserver_clipboard_source *>( pWlrSource );

	// Non-blocking, so a slow reader can't stall the Wayland thread.
	fcntl( nFd, F_SETFL, fcntl( nFd, F_GETFL ) | O_NONBLOCK );

	wlserver_clipboard_write *pWrite = new wlserver_clipboard_write;
	pWrite->nFd = nFd;
	pWrite->pContents = pSource->pContents;

	// Most pastes fit the pipe in one go, only watch the fd for what is left.
	if ( !wlserver_clipboard_write_some( pWrite ) )
		pWrite->pEventSource = wl_event_loop_add_fd( wlserver.event_loop, nFd, WL_EVENT_WRITABLE, wlserver_clipboard_write_handle, pWrite );

	if ( !pWrite->pEventSource )
		wlserver_clipboard_write_finish( pWrite );
}

static void wlserver_clipboard_source_destroy( struct wlr_data_source *pWlrSource )
{
	delete static_cast<wlserver_clipboard_source *>( pWlrSource );
}

static const struct wlr_data_source_impl s_ClipboardSourceImpl =
{
	.send = wlserver_clipboard_source_send,
	.destroy = wlserver_clipboard_source_destroy,
};

struct wlserver_clipboard_read
{
	int nFd = -1;
	struct wl_event_source *pEventSource = nullptr;
	struct wlr_data_source *pWlrSource = nullptr;
	std::string sContents;
};

static wlserver_clipboard_read *s_pClipboardRead = nullptr;

static void wlserver_clipboard_read_finish( wlserver_clipboard_read *pRead, bool bSuccess )
{
	if ( pRead->pEventSource )
		wl_event_source_remove( pRead->pEventSource );
	close( pRead->nFd );

	if ( s_pClipboardRead == pRead )
		s_pClipboardRead = nullptr;

	// Only use the text if the source we read it from is still the selection.
	if ( bSuccess && wlserver.wlr.seat->selection_source == pRead->pWlrSource )
	{
		s_sWaylandClipboard = pRead->sContents;
		gamescope_set_selection_from_wayland( std::make_shared<std::string>( std::move( pRead->sContents ) ) );
	}

	delete pRead;
}

void wlserver_set_clipboard( const std::string &sContents )
{
	if ( sContents.empty() )
		return;

	wlserver_lock();

	if ( wlserver.wlr.seat && ( !wlserver.wlr.seat->selection_source || sContents != s_sWaylandClipboard ) )
	{
		// Ours supersedes a client copy that is still being read or waiting on steamcompmgr.
		if ( s_pClipboardRead )
			wlserver_clipboard_read_finish( s_pClipboardRead, false );
		gamescope_set_selection_from_wayland( nullptr );

		wlserver_clipboard_source *pSource = new wlserver_clipboard_source;
		wlr_data_source_init( pSource, &s_ClipboardSourceImpl );
		pSource->pContents = std::make_shared<const std::string>( sContents );

		for ( const char *pszMimeType : s_pszClipboardTextMimeTypes )
		{
			char **ppMimeType = (char **) wl_array_add( &pSource->mime_types, sizeof( char * ) );
			if ( ppMimeType )
				*ppMimeType = strdup( pszMimeType );
		}

		s_sWaylandClipboard = sContents;
		wlr_seat_set_selection( wlserver.wlr.seat, pSource, wl_display_next_serial( wlserver.display ) );
	}

	wlserver_unlock();
}

static int wlserver_clipboard_read_handle( int nFd, uint32_t uMask, void *pData )
{
	wlserver_clipboard_read *pRead = (wlserver_clipboard_read *) pData;

	if ( uMask & WL_EVENT_READABLE )
	{
		char buf[ 4096 ];
		ssize_t nRead = read( nFd, buf, sizeof( buf ) );
		if ( nRead > 0 )
		{
			pRead->sContents.append( buf, nRead );
			if ( pRead->sContents.size() > k_uMaxClipboardSize )
			{
				wl_log.errorf( "Clipboard contents from Wayland client are too large, ignoring" );
				wlserver_clipboard_read_finish( pRead, false );
			}
			return 0;
		}

		if ( nRead < 0 && ( errno == EAGAIN || errno == EINTR ) )
			return 0;

		wlserver_clipboard_read_finish( pRead, nRead == 0 );
		return 0;
	}

	// The client closed its end without anything left to read.
	wlserver_clipboard_read_finish( pRead, ( uMask & WL_EVENT_HANGUP ) && !( uMask & WL_EVENT_ERROR ) );
	return 0;
}

static struct wl_listener s_RequestSetSelectionListener;

// Xwayland cursors use XFixes instead of this state.
static struct
{
	struct wl_client *pClient = nullptr;
	struct wlr_surface *pSurface = nullptr;
	int32_t nHotspotX = 0;
	int32_t nHotspotY = 0;
	ClientCursorImage_t image;
	uint64_t ulSerial = 0;
	struct wl_listener commit{};
	struct wl_listener destroy{};
	struct wl_listener clientDestroy{};
} s_ClientCursor;
static std::mutex s_ClientCursorImageMutex;
static std::atomic<uint64_t> s_ulActiveClientCursorSerial = { 0 };

static void wlserver_update_client_cursor_active()
{
	struct wlr_seat_client *pFocused = wlserver.wlr.seat->pointer_state.focused_client;
	uint64_t ulSerial = pFocused && s_ClientCursor.pClient && pFocused->client == s_ClientCursor.pClient ? s_ClientCursor.ulSerial : 0;
	if ( s_ulActiveClientCursorSerial.exchange( ulSerial ) != ulSerial )
		hasCursorRepaint = true;
}

static void wlserver_read_client_cursor()
{
	static uint64_t s_ulSerial = 0;
	ClientCursorImage_t image;

	if ( struct wlr_surface *pSurface = s_ClientCursor.pSurface )
	{
		VulkanWlrTexture_t *pTex = (VulkanWlrTexture_t *) wlr_surface_get_texture( pSurface );
		void *pData = nullptr;
		uint32_t uFormat = 0;
		size_t uStride = 0;
		if ( pTex && pTex->buf && wlr_buffer_begin_data_ptr_access( pTex->buf, WLR_BUFFER_DATA_PTR_ACCESS_READ, &pData, &uFormat, &uStride ) )
		{
			if ( uFormat == DRM_FORMAT_ARGB8888 || uFormat == DRM_FORMAT_XRGB8888 )
			{
				image.nWidth = pTex->buf->width;
				image.nHeight = pTex->buf->height;
				image.pixels.resize( size_t( image.nWidth ) * image.nHeight );
				for ( int32_t y = 0; y < image.nHeight; y++ )
				{
					const uint32_t *pRow = (const uint32_t *)( (const uint8_t *)pData + y * uStride );
					for ( int32_t x = 0; x < image.nWidth; x++ )
						image.pixels[ y * image.nWidth + x ] = uFormat == DRM_FORMAT_XRGB8888 ? ( pRow[ x ] | 0xff000000 ) : pRow[ x ];
				}
			}
			wlr_buffer_end_data_ptr_access( pTex->buf );
		}
	}

	image.nHotspotX = s_ClientCursor.nHotspotX;
	image.nHotspotY = s_ClientCursor.nHotspotY;
	{
		std::scoped_lock lock( s_ClientCursorImageMutex );
		s_ClientCursor.image = std::move( image );
	}
	s_ClientCursor.ulSerial = ++s_ulSerial;
	wlserver_update_client_cursor_active();
}

static void wlserver_set_client_cursor_surface( struct wlr_surface *pSurface )
{
	if ( s_ClientCursor.pSurface )
	{
		wl_list_remove( &s_ClientCursor.commit.link );
		wl_list_remove( &s_ClientCursor.destroy.link );
	}

	s_ClientCursor.pSurface = pSurface;
	if ( pSurface )
	{
		s_ClientCursor.commit.notify = []( struct wl_listener *, void * )
		{
			s_ClientCursor.nHotspotX -= s_ClientCursor.pSurface->current.dx;
			s_ClientCursor.nHotspotY -= s_ClientCursor.pSurface->current.dy;
			wlserver_read_client_cursor();
		};
		wl_signal_add( &pSurface->events.commit, &s_ClientCursor.commit );
		s_ClientCursor.destroy.notify = []( struct wl_listener *, void * )
		{
			wlserver_set_client_cursor_surface( nullptr );
			wlserver_read_client_cursor();
		};
		wl_signal_add( &pSurface->events.destroy, &s_ClientCursor.destroy );
	}
}

static void wlserver_handle_request_set_cursor( struct wl_listener *pListener, void *pData )
{
	auto *pEvent = (struct wlr_seat_pointer_request_set_cursor_event *) pData;
	if ( pEvent->seat_client != wlserver.wlr.seat->pointer_state.focused_client )
		return;

	struct wl_client *pClient = pEvent->seat_client->client;
	for ( auto &pServer : wlserver.wlr.xwayland_servers )
	{
		if ( pServer && pServer->get_client() == pClient )
			return;
	}

	if ( s_ClientCursor.pClient != pClient )
	{
		if ( s_ClientCursor.pClient )
			wl_list_remove( &s_ClientCursor.clientDestroy.link );
		s_ClientCursor.pClient = pClient;
		s_ClientCursor.clientDestroy.notify = []( struct wl_listener *, void * )
		{
			wl_list_remove( &s_ClientCursor.clientDestroy.link );
			s_ClientCursor.pClient = nullptr;
			wlserver_set_client_cursor_surface( nullptr );
			wlserver_update_client_cursor_active();
		};
		wl_client_add_destroy_listener( pClient, &s_ClientCursor.clientDestroy );
	}
	s_ClientCursor.nHotspotX = pEvent->hotspot_x;
	s_ClientCursor.nHotspotY = pEvent->hotspot_y;
	wlserver_set_client_cursor_surface( pEvent->surface );
	wlserver_read_client_cursor();
}
static struct wl_listener s_RequestSetCursorListener;

uint64_t wlserver_client_cursor_serial()
{
	return s_ulActiveClientCursorSerial.load();
}

ClientCursorImage_t wlserver_client_cursor_image()
{
	std::scoped_lock lock( s_ClientCursorImageMutex );
	return s_ClientCursor.image;
}

static void wlserver_handle_request_set_selection( struct wl_listener *pListener, void *pData )
{
	struct wlr_seat_request_set_selection_event *pEvent = (struct wlr_seat_request_set_selection_event *) pData;

	// A newer selection supersedes whatever we were still reading.
	if ( s_pClipboardRead )
		wlserver_clipboard_read_finish( s_pClipboardRead, false );

	wlr_seat_set_selection( wlserver.wlr.seat, pEvent->source, pEvent->serial );

	s_sWaylandClipboard.clear();

	if ( !pEvent->source || wlserver.wlr.seat->selection_source != pEvent->source )
		return;

	// Find the text type we like best among the ones the client offers.
	const char *pszMimeType = nullptr;
	char **ppOffered = (char **) pEvent->source->mime_types.data;
	size_t uOffered = pEvent->source->mime_types.size / sizeof( char * );
	for ( const char *pszWanted : s_pszClipboardTextMimeTypes )
	{
		for ( size_t i = 0; i < uOffered && !pszMimeType; i++ )
		{
			if ( ppOffered[ i ] && !strcmp( ppOffered[ i ], pszWanted ) )
				pszMimeType = ppOffered[ i ];
		}
		if ( pszMimeType )
			break;
	}

	if ( !pszMimeType )
		return;

	// Only our read end is non-blocking, the client keeps a blocking write end.
	int nFds[ 2 ];
	if ( pipe2( nFds, O_CLOEXEC ) != 0 )
	{
		wl_log.errorf_errno( "Failed to create pipe for clipboard" );
		return;
	}
	fcntl( nFds[ 0 ], F_SETFL, fcntl( nFds[ 0 ], F_GETFL ) | O_NONBLOCK );

	wlserver_clipboard_read *pRead = new wlserver_clipboard_read;
	pRead->nFd = nFds[ 0 ];
	pRead->pWlrSource = pEvent->source;

	pRead->pEventSource = wl_event_loop_add_fd( wlserver.event_loop, pRead->nFd, WL_EVENT_READABLE, wlserver_clipboard_read_handle, pRead );
	if ( !pRead->pEventSource )
	{
		wl_log.errorf( "Failed to watch clipboard pipe" );
		close( nFds[ 0 ] );
		close( nFds[ 1 ] );
		delete pRead;
		return;
	}

	// Closes the write end once it has been sent to the client.
	wlr_data_source_send( pEvent->source, pszMimeType, nFds[ 1 ] );

	s_pClipboardRead = pRead;
}

bool wlserver_init( void ) {
	assert( wlserver.display != nullptr );

	wl_list_init(&pending_surfaces);

	wlserver.wlr.multi_backend = wlr_multi_backend_create( wlserver.event_loop );
	wlr_multi_backend_add( wlserver.wlr.multi_backend, wlserver.wlr.headless_backend );

	assert( wlserver.event_loop && wlserver.wlr.multi_backend );

	wl_signal_add( &wlserver.wlr.multi_backend->events.new_input, &new_input_listener );

	if ( GetBackend()->IsSessionBased() )
	{
#if HAVE_DRM
		wlserver.wlr.libinput_backend = wlr_libinput_backend_create( wlserver.wlr.session );
		if ( wlserver.wlr.libinput_backend == NULL)
		{
			return false;
		}
		wlr_multi_backend_add( wlserver.wlr.multi_backend, wlserver.wlr.libinput_backend );
#endif
	}

	// Create a stub wlr_keyboard only used to set the keymap
	// We need to wait for the backend to be started before adding the device
	struct wlr_keyboard *kbd = (struct wlr_keyboard *) calloc(1, sizeof(*kbd));
	wlr_keyboard_init(kbd, nullptr, "virtual");
	wlserver.wlr.virtual_keyboard_device = kbd;

	// Create a keyboard group to keep all externally connected keyboards
	// in sync (one single layout and a shared state)
	wlserver.keyboard_group = wlr_keyboard_group_create();
	struct wlr_keyboard *keyboard = &wlserver.keyboard_group->keyboard;
	wlr_keyboard_set_repeat_info(keyboard, 25, 600);
	wlserver_update_keymap();
	wlserver.keyboard_group_modifiers.notify = wlserver_handle_modifiers;
	wl_signal_add(&keyboard->events.modifiers, &wlserver.keyboard_group_modifiers);
	wlserver.keyboard_group_key.notify = wlserver_handle_key;
	wl_signal_add(&keyboard->events.key, &wlserver.keyboard_group_key);

	wlserver.wlr.renderer = vulkan_renderer_create();

	wlr_renderer_init_wl_display(wlserver.wlr.renderer, wlserver.display);

	wlserver.wlr.compositor = wlr_compositor_create(wlserver.display, 5, wlserver.wlr.renderer);

	wl_signal_add( &wlserver.wlr.compositor->events.new_surface, &new_surface_listener );

	if ( !wlr_subcompositor_create( wlserver.display ) )
	{
		wl_log.errorf( "Unable to create subcompositor interface" );
		return false;
	}

	create_ime_manager( &wlserver );

	create_reshade();

	new gamescope::WaylandServer::CGamescopeActionBindingProtocol( wlserver.display );

	create_gamescope_xwayland();

	create_gamescope_swapchain_factory_v2();

	new gamescope::WaylandServer::CGamescopeLimiterProtocol( wlserver.display );

#if HAVE_PIPEWIRE
	create_gamescope_pipewire();
#endif

	create_gamescope_control();

	create_gamescope_private();

	create_presentation_time();

	// Have to make this old ancient thing for compat with older XWayland.
	// Someday, he will be purged.
	wlr_drm_create(wlserver.display, wlserver.wlr.renderer);

	if ( GetBackend()->SupportsExplicitSync() )
	{
		create_explicit_sync();
		wl_log.infof( "Using explicit sync when available" );
	}

	wlserver.relative_pointer_manager = wlr_relative_pointer_manager_v1_create(wlserver.display);
	if ( !wlserver.relative_pointer_manager )
	{
		wl_log.errorf( "Failed to create relative pointer manager" );
		return false;
	}
	wlserver.constraints = wlr_pointer_constraints_v1_create(wlserver.display);
	if ( !wlserver.constraints )
	{
		wl_log.errorf( "Failed to create pointer constraints" );
		return false;
	}
	wlserver.new_pointer_constraint.notify = handle_pointer_constraint;
	wl_signal_add(&wlserver.constraints->events.new_constraint, &wlserver.new_pointer_constraint);

	wlr_data_device_manager_create(wlserver.display);

	wlserver.xdg_shell = wlr_xdg_shell_create(wlserver.display, 3);
	if (!wlserver.xdg_shell)
	{
		wl_log.infof("Unable to create XDG shell interface");
		return false;
	}
	wlserver.new_xdg_toplevel.notify = xdg_toplevel_new;
	wl_signal_add(&wlserver.xdg_shell->events.new_toplevel, &wlserver.new_xdg_toplevel);

	wlserver.layer_shell_v1 = wlr_layer_shell_v1_create(wlserver.display, 4);
	if (!wlserver.layer_shell_v1)
	{
		wl_log.infof("Unable to create layer shell interface");
		return false;
	}
	wlserver.new_layer_shell_surface.notify = layer_shell_surface_new;
	wl_signal_add(&wlserver.layer_shell_v1->events.new_surface, &wlserver.new_layer_shell_surface);

	int result = -1;
	int display_slot = 0;

	while ( result != 0 && display_slot < 128 )
	{
		sprintf( wlserver.wl_display_name, "gamescope-%d", display_slot );
		result = wl_display_add_socket( wlserver.display, wlserver.wl_display_name );
		display_slot++;
	}

	if ( result != 0 )
	{
		wl_log.errorf_errno("Unable to open wayland socket");
		wlr_backend_destroy( wlserver.wlr.multi_backend );
		return false;
	}

	wlserver.wlr.seat = wlr_seat_create(wlserver.display, "seat0");
	wlr_seat_set_capabilities( wlserver.wlr.seat, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_TOUCH );

	wl_log.infof("Running compositor on wayland display '%s'", wlserver.wl_display_name);

	wlserver_lock();
	bool bBackendStarted = wlr_backend_start( wlserver.wlr.multi_backend );
	wlserver_unlock();

	if (!bBackendStarted)
	{
		wl_log.errorf("Failed to start backend");
		wlr_backend_destroy( wlserver.wlr.multi_backend );
		wl_display_destroy(wlserver.display);
		return false;
	}

	s_RequestSetSelectionListener.notify = wlserver_handle_request_set_selection;
	wl_signal_add( &wlserver.wlr.seat->events.request_set_selection, &s_RequestSetSelectionListener );
	s_RequestSetCursorListener.notify = wlserver_handle_request_set_cursor;
	wl_signal_add( &wlserver.wlr.seat->events.request_set_cursor, &s_RequestSetCursorListener );

	wl_signal_emit( &wlserver.wlr.multi_backend->events.new_input, kbd );

#if HAVE_LIBEIS
	{
		char szEISocket[ 64 ];
		snprintf( szEISocket, sizeof( szEISocket ), "%s-ei", wlserver.wl_display_name );

		std::unique_ptr<gamescope::GamescopeInputServer> pInputServer = std::make_unique<gamescope::GamescopeInputServer>();
		if ( pInputServer->Init( szEISocket ) )
		{
			g_InputServer = std::move( pInputServer );

			setenv( "LIBEI_SOCKET", szEISocket, 1 );
			g_LibEisWaiter.AddWaitable( g_InputServer.get() );
			wl_log.infof( "Successfully initialized libei for input emulation!" );
		}
		else
		{
			wl_log.errorf( "Initializing libei failed, XTEST will not be available!" );
		}
	}
#else
	wl_log.errorf( "Gamescope built without libei, XTEST will not be available!" );
#endif

	for (int i = 0; i < g_nXWaylandCount; i++)
	{
		auto server = std::make_unique<gamescope_xwayland_server_t>(wlserver.display, i);
		wlserver.wlr.xwayland_servers.emplace_back(std::move(server));
	}

	for (size_t i = 0; i < wlserver.wlr.xwayland_servers.size(); i++)
	{
		while (!wlserver.wlr.xwayland_servers[i]->is_xwayland_ready()) {
			wlserver_lock();
			wl_display_flush_clients(wlserver.display);
			int ret = wl_event_loop_dispatch(wlserver.event_loop, -1);
			wlserver_unlock();
			if (ret < 0) {
				wl_log.errorf("wl_event_loop_dispatch failed\n");
				return false;
			}
		}
	}

	return true;
}

pthread_mutex_t waylock = PTHREAD_MUTEX_INITIALIZER;

bool wlserver_is_lock_held(void)
{
	int err = pthread_mutex_trylock(&waylock);
	if (err == 0)
	{
		pthread_mutex_unlock(&waylock);
		return false;
	}
	return true;
}

void wlserver_lock(void)
{
	pthread_mutex_lock(&waylock);
}

void wlserver_unlock(bool flush)
{
    if (flush)
	    wl_display_flush_clients(wlserver.display);
	pthread_mutex_unlock(&waylock);
}

extern std::mutex g_SteamCompMgrXWaylandServerMutex;

static int g_wlserverNudgePipe[2] = {-1, -1};

void wlserver_run(void)
{
	pthread_setname_np( pthread_self(), "gamescope-wl" );

	if ( pipe2( g_wlserverNudgePipe, O_CLOEXEC | O_NONBLOCK ) != 0 )
	{
		wl_log.errorf_errno( "wlserver: pipe2 failed" );
		exit( 1 );
	}

	struct pollfd pollfds[2] = {
        {
            .fd = wl_event_loop_get_fd( wlserver.event_loop ),
            .events = POLLIN,
	    },
        {
			.fd = g_wlserverNudgePipe[ 0 ],
			.events = POLLIN,
        },
    };

	wlserver.bWaylandServerRunning = true;
	wlserver.bWaylandServerRunning.notify_all();

	while ( !g_bShutdownWLServer )
	{
		int ret = poll( pollfds, 2, -1 );

		if ( ret < 0 ) {
			if ( errno == EINTR || errno == EAGAIN )
				continue;
			wl_log.errorf_errno( "poll failed" );
			break;
		}

		if ( pollfds[ 0 ].revents & (POLLHUP | POLLERR) ) {
			wl_log.errorf( "socket %s", ( pollfds[ 0 ].revents & POLLERR ) ? "error" : "closed" );
			break;
		}

		if ( pollfds[ 0 ].revents & POLLIN ) {
			// We have wayland stuff to do, do it while locked
			wlserver_lock();

			wl_display_flush_clients(wlserver.display);
			int ret = wl_event_loop_dispatch(wlserver.event_loop, 0);
			if (ret < 0) {
				wlserver_unlock();
				break;
			}

			wlserver_unlock();

			// need to defer these to avoid double-locking with m_mutActiveConnectors.
			if ( wlserver.physical_cursor_move )
			{
				if ( GetBackend() )
				{
					GetBackend()->NotifyPhysicalInput( gamescope::InputType::Mouse );
				}
				wlserver.physical_cursor_move = false;
			}
		}
	}

	wlserver.bWaylandServerRunning = false;
	wlserver.bWaylandServerRunning.notify_all();

	{
		wlserver_lock();
		{
			std::unique_lock lock3(wlserver.xdg_commit_lock);
			for ( auto &entry : wlserver.xdg_commit_queue )
				wlserver_present_timing_discard( entry.present_timing );
			wlserver.xdg_commit_queue.clear();
		}
		wlserver_unlock();
	}

	{
		std::unique_lock lock4(wlserver.non_toplevel_commit_lock);
		for ( auto &entry : wlserver.non_toplevel_commit_queue )
		{
			wlserver_presentation_feedback_discard( entry.presentation_feedbacks );
			if ( entry.buf )
				wlr_buffer_unlock( entry.buf );
		}
		wlserver.non_toplevel_commit_queue.clear();
	}

	{
		std::unique_lock lock2(g_wlserver_xdg_shell_windows_lock);
		wlserver.xdg_wins.clear();
	}

#if HAVE_LIBEIS
	g_InputServer = nullptr;
#endif

	// Released when steamcompmgr closes.
	std::unique_lock<std::mutex> xwayland_server_guard(g_SteamCompMgrXWaylandServerMutex);
	// We need to shutdown Xwayland before disconnecting all clients, otherwise
	// wlroots will restart it automatically.
	wlserver_lock();
	wlserver.wlr.xwayland_servers.clear();

	{
		std::vector<NonToplevelCommit_t> &deferred = wlserver_non_toplevel_deferred_commits();
		for ( auto &entry : deferred )
			wlserver_presentation_feedback_discard( entry.presentation_feedbacks );
		deferred.clear();
	}

	wl_list_remove( &new_surface_listener.link );
	wl_list_remove( &new_input_listener.link );
	wl_list_remove( &wlserver.new_pointer_constraint.link );
	wl_list_remove( &wlserver.new_xdg_toplevel.link );
	wl_list_remove( &wlserver.new_layer_shell_surface.link );
	wl_list_remove( &s_RequestSetSelectionListener.link );
	wl_list_remove( &s_RequestSetCursorListener.link );
	wlserver_set_client_cursor_surface( nullptr );
	if ( s_ClientCursor.pClient )
		wl_list_remove( &s_ClientCursor.clientDestroy.link );
	s_ClientCursor.pClient = nullptr;

#if HAVE_SESSION
	if ( wlserver.wlr.session )
		wl_list_remove( &wlserver.session_active.link );
#endif

	wl_display_destroy_clients(wlserver.display);
	wl_display_destroy(wlserver.display);
    wlserver.display = NULL;
	wlserver_unlock(false);
}

void wlserver_shutdown()
{
    assert( wlserver_is_lock_held() );

	g_bShutdownWLServer = true;

    if (wlserver.display)
    {
        if ( write( g_wlserverNudgePipe[ 1 ], "\n", 1 ) < 0 )
            wl_log.errorf_errno( "wlserver_force_shutdown: write failed" );
    }
}

void wlserver_keyboardfocus( struct wlr_surface *surface, bool bConstrain )
{
	assert( wlserver_is_lock_held() );

	if (wlserver.kb_focus_surface != surface) {
		if ( wlserver.kb_focus_surface ) {
			auto wl_surf = get_wl_surface_info( wlserver.kb_focus_surface );
			if ( wl_surf && wl_surf->xdg_surface ) {
				auto old_xdg = wlr_xdg_surface_try_from_wlr_surface( wlserver.kb_focus_surface );
				if ( old_xdg && old_xdg->toplevel )
					wlr_xdg_toplevel_set_activated( old_xdg->toplevel, false );
			}
		}

		if ( surface ) {
			auto wl_surf = get_wl_surface_info( surface );
			if ( wl_surf && wl_surf->xdg_surface ) {
				auto new_xdg = wlr_xdg_surface_try_from_wlr_surface( surface );
				if ( new_xdg && new_xdg->toplevel )
					wlr_xdg_toplevel_set_activated( new_xdg->toplevel, true );
			}
		}
	}

	assert( wlserver.wlr.virtual_keyboard_device != nullptr );
	wlr_seat_set_keyboard( wlserver.wlr.seat, wlserver.wlr.virtual_keyboard_device );

	struct wlr_keyboard *keyboard = wlr_seat_get_keyboard( wlserver.wlr.seat );
	if ( keyboard == nullptr )
		wlr_seat_keyboard_notify_enter( wlserver.wlr.seat, surface, nullptr, 0, nullptr);
	else
		wlr_seat_keyboard_notify_enter( wlserver.wlr.seat, surface, keyboard->keycodes, keyboard->num_keycodes, &keyboard->modifiers);

	wlserver.kb_focus_surface = surface;

	if ( bConstrain )
		wlserver_constrain_cursor( wlserver_kb_focus_constraint() );
}

// A layer overlay that gives up the keyboard may have no window to return it to.
void wlserver_release_layer_keyboard_focus()
{
	assert( wlserver_is_lock_held() );

	if ( !wlserver.kb_focus_surface || !wlr_layer_surface_v1_try_from_wlr_surface( wlserver.kb_focus_surface ) )
		return;

	wlr_seat_keyboard_notify_clear_focus( wlserver.wlr.seat );
	wlserver.kb_focus_surface = nullptr;
	wlserver_constrain_cursor( nullptr );
}

bool wlserver_process_hotkeys( wlr_keyboard *keyboard, uint32_t key, bool press )
{
	xkb_keycode_t keycode = key + 8;

	// Remember the sym at press time so a release erases exactly what the press inserted.
	if ( press )
	{
		xkb_keysym_t keysym = xkb_state_key_get_one_sym( keyboard->xkb_state, keycode );
		wlserver.mapPressedHotkeyKeys[ { keyboard, keycode } ] = NormalizeKeysymForHotkey( keysym );
	}
	else
	{
		auto it = wlserver.mapPressedHotkeyKeys.find( { keyboard, keycode } );

		// A release we never saw the press for cannot end a binding.
		if ( it == wlserver.mapPressedHotkeyKeys.end() )
			return false;

		xkb_keysym_t released = it->second;
		wlserver.mapPressedHotkeyKeys.erase( it );

		// Two keycodes can resolve to the same sym, so only a release that actually drops the sym can end a binding.
		for ( const auto &[ deviceKey, uKeySym ] : wlserver.mapPressedHotkeyKeys )
			if ( uKeySym == released )
				return false;
	}

	std::unordered_set<xkb_keysym_t> setPressedKeySyms;
	for ( const auto &[ deviceKey, uKeySym ] : wlserver.mapPressedHotkeyKeys )
		setPressedKeySyms.emplace( uKeySym );

	if ( log_binding.Enabled( LOG_DEBUG ) )
	{
		std::string sPressedKeySymsDebugName = ComputeDebugName( setPressedKeySyms );
		log_binding.debugf( "Looking for: [%s].", sPressedKeySymsDebugName.c_str() );
	}

	{
		using namespace gamescope::WaylandServer;

		std::span<CGamescopeActionBinding *> ppBindings = CGamescopeActionBinding::GetBindings();

		for ( CGamescopeActionBinding *pBinding : ppBindings )
		{
			if ( !pBinding->IsArmed() )
				continue;

			std::span<Keybind_t> pKeybinds = pBinding->GetKeyboardTriggers();
			for ( const Keybind_t &keybind : pKeybinds )
			{
				if ( !pBinding->IsArmed() )
					break;

				if ( setPressedKeySyms != keybind.setKeySyms )
					continue;

				if ( pBinding->Execute() )
					return true;
			}
		}
	}

	return false;
}

void wlserver_key( uint32_t key, bool press, uint32_t time )
{
	assert( wlserver_is_lock_held() );

	wlr_keyboard *keyboard = wlserver.wlr.virtual_keyboard_device;

	if ( !wlserver_process_hotkeys( keyboard, key, press ) )
	{
		assert( keyboard != nullptr );
		wlr_seat_set_keyboard( wlserver.wlr.seat, keyboard );
		wlr_seat_keyboard_notify_key( wlserver.wlr.seat, time, key, press );
	}

	bump_input_counter();
}

void wlserver_keyboard_modifiers( uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group )
{
	assert( wlserver_is_lock_held() );

	wlr_keyboard *keyboard = wlserver.wlr.virtual_keyboard_device;
	if ( keyboard->keymap && group >= xkb_keymap_num_layouts( keyboard->keymap ) )
		group = 0;
	keyboard->modifiers = { .depressed = depressed, .latched = latched, .locked = locked, .group = group };

	if ( wlserver.wlr.seat->keyboard_state.keyboard == keyboard )
		wlr_seat_keyboard_notify_modifiers( wlserver.wlr.seat, &keyboard->modifiers );

	bump_input_counter();
}

void wlserver_keyboard_release_modifiers()
{
	const wlr_keyboard_modifiers &mods = wlserver.wlr.virtual_keyboard_device->modifiers;
	wlserver_keyboard_modifiers( 0, 0, mods.locked, mods.group );
}

struct wlr_surface *wlserver_surface_to_main_surface( struct wlr_surface *pSurface )
{
	if ( !pSurface )
		return nullptr;

	wlserver_wl_surface_info *pInfo = get_wl_surface_info( pSurface );
	if ( !pInfo )
		return nullptr;

	if ( pInfo->x11_surface )
	{
		wlr_surface *pMain = pInfo->x11_surface->main_surface.load();
		if ( pMain )
			pSurface = pMain;
	}

	return pSurface;
}

struct wlr_surface *wlserver_surface_to_override_surface( struct wlr_surface *pSurface )
{
	if ( !pSurface )
		return nullptr;

	wlserver_wl_surface_info *pInfo = get_wl_surface_info( pSurface );
	if ( !pInfo )
		return nullptr;

	if ( pInfo->x11_surface )
	{
		wlr_surface *pOverride = pInfo->x11_surface->override_surface.load();
		if ( pOverride )
			pSurface = pOverride;
	}

	return pSurface;
}

std::pair<int, int> wlserver_get_surface_extent( struct wlr_surface *pSurface )
{
	assert( wlserver_is_lock_held() );

	pSurface = wlserver_surface_to_override_surface( pSurface );

	if ( !pSurface )
		return std::make_pair( g_nNestedWidth, g_nNestedHeight );

	return std::make_pair( pSurface->current.width, pSurface->current.height );
}

bool ShouldDrawCursor();
void wlserver_oncursorevent()
{
	// Don't repaint if we would use a nested cursor.
	if ( !ShouldDrawCursor() )
		return;

	if ( !wlserver.bCursorHidden && wlserver.bCursorHasImage )
	{
		hasCursorRepaint = true;
	}
}

bool wlserver_input_held()
{
	assert( wlserver_is_lock_held() );

	return wlserver.wlr.seat->pointer_state.button_count > 0 || !wlserver.touch_down_ids.empty();
}

// Xwayland adds the window origin to the pointer position, so a dragging
// client reads its own moves back as motion. Subtract them until the press ends.
void wlserver_drag_anchor_move( struct wlr_surface *surface, int x, int y, int base_x, int base_y )
{
	assert( wlserver_is_lock_held() );

	if ( wlserver.drag_anchor.surface != surface )
	{
		wl_log.debugf( "drag anchor: now tracking surface %p", (void *)surface );
		wlserver.drag_anchor = { .surface = surface, .last_x = base_x, .last_y = base_y };
	}

	// A new drag supersedes any pending settle.
	wlserver.drag_settle_surface = nullptr;

	wlserver.drag_anchor.dx += x - wlserver.drag_anchor.last_x;
	wlserver.drag_anchor.dy += y - wlserver.drag_anchor.last_y;
	wlserver.drag_anchor.last_x = x;
	wlserver.drag_anchor.last_y = y;
}

static void wlserver_drag_anchor_apply( double &x, double &y )
{
	assert( wlserver_is_lock_held() );

	if ( wlserver.drag_anchor.surface != wlserver.mouse_focus_surface )
		return;

	x -= wlserver.drag_anchor.dx;
	y -= wlserver.drag_anchor.dy;
}

// The dragged surface is gone, drop the anchor and let the focus pass re-place.
static void wlserver_drag_anchor_forget( struct wlr_surface *surface )
{
	assert( wlserver_is_lock_held() );

	if ( wlserver.drag_settle_surface == surface )
		wlserver.drag_settle_surface = nullptr;

	if ( wlserver.drag_anchor.surface != surface )
		return;

	wlserver.drag_anchor = {};
	MakeFocusDirty();
	nudge_steamcompmgr();
}

// Covers the moves a client keeps sending before it sees the release.
static constexpr int k_nDragSettleBudget = 32;

// Nothing is pressed any more, let the focus pass put the window back on the screen.
static void wlserver_drag_anchor_release()
{
	assert( wlserver_is_lock_held() );

	if ( wlserver_input_held() )
		return;

	if ( !wlserver.drag_anchor.surface )
	{
		// A press without a drag ends any pending settle.
		wlserver.drag_settle_surface = nullptr;
		return;
	}

	wl_log.debugf( "drag anchor: released at %f,%f, placing the window again", wlserver.drag_anchor.dx, wlserver.drag_anchor.dy );
	wlserver.drag_settle_surface = wlserver.drag_anchor.surface;
	wlserver.drag_settle_budget = k_nDragSettleBudget;
	wlserver.drag_anchor = {};
	MakeFocusDirty();
	nudge_steamcompmgr();
}

static std::pair<int, int> wlserver_get_cursor_bounds()
{
	auto [nWidth, nHeight] = wlserver_get_surface_extent( wlserver.mouse_focus_surface );
	for ( auto iter : wlserver.current_dropdown_surfaces )
	{
		auto [nDropdownX, nDropdownY] = iter.second;
		auto [nDropdownWidth, nDropdownHeight] = wlserver_get_surface_extent( iter.first );

		nWidth = std::max( nWidth, nDropdownX + nDropdownWidth );
		nHeight = std::max( nHeight, nDropdownY + nDropdownHeight );
	}

	return std::make_pair( nWidth, nHeight );
}

struct CursorExtents_t
{
	double flMinX = 0.0, flMinY = 0.0, flMaxX = 0.0, flMaxY = 0.0;
};

// Overlay input must remain reachable in letterbox margins.
static CursorExtents_t wlserver_get_cursor_extents()
{
	auto [nWidth, nHeight] = wlserver_get_cursor_bounds();
	CursorExtents_t extents{ 0.0, 0.0, double( nWidth ), double( nHeight ) };

	bool bOverlayInput = std::any_of( wlserver.pointer_overlays.begin(), wlserver.pointer_overlays.end(),
		[]( struct wlr_surface *pOverlay ) { return pixman_region32_not_empty( &pOverlay->input_region ); } );
	if ( bOverlayInput && focusedWindowScaleX != 0.0f && focusedWindowScaleY != 0.0f )
	{
		extents.flMinX = std::min( extents.flMinX, double( focusedWindowOffsetX ) * focusedWindowScaleX );
		extents.flMinY = std::min( extents.flMinY, double( focusedWindowOffsetY ) * focusedWindowScaleY );
		extents.flMaxX = std::max( extents.flMaxX, ( g_nOutputWidth + double( focusedWindowOffsetX ) ) * focusedWindowScaleX );
		extents.flMaxY = std::max( extents.flMaxY, ( g_nOutputHeight + double( focusedWindowOffsetY ) ) * focusedWindowScaleY );
	}

	return extents;
}

static void wlserver_clampcursor()
{
	CursorExtents_t extents = wlserver_get_cursor_extents();
	wlserver.mouse_surface_cursorx = std::clamp( wlserver.mouse_surface_cursorx, extents.flMinX, std::max( extents.flMaxX - 1.0, extents.flMinX ) );
	wlserver.mouse_surface_cursory = std::clamp( wlserver.mouse_surface_cursory, extents.flMinY, std::max( extents.flMaxY - 1.0, extents.flMinY ) );
}

static struct wlr_surface *wlserver_pointer_surface_at( struct wlr_surface *surface, double x, double y, double *sx, double *sy )
{
	if ( !surface )
		return nullptr;

	if ( struct wlr_xdg_surface *xdg_surface = wlr_xdg_surface_try_from_wlr_surface( surface ) )
		if ( struct wlr_surface *hit = wlr_xdg_surface_popup_surface_at( xdg_surface, x, y, sx, sy ) )
			return hit;

	*sx = x;
	*sy = y;
	return surface;
}

static bool wlserver_is_pointer_overlay( struct wlr_surface *pSurface )
{
	return std::find( wlserver.pointer_overlays.begin(), wlserver.pointer_overlays.end(), pSurface ) != wlserver.pointer_overlays.end();
}

static std::pair<int32_t, int32_t> wlserver_layer_position( struct wlr_surface *pSurface )
{
	wlserver_wl_surface_info *pInfo = pSurface ? get_wl_surface_info( pSurface ) : nullptr;
	if ( !pInfo || !pInfo->xdg_surface || !pInfo->xdg_surface->layer_surface )
		return { 0, 0 };
	return { pInfo->xdg_surface->nLayerX.load(), pInfo->xdg_surface->nLayerY.load() };
}

static void wlserver_focus_to_overlay( struct wlr_surface *pOverlay, double x, double y, double *ox, double *oy )
{
	auto [nLayerX, nLayerY] = wlserver_layer_position( pOverlay );
	float flRatio, flOffsetX, flOffsetY;
	wlserver_layer_overlay_fit( g_nOutputWidth, g_nOutputHeight, flRatio, flOffsetX, flOffsetY );
	*ox = ( x / focusedWindowScaleX - focusedWindowOffsetX - flOffsetX ) / flRatio - nLayerX;
	*oy = ( y / focusedWindowScaleY - focusedWindowOffsetY - flOffsetY ) / flRatio - nLayerY;
}

static struct wlr_surface *wlserver_overlay_hit( double x, double y, double *sx, double *sy )
{
	if ( wlserver.pointer_overlays.empty() || focusedWindowScaleX == 0.0f || focusedWindowScaleY == 0.0f )
		return nullptr;

	for ( struct wlr_surface *pOverlay : wlserver.pointer_overlays )
	{
		double flOverlayX, flOverlayY;
		wlserver_focus_to_overlay( pOverlay, x, y, &flOverlayX, &flOverlayY );
		if ( pixman_region32_contains_point( &pOverlay->input_region, int( floor( flOverlayX ) ), int( floor( flOverlayY ) ), nullptr ) )
		{
			*sx = flOverlayX;
			*sy = flOverlayY;
			return pOverlay;
		}
	}

	return nullptr;
}

static struct wlr_surface *wlserver_pointer_overlay_at( double x, double y, double *sx, double *sy )
{
	// Crossing an overlay must not move an active drag to another surface.
	if ( wlserver_input_held() )
	{
		struct wlr_surface *pFocused = wlserver.wlr.seat->pointer_state.focused_surface;
		if ( !wlserver_is_pointer_overlay( pFocused ) || focusedWindowScaleX == 0.0f || focusedWindowScaleY == 0.0f )
			return nullptr;
		wlserver_focus_to_overlay( pFocused, x, y, sx, sy );
		return pFocused;
	}

	return wlserver_overlay_hit( x, y, sx, sy );
}

// Remember the clicked overlay so keyboard focus survives pointer motion.
static void wlserver_note_press( struct wlr_surface *pSurface )
{
	// Presses on Steam's overlay must not take the keyboard from a clicked overlay.
	if ( wlserver.steam_overlay_has_input )
		return;

	struct wlr_surface *pClicked = wlserver_is_pointer_overlay( pSurface ) ? pSurface : nullptr;
	if ( wlserver.clicked_overlay == pClicked )
		return;

	wlserver.clicked_overlay = pClicked;
	MakeFocusDirty();
	nudge_steamcompmgr();
}

static struct wlr_surface *wlserver_pointer_target( double x, double y, double *sx, double *sy )
{
	if ( struct wlr_surface *pOverlay = wlserver_pointer_overlay_at( x, y, sx, sy ) )
		return pOverlay;

	auto [nWidth, nHeight] = wlserver_get_cursor_bounds();
	x = std::clamp( x, 0.0, double( std::max( nWidth - 1, 0 ) ) );
	y = std::clamp( y, 0.0, double( std::max( nHeight - 1, 0 ) ) );
	// Anchor after clamping since anchored positions can leave the bounds.
	wlserver_drag_anchor_apply( x, y );
	return wlserver_pointer_surface_at( wlserver.mouse_focus_surface, x, y, sx, sy );
}

static void wlserver_refresh_pointer_target()
{
	if ( !wlserver.mouse_focus_surface || wlserver_input_held() )
		return;

	double flCursorX = wlserver.mouse_surface_cursorx;
	double flCursorY = wlserver.mouse_surface_cursory;

	// A locked pointer is drawn at its hint.
	struct wlr_pointer_constraint_v1 *pConstraint = wlserver.GetCursorConstraint();
	if ( pConstraint && pConstraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
		 pConstraint->current.cursor_hint.enabled && pConstraint->surface == wlserver.mouse_focus_surface )
	{
		flCursorX = pConstraint->current.cursor_hint.x;
		flCursorY = pConstraint->current.cursor_hint.y;
	}

	double sx, sy;
	struct wlr_surface *focus = wlserver_pointer_target( flCursorX, flCursorY, &sx, &sy );
	if ( focus && focus != wlserver.wlr.seat->pointer_state.focused_surface )
	{
		// Keep the cursor where it was drawn when another surface takes the pointer.
		wlserver.mouse_surface_cursorx = flCursorX;
		wlserver.mouse_surface_cursory = flCursorY;
	}
	wlserver_update_pointer_focus( focus, sx, sy );
}

std::pair<int, int> wlserver_get_layer_space()
{
	// Native clients only see server 0's wl_output.
	gamescope_xwayland_server_t *pServer = wlserver_get_xwayland_server( 0 );
	struct wlr_output *pOutput = pServer ? pServer->get_output() : nullptr;
	if ( !pOutput || pOutput->width <= 0 || pOutput->height <= 0 )
		return { g_nNestedWidth, g_nNestedHeight };
	return { pOutput->width, pOutput->height };
}

void wlserver_layer_overlay_fit( int nOutputWidth, int nOutputHeight, float &flRatio, float &flOffsetX, float &flOffsetY )
{
	auto [nSpaceWidth, nSpaceHeight] = wlserver_get_layer_space();
	flRatio = std::min( nOutputWidth / float( nSpaceWidth ), nOutputHeight / float( nSpaceHeight ) );
	flOffsetX = truncf( ( nOutputWidth - nSpaceWidth * flRatio ) / 2.0f );
	flOffsetY = truncf( ( nOutputHeight - nSpaceHeight * flRatio ) / 2.0f );
}

void wlserver_refresh_overlay_pointer_target()
{
	assert( wlserver_is_lock_held() );

	if ( !wlserver.pointer_overlays.empty() )
		wlserver_refresh_pointer_target();
}

void wlserver_set_pointer_overlays( std::vector<struct wlr_surface *> overlays )
{
	assert( wlserver_is_lock_held() );

	if ( wlserver.pointer_overlays == overlays )
		return;

	wlserver.pointer_overlays = std::move( overlays );
	wlserver_refresh_pointer_target();
}

static void wlserver_update_pointer_focus( struct wlr_surface *surface, double sx, double sy )
{
	if ( !surface || wlserver.wlr.seat->pointer_state.focused_surface == surface )
		return;

	wlr_seat_pointer_notify_enter( wlserver.wlr.seat, surface, sx, sy );
	wlserver_update_client_cursor_active();

	// The old constraint's hint is in the previous surface's coordinates.
	wlserver_constrain_cursor( wlserver_kb_focus_constraint(), false );
}

void wlserver_mousefocus( struct wlr_surface *wlrsurface, int x /* = 0 */, int y /* = 0 */ )
{
	assert( wlserver_is_lock_held() );

	if ( wlserver.mouse_focus_surface == wlrsurface )
	{
		wlserver_clampcursor();
	}
	else
	{
		wlserver.mouse_focus_surface = wlrsurface;

		auto [nWidth, nHeight] = wlserver_get_surface_extent( wlrsurface );

		if ( x < nWidth && y < nHeight )
		{
			wlserver.mouse_surface_cursorx = x;
			wlserver.mouse_surface_cursory = y;
		}
		else
		{
			wlserver.mouse_surface_cursorx = nWidth / 2.0;
			wlserver.mouse_surface_cursory = nHeight / 2.0;
		}
	}

	double sx = wlserver.mouse_surface_cursorx;
	double sy = wlserver.mouse_surface_cursory;
	struct wlr_surface *focus = wlserver_pointer_target( sx, sy, &sx, &sy );

	wlserver_oncursorevent();
	wlserver_update_pointer_focus( focus, sx, sy );
}

void wlserver_clear_dropdowns()
{
	wlserver.current_dropdown_surfaces.clear();
}

void wlserver_notify_dropdown( struct wlr_surface *wlrsurface, int nX, int nY )
{
	wlserver.current_dropdown_surfaces[wlrsurface] = std::make_pair( nX, nY );
}

void wlserver_mousehide()
{
	wlserver.ulLastMovedCursorTime = 0;
	if ( wlserver.bCursorHidden != true )
	{
		wlserver.bCursorHidden = true;
		hasCursorRepaint = true;
	}
}

struct GamescopePointerConstraint
{
	struct wlr_pointer_constraint_v1 *pConstraint = nullptr;

	struct wl_listener set_region{};
	struct wl_listener destroy{};
};

static void wlserver_warp_to_constraint_hint()
{
	struct wlr_pointer_constraint_v1 *pConstraint = wlserver.GetCursorConstraint();
	
	if (pConstraint->current.cursor_hint.enabled)
	{
		double sx = pConstraint->current.cursor_hint.x;
		double sy = pConstraint->current.cursor_hint.y;

		if ( wlserver.mouse_surface_cursorx == sx && wlserver.mouse_surface_cursory == sy )
			return;

		wlserver.mouse_surface_cursorx = sx;
		wlserver.mouse_surface_cursory = sy;
		wlr_seat_pointer_warp( wlserver.wlr.seat, sx, sy );

		uint64_t ulNow = get_time_in_nanos();
		static uint32_t s_unSyntheticMoveCount = 0;

		// Add a heuristic for whether the cursor is continually moving, or if
		// this is just a simple warp to the saame place.
		bool bSynthetic = true;
		if ( wlserver.ulLastMovedCursorTime + 200'000'000 >= ulNow )
		{
			if ( s_unSyntheticMoveCount++ >= 3 )
			{
				bSynthetic = false;
			}
		}
		else
		{
			s_unSyntheticMoveCount = 0;
		}

		wlserver.ulLastMovedCursorTime = ulNow;

		if ( !bSynthetic )
			wlserver.bCursorHidden = !wlserver.bCursorHasImage;
	}
}

static void wlserver_update_cursor_constraint()
{
	struct wlr_pointer_constraint_v1 *pConstraint = wlserver.GetCursorConstraint();
	pixman_region32_t *pRegion = &pConstraint->region;

	if ( wlserver.mouse_constraint_requires_warp && pConstraint->surface )
	{
		wlserver.mouse_constraint_requires_warp = false;

		wlserver_warp_to_constraint_hint();

		if (!pixman_region32_contains_point(pRegion, floor(wlserver.mouse_surface_cursorx), floor(wlserver.mouse_surface_cursory), NULL))
		{
			int nboxes;
			pixman_box32_t *boxes = pixman_region32_rectangles(pRegion, &nboxes);
			if ( nboxes )
			{
				double flBestDistSqr = DBL_MAX;
				int nBestBox = 0;
				for ( int i = 0; i < nboxes; i++ )
				{
					double cx = std::clamp<double>( wlserver.mouse_surface_cursorx, boxes[i].x1, boxes[i].x2 );
					double cy = std::clamp<double>( wlserver.mouse_surface_cursory, boxes[i].y1, boxes[i].y2 );
					double dx = cx - wlserver.mouse_surface_cursorx;
					double dy = cy - wlserver.mouse_surface_cursory;
					double flDistSqr = dx * dx + dy * dy;
					if ( flDistSqr < flBestDistSqr )
					{
						flBestDistSqr = flDistSqr;
						nBestBox = i;
					}
				}

				wlserver.mouse_surface_cursorx = std::clamp<double>( wlserver.mouse_surface_cursorx, boxes[nBestBox].x1, boxes[nBestBox].x2);
				wlserver.mouse_surface_cursory = std::clamp<double>( wlserver.mouse_surface_cursory, boxes[nBestBox].y1, boxes[nBestBox].y2);

				wlr_seat_pointer_warp( wlserver.wlr.seat, wlserver.mouse_surface_cursorx, wlserver.mouse_surface_cursory );
			}
		}
	}

	if (pConstraint->type == WLR_POINTER_CONSTRAINT_V1_CONFINED)
		pixman_region32_copy(&wlserver.confine, pRegion);
	else
		pixman_region32_clear(&wlserver.confine);
}

static struct wlr_pointer_constraint_v1 *wlserver_kb_focus_constraint()
{
	struct wlr_surface *pKbSurface = wlserver.kb_focus_surface;
	struct wlr_surface *pMouseSurface = wlserver.wlr.seat->pointer_state.focused_surface;
	if ( !pMouseSurface )
		pMouseSurface = wlserver.mouse_focus_surface;
	if ( !pKbSurface )
		return nullptr;
	if ( pMouseSurface && wl_resource_get_client( pMouseSurface->resource ) != wl_resource_get_client( pKbSurface->resource ) )
		return nullptr;
	return wlr_pointer_constraints_v1_constraint_for_surface( wlserver.constraints, pKbSurface, wlserver.wlr.seat );
}

static void wlserver_constrain_cursor( struct wlr_pointer_constraint_v1 *pNewConstraint, bool bWarpToHint )
{
	struct wlr_pointer_constraint_v1 *pOldConstraint = wlserver.GetCursorConstraint();

	if ( pOldConstraint == pNewConstraint )
		return;

	if ( pOldConstraint )
	{
		if ( !pNewConstraint && bWarpToHint )
			wlserver_warp_to_constraint_hint();

		wlr_pointer_constraint_v1_send_deactivated( pOldConstraint );
	}

	wlserver.SetMouseConstraint( pNewConstraint );

	if ( !pNewConstraint )
	{
		pixman_region32_clear( &wlserver.confine );
		return;
	}

	wlserver.mouse_constraint_requires_warp = true;

	wlserver_update_cursor_constraint();

	wlr_pointer_constraint_v1_send_activated( pNewConstraint );
}

static void handle_pointer_constraint_set_region(struct wl_listener *listener, void *data)
{
	GamescopePointerConstraint *pGamescopeConstraint = wl_container_of(listener, pGamescopeConstraint, set_region);

	// If the region has been updated, we might need to warp again next commit.
	if ( pGamescopeConstraint->pConstraint == wlserver.GetCursorConstraint() )
		wlserver.mouse_constraint_requires_warp = true;
}

void handle_constraint_destroy(struct wl_listener *listener, void *data)
{
	GamescopePointerConstraint *pGamescopeConstraint = wl_container_of(listener, pGamescopeConstraint, destroy);

	wl_list_remove(&pGamescopeConstraint->set_region.link);
	wl_list_remove(&pGamescopeConstraint->destroy.link);

	struct wlr_pointer_constraint_v1 *pCurrentConstraint = wlserver.GetCursorConstraint();
	if ( pCurrentConstraint == pGamescopeConstraint->pConstraint )
	{
		wlserver_warp_to_constraint_hint();

		wlserver.SetMouseConstraint( nullptr );
		pixman_region32_clear( &wlserver.confine );
	}

	delete pGamescopeConstraint;
}

static void handle_pointer_constraint(struct wl_listener *listener, void *data)
{
	struct wlr_pointer_constraint_v1 *pConstraint = (struct wlr_pointer_constraint_v1 *) data;

	GamescopePointerConstraint *pGamescopeConstraint = new GamescopePointerConstraint;
	pGamescopeConstraint->pConstraint = pConstraint;

	pGamescopeConstraint->set_region.notify = handle_pointer_constraint_set_region;
	wl_signal_add(&pConstraint->events.set_region, &pGamescopeConstraint->set_region);

	pGamescopeConstraint->destroy.notify = handle_constraint_destroy;
	wl_signal_add(&pConstraint->events.destroy, &pGamescopeConstraint->destroy);

	if ( pConstraint == wlserver_kb_focus_constraint() )
		wlserver_constrain_cursor(pConstraint);
}

static bool wlserver_apply_constraint( double *dx, double *dy )
{
	struct wlr_pointer_constraint_v1 *pConstraint = wlserver.GetCursorConstraint();

	if ( pConstraint )
	{
		if ( pConstraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED )
			return false;

		// wlroots >= 0.19 leaves constraint->region empty until the first commit after a regionless confine
		if ( pixman_region32_empty( &wlserver.confine ) )
			return true;

		double sx = wlserver.mouse_surface_cursorx;
		double sy = wlserver.mouse_surface_cursory;

		double sx_confined, sy_confined;
		if ( !wlr_region_confine( &wlserver.confine, sx, sy, sx + *dx, sy + *dy, &sx_confined, &sy_confined ) )
			return false;

		*dx = sx_confined - sx;
		*dy = sy_confined - sy;

		if ( *dx == 0.0 && *dy == 0.0 )
			return false;
	}

	return true;
}

void wlserver_mousemotion( double dx, double dy, uint32_t time )
{
	assert( wlserver_is_lock_held() );

	dx *= g_mouseSensitivity;
	dy *= g_mouseSensitivity;

	wlserver_perform_rel_pointer_motion( dx, dy );

	if ( !wlserver_apply_constraint( &dx, &dy ) )
	{
		wlr_seat_pointer_notify_frame( wlserver.wlr.seat );
		return;
	}

	wlserver.ulLastMovedCursorTime = get_time_in_nanos();
	wlserver.bCursorHidden = !wlserver.bCursorHasImage;

	wlserver.mouse_surface_cursorx += dx;
	wlserver.mouse_surface_cursory += dy;

	wlserver_clampcursor();

	wlserver_oncursorevent();

	double sx = wlserver.mouse_surface_cursorx;
	double sy = wlserver.mouse_surface_cursory;

	struct wlr_pointer_constraint_v1 *pOldConstraint = wlserver.GetCursorConstraint();
	struct wlr_surface *focus = wlserver_pointer_target( sx, sy, &sx, &sy );
	wlserver_update_pointer_focus( focus, sx, sy );

	// A lock activated by entering the surface sends no motion.
	struct wlr_pointer_constraint_v1 *pConstraint = wlserver.GetCursorConstraint();
	if ( !pConstraint || pConstraint == pOldConstraint || pConstraint->type != WLR_POINTER_CONSTRAINT_V1_LOCKED )
		wlr_seat_pointer_notify_motion( wlserver.wlr.seat, time, sx, sy );
	wlr_seat_pointer_notify_frame( wlserver.wlr.seat );
}

void wlserver_mousewarp( double x, double y, uint32_t time, bool bSynthetic )
{
	assert( wlserver_is_lock_held() );

	wlserver.mouse_surface_cursorx = x;
	wlserver.mouse_surface_cursory = y;

	wlserver_clampcursor();

	wlserver.ulLastMovedCursorTime = get_time_in_nanos();
	if ( !bSynthetic )
		wlserver.bCursorHidden = !wlserver.bCursorHasImage;

	wlserver_oncursorevent();

	double sx = wlserver.mouse_surface_cursorx;
	double sy = wlserver.mouse_surface_cursory;

	struct wlr_pointer_constraint_v1 *pOldConstraint = wlserver.GetCursorConstraint();
	struct wlr_surface *focus = wlserver_pointer_target( sx, sy, &sx, &sy );
	wlserver_update_pointer_focus( focus, sx, sy );

	// A lock activated by entering the surface sends no motion.
	struct wlr_pointer_constraint_v1 *pConstraint = wlserver.GetCursorConstraint();
	if ( !pConstraint || pConstraint == pOldConstraint || pConstraint->type != WLR_POINTER_CONSTRAINT_V1_LOCKED )
		wlr_seat_pointer_notify_motion( wlserver.wlr.seat, time, sx, sy );
	wlr_seat_pointer_notify_frame( wlserver.wlr.seat );
}

void wlserver_fake_mouse_pos( double x, double y )
{
	// Fake a pos for eg. hiding true cursor state from Steam.
	wlr_seat_pointer_notify_motion( wlserver.wlr.seat, 0, x, y );
	wlr_seat_pointer_notify_frame( wlserver.wlr.seat );
}

void wlserver_mousebutton( int button, bool press, uint32_t time )
{
	assert( wlserver_is_lock_held() );

	if ( press )
		wlserver_note_press( wlserver.wlr.seat->pointer_state.focused_surface );

	wlserver.bCursorHidden = !wlserver.bCursorHasImage;

	wlserver_oncursorevent();

	wlr_seat_pointer_notify_button( wlserver.wlr.seat, time, button, press ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED );
	wlr_seat_pointer_notify_frame( wlserver.wlr.seat );
	wlserver_drag_anchor_release();

	// Apply any re-route the press held back.
	if ( !press )
		wlserver_refresh_pointer_target();
}

void wlserver_mousewheel( double flX, double flY, uint32_t time )
{
	assert( wlserver_is_lock_held() );

	wlr_seat_pointer_notify_axis( wlserver.wlr.seat, time, WL_POINTER_AXIS_HORIZONTAL_SCROLL, flX, flX * WLR_POINTER_AXIS_DISCRETE_STEP, WL_POINTER_AXIS_SOURCE_WHEEL, WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL );
	wlr_seat_pointer_notify_axis( wlserver.wlr.seat, time, WL_POINTER_AXIS_VERTICAL_SCROLL, flY, flY * WLR_POINTER_AXIS_DISCRETE_STEP, WL_POINTER_AXIS_SOURCE_WHEEL, WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL );
	wlr_seat_pointer_notify_frame( wlserver.wlr.seat );
}

void wlserver_send_frame_done( struct wlr_surface *surf, const struct timespec *when )
{
	assert( wlserver_is_lock_held() );

	wlr_surface_send_frame_done( surf, when );
}

bool wlserver_surface_is_async( struct wlr_surface *surf )
{
	assert( wlserver_is_lock_held() );

	auto wl_surf = get_wl_surface_info( surf );
	if ( !wl_surf )
		return false;

	// If we are using the Gamescope WSI layer, treat both immediate and mailbox as
	// "async", this is because we have a global tearing override for games.
	// When that is enabled we want anything not FIFO or explicitly vsynced to
	// have tearing.
	if ( wl_surf->oCurrentPresentMode )
	{
		return wl_surf->oCurrentPresentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ||
			   wl_surf->oCurrentPresentMode == VK_PRESENT_MODE_MAILBOX_KHR;
	}

	return false;
}

bool wlserver_surface_is_fifo( struct wlr_surface *surf )
{
	assert( wlserver_is_lock_held() );

	auto wl_surf = get_wl_surface_info( surf );
	if ( !wl_surf )
		return false;

	if ( wl_surf->oCurrentPresentMode )
	{
		return wl_surf->oCurrentPresentMode == VK_PRESENT_MODE_FIFO_KHR;
	}

	return false;
}

static std::shared_ptr<wlserver_vk_swapchain_feedback> s_NullFeedback;

const std::shared_ptr<wlserver_vk_swapchain_feedback>& wlserver_surface_swapchain_feedback( struct wlr_surface *surf )
{
	assert( wlserver_is_lock_held() );

	auto wl_surf = get_wl_surface_info( surf );
	if ( !wl_surf )
		return s_NullFeedback;

	return wl_surf->swapchain_feedback;
}

/* Handle the orientation of the touch inputs */
static void apply_touchscreen_orientation(GamescopePanelOrientation orientation, double *x, double *y )
{
	double tx = 0;
	double ty = 0;

	switch ( orientation )
	{
		default:
		case GAMESCOPE_PANEL_ORIENTATION_AUTO:
		case GAMESCOPE_PANEL_ORIENTATION_0:
			tx = *x;
			ty = *y;
			break;
		case GAMESCOPE_PANEL_ORIENTATION_90:
			tx = 1.0 - *y;
			ty = *x;
			break;
		case GAMESCOPE_PANEL_ORIENTATION_180:
			tx = 1.0 - *x;
			ty = 1.0 - *y;
			break;
		case GAMESCOPE_PANEL_ORIENTATION_270:
			tx = *y;
			ty = 1.0 - *x;
			break;
	}

	*x = tx;
	*y = ty;
}

void wlserver_touchmotion( double x, double y, int touch_id, uint32_t time, bool bAlwaysWarpCursor, gamescope::IBackendConnector* connector )
{
	assert( wlserver_is_lock_held() );

	if ( wlserver.mouse_focus_surface != NULL )
	{
		double tx = x;
		double ty = y;

		if ( connector )
		{
			apply_touchscreen_orientation(connector->GetCurrentOrientation(), &tx, &ty);
		}

		tx *= g_nOutputWidth;
		ty *= g_nOutputHeight;
		tx += focusedWindowOffsetX;
		ty += focusedWindowOffsetY;
		tx *= focusedWindowScaleX;
		ty *= focusedWindowScaleY;

		CursorExtents_t extents = wlserver_get_cursor_extents();
		tx = clamp( tx, extents.flMinX, extents.flMaxX - 0.1 );
		ty = clamp( ty, extents.flMinY, extents.flMaxY - 0.1 );

		double trackpad_dx, trackpad_dy;

		trackpad_dx = tx - wlserver.mouse_surface_cursorx;
		trackpad_dy = ty - wlserver.mouse_surface_cursory;

		gamescope::TouchClickMode eMode = GetBackend()->GetTouchClickMode();

		if ( eMode == gamescope::TouchClickModes::Passthrough )
		{
			double sx, sy;
			struct wlr_touch_point *pPoint = wlr_seat_touch_get_point( wlserver.wlr.seat, touch_id );
			if ( wlserver.touch_overlay_ids.count( touch_id ) && pPoint )
				wlserver_focus_to_overlay( pPoint->surface, tx, ty, &sx, &sy );
			else
			{
				auto [nWidth, nHeight] = wlserver_get_cursor_bounds();
				sx = clamp( tx, 0.0, nWidth - 0.1 );
				sy = clamp( ty, 0.0, nHeight - 0.1 );
				wlserver_drag_anchor_apply( sx, sy );
			}
			wlr_seat_touch_notify_motion( wlserver.wlr.seat, time, touch_id, sx, sy );

			if ( bAlwaysWarpCursor )
				wlserver_mousewarp( tx, ty, time, false );
		}
		else if ( eMode == gamescope::TouchClickModes::Disabled )
		{
			return;
		}
		else if ( eMode == gamescope::TouchClickModes::Trackpad )
		{
			wlserver_mousemotion( trackpad_dx, trackpad_dy, time );
		}
		else
		{
			g_bPendingTouchMovement = true;

			wlserver_mousewarp( tx, ty, time, false );
		}
	}

	bump_input_counter();
}

void wlserver_touchdown( double x, double y, int touch_id, uint32_t time, gamescope::IBackendConnector* connector )
{
	assert( wlserver_is_lock_held() );

	if ( wlserver.mouse_focus_surface != NULL )
	{
		double tx = x;
		double ty = y;

		if ( connector )
		{
			apply_touchscreen_orientation(connector->GetCurrentOrientation(), &tx, &ty);
		}

		tx *= g_nOutputWidth;
		ty *= g_nOutputHeight;
		tx += focusedWindowOffsetX;
		ty += focusedWindowOffsetY;
		tx *= focusedWindowScaleX;
		ty *= focusedWindowScaleY;

		gamescope::TouchClickMode eMode = GetBackend()->GetTouchClickMode();

		if ( eMode == gamescope::TouchClickModes::Passthrough )
		{
			double sx = tx, sy = ty;
			struct wlr_surface *pTarget = wlserver_overlay_hit( tx, ty, &sx, &sy );
			if ( pTarget )
				wlserver.touch_overlay_ids.insert( touch_id );
			else
			{
				pTarget = wlserver.mouse_focus_surface;
				wlserver_drag_anchor_apply( sx, sy );
			}
			wlserver_note_press( pTarget );
			wlr_seat_touch_notify_down( wlserver.wlr.seat, pTarget, time, touch_id, sx, sy );

			wlserver.touch_down_ids.insert( touch_id );
		}
		else if ( eMode == gamescope::TouchClickModes::Disabled )
		{
			return;
		}
		else
		{
			g_bPendingTouchMovement = true;

			if ( eMode != gamescope::TouchClickModes::Trackpad )
			{
				wlserver_mousewarp( tx, ty, time, false );
			}

			uint32_t button = TouchClickModeToLinuxButton( eMode );

			if ( button != 0 && eMode < WLSERVER_BUTTON_COUNT && !wlserver.button_held[ eMode ] )
			{
				wlserver_note_press( wlserver.wlr.seat->pointer_state.focused_surface );
				wlr_seat_pointer_notify_button( wlserver.wlr.seat, time, button, WL_POINTER_BUTTON_STATE_PRESSED );
				wlr_seat_pointer_notify_frame( wlserver.wlr.seat );

				wlserver.button_held[ eMode ] = true;
			}
		}
	}

	bump_input_counter();
}

void wlserver_touchup( int touch_id, uint32_t time )
{
	assert( wlserver_is_lock_held() );

	// Release whatever the touch pressed even if its surface is gone, or the seat keeps the button down.
	bool bReleasedAny = false;
	for ( int i = 0; i < WLSERVER_BUTTON_COUNT; i++ )
	{
		if ( wlserver.button_held[ i ] == true )
		{
			uint32_t button = TouchClickModeToLinuxButton( (gamescope::TouchClickMode) i );

			if ( button != 0 )
			{
				wlr_seat_pointer_notify_button( wlserver.wlr.seat, time, button, WL_POINTER_BUTTON_STATE_RELEASED );
				bReleasedAny = true;
			}

			wlserver.button_held[ i ] = false;
		}
	}

	if ( bReleasedAny == true )
	{
		wlr_seat_pointer_notify_frame( wlserver.wlr.seat );
	}

	if ( wlserver.touch_down_ids.count( touch_id ) > 0 )
	{
		wlr_seat_touch_notify_up( wlserver.wlr.seat, time, touch_id );
		wlserver.touch_down_ids.erase( touch_id );
		wlserver.touch_overlay_ids.erase( touch_id );
	}

	wlserver_drag_anchor_release();
	wlserver_refresh_pointer_target();
	bump_input_counter();
}

// Ends a group of touch events. Clients may not act on them until this is sent.
void wlserver_touchframe()
{
	assert( wlserver_is_lock_held() );

	wlr_seat_touch_notify_frame( wlserver.wlr.seat );
}

gamescope_xwayland_server_t *wlserver_get_xwayland_server( size_t index )
{
	if (index >= wlserver.wlr.xwayland_servers.size() )
		return NULL;
	return wlserver.wlr.xwayland_servers[index].get();
}

const char *wlserver_get_wl_display_name( void )
{
	return wlserver.wl_display_name;
}

static void wlserver_x11_surface_info_set_wlr( struct wlserver_x11_surface_info *surf, struct wlr_surface *wlr_surf, bool override )
{
	assert( wlserver_is_lock_held() );

	if (!override)
	{
		wl_list_remove( &surf->pending_link );
		wl_list_init( &surf->pending_link );
	}

	wlserver_wl_surface_info *wl_surf_info = get_wl_surface_info(wlr_surf);
	if ( wl_surf_info->x11_surface && wl_surf_info->x11_surface != surf )
	{
		if ( wl_surf_info->x11_surface->override_surface == wlr_surf )
			wl_surf_info->x11_surface->override_surface = nullptr;
		if ( wl_surf_info->x11_surface->main_surface == wlr_surf )
			wl_surf_info->x11_surface->main_surface = nullptr;
	}
	if (override)
	{
		if ( surf->override_surface && surf->override_surface != wlr_surf )
		{
			wlserver_wl_surface_info *wl_info = get_wl_surface_info(surf->override_surface);
			if ( wl_info && wl_info->x11_surface == surf && surf->main_surface != surf->override_surface )
				wl_info->x11_surface = nullptr;
		}

		surf->override_surface = wlr_surf;
	}
	else
	{
		if ( surf->main_surface && surf->main_surface != wlr_surf )
		{
			wlserver_wl_surface_info *wl_info = get_wl_surface_info(surf->main_surface);
			if ( wl_info && wl_info->x11_surface == surf && surf->override_surface != surf->main_surface )
				wl_info->x11_surface = nullptr;
		}

		surf->main_surface = wlr_surf;
	}
	wl_surf_info->x11_surface = surf;

	for (auto it = g_PendingCommits.begin(); it != g_PendingCommits.end();)
	{
		if (it->surf == wlr_surf)
		{
			ResListEntry_t pending = std::move( *it );

			// Still have the buffer lock from before...
			wlserver_x11_surface_info *wlserver_x11_surface_info = get_wl_surface_info(wlr_surf)->x11_surface;
			assert(wlserver_x11_surface_info);
			assert(wlserver_x11_surface_info->xwayland_server);
			wlserver_x11_surface_info->xwayland_server->wayland_commit( std::move( pending ) );

			it = g_PendingCommits.erase(it);
		}
		else
		{
			it++;
		}
	}
}

void wlserver_x11_surface_info_init( struct wlserver_x11_surface_info *surf, gamescope_xwayland_server_t *server, uint32_t x11_id )
{
	surf->wl_id = 0;
	surf->x11_id = x11_id;
	surf->main_surface = nullptr;
	surf->override_surface = nullptr;
	surf->xwayland_server = server;
	wl_list_init( &surf->pending_link );
}

void gamescope_xwayland_server_t::set_wl_id( struct wlserver_x11_surface_info *surf, uint32_t id )
{
	if (surf->wl_id)
	{
		if (surf->main_surface)
		{
			struct wl_resource *old_resource = wl_client_get_object( xwayland_server->client, surf->wl_id );
			if (!old_resource)
			{
				wl_log.errorf("wlserver_x11_surface_info had bad wl_id? Oh no! %d", surf->wl_id);
				return;
			}
			wlr_surface *old_wlr_surf = wlr_surface_from_resource( old_resource );
			if (!old_wlr_surf)
			{
				wl_log.errorf("wlserver_x11_surface_info wl_id's was not a wlr_surf?! Oh no! %d", surf->wl_id);
				return;
			}

			wlserver_wl_surface_info *old_surface_info = get_wl_surface_info(old_wlr_surf);
			old_surface_info->x11_surface = nullptr;
		}
		else
		{
			wl_list_remove( &surf->pending_link );
			wl_list_init( &surf->pending_link );
		}
	}

	surf->wl_id = id;
	surf->main_surface = nullptr;
	surf->xwayland_server = this;

	wl_list_insert( &pending_surfaces, &surf->pending_link );

	
	struct wl_resource *resource = wl_client_get_object( xwayland_server->client, id );
	if ( resource != nullptr )
	{
		struct wlr_surface *wlr_surf = wlr_surface_from_resource( resource );

		if ( wlr_surf != nullptr )
			wlserver_x11_surface_info_set_wlr( surf, wlr_surf, false );
	}
}

void gamescope_xwayland_server_t::link_override( struct wlserver_x11_surface_info *surf )
{
	if ( content_overrides.count( surf->x11_id ) )
	{
		struct wlr_surface *wlr_override_surf = content_overrides[ surf->x11_id ]->surface;

		if ( wlr_override_surf != nullptr )
			wlserver_x11_surface_info_set_wlr( surf, wlr_override_surf, true );
	}
}

bool gamescope_xwayland_server_t::is_xwayland_ready() const
{
	return xwayland_ready;
}

_XDisplay *gamescope_xwayland_server_t::get_xdisplay()
{
	return dpy;
}

const char *gamescope_xwayland_server_t::get_nested_display_name() const
{
	return xwayland_server->display_name;
}

void wlserver_x11_surface_info_finish( struct wlserver_x11_surface_info *surf )
{
	assert( wlserver_is_lock_held() );

	struct wlr_surface *main_surface = surf->main_surface;
	if (main_surface)
	{
		surf->xwayland_server->destroy_content_override( surf, main_surface );

		wlserver_wl_surface_info *wl_info = get_wl_surface_info(main_surface);
		if (wl_info && wl_info->x11_surface == surf)
			wl_info->x11_surface = nullptr;
	}

	struct wlr_surface *override_surface = surf->override_surface;
	if (override_surface)
	{
		surf->xwayland_server->destroy_content_override( surf, override_surface );

		wlserver_wl_surface_info *wl_info = get_wl_surface_info(override_surface);
		if (wl_info && wl_info->x11_surface == surf)
			wl_info->x11_surface = nullptr;
	}

	surf->wl_id = 0;
	surf->main_surface = nullptr;
	surf->override_surface = nullptr;
	wl_list_remove( &surf->pending_link );
}

void wlserver_set_xwayland_server_mode( size_t idx, int w, int h, int nRefreshmHz )
{
	assert( wlserver_is_lock_held() );

	gamescope_xwayland_server_t *server = wlserver_get_xwayland_server( idx );
	if ( !server )
		return;

	struct wlr_output *output = server->get_output();
	struct wlr_output_state *output_state = server->get_output_state();
	wlr_output_state_set_custom_mode(output_state, w, h, nRefreshmHz );
	if (!wlr_output_commit_state(output, output_state))
	{
		wl_log.errorf("Failed to commit headless output");
		abort();
	}

	wl_log.infof("Updating mode for xwayland server #%zu: %dx%d@%d", idx, w, h, gamescope::ConvertmHzToHz( nRefreshmHz ) );

	if ( idx != 0 )
		return;

	// A fixed-size layer surface has no reason to commit after a resize.
	for ( auto &pWindow : wlserver_get_xdg_shell_windows() )
	{
		if ( pWindow->xdg().surface.layer_surface )
			wlserver_place_layer_surface( &pWindow->xdg().surface );
	}
}

// Definitely not very efficient if we end up with
// a lot of Wayland windows in the future.
//
// Lots of atomic reference stuff will happen whenever
// this is called with a lot of windows.
// May want to change this down the line.
//
// Given we are only expecting like 1-2 xdg-shell
// windows for our current usecases (Waydroid, etc)
// I think this is reasonable for now.
std::vector<std::shared_ptr<steamcompmgr_win_t>> wlserver_get_xdg_shell_windows()
{
	std::unique_lock lock(g_wlserver_xdg_shell_windows_lock);
	return wlserver.xdg_wins;
}

bool wlserver_xdg_dirty()
{
	return wlserver.xdg_dirty.exchange(false);
}

std::vector<ResListEntry_t> wlserver_xdg_commit_queue()
{
	std::vector<ResListEntry_t> commits;
	{
		std::lock_guard<std::mutex> lock( wlserver.xdg_commit_lock );
		commits = std::move(wlserver.xdg_commit_queue);
	}
	return commits;
}

std::vector<ResListEntry_t> wlserver_non_toplevel_commit_queue()
{
	std::vector<ResListEntry_t> commits;
	{
		std::lock_guard<std::mutex> lock( wlserver.non_toplevel_commit_lock );
		commits = std::move(wlserver.non_toplevel_commit_queue);
	}
	return commits;
}

std::vector<NonToplevelCommit_t> &wlserver_non_toplevel_deferred_commits()
{
	assert( wlserver_is_lock_held() );

	return wlserver.non_toplevel_deferred_commits;
}

uint32_t wlserver_make_new_xwayland_server()
{
	assert( wlserver_is_lock_held() );

	auto& server = wlserver.wlr.xwayland_servers.emplace_back(std::make_unique<gamescope_xwayland_server_t>(wlserver.display, (int)wlserver.wlr.xwayland_servers.size()));

	while (!server->is_xwayland_ready()) {
		wl_display_flush_clients(wlserver.display);
		if (wl_event_loop_dispatch(wlserver.event_loop, -1) < 0) {
			wl_log.errorf("wl_event_loop_dispatch failed\n");
			return ~0u;
		}
	}

	return uint32_t(wlserver.wlr.xwayland_servers.size() - 1);
}

void wlserver_destroy_xwayland_server(gamescope_xwayland_server_t *server)
{
	assert( wlserver_is_lock_held() );

	std::erase_if(wlserver.wlr.xwayland_servers, [=](const auto& other) { return other.get() == server; });
}
