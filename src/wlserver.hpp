// Wayland stuff

#pragma once

#include <wayland-server-core.h>
#include <atomic>
#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <map>
#include <set>
#include <list>
#include <unordered_map>
#include <optional>

#include <xkbcommon/xkbcommon.h>

#include "WaylandServer/WaylandDecls.h"
#include "WaylandServer/WaylandServerLegacy.h"

#include <pixman-1/pixman.h>

#include "vulkan_include.h"

#include "steamcompmgr_shared.hpp"

#if HAVE_DRM
#define HAVE_SESSION 1
#endif

#define WLSERVER_BUTTON_COUNT 7

struct _XDisplay;
struct xwayland_ctx_t;
struct wlr_color_manager_v1;
struct wlr_fractional_scale_manager_v1;

struct GamescopeAcquireTimelineState
{
	int32_t nEventFd = -1;
	bool bKnownReady = false;
};

struct ResListEntry_t {
	struct wlr_surface *surf;
	struct wlr_buffer *buf;
	bool async;
	bool fifo;
	std::shared_ptr<wlserver_vk_swapchain_feedback> feedback;
	std::vector<wlserver_presentation_feedback_ref> presentation_feedbacks;
	gamescope::PresentTiming present_timing;
	std::shared_ptr<gamescope::CAcquireTimelinePoint> pAcquirePoint;
	std::shared_ptr<gamescope::CReleaseTimelinePoint> pReleasePoint;
	pixman_box32_t damageExtents;
	std::vector<pixman_box32_t> damage;
};

// A commit for a surface that is not a toplevel. These are composited as part
// of their parent's surface tree.
struct NonToplevelCommit_t
{
	struct wlr_surface *surf;
	std::shared_ptr<struct wlr_buffer> buf;
	struct wlr_surface *root;
	uint64_t sequence;
	std::vector<wlserver_presentation_feedback_ref> presentation_feedbacks;
	std::shared_ptr<gamescope::CReleaseTimelinePoint> pReleasePoint;
};

std::optional<GamescopeAppTextureColorspace> wlserver_surface_hdr_colorspace(struct wlr_surface *surface);
void wlserver_set_hdr_output(bool aExposeHDR);

struct wlserver_content_override;

namespace lilypad
{
	class WaylandDisplay;
}

class gamescope_xwayland_server_t
{
public:
	gamescope_xwayland_server_t(wl_display *display, int nIndex);
	~gamescope_xwayland_server_t();

	void on_xwayland_ready(void *data);
	static void xwayland_ready_callback(struct wl_listener *listener, void *data);

	bool is_xwayland_ready() const;
	const char *get_nested_display_name() const;

	void set_wl_id( struct wlserver_x11_surface_info *surf, uint32_t id );
	void link_override( struct wlserver_x11_surface_info *surf );

	_XDisplay *get_xdisplay();

	std::unique_ptr<xwayland_ctx_t> ctx;

	void wayland_commit(ResListEntry_t entry);

	std::vector<ResListEntry_t>& retrieve_commits();

	void handle_override_window_content( struct wl_client *client, struct wl_resource *gamescope_swapchain_resource, struct wlr_surface *surface, uint32_t x11_window );
	void destroy_content_override( struct wlserver_x11_surface_info *x11_surface, struct wlr_surface *surf);
	void destroy_content_override(struct wlserver_content_override *co);
	void clear_content_override_swapchain( struct wl_resource *gamescope_swapchain_resource );

	struct wl_client *get_client();
	struct wlr_output *get_output();
	struct wlr_output_state *get_output_state();

	void update_output_info();

	int get_index() const { return m_nIndex; }

private:
	struct wlr_xwayland_server *xwayland_server = NULL;
	struct wl_listener xwayland_ready_listener = { .notify = xwayland_ready_callback };

	struct wlr_output *output = nullptr;
	struct wlr_output_state *output_state = nullptr;

	std::unordered_map<uint32_t, wlserver_content_override *> content_overrides;

	bool xwayland_ready = false;
	_XDisplay *dpy = NULL;

	int m_nIndex = 0;

	std::mutex wayland_commit_lock;
	std::vector<ResListEntry_t> wayland_commit_queue;
};

bool wlserver_is_command_thread(void);

struct wlserver_t {
	lilypad::WaylandDisplay *wayland_display = nullptr;
	struct wl_display *display;
	struct wl_event_loop *event_loop;
	char wl_display_name[32];

	struct {
		struct wlr_backend *multi_backend;
		struct wlr_backend *headless_backend;
		struct wlr_backend *libinput_backend;

		struct wlr_renderer *renderer;
		struct wlr_compositor *compositor;
		struct wlr_session *session;
		struct wlr_seat *seat;

		// Used to simulate key events and set the keymap
		struct wlr_keyboard *virtual_keyboard_device;

		struct wlr_device *device;
		struct wl_listener device_change_listener = {};

		std::vector<std::unique_ptr<gamescope_xwayland_server_t>> xwayland_servers;
	} wlr;

	struct wlr_color_manager_v1 *color_manager = nullptr;
	struct wlr_fractional_scale_manager_v1 *fractional_scale_manager = nullptr;
	
	struct wlr_surface *mouse_focus_surface;
	struct wlr_surface *kb_focus_surface;
	std::unordered_map<struct wlr_surface *, std::pair<int, int>> current_dropdown_surfaces;
	// Topmost first so the first hit wins.
	std::vector<struct wlr_surface *> pointer_overlays;
	struct wlr_surface *clicked_overlay = nullptr;
	bool steam_overlay_has_input = false;
	double mouse_surface_cursorx = 0.0f;
	double mouse_surface_cursory = 0.0f;
	bool mouse_constraint_requires_warp = false;
	std::atomic<bool> physical_cursor_move = { false };
	pixman_region32_t confine;
	std::atomic<struct wlr_pointer_constraint_v1 *> mouse_constraint = { nullptr };

	void SetMouseConstraint( struct wlr_pointer_constraint_v1 *pConstraint )
	{
		assert( wlserver_is_command_thread() );
		// Set by wlserver only. Read by both wlserver + steamcompmgr with no
		// need to actually be sequentially consistent.
		mouse_constraint.store( pConstraint, std::memory_order_relaxed );
	}

	struct wlr_pointer_constraint_v1 *GetCursorConstraint() const
	{
		assert( wlserver_is_command_thread() );
		return mouse_constraint.load( std::memory_order_relaxed );
	}

	bool HasMouseConstraint() const
	{
		// Does not need to be sequentially consistent.
		// Used by the steamcompmgr thread to check if there is currently a mouse constraint.
		return mouse_constraint.load( std::memory_order_relaxed ) != nullptr;
	}

	uint64_t ulLastMovedCursorTime = 0;
	bool bCursorHidden = true;
	bool bCursorHasImage = true;
	
	bool button_held[ WLSERVER_BUTTON_COUNT ];
	std::set <uint32_t> touch_down_ids;
	std::set <uint32_t> touch_overlay_ids;

	// Moves a client made to the surface under the pointer during the current
	// press, taken back out of the pointer position so its root position holds.
	struct {
		struct wlr_surface *surface = nullptr;
		double dx = 0.0;
		double dy = 0.0;
		int last_x = 0;
		int last_y = 0;
	} drag_anchor;

	// The last dragged surface, and a bound on the moves it keeps sending
	// after the release that re-arm the placement.
	struct wlr_surface *drag_settle_surface = nullptr;
	int drag_settle_budget = 0;

	struct {
		char *name;
		char *description;
		int phys_width, phys_height; // millimeters
	} output_info;

	struct wl_listener session_active;
	struct wl_listener new_input_method;

	struct wlr_xdg_shell *xdg_shell;
	struct wlr_layer_shell_v1 *layer_shell_v1;
	struct wlr_relative_pointer_manager_v1 *relative_pointer_manager;
	struct wlr_pointer_constraints_v1 *constraints;
	struct wl_listener new_xdg_toplevel;
	struct wl_listener new_layer_shell_surface;
	struct wl_listener new_pointer_constraint;
	std::vector<std::shared_ptr<steamcompmgr_win_t>> xdg_wins;
	std::atomic<bool> xdg_dirty;
	std::mutex xdg_commit_lock;
	std::vector<ResListEntry_t> xdg_commit_queue;

	std::mutex non_toplevel_commit_lock;
	std::vector<ResListEntry_t> non_toplevel_commit_queue;
	std::vector<NonToplevelCommit_t> non_toplevel_deferred_commits;

	std::vector<wl_resource*> gamescope_controls;
	std::unordered_map< uint32_t, std::vector<wl_resource*> > app_perf_requests;

	std::atomic<bool> bWaylandServerRunning = { false };

    // Share one single keymap and state between all connected physical keyboards
    struct wlr_keyboard_group *keyboard_group;
    struct wl_listener keyboard_group_modifiers;
    struct wl_listener keyboard_group_key;

    // Sym each held key resolved to at press time, keyed by device and keycode.
    std::map<std::pair<struct wlr_keyboard *, xkb_keycode_t>, xkb_keysym_t> mapPressedHotkeyKeys;
};

extern struct wlserver_t wlserver;

std::vector<ResListEntry_t> wlserver_xdg_commit_queue();
std::vector<ResListEntry_t> wlserver_non_toplevel_commit_queue();
std::vector<NonToplevelCommit_t> &wlserver_non_toplevel_deferred_commits();

struct wlserver_pointer {
	struct wlr_pointer *wlr;
	
	struct wl_listener motion;
	struct wl_listener button;
	struct wl_listener axis;
	struct wl_listener frame;
	struct wl_listener destroy;
};

struct wlserver_touch {
	struct wlr_touch *wlr;
	
	struct wl_listener down;
	struct wl_listener up;
	struct wl_listener motion;
	struct wl_listener frame;
	struct wl_listener destroy;

    gamescope::IBackendConnector* connector;
};

void xwayland_surface_commit(struct wlr_surface *wlr_surface);

bool wlsession_init( void );
int wlsession_open_kms( const char *device_name );
void wlsession_close_kms();

bool wlserver_init( void );

void wlserver_run(void);

// Stand in for the display's own calls, as Lilypad's macros clash with headers included beside this one.
void wlserver_emit( std::function<void()> func );
void wlserver_emit_and_wait( std::function<void()> func );

void wlserver_keyboardfocus( struct wlr_surface *surface, bool bConstrain = true );
void wlserver_release_layer_keyboard_focus();
void wlserver_key( uint32_t key, bool press, uint32_t time );
void wlserver_keyboard_modifiers( uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group );
void wlserver_keyboard_release_modifiers();
void wlserver_set_keyboard_layout( const char *pszLayout );

void wlserver_mousefocus( struct wlr_surface *wlrsurface, int x = 0, int y = 0 );
void wlserver_clear_dropdowns();
void wlserver_notify_dropdown( struct wlr_surface *wlrsurface, int nX, int nY );
void wlserver_set_pointer_overlays( std::vector<struct wlr_surface *> overlays );
std::pair<int, int> wlserver_get_layer_space();
void wlserver_refresh_overlay_pointer_target();
void wlserver_layer_overlay_fit( int nOutputWidth, int nOutputHeight, float &flRatio, float &flOffsetX, float &flOffsetY );

struct ClientCursorImage_t
{
	std::vector<uint32_t> pixels;
	int32_t nWidth = 0;
	int32_t nHeight = 0;
	int32_t nHotspotX = 0;
	int32_t nHotspotY = 0;
};
// Both may be called from any thread. Serial 0 means use XFixes.
uint64_t wlserver_client_cursor_serial();
ClientCursorImage_t wlserver_client_cursor_image();
void wlserver_mousemotion( double x, double y, uint32_t time );
void wlserver_mousehide();
void wlserver_mousewarp( double x, double y, uint32_t time, bool bSynthetic );
void wlserver_mousebutton( int button, bool press, uint32_t time );
void wlserver_mousewheel( double x, double y, uint32_t time );
bool wlserver_input_held();
void wlserver_drag_anchor_move( struct wlr_surface *surface, int x, int y, int base_x, int base_y );

void wlserver_touchmotion( double x, double y, int touch_id, uint32_t time, bool bAlwaysWarpCursor = false, gamescope::IBackendConnector* connector = nullptr );
void wlserver_touchdown( double x, double y, int touch_id, uint32_t time, gamescope::IBackendConnector* connector = nullptr );
void wlserver_touchup( int touch_id, uint32_t time );
void wlserver_touchframe();

void wlserver_send_frame_done( struct wlr_surface *surf, const struct timespec *when );

bool wlserver_surface_is_async( struct wlr_surface *surf );
bool wlserver_surface_is_fifo( struct wlr_surface *surf );
const std::shared_ptr<wlserver_vk_swapchain_feedback>& wlserver_surface_swapchain_feedback( struct wlr_surface *surf );

std::vector<std::shared_ptr<steamcompmgr_win_t>> wlserver_get_xdg_shell_windows();
bool wlserver_xdg_dirty();

struct wlserver_output_info {
	const char *description;
	int phys_width, phys_height; // millimeters
};

void wlserver_set_output_info( const wlserver_output_info *info );

gamescope_xwayland_server_t *wlserver_get_xwayland_server( size_t index );

// Offers the given text to Wayland clients as the clipboard.
void wlserver_set_clipboard( const std::string &sContents );

const char *wlserver_get_wl_display_name( void );

void wlserver_x11_surface_info_init( struct wlserver_x11_surface_info *surf, gamescope_xwayland_server_t *server, uint32_t x11_id );
void wlserver_x11_surface_info_finish( struct wlserver_x11_surface_info *surf );

void wlserver_set_xwayland_server_mode( size_t idx, int w, int h, int refresh );

extern std::atomic<bool> g_bPendingTouchMovement;

void wlserver_open_steam_menu( bool qam );

uint32_t wlserver_make_new_xwayland_server();
void wlserver_destroy_xwayland_server(gamescope_xwayland_server_t *server);

void wlserver_presentation_feedback_presented( std::vector<wlserver_presentation_feedback_ref>& presentation_feedbacks, uint64_t last_refresh_nsec, uint64_t refresh_cycle, uint64_t sequence );
void wlserver_presentation_feedback_discard( std::vector<wlserver_presentation_feedback_ref>& presentation_feedbacks );

extern LogScope present_timing_log;

void wlserver_present_timing_report( gamescope::PresentTiming &timing, uint64_t queue_end, uint64_t dequeued, uint64_t pixel_out, uint64_t earliest_present_time, uint64_t earliest_latch_time );
void wlserver_present_timing_discard( gamescope::PresentTiming &timing );
void wlserver_refresh_cycle( struct wlr_surface *surface, uint64_t refresh_cycle, uint64_t refresh_interval );

void wlserver_app_presented( uint32_t app_id, uint64_t frametime_ns );

void wlserver_shutdown();

void wlserver_send_gamescope_control( wl_resource *control );

void wlserver_set_frame_limiter_state( uint32_t uState );
uint32_t wlserver_get_frame_limiter_state( void );
void wlserver_flush_frame_limiter_state( void );

bool wlsession_active();

void wlserver_fake_mouse_pos( double x, double y );

void wlserver_mousewheel2( int32_t nDiscreteX, int32_t nDiscreteY, double flX, double flY, uint32_t uTime );
