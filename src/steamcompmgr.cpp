/*
 * Based on xcompmgr by Keith Packard et al.
 * http://cgit.freedesktop.org/xorg/app/xcompmgr/
 * Original xcompmgr legal notices follow:
 *
 * Copyright © 2003 Keith Packard
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Keith Packard not be used in
 * advertising or publicity pertaining to distribution of the software without
 * specific, written prior permission.  Keith Packard makes no
 * representations about the suitability of this software for any purpose.  It
 * is provided "as is" without express or implied warranty.
 *
 * KEITH PACKARD DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL KEITH PACKARD BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */


/* Modified by Matthew Hawn. I don't know what to say here so follow what it
 *   says above. Not that I can really do anything about it
 */

#include "backend.h"
#include "gamescope_shared.h"
#include "xwayland_ctx.hpp"
#include <X11/X.h>
#include <X11/Xlib.h>
#include <X11/Xcursor/Xcursor.h>
#include <X11/extensions/xfixeswire.h>
#include <X11/extensions/XInput2.h>
#include <cstdint>
#include <memory>
#include <thread>
#include <condition_variable>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <string>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>

#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <sys/poll.h>
#include <sys/inotify.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/types.h>
#if defined(__linux__)
#include <sys/prctl.h>
#elif defined(__DragonFly__) || defined(__FreeBSD__)
#include <sys/procctl.h>
#endif
#include <sys/socket.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <getopt.h>
#include <spawn.h>
#include <signal.h>
#include <linux/input-event-codes.h>
#include <X11/Xmu/CurUtil.h>
#include "waitable.h"
#include <inttypes.h>

#include "main.hpp"
#include "wlserver.hpp"
#include "rendervulkan.hpp"
#include "steamcompmgr.hpp"
#include "focus_placement.h"
#include "mangoapp_config.h"
#include "vblankmanager.hpp"
#include "log.hpp"
#include "Utils/Defer.h"
#include "win32_styles.h"
#include "edid.h"
#include "hdmi.h"
#include "convar.h"
#include "Script/Script.h"
#include "refresh_rate.h"
#include "commit.h"
#include "reshade_effect_manager.hpp"
#include "BufferMemo.h"
#include "vrclient_detect.h"
#include "Utils/Process.h"
#include "Utils/PresentTiming.h"
#include "Utils/CommitQueue.h"

#include "wlr_begin.hpp"
#include "wlr/types/wlr_pointer_constraints_v1.h"
#include "wlr/types/wlr_subcompositor.h"
#include "wlr/types/wlr_xdg_shell.h"
#include "wlr_end.hpp"

#if HAVE_AVIF
#include "avif/avif.h"
#endif

static const int g_nBaseCursorScale = 36;

#if HAVE_PIPEWIRE
#include "pipewire.hpp"
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image.h>
#include <stb_image_write.h>
#include <stb_image_resize.h>

#define GPUVIS_TRACE_IMPLEMENTATION
#include "gpuvis_trace_utils.h"

LogScope xwm_log("xwm");
LogScope focus_log("focus");
LogScope present_timing_log("present_timing");
LogScope g_WaitableLog("waitable");
LogScope non_toplevel_log("non_toplevel");

gamescope::ConVar<bool> cv_overlay_unmultiplied_alpha{ "overlay_unmultiplied_alpha", false };

gamescope::ConVar<bool> cv_vr_show_forwarded_overlays{ "vr_show_forwarded_overlays", false };

std::string *g_pVROverlayKey = nullptr;
bool g_bWasPartialComposite = false;

bool ShouldDrawCursor();

std::atomic<uint32_t> g_unCurrentVRSceneAppId;
std::atomic<uint64_t> g_FocusedVROverlayMouse;
std::atomic<uint64_t> g_FocusedVROverlayKeyboard;

///
// Color Mgmt
//

gamescope_color_mgmt_tracker_t g_ColorMgmt{};

static gamescope_color_mgmt_luts g_ColorMgmtLutsOverride[ EOTF_Count ];
std::atomic<std::shared_ptr<lut3d_t>> g_ColorMgmtLooks[EOTF_Count];


gamescope_color_mgmt_luts g_ColorMgmtLuts[ EOTF_Count ];

gamescope_color_mgmt_luts g_ScreenshotColorMgmtLuts[ EOTF_Count ];
gamescope_color_mgmt_luts g_ScreenshotColorMgmtLutsHDR[ EOTF_Count ];

static lut1d_t g_tmpLut1d;
static lut3d_t g_tmpLut3d;

extern int g_nDynamicRefreshHz;

bool g_bForceHDRSupportDebug = false;
extern float g_flInternalDisplayBrightnessNits;
extern float g_flHDRItmSdrNits;
extern float g_flHDRItmTargetNits;

uint64_t g_lastWinSeq = 0;

static std::shared_ptr<gamescope::BackendBlob> s_scRGB709To2020Matrix;

std::string clipboard;
std::string primarySelection;

std::string g_reshade_effect{};
extern ReshadeEffectPipeline *g_pLastReshadeEffect;
uint32_t g_reshade_technique_idx = 0;

bool g_bSteamIsActiveWindow = false;
bool g_bForceInternal = false;

namespace gamescope
{
	extern std::shared_ptr<INestedHints::CursorInfo> GetX11HostCursor();
}

static std::unordered_map<std::string, uint64_t> g_vramCapacities;

static const char *cgroupPathFromPID(pid_t pid) {
	if (!pid)
		return NULL;

	char procfsPath[512];
	if (snprintf(procfsPath, 512, "/proc/%ld/cgroup", (long)pid) < 0)
		return NULL;

	FILE *procfsFile = fopen(procfsPath, "r");
	if (!procfsFile)
		return NULL;

	char *retPath = NULL;

	char *line = NULL;
	size_t lineSize;
	while (getline(&line, &lineSize, procfsFile) > 0) {
		/* cgroup v2 pathsi are always in the format "0::$PATH" */
		const char *pathHeader = "0::";
		/* Does the line start with "0::"? */
		if (strncmp(line, pathHeader, strlen(pathHeader)))
			continue;
		char *path = line;
		/* Skip over the header */
		path = path + strlen(pathHeader);

		/* According to https://docs.kernel.org/admin-guide/cgroup-v2.html,
		 * (deleted) is added to the path if pid refers to a zombie process,
		 * and the process's cgroup has been deleted.
		 * It's nonsensical for us to try setting cgroup limits in such a case,
		 * so bail out.
		 */
		if (strstr(path, "(deleted)"))
			break;

		/* Remove trailing newlines. */
		char *delim = strstr(path, "\n");
		if (delim)
			*delim = '\0';

		retPath = strdup(path);
		break;
	}

	free(line);
	fclose(procfsFile);
	return retPath;
}

static int setDMemMemoryLow(const char *cgroupPath, bool focused) {
	char *limitPath;

	int r = asprintf(&limitPath, "/sys/fs/cgroup%s/dmem.low", cgroupPath);
	if (r < 0)
		return r;

	FILE *limitFile = fopen(limitPath, "w");

	free(limitPath);
	if (!limitFile)
		return -1;

	for (const auto& cap : g_vramCapacities) {
		fprintf(limitFile, "%s %" PRIu64 "\n", cap.first.c_str(), focused ? cap.second : 0);
	}

	fclose(limitFile);
	return 0;
}

static std::vector< steamcompmgr_win_t* > GetGlobalPossibleFocusWindows();
static uint32_t mangoapp_msg_type_for_key( gamescope::VirtualConnectorKey_t ulKey );
static bool
pick_primary_focus_and_override(
	focus_t *out,
	Window focusControlWindow,
	const std::vector<steamcompmgr_win_t*>& vecPossibleFocusWindows,
	bool globalFocus,
	const std::vector<uint32_t>& ctxFocusControlAppIDs,
	uint64_t ulVirtualFocusKey = 0,
	gamescope::VirtualConnectorStrategy eStrategy = gamescope::VirtualConnectorStrategies::PerWindow);

bool env_to_bool(const char *env)
{
	if (!env || !*env)
		return false;

	return !!atoi(env);
}

uint64_t timespec_to_nanos(struct timespec& spec)
{
	return spec.tv_sec * 1'000'000'000ul + spec.tv_nsec;
}

timespec nanos_to_timespec( uint64_t ulNanos )
{
	timespec ts =
	{
		.tv_sec = time_t( ulNanos / 1'000'000'000ul ),
		.tv_nsec = long( ulNanos % 1'000'000'000ul ),
	};
	return ts;
}

static void
update_runtime_info();

gamescope::ConVar<bool> cv_adaptive_sync( "adaptive_sync", false, "Whether or not adaptive sync is enabled if available." );
gamescope::ConVar<bool> cv_adaptive_sync_ignore_overlay( "adaptive_sync_ignore_overlay", false, "Whether or not to ignore overlay planes for pushing commits with adaptive sync." );
gamescope::ConVar<int> cv_adaptive_sync_overlay_cycles( "adaptive_sync_overlay_cycles", 1, "Number of vblank cycles to ignore overlay repaints before forcing a commit with adaptive sync." );
gamescope::ConVar<bool> cv_adaptive_sync_uncapped( "adaptive_sync_uncapped", true, "Whether or not to allow mailbox/immediate clients to run uncapped with adaptive sync by deferring paints until the display can take a new flip." );
gamescope::ConVar<int> cv_adaptive_sync_cursor_min_fps( "adaptive_sync_cursor_min_fps", 30, "Content frame rate at or above which cursor repaints coalesce with content frames when adaptive sync is on. 0 = repaint the cursor immediately." );
gamescope::ConVar<bool> cv_adaptive_sync_idle_hold( "adaptive_sync_idle_hold", true, "Hold the display at its refresh rate while the Steam UI is focused with adaptive sync." );

gamescope::ConVar<bool> cv_upscale_preemptive( "upscale_preemptive", true, "Allow pre-emptive upscaling" );
gamescope::ConVar<bool> cv_upscale_preemptive_debug_force_sync( "upscale_preemptive_debug_force_sync", false, "Force synchronize pre-emptive upscaling" );

uint64_t g_SteamCompMgrLimitedAppRefreshCycle = 16'666'666;
uint64_t g_SteamCompMgrAppRefreshCycle = 16'666'666;

static const gamescope_color_mgmt_t k_ScreenshotColorMgmt =
{
	.enabled = true,
	.displayColorimetry = displaycolorimetry_709,
	.displayEOTF = EOTF_Gamma22,
	.outputEncodingColorimetry = displaycolorimetry_709,
	.outputEncodingEOTF = EOTF_Gamma22,
};

static const gamescope_color_mgmt_t k_ScreenshotColorMgmtHDR =
{
	.enabled = true,
	.displayColorimetry = displaycolorimetry_2020,
	.displayEOTF = EOTF_PQ,
	.outputEncodingColorimetry = displaycolorimetry_2020,
	.outputEncodingEOTF = EOTF_PQ,
};

//#define COLOR_MGMT_MICROBENCH
// sudo cpupower frequency-set --governor performance

static void
create_color_mgmt_luts(const gamescope_color_mgmt_t& newColorMgmt, gamescope_color_mgmt_luts outColorMgmtLuts[ EOTF_Count ])
{
	const displaycolorimetry_t& displayColorimetry = newColorMgmt.displayColorimetry;
	const displaycolorimetry_t& outputEncodingColorimetry = newColorMgmt.outputEncodingColorimetry;

	for ( uint32_t nInputEOTF = 0; nInputEOTF < EOTF_Count; nInputEOTF++ )
	{
		if (!outColorMgmtLuts[nInputEOTF].vk_lut1d)
			outColorMgmtLuts[nInputEOTF].vk_lut1d = vulkan_create_1d_lut(s_nLutSize1d);

		if (!outColorMgmtLuts[nInputEOTF].vk_lut3d)
			outColorMgmtLuts[nInputEOTF].vk_lut3d = vulkan_create_3d_lut(s_nLutEdgeSize3d, s_nLutEdgeSize3d, s_nLutEdgeSize3d);

		// FIXME: an override bypasses the backlight gain below, like night mode and looks.
		if ( g_ColorMgmtLutsOverride[nInputEOTF].HasLuts() )
		{
			memcpy(g_ColorMgmtLuts[nInputEOTF].lut1d, g_ColorMgmtLutsOverride[nInputEOTF].lut1d, sizeof(g_ColorMgmtLutsOverride[nInputEOTF].lut1d));
			memcpy(g_ColorMgmtLuts[nInputEOTF].lut3d, g_ColorMgmtLutsOverride[nInputEOTF].lut3d, sizeof(g_ColorMgmtLutsOverride[nInputEOTF].lut3d));
			outColorMgmtLuts[nInputEOTF].vScanoutGain = glm::vec3( 1.0f );
			outColorMgmtLuts[nInputEOTF].bShaperIdentity = false;
		}
		else
		{
			displaycolorimetry_t inputColorimetry{};
			colormapping_t colorMapping{};

			tonemapping_t tonemapping{};
			tonemapping.bUseShaper = true;

			EOTF inputEOTF = static_cast<EOTF>( nInputEOTF );
			float flGain = 1.f;
			std::shared_ptr<lut3d_t> pSharedLook = g_ColorMgmtLooks[ nInputEOTF ];
			lut3d_t * pLook = pSharedLook && pSharedLook->lutEdgeSize > 0 ? pSharedLook.get() : nullptr;

			if ( inputEOTF == EOTF_Gamma22 )
			{
				flGain = newColorMgmt.flSDRInputGain;
				if ( newColorMgmt.outputEncodingEOTF == EOTF_Gamma22 )
				{
					// G22 -> G22. Does not matter what the g22 mult is
					tonemapping.g22_luminance = 1.f;
					// xwm_log.infof("G22 -> G22");
				}
				else if ( newColorMgmt.outputEncodingEOTF == EOTF_PQ )
				{
					// G22 -> PQ. SDR content going on an HDR output
					tonemapping.g22_luminance = newColorMgmt.flSDROnHDRBrightness;
					// xwm_log.infof("G22 -> PQ");
				}

				// Virtual connectors send uncomposited SDR layers without a color transform.
				const bool bVirtualSDROutput = GetBackend()->UsesVirtualConnectors() && newColorMgmt.outputEncodingEOTF == EOTF_Gamma22;
				const float flSDRGamutWideness = bVirtualSDROutput ? -1.f : newColorMgmt.sdrGamutWideness;

				// The final display colorimetry is used to build the output mapping, as we want a gamut-aware handling
				// for sdrGamutWideness indepdendent of the output encoding (for SDR data), and when mapping SDR -> PQ output
				// we only want to utilize a portion of the gamut the actual display can reproduce
				buildSDRColorimetry( &inputColorimetry, &colorMapping, flSDRGamutWideness, displayColorimetry );
			}
			else if ( inputEOTF == EOTF_PQ )
			{
				flGain = newColorMgmt.flHDRInputGain;
				if ( newColorMgmt.outputEncodingEOTF == EOTF_Gamma22 )
				{
					// PQ -> G22  Leverage the display's native brightness
					tonemapping.g22_luminance = newColorMgmt.flInternalDisplayBrightness;

					// Determine the tonemapping parameters
					// Use the external atoms if provided
					tonemap_info_t source = newColorMgmt.hdrTonemapSourceMetadata;
					tonemap_info_t dest = newColorMgmt.hdrTonemapDisplayMetadata;
					// Otherwise, rely on the Vulkan source info and the EDID
					// TODO: If source is invalid, use the provided metadata.
					// TODO: If hdrTonemapDisplayMetadata is invalid, use the one provided by the display

					// Adjust the source brightness range by the requested HDR input gain
					dest.flBlackPointNits /= flGain;
					dest.flWhitePointNits /= flGain;

					if ( source.BIsValid() && dest.BIsValid() )
					{
						tonemapping.eOperator = newColorMgmt.hdrTonemapOperator;
						tonemapping.eetf2390.init( source, newColorMgmt.hdrTonemapDisplayMetadata );
					}
					else
					{
						tonemapping.eOperator = ETonemapOperator_None;
					}
					/*
					xwm_log.infof("PQ -> 2.2  -   g22_luminance %f gain %f", tonemapping.g22_luminance, flGain );
					xwm_log.infof("source %f %f", source.flBlackPointNits, source.flWhitePointNits );
					xwm_log.infof("dest %f %f", dest.flBlackPointNits, dest.flWhitePointNits );
					xwm_log.infof("operator %d", (int) tonemapping.eOperator );*/
				}
				else if ( newColorMgmt.outputEncodingEOTF == EOTF_PQ )
				{
					// PQ -> PQ passthrough (though this does apply gain)
					// TODO: should we manipulate the output static metadata to reflect the gain factor?
					tonemapping.g22_luminance = 1.f;
					// xwm_log.infof("PQ -> PQ");
				}

				buildPQColorimetry( &inputColorimetry, &colorMapping, displayColorimetry );
			}

			// Software backlight dim, only ever != 1 on PQ outputs.
			flGain *= newColorMgmt.flBacklightLutGain;

			calcColorTransform<s_nLutEdgeSize3d>( &g_tmpLut1d, s_nLutSize1d, &g_tmpLut3d, inputColorimetry, inputEOTF,
				outputEncodingColorimetry, newColorMgmt.outputEncodingEOTF,
				displayColorimetry,
				newColorMgmt.outputVirtualWhite, newColorMgmt.chromaticAdaptationMode,
				colorMapping, newColorMgmt.nightmode, tonemapping, pLook, flGain );

			outColorMgmtLuts[nInputEOTF].vScanoutGain = calcScanoutGain( inputEOTF, newColorMgmt.outputEncodingEOTF, newColorMgmt.nightmode );
			outColorMgmtLuts[nInputEOTF].bShaperIdentity = BIsShaperIdentity( inputEOTF, newColorMgmt.outputEncodingEOTF, flGain );

			// Create quantized output luts
			for ( size_t i=0, end = g_tmpLut1d.dataR.size(); i<end; ++i )
			{
				outColorMgmtLuts[nInputEOTF].lut1d[4*i+0] = quantize_lut_value_16bit( g_tmpLut1d.dataR[i] );
				outColorMgmtLuts[nInputEOTF].lut1d[4*i+1] = quantize_lut_value_16bit( g_tmpLut1d.dataG[i] );
				outColorMgmtLuts[nInputEOTF].lut1d[4*i+2] = quantize_lut_value_16bit( g_tmpLut1d.dataB[i] );
				outColorMgmtLuts[nInputEOTF].lut1d[4*i+3] = 0;
			}

			for ( size_t i=0, end = g_tmpLut3d.data.size(); i<end; ++i )
			{
				outColorMgmtLuts[nInputEOTF].lut3d[4*i+0] = quantize_lut_value_16bit( g_tmpLut3d.data[i].r );
				outColorMgmtLuts[nInputEOTF].lut3d[4*i+1] = quantize_lut_value_16bit( g_tmpLut3d.data[i].g );
				outColorMgmtLuts[nInputEOTF].lut3d[4*i+2] = quantize_lut_value_16bit( g_tmpLut3d.data[i].b );
				outColorMgmtLuts[nInputEOTF].lut3d[4*i+3] = 0;
			}
		}

		outColorMgmtLuts[nInputEOTF].bHasLut1D = true;
		outColorMgmtLuts[nInputEOTF].bHasLut3D = true;

		vulkan_update_luts(outColorMgmtLuts[nInputEOTF].vk_lut1d, outColorMgmtLuts[nInputEOTF].vk_lut3d, outColorMgmtLuts[nInputEOTF].lut1d, outColorMgmtLuts[nInputEOTF].lut3d);
	}
}

gamescope::ConVar<bool> cv_tearing_enabled{ "tearing_enabled", false, "Whether or not tearing is enabled." };
int g_nSteamMaxHeight = 0;
bool g_bVRRCapable_CachedValue = false;
bool g_bVRRInUse_CachedValue = false;
bool g_bSupportsHDR_CachedValue = false;
bool g_bForceHDR10OutputDebug = false;
gamescope::ConVar<bool> cv_hdr_enabled{ "hdr_enabled", false, "Whether or not HDR is enabled if it is available." };
gamescope::ConVar<bool> cv_hdr_content_driven{ "hdr_content_driven", false, "Only drive a panel in HDR while an HDR app is running." };
bool g_bHDRItmEnable = false;
int g_nCurrentRefreshRate_CachedValue = 0;

// Follows the panel backlight over sysfs for panels that ignore it in PQ. steamcompmgr thread only.
class CBacklightWatcher final : public gamescope::IWaitable
{
public:
	~CBacklightWatcher()
	{
		if ( m_nFD >= 0 )
			close( m_nFD );
	}

	bool Init()
	{
		// amdgpu registers the panel as amdgpu_bl*, prefer it over firmware shims, lowest name for a stable pick.
		std::string sDevice;
		std::error_code ec;
		for ( const auto &entry : std::filesystem::directory_iterator( "/sys/class/backlight", ec ) )
		{
			std::string sName = entry.path().filename().string();
			bool bPreferred = sName.starts_with( "amdgpu_bl" );
			bool bHavePreferred = sDevice.starts_with( "amdgpu_bl" );
			if ( sDevice.empty() || ( bPreferred && !bHavePreferred ) || ( bPreferred == bHavePreferred && sName < sDevice ) )
				sDevice = sName;
		}

		if ( sDevice.empty() )
			return false;

		std::string sBase = "/sys/class/backlight/" + sDevice;
		int nMaxFD = open( ( sBase + "/max_brightness" ).c_str(), O_RDONLY | O_CLOEXEC );
		m_nMaxBrightness = ReadInt( nMaxFD );
		if ( nMaxFD >= 0 )
			close( nMaxFD );
		if ( m_nMaxBrightness <= 0 )
			return false;

		m_nFD = open( ( sBase + "/actual_brightness" ).c_str(), O_RDONLY | O_CLOEXEC );
		if ( m_nFD < 0 )
			return false;

		m_flFactor = ReadFactor();
		// The first read may have failed and closed the fd.
		if ( m_nFD < 0 )
			return false;

		xwm_log.debugf( "Software backlight: watching %s, max brightness %d", sDevice.c_str(), m_nMaxBrightness );
		return true;
	}

	int GetFD() final { return m_nFD; }
	void OnPollPri() final
	{
		float flFactor = ReadFactor();
		if ( flFactor == m_flFactor )
			return;

		m_flFactor = flFactor;

		gamescope::IBackendConnector *pConn = GetBackend()->GetCurrentConnector();
		if ( pConn && pConn->GetHDRInfo().bSoftwareBacklight )
			hasRepaint = true;
	}

	// Drop the fd instead of the base class abort.
	void OnPollHangUp() final
	{
		Disable();
	}

	float GetFactor() const { return m_flFactor; }

private:
	// Closing also removes the fd from the epoll set, the repaint restores unity gain.
	void Disable()
	{
		if ( m_nFD < 0 )
			return;

		close( m_nFD );
		m_nFD = -1;
		m_flFactor = 1.0f;
		hasRepaint = true;
	}

	static long ReadInt( int nFD )
	{
		if ( nFD < 0 )
			return -1;

		char szBuf[32];
		lseek( nFD, 0, SEEK_SET );
		ssize_t nRead = read( nFD, szBuf, sizeof( szBuf ) - 1 );
		if ( nRead <= 0 )
			return -1;
		szBuf[nRead] = '\0';
		return strtol( szBuf, nullptr, 10 );
	}

	// Reads actual_brightness, which also consumes the pending poll event.
	float ReadFactor()
	{
		long nValue = ReadInt( m_nFD );
		if ( nValue < 0 )
		{
			// A dead node reports EPOLLERR forever, drop it before it spins us.
			Disable();
			return m_flFactor;
		}

		return std::clamp( (float)nValue / (float)m_nMaxBrightness, 0.0f, 1.0f );
	}

	int m_nFD = -1;
	int m_nMaxBrightness = -1;
	float m_flFactor = 1.0f;
};

static CBacklightWatcher g_BacklightWatcher;

static void
update_color_mgmt()
{
	if ( !GetBackend()->GetCurrentConnector() )
		return;

	GetBackend()->GetCurrentConnector()->GetNativeColorimetry(
		g_bOutputHDREnabled,
		&g_ColorMgmt.pending.displayColorimetry, &g_ColorMgmt.pending.displayEOTF,
		&g_ColorMgmt.pending.outputEncodingColorimetry, &g_ColorMgmt.pending.outputEncodingEOTF );

	g_ColorMgmt.pending.flInternalDisplayBrightness =
		GetBackend()->GetCurrentConnector()->GetHDRInfo().uMaxContentLightLevel;

	// Panels that ignore the hardware backlight in PQ get it baked into the LUTs instead, never fully to black.
	g_ColorMgmt.pending.flBacklightLutGain =
		( GetBackend()->GetCurrentConnector()->GetHDRInfo().bSoftwareBacklight && g_ColorMgmt.pending.enabled && g_ColorMgmt.pending.outputEncodingEOTF == EOTF_PQ )
			? std::max( g_BacklightWatcher.GetFactor(), 0.01f ) : 1.0f;

#ifdef COLOR_MGMT_MICROBENCH
	struct timespec t0, t1;
#else
	// check if any part of our color mgmt stack is dirty
	if ( g_ColorMgmt.pending == g_ColorMgmt.current && g_ColorMgmt.serial != 0 )
		return;
#endif

#ifdef COLOR_MGMT_MICROBENCH
	clock_gettime(CLOCK_MONOTONIC_RAW, &t0);
#endif

	if (g_ColorMgmt.pending.enabled)
	{
		create_color_mgmt_luts(g_ColorMgmt.pending, g_ColorMgmtLuts);
	}
	else
	{
		for ( uint32_t i = 0; i < EOTF_Count; i++ )
			g_ColorMgmtLuts[i].reset();
	}

#ifdef COLOR_MGMT_MICROBENCH
	clock_gettime(CLOCK_MONOTONIC_RAW, &t1);
#endif

#ifdef COLOR_MGMT_MICROBENCH
	double delta = (timespec_to_nanos(t1) - timespec_to_nanos(t0)) / 1000000.0;

	static uint32_t iter = 0;
	static const uint32_t iter_count = 120;
	static double accum = 0;

	accum += delta;

	if (iter++ == iter_count)
	{
		printf("update_color_mgmt: %.3fms\n", accum / iter_count);

		iter = 0;
		accum = 0;
	}
#endif

	static uint32_t s_NextColorMgmtSerial = 0;

	g_ColorMgmt.serial = ++s_NextColorMgmtSerial;
	g_ColorMgmt.current = g_ColorMgmt.pending;
}

static void
update_screenshot_color_mgmt()
{
	create_color_mgmt_luts(k_ScreenshotColorMgmt, g_ScreenshotColorMgmtLuts);
	create_color_mgmt_luts(k_ScreenshotColorMgmtHDR, g_ScreenshotColorMgmtLutsHDR);
}

bool set_color_sdr_gamut_wideness( float flVal )
{
	if ( g_ColorMgmt.pending.sdrGamutWideness == flVal )
		return false;

	g_ColorMgmt.pending.sdrGamutWideness = flVal;

	return g_ColorMgmt.pending.enabled;
}

bool set_internal_display_brightness( float flVal )
{
	if ( flVal < 1.f )
	{
		flVal = 500.f;
	}

	if ( g_ColorMgmt.pending.flInternalDisplayBrightness == flVal )
		return false;

	g_ColorMgmt.pending.flInternalDisplayBrightness = flVal;
	g_flInternalDisplayBrightnessNits = flVal;

	return g_ColorMgmt.pending.enabled;
}

bool set_sdr_on_hdr_brightness( float flVal )
{
	if ( flVal < 1.f )
	{
		flVal = 203.f;
	}

	if ( g_ColorMgmt.pending.flSDROnHDRBrightness == flVal )
		return false;

	g_ColorMgmt.pending.flSDROnHDRBrightness = flVal;

	return g_ColorMgmt.pending.enabled;
}

bool set_hdr_input_gain( float flVal )
{
	if ( flVal < 0.f )
	{
		flVal = 1.f;
	}

	if ( g_ColorMgmt.pending.flHDRInputGain == flVal )
		return false;

	g_ColorMgmt.pending.flHDRInputGain = flVal;

	return g_ColorMgmt.pending.enabled;
}

bool set_sdr_input_gain( float flVal )
{
	if ( flVal < 0.f )
	{
		flVal = 1.f;
	}

	if ( g_ColorMgmt.pending.flSDRInputGain == flVal )
		return false;

	g_ColorMgmt.pending.flSDRInputGain = flVal;
	return g_ColorMgmt.pending.enabled;
}

bool set_color_nightmode( const nightmode_t &nightmode )
{
	if ( g_ColorMgmt.pending.nightmode == nightmode )
		return false;

	g_ColorMgmt.pending.nightmode = nightmode;

	return g_ColorMgmt.pending.enabled;
}
bool set_color_mgmt_enabled( bool bEnabled )
{
	if ( g_ColorMgmt.pending.enabled == bEnabled )
		return false;

	g_ColorMgmt.pending.enabled = bEnabled;

	return true;
}

static gamescope::PrivateRc<CVulkanTexture> s_MuraCorrectionImage[gamescope::GAMESCOPE_SCREEN_TYPE_COUNT];
static std::shared_ptr<gamescope::BackendBlob> s_MuraCTMBlob[gamescope::GAMESCOPE_SCREEN_TYPE_COUNT];
static float g_flMuraScale = 1.0f;
static bool g_bMuraCompensationDisabled = false;

bool is_mura_correction_enabled()
{
	if ( !GetBackend()->GetCurrentConnector() )
		return false;

	return s_MuraCorrectionImage[GetBackend()->GetCurrentConnector()->GetScreenType()] != nullptr && !g_bMuraCompensationDisabled;
}

void update_mura_ctm()
{
	s_MuraCTMBlob[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] = nullptr;
	if (s_MuraCorrectionImage[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] == nullptr)
		return;

	static constexpr float kMuraMapScale = 0.0625f;
	static constexpr float kMuraOffset = -127.0f / 255.0f;

	// Mura's influence scales non-linearly with brightness, so we have an additional scale
	// on top of the scale factor for the underlying mura map.
	const float flScale = g_flMuraScale * kMuraMapScale;
	glm::mat3x4 mura_scale_offset = glm::mat3x4
	{
		flScale, 0,       0,       kMuraOffset * flScale,
		0,       flScale, 0,       kMuraOffset * flScale,
		0,       0,       0,       0, // No mura comp for blue channel.
	};
	s_MuraCTMBlob[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] = GetBackend()->CreateBackendBlob( mura_scale_offset );
}

bool g_bMuraDebugFullColor = false;

bool set_mura_overlay( const char *path )
{
	xwm_log.infof("[josh mura correction] Setting mura correction image to: %s", path);
	s_MuraCorrectionImage[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] = nullptr;
	update_mura_ctm();

	std::string red_path = std::string(path) + "_red.png";
	std::string green_path = std::string(path) + "_green.png";

	int red_w, red_h, red_comp;
	unsigned char *red_data = stbi_load(red_path.c_str(), &red_w, &red_h, &red_comp, 1);
	int green_w, green_h, green_comp;
	unsigned char *green_data = stbi_load(green_path.c_str(), &green_w, &green_h, &green_comp, 1);
	if (!red_data || !green_data || red_w != green_w || red_h != green_h || red_comp != green_comp || red_comp != 1 || green_comp != 1)
	{
		xwm_log.infof("[josh mura correction] Couldn't load mura correction image, disabling mura correction.");
		return true;
	}

	int w = red_w;
	int h = red_h;
	unsigned char *data = (unsigned char*)malloc(red_w * red_h * 4);

	for (int y = 0; y < h; y++)
	{
		for (int x = 0; x < w; x++)
		{
			data[(y * w * 4) + (x * 4) + 0] = g_bMuraDebugFullColor ? 255 : red_data[y * w + x];
			data[(y * w * 4) + (x * 4) + 1] = g_bMuraDebugFullColor ? 255 : green_data[y * w + x];
			data[(y * w * 4) + (x * 4) + 2] = 127; // offset of 0.
			data[(y * w * 4) + (x * 4) + 3] = 0;   // Make alpha = 0 so we act as addtive.
		}
	}
	free(red_data);
	free(green_data);

	CVulkanTexture::createFlags texCreateFlags;
	texCreateFlags.bFlippable = true;
	texCreateFlags.bSampled = true;
	s_MuraCorrectionImage[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] = vulkan_create_texture_from_bits(w, h, w, h, DRM_FORMAT_ABGR8888, texCreateFlags, (void*)data);
	free(data);

	xwm_log.infof("[josh mura correction] Loaded new mura correction image!");

	update_mura_ctm();

	return true;
}

bool set_mura_scale(float new_scale)
{
	bool diff = g_flMuraScale != new_scale;
	g_flMuraScale = new_scale;
	update_mura_ctm();
	return diff;
}

bool set_color_3dlut_override(const char *path)
{
	int nLutIndex = EOTF_Gamma22;
	g_ColorMgmt.pending.externalDirtyCtr++;
	g_ColorMgmtLutsOverride[nLutIndex].bHasLut3D = false;

	FILE *f = fopen(path, "rb");
	if (!f) {
		return true;
	}
	defer( fclose(f) );

	fseek(f, 0, SEEK_END);
	long fsize = ftell(f);
	fseek(f, 0, SEEK_SET);

	size_t elems = fsize / sizeof(uint16_t);

	if (elems == 0) {
		return true;
	}

	fread(g_ColorMgmtLutsOverride[nLutIndex].lut3d, elems, sizeof(uint16_t), f);
	g_ColorMgmtLutsOverride[nLutIndex].bHasLut3D = true;

	return true;
}

bool set_color_shaperlut_override(const char *path)
{
	int nLutIndex = EOTF_Gamma22;
	g_ColorMgmt.pending.externalDirtyCtr++;
	g_ColorMgmtLutsOverride[nLutIndex].bHasLut1D = false;

	FILE *f = fopen(path, "rb");
	if (!f) {
		return true;
	}
	defer( fclose(f) );

	fseek(f, 0, SEEK_END);
	long fsize = ftell(f);
	fseek(f, 0, SEEK_SET);

	size_t elems = fsize / sizeof(uint16_t);

	if (elems == 0) {
		return true;
	}

	fread(g_ColorMgmtLutsOverride[nLutIndex].lut1d, elems, sizeof(uint16_t), f);
	g_ColorMgmtLutsOverride[nLutIndex].bHasLut1D = true;

	return true;
}

bool set_color_look_pq(const char *path)
{
	bool bRaisesBlackLevelFloor = false;
	g_ColorMgmtLooks[EOTF_PQ] = LoadCubeLut( path, bRaisesBlackLevelFloor );
	cv_overlay_unmultiplied_alpha = bRaisesBlackLevelFloor;
	g_ColorMgmt.pending.externalDirtyCtr++;
	return true;
}

bool set_color_look_g22(const char *path)
{
	bool bRaisesBlackLevelFloor = false;
	g_ColorMgmtLooks[EOTF_Gamma22] = LoadCubeLut( path, bRaisesBlackLevelFloor );
	cv_overlay_unmultiplied_alpha = bRaisesBlackLevelFloor;
	g_ColorMgmt.pending.externalDirtyCtr++;
	return true;
}

bool g_bColorSliderInUse = false;

template< typename T >
constexpr const T& clamp( const T& x, const T& min, const T& max )
{
    return x < min ? min : max < x ? max : x;
}

extern bool g_bForceRelativeMouse;

std::shared_ptr<CommitDoneList_t> g_steamcompmgr_xdg_done_commits = std::make_shared<CommitDoneList_t>();


static std::mutex s_KeysToCloseMutex;
static std::vector<gamescope::VirtualConnectorKey_t> s_KeysToClose;
void close_virtual_connector_key(gamescope::VirtualConnectorKey_t eKey)
{
	std::unique_lock lock{ s_KeysToCloseMutex };
	s_KeysToClose.push_back( eKey );
}

struct ignore {
	struct ignore	*next;
	unsigned long	sequence;
};

gamescope::CAsyncWaiter<gamescope::Rc<commit_t>> g_ImageWaiter{ "gamescope_img" };

gamescope::CWaiter g_SteamCompMgrWaiter;

static bool win_is_layer_overlay( steamcompmgr_win_t *w )
{
	return w && w->isExternalOverlay && w->type == steamcompmgr_win_type_t::XDG;
}

Window x11_win(steamcompmgr_win_t *w) {
	if (w == nullptr)
		return None;
	if (w->type != steamcompmgr_win_type_t::XWAYLAND)
		return None;
	return w->xwayland().id;
}

static std::atomic<uint64_t> s_ulFocusSerial = 0ul;
void MakeFocusDirty()
{
	s_ulFocusSerial++;
}

static inline uint64_t GetFocusSerial()
{
	return s_ulFocusSerial;
}

bool focus_t::IsDirty()
{
	return ulCurrentFocusSerial != GetFocusSerial();
}

enum HeldCommitTypes_t
{
	HELD_COMMIT_BASE,
	HELD_COMMIT_FADE,

	HELD_COMMIT_COUNT,
};

struct BaseLayerInfo_t
{
	// The window's own transform, which fits the commit's raw texture. The
	// pre-emptively upscaled texture is output sized and needs no transform.
	float windowScale[2] = { 1.0f, 1.0f };
	float windowOffset[2] = {};
	float opacity;
	GamescopeUpscaleFilter filter;
	// The requested upscale settings, to pick the commit's upscaled texture
	// back up. The layer filter above may have been downgraded from these.
	GamescopeUpscaleFilter eUpscaleFilter = GamescopeUpscaleFilter::LINEAR;
	GamescopeUpscaleScaler eUpscaleScaler = GamescopeUpscaleScaler::AUTO;
	// The output size the transform was computed for, so a replay after a mode
	// change recomputes rather than applying a stale mapping.
	uint32_t uOutputWidth = 0;
	uint32_t uOutputHeight = 0;
	AlphaBlendingMode_t eAlphaBlendingMode = ALPHA_BLENDING_MODE_PREMULTIPLIED;
};

struct global_focus_t : public focus_t
{
	steamcompmgr_win_t	  	 		*keyboardFocusWindow;
	steamcompmgr_win_t		  	 		*fadeWindow;
	MouseCursor		*cursor;

	GamescopeUpscaleFilter eUpscaleFilter = GamescopeUpscaleFilter::LINEAR;
	GamescopeUpscaleScaler eUpscaleScaler = GamescopeUpscaleScaler::AUTO;
	int nUpscaleSharpness = 0;
	// Cleanup for the previous pre-emptive upscale, kept a frame behind.
	std::optional<uint64_t> oLastPreemptiveUpscaleSeqNo;
	std::vector<PooledImage_t> UpscaleImages;
	size_t uNextUpscaleImage = 0;

	std::array< gamescope::Rc<commit_t>, HELD_COMMIT_COUNT > HeldCommits;
	std::array< BaseLayerInfo_t, HELD_COMMIT_COUNT > CachedPlanes = {};
	unsigned int uFadeOutStartTime = 0;
	bool bPendingFade = false;
	GamescopeUpscaleFilter eActiveUpscaler = GamescopeUpscaleFilter::LINEAR;
	uint64_t ulBasePlaneCommitID = 0;
	uint32_t uBasePlaneAppID = 0;
	bool bBasePlaneIsFifo = false;
	pid_t nFocusWindowPid = 0;
	std::shared_ptr<std::string> pFocusWindowEngine;
	uint64_t ulNestedCursorSerial = 0;

	gamescope::VirtualConnectorKey_t ulVirtualFocusKey = 0;
	std::shared_ptr<gamescope::IBackendConnector> pVirtualConnector;

	gamescope::INestedHints *GetNestedHints()
	{
		gamescope::IBackendConnector *pConnector = this->pVirtualConnector.get();
		if ( !pConnector )
			pConnector = GetBackend()->GetCurrentConnector();

		if ( pConnector )
		{
			return pConnector->GetNestedHints();
		}

		return nullptr;
	}
};

std::unordered_map<gamescope::VirtualConnectorKey_t, global_focus_t> g_VirtualConnectorFocuses;
global_focus_t *GetCurrentFocus()
{
	uint64_t ulKey = GetBackend()->GetCurrentConnector() ? GetBackend()->GetCurrentConnector()->GetVirtualConnectorKey() : 0;

	auto iter = g_VirtualConnectorFocuses.find( ulKey );
	if ( iter != g_VirtualConnectorFocuses.end() )
		return &iter->second;

	return nullptr;
}

global_focus_t *GetCurrentMouseFocus()
{
	uint64_t ulKey = GetBackend()->GetCurrentMouseConnector() ? GetBackend()->GetCurrentMouseConnector()->GetVirtualConnectorKey() : 0;

	auto iter = g_VirtualConnectorFocuses.find( ulKey );
	if ( iter != g_VirtualConnectorFocuses.end() )
		return &iter->second;

	return GetCurrentFocus();
}

// The focus whose focusWindow is w, ignoring the other window roles.
// Guards w because a null one would match any focus without a window.
global_focus_t *GetFocusForWindow( steamcompmgr_win_t *w )
{
	if ( !w )
		return nullptr;

	for ( auto &iter : g_VirtualConnectorFocuses )
	{
		if ( iter.second.focusWindow == w )
			return &iter.second;
	}

	return nullptr;
}

uint32_t		currentOutputWidth, currentOutputHeight;
int 			currentOutputRefresh;
uint32_t		currentOutputRotation = 0;
bool			currentHDROutput = false;
bool			currentHDRCapable = false;
bool			currentHDRForce = false;

std::vector< uint32_t > vecFocuscontrolAppIDs;

bool			gameFocused;

unsigned int 	gamesRunningCount;

float			overscanScaleRatio = 1.0;
float			zoomScaleRatio = 1.0;
float			globalScaleRatio = 1.0f;

float			focusedWindowScaleX = 1.0f;
float			focusedWindowScaleY = 1.0f;
float			focusedWindowOffsetX = 0.0f;
float			focusedWindowOffsetY = 0.0f;

uint32_t		inputCounter;
uint32_t		lastPublishedInputCounter;

std::atomic<bool> hasRepaint = false;
bool			hasRepaintNonBasePlane = false;
std::atomic<bool> hasCursorRepaint = false;

bool			g_bUpdateForwardedVROverlays = false;

static gamescope::ConCommand cc_debug_force_repaint( "debug_force_repaint", "Force a repaint",
[]( std::span<std::string_view> args )
{
	hasRepaint = true;
});

// The main loop dumps this on the steamcompmgr thread, which owns the
// focus state and the X connections.
static std::atomic<bool> g_bPendingFocusInfo = { false };

static gamescope::ConCommand cc_focus_info( "focus_info", "Dump debug info about the focus state",
[]( std::span<std::string_view> args )
{
	g_bPendingFocusInfo = true;
});

// The upscale globals belong to the steamcompmgr thread, the main loop applies these.
static std::atomic<int32_t> g_nPendingUpscaleFilter = { -1 };
static std::atomic<int32_t> g_nPendingUpscaleSharpness = { -1 };

static gamescope::ConCommand cc_scaling_filter( "scaling_filter", "Set the scaling filter (linear, nearest, fsr, nis, pixel, sgsr)",
[]( std::span<std::string_view> args )
{
	if ( args.size() < 2 )
	{
		console_log.errorf( "Usage: scaling_filter <filter>" );
		return;
	}

	std::optional<GamescopeUpscaleFilter> oFilter = ParseUpscaleFilter( args[1] );
	if ( !oFilter )
	{
		console_log.errorf( "Unknown scaling filter '%.*s'", (int)args[1].size(), args[1].data() );
		return;
	}

	g_nPendingUpscaleFilter = int32_t( *oFilter );
});

static gamescope::ConCommand cc_scaling_sharpness( "scaling_sharpness", "Set the scaling sharpness (0 to 20)",
[]( std::span<std::string_view> args )
{
	if ( args.size() < 2 )
	{
		console_log.errorf( "Usage: scaling_sharpness <0 to 20>" );
		return;
	}

	std::optional<int32_t> onSharpness = gamescope::Parse<int32_t>( args[1] );
	if ( !onSharpness )
	{
		console_log.errorf( "Failed to parse sharpness." );
		return;
	}

	g_nPendingUpscaleSharpness = clamp( *onSharpness, 0, 20 );
});

static void ApplyPendingUpscaleSettings()
{
	int32_t nSharpness = g_nPendingUpscaleSharpness.exchange( -1 );
	if ( nSharpness >= 0 )
		g_upscaleFilterSharpness = nSharpness;

	int32_t nFilter = g_nPendingUpscaleFilter.exchange( -1 );
	if ( nFilter >= 0 )
		g_wantedUpscaleFilter = GamescopeUpscaleFilter( nFilter );

	if ( nSharpness >= 0 || nFilter >= 0 )
		hasRepaint = true;
}

unsigned long	damageSequence = 0;

uint64_t		cursorHideTime = 10'000ul * 1'000'000ul;

bool			gotXError = false;

unsigned int 	g_FadeOutDuration = 0;

extern float g_flMaxWindowScale;

bool			synchronize;

std::mutex g_SteamCompMgrXWaylandServerMutex;

gamescope::VBlankTime g_SteamCompMgrVBlankTime = {};

uint64_t g_uCurrentBasePlaneCommitID = 0;
uint32_t g_uCurrentBasePlaneAppID = 0;
bool g_bCurrentBasePlaneIsFifo = false;

static int g_nSteamCompMgrTargetFPS = 0;
// Limit requested with --framerate-limit. Used whenever no refresh cycle override sets the FPS cap.
static int g_nSteamCompMgrBaseTargetFPS = 0;
static uint64_t g_uDynamicRefreshEqualityTime = 0;
static int g_nDynamicRefreshRate[gamescope::GAMESCOPE_SCREEN_TYPE_COUNT] = { 0, 0 };
// Delay to stop modes flickering back and forth.
static const uint64_t g_uDynamicRefreshDelay = 600'000'000; // 600ms

static int g_nCombinedAppRefreshCycleOverride[gamescope::GAMESCOPE_SCREEN_TYPE_COUNT] = { 0, 0 };
bool g_nCombinedAppRefreshCycleChangeRefresh[gamescope::GAMESCOPE_SCREEN_TYPE_COUNT] = { true, true };
bool g_nCombinedAppRefreshCycleChangeFPS[gamescope::GAMESCOPE_SCREEN_TYPE_COUNT] = { true, true };

static void _update_app_target_refresh_cycle()
{
	if ( !GetBackend()->GetCurrentConnector() )
		return;

	gamescope::GamescopeScreenType type = GetBackend()->GetCurrentConnector()->GetScreenType();

	int target_fps = g_nCombinedAppRefreshCycleOverride[type];

	g_nDynamicRefreshRate[ type ] = 0;
	g_nSteamCompMgrTargetFPS = g_nSteamCompMgrBaseTargetFPS;

	if ( !target_fps )
	{
		return;
	}

	if ( g_nCombinedAppRefreshCycleChangeFPS[ type ] )
	{
		g_nSteamCompMgrTargetFPS = target_fps;
	}

	if ( g_nCombinedAppRefreshCycleChangeRefresh[ type ] )
	{
		auto rates = GetBackend()->GetCurrentConnector()->GetValidDynamicRefreshRates();

		// Find highest mode to do refresh doubling with.
		for ( auto rate = rates.rbegin(); rate != rates.rend(); rate++ )
		{
			if (*rate % target_fps == 0)
			{
				g_nDynamicRefreshRate[ type ] = *rate;
				return;
			}
		}
	}
}

static void update_app_target_refresh_cycle()
{
	int nPrevFPSLimit = g_nSteamCompMgrTargetFPS;
	_update_app_target_refresh_cycle();
	if ( !!g_nSteamCompMgrTargetFPS != !!nPrevFPSLimit )
		update_runtime_info();
}

void steamcompmgr_set_app_refresh_cycle_override( gamescope::GamescopeScreenType type, int override_fps, bool change_refresh, bool change_fps_cap )
{
	g_nCombinedAppRefreshCycleOverride[ type ] = override_fps;
	g_nCombinedAppRefreshCycleChangeRefresh[ type ] = change_refresh;
	g_nCombinedAppRefreshCycleChangeFPS[ type ] = change_fps_cap;
	update_app_target_refresh_cycle();
}

gamescope::ConCommand cc_debug_set_fps_limit( "debug_set_fps_limit", "Set refresh cycle (debug)",
[](std::span<std::string_view> svArgs)
{
	if ( svArgs.size() < 2 )
		return;

	// TODO: Expose all facets as args.
	std::optional<int32_t> onFps = gamescope::Parse<int32_t>( svArgs[1] );
	if ( !onFps )
	{
		console_log.errorf( "Failed to parse FPS." );
		return;
	}

	int32_t nFps = *onFps;

	steamcompmgr_set_app_refresh_cycle_override( GetBackend()->GetScreenType(), nFps, true, true );
});

static int g_nRuntimeInfoFd = -1;

// The shader upscaler that produced the base layer, LINEAR when none did.
GamescopeUpscaleFilter g_eActiveUpscaler = GamescopeUpscaleFilter::LINEAR;
GamescopeUpscaleFilter g_eWantedUpscaler = GamescopeUpscaleFilter::LINEAR;
int g_nActiveUpscaleSharpness = 0;

BlurMode g_BlurMode = BLUR_MODE_OFF;
BlurMode g_BlurModeOld = BLUR_MODE_OFF;
unsigned int g_BlurFadeDuration = 0;
int g_BlurRadius = 5;
unsigned int g_BlurFadeStartTime = 0;

pid_t focusWindow_pid, sdFocusWindow_pid;
std::atomic<std::shared_ptr<std::string>> focusWindow_engine = nullptr;

focus_t g_steamcompmgr_xdg_focus;
std::vector<std::shared_ptr<steamcompmgr_win_t>> g_steamcompmgr_xdg_wins;

static bool
window_is_steam( steamcompmgr_win_t *w )
{
	return w && ( w->isSteamLegacyBigPicture || w->appID == 769 );
}

static bool
window_is_vr_scene_app( steamcompmgr_win_t *w )
{
	return w && w->appID && w->appID == g_unCurrentVRSceneAppId.load( std::memory_order_relaxed );
}

// Windows the limiter never covers. The streaming client video window
// carries the remote game, so the cap still applies to it.
static bool
window_is_limiter_exempt( steamcompmgr_win_t *w )
{
	if ( !w )
		return true;

	if ( w->isSteamStreamingClientVideo )
		return false;

	// Under -vrgamepadui the Steam UI panels carry a VR overlay target instead of the Steam appid.
	return window_is_steam( w ) || w->oulTargetVROverlay.has_value() ||
		w->isOverlay || w->isExternalOverlay || window_is_vr_scene_app( w );
}

gamescope::ConVar<bool> cv_limiter_vr_exempt( "limiter_vr_exempt", true, "Exempt VR app windows from the fps limiter during VR sessions." );

// Poller thread <-> steamcompmgr shared state. Leaked so shutdown never
// races the detached thread.
struct VRSessionPollState_t
{
	std::mutex mutex;
	bool bEnabled = false;
	bool bLimiterActive = false;
	std::vector<pid_t> vecWantPids;
	bool bSessionActive = false;
	std::unordered_set<pid_t> setVRClientPids;
};
static VRSessionPollState_t *s_pVRSessionPollState = nullptr;

// Only touched by the steamcompmgr thread, or by the Wayland thread while that waits on it.
static bool s_bVRSessionActive = false;
static std::unordered_set<pid_t> s_setVRClientPids;

// The probes block on /proc, so they live on their own thread. A VR
// session is "a vrserver process exists".
static void
vr_session_poll_thread( VRSessionPollState_t *pState )
{
	pthread_setname_np( pthread_self(), "gamescope-vrmon" );

	struct VRClientEntry_t
	{
		bool bMapped = false;
		uint64_t ulLastCheckTime = 0;
	};
	std::unordered_map<pid_t, VRClientEntry_t> cache;
	bool bSessionActive = false;
	uint64_t ulLastSessionCheckTime = 0;

	bool bEnabled = true;

	for ( ;; )
	{
		std::this_thread::sleep_for( std::chrono::seconds( bEnabled ? 1 : 5 ) );

		bool bLimiterActive;
		std::vector<pid_t> vecWantPids;
		{
			std::scoped_lock lock{ pState->mutex };
			bEnabled = pState->bEnabled;
			bLimiterActive = pState->bLimiterActive;
			vecWantPids = pState->vecWantPids;
		}

		// No candidate windows makes the session state unobservable, skip scanning.
		if ( !bEnabled || vecWantPids.empty() )
		{
			bSessionActive = false;
			ulLastSessionCheckTime = 0;
			cache.clear();
		}
		else
		{
			uint64_t now = get_time_in_nanos();

			// Back off when nothing needs a prompt answer.
			uint64_t ulSessionRecheckInterval = ( bSessionActive || bLimiterActive )
				? 5'000'000'000ul
				: 30'000'000'000ul;
			if ( !ulLastSessionCheckTime || now - ulLastSessionCheckTime >= ulSessionRecheckInterval )
			{
				ulLastSessionCheckTime = now;
				bSessionActive = gamescope::Process::IsProcessRunning( "vrserver" );
			}

			if ( bSessionActive )
			{
				// Re-validates in both directions, vrclient can unload.
				static constexpr uint64_t k_ulVRClientRecheckInterval = 2'000'000'000ul;
				for ( pid_t pid : vecWantPids )
				{
					VRClientEntry_t &entry = cache[ pid ];
					if ( !entry.ulLastCheckTime || now - entry.ulLastCheckTime >= k_ulVRClientRecheckInterval )
					{
						entry.ulLastCheckTime = now;
						entry.bMapped = gamescope::ProcessHasVRClientMapped( pid );
					}
				}

				std::erase_if( cache, [&]( const auto &entry )
				{
					return std::find( vecWantPids.begin(), vecWantPids.end(), entry.first ) == vecWantPids.end();
				});
			}
			else
			{
				cache.clear();
			}
		}

		std::unordered_set<pid_t> setVRClientPids;
		for ( const auto &entry : cache )
		{
			if ( entry.second.bMapped )
				setVRClientPids.insert( entry.first );
		}

		std::scoped_lock lock{ pState->mutex };
		pState->bSessionActive = bSessionActive;
		if ( pState->setVRClientPids != setVRClientPids )
			pState->setVRClientPids = std::move( setVRClientPids );
	}
}

// Hands the poller the pids worth probing and mirrors its results.
static void
steamcompmgr_update_vr_session_state()
{
	if ( GetBackend()->UsesVirtualConnectors() )
		return;

	if ( !s_pVRSessionPollState )
	{
		s_pVRSessionPollState = new VRSessionPollState_t;
		std::thread( vr_session_poll_thread, s_pVRSessionPollState ).detach();
	}

	static std::vector<pid_t> vecWantPids;
	vecWantPids.clear();
	gamescope_xwayland_server_t *server = NULL;
	for ( size_t i = 0; ( server = wlserver_get_xwayland_server( i ) ); i++ )
	{
		for ( steamcompmgr_win_t *w = server->ctx->list; w; w = w->xwayland().next )
		{
			if ( w->pid <= 0 || window_is_limiter_exempt( w ) )
				continue;

			if ( std::find( vecWantPids.begin(), vecWantPids.end(), w->pid ) == vecWantPids.end() )
				vecWantPids.push_back( w->pid );
		}
	}

	std::scoped_lock lock{ s_pVRSessionPollState->mutex };
	s_pVRSessionPollState->bEnabled = cv_limiter_vr_exempt;
	s_pVRSessionPollState->bLimiterActive = g_nSteamCompMgrTargetFPS != 0;
	s_pVRSessionPollState->vecWantPids = vecWantPids;
	s_bVRSessionActive = s_pVRSessionPollState->bSessionActive;
	if ( s_setVRClientPids != s_pVRSessionPollState->setVRClientPids )
		s_setVRClientPids = s_pVRSessionPollState->setVRClientPids;
}

// Limiting a VR app's flat companion presents throttles its VR render loop.
// Residual: a flat game that probed for VR keeps vrclient mapped and slips
// the limiter while a session runs.
static bool
window_is_vr_app( steamcompmgr_win_t *w )
{
	return window_is_vr_scene_app( w ) ||
		( w && cv_limiter_vr_exempt && s_bVRSessionActive && s_setVRClientPids.count( w->pid ) > 0 );
}

bool g_bChangeDynamicRefreshBasedOnGameOpenRatherThanActive = false;

bool steamcompmgr_window_should_limit_fps( steamcompmgr_win_t *w )
{
	return !window_is_limiter_exempt( w ) && !window_is_vr_app( w );
}

static bool
steamcompmgr_user_has_any_game_open()
{
	gamescope_xwayland_server_t *server = NULL;
	for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
	{
		if (!server->ctx)
			continue;

		if (steamcompmgr_window_should_limit_fps( server->ctx->focus.focusWindow ))
			return true;
	}

	return false;
}

bool steamcompmgr_window_should_refresh_switch( steamcompmgr_win_t *w )
{
	if ( GetBackend()->GetCurrentConnector() && GetBackend()->GetCurrentConnector()->IsVRRActive() )
		return false;

	if ( g_bChangeDynamicRefreshBasedOnGameOpenRatherThanActive )
		return steamcompmgr_user_has_any_game_open();

	return steamcompmgr_window_should_limit_fps( w );
}


/* opacity property name; sometime soon I'll write up an EWMH spec for it */
#define OPACITY_PROP		"_NET_WM_WINDOW_OPACITY"
#define GAME_PROP			"STEAM_GAME"
#define STEAM_PROP			"STEAM_BIGPICTURE"
#define OVERLAY_PROP		"STEAM_OVERLAY"
#define EXTERNAL_OVERLAY_PROP		"GAMESCOPE_EXTERNAL_OVERLAY"
#define MANGOAPP_MSG_TYPE_PROP		"GAMESCOPE_MANGOAPP_MSG_TYPE"
#define GAMES_RUNNING_PROP 	"STEAM_GAMES_RUNNING"
#define SCREEN_SCALE_PROP	"STEAM_SCREEN_SCALE"
#define SCREEN_MAGNIFICATION_PROP	"STEAM_SCREEN_MAGNIFICATION"

#define TRANSLUCENT	0x00000000
#define OPAQUE		0xffffffff

#define ICCCM_WITHDRAWN_STATE 0
#define ICCCM_NORMAL_STATE 1
#define ICCCM_ICONIC_STATE 3

#define NET_WM_STATE_REMOVE 0
#define NET_WM_STATE_ADD 1
#define NET_WM_STATE_TOGGLE 2

#define SYSTEM_TRAY_REQUEST_DOCK 0
#define SYSTEM_TRAY_BEGIN_MESSAGE 1
#define SYSTEM_TRAY_CANCEL_MESSAGE 2

#define			FRAME_RATE_SAMPLING_PERIOD 160

unsigned int	frameCounter;
unsigned int	lastSampledFrameTime;
float			currentFrameRate;

static bool		debugFocus = false;
static bool		drawDebugInfo = false;
static bool		debugEvents = false;
extern bool		steamMode;

gamescope::ConVar<bool> cv_composite_force{ "composite_force", false, "Force composition always, never use scanout" };
static bool		useXRes = true;

namespace gamescope
{
	CScreenshotManager &CScreenshotManager::Get()
	{
		static CScreenshotManager s_Instance;
		return s_Instance;
	}

	static ConCommand cc_screenshot( "screenshot", "Take a screenshot to a given path.",
	[]( std::span<std::string_view> args )
	{
		std::string_view szPath = "/tmp/gamescope.png";
		if ( args.size() > 1 )
			szPath = args[1];

		gamescope_control_screenshot_type eScreenshotType = GAMESCOPE_CONTROL_SCREENSHOT_TYPE_BASE_PLANE_ONLY;
		if ( args.size() > 2 )
		{
			std::optional<uint32_t> oType = Parse<uint32_t>( args[2] );
			if ( oType )
				eScreenshotType = static_cast<gamescope_control_screenshot_type>( *oType );
		}

		gamescope::CScreenshotManager::Get().TakeScreenshot( gamescope::GamescopeScreenshotInfo
		{
			.szScreenshotPath      = std::string( szPath ),
			.eScreenshotType       = eScreenshotType,
			.uScreenshotFlags      = 0,
			.bX11PropertyRequested = false,
		} );
	});
}


static std::atomic<bool> g_bForceRepaint{false};

extern int g_nCursorScaleHeight;

// poor man's semaphore
class sem
{
public:
	void wait( void )
	{
		std::unique_lock<std::mutex> lock(mtx);

		while(count == 0){
			cv.wait(lock);
		}
		count--;
	}

	void signal( void )
	{
		std::unique_lock<std::mutex> lock(mtx);
		count++;
		cv.notify_one();
	}

private:
	std::mutex mtx;
	std::condition_variable cv;
	int count = 0;
};

sem statsThreadSem;
std::mutex statsEventQueueLock;
std::vector< std::string > statsEventQueue;

std::string statsThreadPath;
int			statsPipeFD = -1;

bool statsThreadRun;

void statsThreadMain( void )
{
	pthread_setname_np( pthread_self(), "gamescope-stats" );
	signal(SIGPIPE, SIG_IGN);

	while ( statsPipeFD == -1 )
	{
		statsPipeFD = open( statsThreadPath.c_str(), O_WRONLY | O_CLOEXEC );

		if ( statsPipeFD == -1 )
		{
			sleep( 10 );
		}
	}

wait:
	statsThreadSem.wait();

	if ( statsThreadRun == false )
	{
		return;
	}

	std::string event;

retry:
	{
		std::unique_lock< std::mutex > lock( statsEventQueueLock );

		if( statsEventQueue.empty() )
		{
			goto wait;
		}

		event = statsEventQueue[ 0 ];
		statsEventQueue.erase( statsEventQueue.begin() );
	}

	dprintf( statsPipeFD, "%s", event.c_str() );

	goto retry;
}

static inline void stats_printf( const char* format, ...)
{
	static char buffer[256];
	static std::string eventstr;

	va_list args;
	va_start(args, format);
	vsprintf(buffer,format, args);
	va_end(args);

	eventstr = buffer;

	{
		{
			std::unique_lock< std::mutex > lock( statsEventQueueLock );

			if( statsEventQueue.size() > 50 )
			{
				// overflow, drop event
				return;
			}

			statsEventQueue.push_back( eventstr );

			statsThreadSem.signal();
		}
	}
}

uint64_t get_time_in_nanos()
{
	timespec ts;
	// Kernel reports page flips with CLOCK_MONOTONIC.
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return timespec_to_nanos(ts);
}

void sleep_for_nanos(uint64_t nanos)
{
	timespec ts = nanos_to_timespec( nanos );
	nanosleep(&ts, nullptr);
}

void sleep_until_nanos(uint64_t nanos)
{
	uint64_t now = get_time_in_nanos();
	if (now >= nanos)
		return;
	sleep_for_nanos(nanos - now);
}

unsigned int
get_time_in_milliseconds(void)
{
	return (unsigned int)(get_time_in_nanos() / 1'000'000ul);
}

static void
handle_wl_surface_id(xwayland_ctx_t *ctx, steamcompmgr_win_t *w, uint32_t surfaceID);

bool xwayland_ctx_t::HasQueuedEvents()
{
	// If mode is QueuedAlready, XEventsQueued() returns the number of
	// events already in the event queue (and never performs a system call).
	return XEventsQueued( dpy, QueuedAlready ) != 0;
}

static steamcompmgr_win_t *
find_win(xwayland_ctx_t *ctx, Window id, bool find_children = true)
{
	steamcompmgr_win_t	*w;

	if (id == None || id == PointerRoot)
	{
		return NULL;
	}

	for (w = ctx->list; w; w = w->xwayland().next)
	{
		if (w->xwayland().id == id)
		{
			return w;
		}
	}

	if ( !find_children )
		return nullptr;

	// Didn't find, must be a children somewhere; try again with parent.
	Window root = None;
	Window parent = None;
	Window *children = NULL;
	unsigned int childrenCount;
	XQueryTree(ctx->dpy, id, &root, &parent, &children, &childrenCount);
	if (children)
		XFree(children);

	if (root == parent || parent == None)
	{
		return NULL;
	}

	return find_win(ctx, parent);
}

static steamcompmgr_win_t * find_win( xwayland_ctx_t *ctx, struct wlr_surface *surf )
{
	steamcompmgr_win_t	*w = nullptr;

	for (w = ctx->list; w; w = w->xwayland().next)
	{
		if ( w->xwayland().surface.main_surface == surf )
			return w;

		if ( w->xwayland().surface.override_surface == surf )
			return w;
	}

	return nullptr;
}

static gamescope::CBufferMemoizer s_BufferMemos;

// This really needs cleanup, this function is so silly...
static gamescope::Rc<commit_t>
import_commit (
	steamcompmgr_win_t *w,
	struct wlr_surface *surf,
	struct wlr_buffer *buf,
	bool async,
	std::shared_ptr<wlserver_vk_swapchain_feedback> swapchain_feedback,
	std::vector<wlserver_presentation_feedback_ref> presentation_feedbacks,
	gamescope::PresentTiming present_timing,
	bool fifo )
{
	gamescope::Rc<commit_t> commit = new commit_t;

	commit->win_seq = w->seq;
	commit->surf = surf;
	commit->buf = buf;
	commit->async = async;
	commit->fifo = fifo;
	commit->is_steam = window_is_steam( w );
	commit->appID = w->appID;
	commit->presentation_feedbacks = std::move(presentation_feedbacks);
	if (swapchain_feedback)
		commit->feedback = *swapchain_feedback;
	commit->present_timing = std::move( present_timing );
	if (window_is_vr_scene_app( w )) {
		commit->async = true;
		commit->fifo = false;
	} else if (window_is_vr_app( w )) {
		// Heuristic match keeps vblank-aligned flips, no async tearing.
		commit->fifo = false;
	}

	if ( gamescope::PrivateRc<CVulkanTexture> pTexture = s_BufferMemos.LookupVulkanTexture( buf ) )
	{
		// Going from PrivateRc -> Rc now.
		commit->vulkanTex = pTexture;
		return commit;
	}

	struct wlr_dmabuf_attributes dmabuf = {0};
	gamescope::PrivateRc<gamescope::IBackendFb> pBackendFb;
	if ( wlr_buffer_get_dmabuf( buf, &dmabuf ) )
	{
		pBackendFb = GetBackend()->ImportDmabufToBackend( &dmabuf );
	}

	gamescope::PrivateRc<CVulkanTexture> pOwnedTexture = vulkan_create_texture_from_wlr_buffer( buf, std::move( pBackendFb ) );

	if ( pOwnedTexture == nullptr ) {
		// Failed to create Vulkan texture from Wayland buffer for some reason.
		return nullptr;
	}

	commit->vulkanTex = pOwnedTexture;

	s_BufferMemos.MemoizeBuffer( buf, std::move( pOwnedTexture ) );

	return commit;
}

static int32_t
window_last_done_commit_index( steamcompmgr_win_t *w )
{
	int32_t lastCommit = -1;
	for ( uint32_t i = 0; i < w->commit_queue.size(); i++ )
	{
		if ( w->commit_queue[ i ]->done )
		{
			lastCommit = i;
		}
	}

	return lastCommit;
}

static bool
window_has_commits( steamcompmgr_win_t *w )
{
	return window_last_done_commit_index( w ) != -1;
}

static void
get_window_last_done_commit( steamcompmgr_win_t *w, gamescope::Rc<commit_t> &commit )
{
	int32_t lastCommit = window_last_done_commit_index( w );

	if ( lastCommit == -1 )
	{
		return;
	}

	if ( commit != w->commit_queue[ lastCommit ] )
		commit = w->commit_queue[ lastCommit ];
}

static commit_t*
get_window_last_done_commit_peek( steamcompmgr_win_t *w )
{
	int32_t lastCommit = window_last_done_commit_index( w );

	if ( lastCommit == -1 )
	{
		return nullptr;
	}

	return w->commit_queue[ lastCommit ].get();
}

static int64_t
window_last_done_commit_id( steamcompmgr_win_t *w )
{
	if ( !w )
		return 0;

	commit_t *pCommit = get_window_last_done_commit_peek( w );
	if ( !pCommit )
		return 0;

	return pCommit->commitID;
}

static bool
external_overlay_ready( steamcompmgr_win_t *w )
{
	return w->opacity && window_has_commits( w );
}

// For Steam, etc.
static bool
window_wants_no_focus_when_mouse_hidden( steamcompmgr_win_t *w )
{
	return window_is_steam( w );
}

static bool
window_is_fullscreen( steamcompmgr_win_t *w )
{
	return w && ( window_is_steam( w ) || w->isFullscreen );
}

void calc_scale_factor_scaler(GamescopeUpscaleScaler eScaler, float &out_scale_x, float &out_scale_y, float sourceWidth, float sourceHeight)
{
	float XOutputRatio = currentOutputWidth / (float)g_nNestedWidth;
	float YOutputRatio = currentOutputHeight / (float)g_nNestedHeight;
	float outputScaleRatio = std::min(XOutputRatio, YOutputRatio);

	float XRatio = (float)g_nNestedWidth / sourceWidth;
	float YRatio = (float)g_nNestedHeight / sourceHeight;

	if (eScaler == GamescopeUpscaleScaler::STRETCH)
	{
		out_scale_x = XRatio * XOutputRatio;
		out_scale_y = YRatio * YOutputRatio;
		return;
	}

	if (eScaler != GamescopeUpscaleScaler::FILL)
	{
		out_scale_x = std::min(XRatio, YRatio);
		out_scale_y = std::min(XRatio, YRatio);
	}
	else
	{
		out_scale_x = std::max(XRatio, YRatio);
		out_scale_y = std::max(XRatio, YRatio);
	}

	if (eScaler == GamescopeUpscaleScaler::AUTO)
	{
		out_scale_x = std::min(g_flMaxWindowScale, out_scale_x);
		out_scale_y = std::min(g_flMaxWindowScale, out_scale_y);
	}

	out_scale_x *= outputScaleRatio;
	out_scale_y *= outputScaleRatio;

	if (eScaler == GamescopeUpscaleScaler::INTEGER)
	{
		if (out_scale_x > 1.0f)
		{
			// x == y here always.
			out_scale_x = out_scale_y = floor(out_scale_x);
		}
	}
}

void calc_scale_factor(GamescopeUpscaleScaler eScaler, float &out_scale_x, float &out_scale_y, float sourceWidth, float sourceHeight)
{
	calc_scale_factor_scaler(eScaler, out_scale_x, out_scale_y, sourceWidth, sourceHeight);

	out_scale_x *= globalScaleRatio;
	out_scale_y *= globalScaleRatio;
}

/**
 * Constructor for a cursor. It is hidden in the beginning (normally until moved by user).
 */
MouseCursor::MouseCursor(xwayland_ctx_t *ctx)
	: m_texture(nullptr)
	, m_dirty(true)
	, m_imageEmpty(false)
	, m_ctx(ctx)
{
	updateCursorFeedback( true );
}

void MouseCursor::UpdatePosition()
{
	wlserver_emit_and_wait( [&]
	{
		struct wlr_pointer_constraint_v1 *pConstraint = wlserver.GetCursorConstraint();
		m_bConstrained = !!pConstraint;
		if ( pConstraint && pConstraint->current.cursor_hint.enabled )
		{
			m_x = pConstraint->current.cursor_hint.x;
			m_y = pConstraint->current.cursor_hint.y;
		}
		else
		{
			m_x = wlserver.mouse_surface_cursorx;
			m_y = wlserver.mouse_surface_cursory;
		}
	} );
}

void MouseCursor::checkSuspension()
{
	getTexture();

	if ( ShouldDrawCursor() )
	{
		const bool suspended = int64_t( get_time_in_nanos() ) - int64_t( wlserver.ulLastMovedCursorTime ) > int64_t( cursorHideTime );
		if (!wlserver.bCursorHidden && suspended) {
			wlserver.bCursorHidden = true;

			steamcompmgr_win_t *window = m_ctx->focus.inputFocusWindow;
			// Rearm warp count
			if (window)
			{
				// Move the cursor to the bottom right corner, just off screen if we can
				// if the window (ie. Steam) doesn't want hover/focus events.
				if ( window_wants_no_focus_when_mouse_hidden(window) )
				{
					wlserver_emit_and_wait( [&]
					{
						wlserver_fake_mouse_pos( window->GetGeometry().nWidth - 1, window->GetGeometry().nHeight - 1 );
						wlserver_mousehide();
					} );
				}
			}

			// We're hiding the cursor, force redraw if we were showing it
			if (window && !m_imageEmpty ) {
				hasCursorRepaint = true;
				nudge_steamcompmgr();
			}
		}
	}
	else
	{
		wlserver.bCursorHidden = false;
	}

	wlserver.bCursorHasImage = !m_imageEmpty;

	updateCursorFeedback();
}

void MouseCursor::setDirty()
{
	// We can't prove it's empty until checking again
	m_imageEmpty = false;
	m_dirty = true;
}

bool MouseCursor::setCursorImage(char *data, int w, int h, int hx, int hy)
{
	XRenderPictFormat *pictformat;
	Picture picture;
	XImage* ximage;
	Pixmap pixmap;
	Cursor cursor;
	GC gc;

	if (!(ximage = XCreateImage(
		m_ctx->dpy,
		DefaultVisual(m_ctx->dpy, DefaultScreen(m_ctx->dpy)),
		32, ZPixmap,
		0,
		data,
		w, h,
		32, 0)))
	{
		xwm_log.errorf("Failed to make ximage for cursor");
		goto error_image;
	}

	if (!(pixmap = XCreatePixmap(m_ctx->dpy, DefaultRootWindow(m_ctx->dpy), w, h, 32)))
	{
		xwm_log.errorf("Failed to make pixmap for cursor");
		goto error_pixmap;
	}

	if (!(gc = XCreateGC(m_ctx->dpy, pixmap, 0, NULL)))
	{
		xwm_log.errorf("Failed to make gc for cursor");
		goto error_gc;
	}

	XPutImage(m_ctx->dpy, pixmap, gc, ximage, 0, 0, 0, 0, w, h);

	if (!(pictformat = XRenderFindStandardFormat(m_ctx->dpy, PictStandardARGB32)))
	{
		xwm_log.errorf("Failed to create pictformat for cursor");
		goto error_pictformat;
	}

	if (!(picture = XRenderCreatePicture(m_ctx->dpy, pixmap, pictformat, 0, NULL)))
	{
		xwm_log.errorf("Failed to create picture for cursor");
		goto error_picture;
	}

	if (!(cursor = XRenderCreateCursor(m_ctx->dpy, picture, hx, hy)))
	{
		xwm_log.errorf("Failed to create cursor");
		goto error_cursor;
	}

	XDefineCursor(m_ctx->dpy, DefaultRootWindow(m_ctx->dpy), cursor);
	XFlush(m_ctx->dpy);
	setDirty();
	return true;

error_cursor:
	XRenderFreePicture(m_ctx->dpy, picture);
error_picture:
error_pictformat:
	XFreeGC(m_ctx->dpy, gc);
error_gc:
	XFreePixmap(m_ctx->dpy, pixmap);
error_pixmap:
	// XDestroyImage frees the data.
	XDestroyImage(ximage);
error_image:
	return false;
}

bool MouseCursor::setCursorImageByName(const char *name)
{
	int index = XmuCursorNameToIndex(name);
	if (index < 0)
		return false;

	Cursor cursor = XcursorShapeLoadCursor( m_ctx->dpy, index );

	XDefineCursor(m_ctx->dpy, DefaultRootWindow(m_ctx->dpy), cursor);
	XFlush(m_ctx->dpy);
	setDirty();
	return true;
}

int MouseCursor::x() const
{
	return m_x;
}

int MouseCursor::y() const
{
	return m_y;
}

bool MouseCursor::getTexture()
{
	uint64_t ulConnectorId = 0;
	if ( GetBackend()->GetCurrentConnector() )
		ulConnectorId = GetBackend()->GetCurrentConnector()->GetConnectorID();

	if ( ulConnectorId != m_ulLastConnectorId )
	{
		m_ulLastConnectorId = ulConnectorId;
		m_dirty = true;
	}

	// Not GetCurrentMouseFocus(), its keyboard focus fallback may show another Xwayland.
	gamescope::IBackendConnector *pMouseConnector = GetBackend()->GetCurrentMouseConnector();
	const bool bNested = pMouseConnector && pMouseConnector->GetNestedHints();
	global_focus_t *pNestedFocus = nullptr;
	if ( bNested )
	{
		auto iter = g_VirtualConnectorFocuses.find( pMouseConnector->GetVirtualConnectorKey() );
		if ( iter != g_VirtualConnectorFocuses.end() && iter->second.cursor == this )
			pNestedFocus = &iter->second;
	}

	if ( pNestedFocus && pNestedFocus->ulNestedCursorSerial != m_ulImageSerial )
		m_dirty = true;

	uint64_t ulClientCursorSerial = wlserver_client_cursor_serial();
	ClientCursorImage_t clientImage;
	if ( ulClientCursorSerial != m_ulClientCursorSerial )
	{
		m_ulClientCursorSerial = ulClientCursorSerial;
		m_dirty = true;
	}
	if ( m_dirty && ulClientCursorSerial )
		clientImage = wlserver_client_cursor_image();

	if (!m_dirty) {
		return !m_imageEmpty;
	}

	XFixesCursorImage clientXImage{};
	std::vector<unsigned long> clientXPixels;
	XFixesCursorImage *image = nullptr;
	if ( ulClientCursorSerial )
	{
		clientXPixels.assign( clientImage.pixels.begin(), clientImage.pixels.end() );
		clientXImage.width = clientImage.nWidth;
		clientXImage.height = clientImage.nHeight;
		clientXImage.xhot = clientImage.nHotspotX;
		clientXImage.yhot = clientImage.nHotspotY;
		clientXImage.pixels = clientXPixels.data();
		image = &clientXImage;
	}
	else
	{
		image = XFixesGetCursorImage(m_ctx->dpy);
	}

	if (!image) {
		return false;
	}
	auto freeImage = [&]() { if ( image != &clientXImage ) XFree( image ); };

	// Unique across Xwaylands, so a focus can tell whose read it last sent.
	static uint64_t s_ulCursorImageSerial = 0;
	m_ulImageSerial = ++s_ulCursorImageSerial;

	m_hotspotX = image->xhot;
	m_hotspotY = image->yhot;

	int nDesiredWidth = image->width;
	int nDesiredHeight = image->height;
	if ( g_nCursorScaleHeight > 0 && !bNested )
	{
		GetDesiredSize( nDesiredWidth, nDesiredHeight );
	}

	uint32_t surfaceWidth;
	uint32_t surfaceHeight;
	glm::uvec2 surfaceSize = GetBackend()->CursorSurfaceSize( glm::uvec2{ (uint32_t)nDesiredWidth, (uint32_t)nDesiredHeight } );
	surfaceWidth = surfaceSize.x;
	surfaceHeight = surfaceSize.y;

	m_texture = nullptr;

	// Assume the cursor is fully translucent unless proven otherwise.
	bool bNoCursor = true;

	// Even an empty client image needs storage for the full-surface scan.
	std::vector<uint32_t> cursorBuffer( surfaceWidth * surfaceHeight );

	int nContentWidth = image->width;
	int nContentHeight = image->height;

	if (image->width && image->height)
	{
		if ( nDesiredWidth < image->width || nDesiredHeight < image->height )
		{
			std::vector<uint32_t> pixels(image->width * image->height);
			for (int i = 0; i < image->height; i++)
			{
				for (int j = 0; j < image->width; j++)
				{
					pixels[i * image->width + j] = image->pixels[i * image->width + j];
				}
			} 
			std::vector<uint32_t> resizeBuffer( nDesiredWidth * nDesiredHeight );
			stbir_resize_uint8_srgb( (unsigned char *)pixels.data(),       image->width,  image->height,  0,
									 (unsigned char *)resizeBuffer.data(), nDesiredWidth, nDesiredHeight, 0,
									 4, 3, STBIR_FLAG_ALPHA_PREMULTIPLIED );

			for (int i = 0; i < nDesiredHeight; i++)
			{
				for (int j = 0; j < nDesiredWidth; j++)
				{
					cursorBuffer[i * surfaceWidth + j] = resizeBuffer[i * nDesiredWidth + j];
				}
			}

			m_hotspotX = ( m_hotspotX * nDesiredWidth ) / image->width;
			m_hotspotY = ( m_hotspotY * nDesiredHeight ) / image->height;

			nContentWidth = nDesiredWidth;
			nContentHeight = nDesiredHeight;
		}
		else
		{
			for (int i = 0; i < image->height; i++)
			{
				for (int j = 0; j < image->width; j++)
				{
					cursorBuffer[i * surfaceWidth + j] = image->pixels[i * image->width + j];
				}
			}
		}
	}

	for (uint32_t i = 0; i < surfaceHeight; i++)
	{
		for (uint32_t j = 0; j < surfaceWidth; j++)
		{
			if ( cursorBuffer[i * surfaceWidth + j] & 0xff000000 )
			{
				bNoCursor = false;
				break;
			}
		}
	}

	if (bNoCursor)
		cursorBuffer.clear();

	m_imageEmpty = bNoCursor;

	m_dirty = false;
	updateCursorFeedback();

	if ( pNestedFocus )
		pNestedFocus->ulNestedCursorSerial = m_ulImageSerial;

	if (m_imageEmpty) {
		if ( pNestedFocus )
			pMouseConnector->GetNestedHints()->SetCursorImage( nullptr );
		freeImage();
		return false;
	}

	CVulkanTexture::createFlags texCreateFlags;
	texCreateFlags.bFlippable = true;
	if ( GetBackend()->SupportsPlaneHardwareCursor() )
	{
		texCreateFlags.bLinear = true; // cursor buffer needs to be linear
		// TODO: choose format & modifiers from cursor plane
	}

	m_texture = vulkan_create_texture_from_bits(surfaceWidth, surfaceHeight, nContentWidth, nContentHeight, DRM_FORMAT_ARGB8888, texCreateFlags, cursorBuffer.data());

	if ( pNestedFocus )
	{
		auto info = std::make_shared<gamescope::INestedHints::CursorInfo>(
			gamescope::INestedHints::CursorInfo
			{
				.pPixels   = std::move( cursorBuffer ),
				.uWidth    = (uint32_t) nDesiredWidth,
				.uHeight   = (uint32_t) nDesiredHeight,
				.uXHotspot = image->xhot,
				.uYHotspot = image->yhot,
			});
		pMouseConnector->GetNestedHints()->SetCursorImage( std::move( info ) );
	}

	assert(m_texture);
	freeImage();

	return true;
}

void MouseCursor::GetDesiredSize( int& nWidth, int &nHeight )
{
	int nSize = g_nBaseCursorScale;
	if ( g_nCursorScaleHeight > 0 )
	{
		nSize = nSize * floor(g_nOutputHeight / (float)g_nCursorScaleHeight);
		nSize = std::clamp( nSize, g_nBaseCursorScale, 256 );
	}

	nSize = std::min<int>( nSize, glm::compMin( GetBackend()->CursorSurfaceSize( glm::uvec2{ (uint32_t)nSize, (uint32_t)nSize } ) ) );

	nWidth = nSize;
	nHeight = nSize;
}

void MouseCursor::paint(steamcompmgr_win_t *window, steamcompmgr_win_t *fit, struct FrameInfo_t *frameInfo)
{
	if ( m_imageEmpty || wlserver.bCursorHidden )
		return;

	int winX = x();
	int winY = y();

	// Also need new texture
	if (!getTexture()) {
		return;
	}

	int32_t sourceWidth = window->GetGeometry().nWidth;
	int32_t sourceHeight = window->GetGeometry().nHeight;

	// Compositing scales a native window by its buffer size.
	if ( window->type == steamcompmgr_win_type_t::XDG && sourceWidth > 0 && sourceHeight > 0 )
	{
		const int32_t nBufferWidth = window->xdg().surface.nBufferWidth;
		const int32_t nBufferHeight = window->xdg().surface.nBufferHeight;
		winX = winX * nBufferWidth / sourceWidth;
		winY = winY * nBufferHeight / sourceHeight;
		sourceWidth = nBufferWidth;
		sourceHeight = nBufferHeight;
	}

	if ( fit )
	{
		// If we have an override window, try to fit it in as long as it won't make our scale go below 1.0.
		sourceWidth = std::max<int32_t>( sourceWidth, clamp<int>( fit->GetGeometry().nX - window->GetGeometry().nX + fit->GetGeometry().nWidth, 0, currentOutputWidth ) );
		sourceHeight = std::max<int32_t>( sourceHeight, clamp<int>( fit->GetGeometry().nY - window->GetGeometry().nY + fit->GetGeometry().nHeight, 0, currentOutputHeight ) );
	}

	float cursor_scale = 1.0f;
	if ( g_nCursorScaleHeight > 0 )
	{
		int nDesiredWidth, nDesiredHeight;
		GetDesiredSize( nDesiredWidth, nDesiredHeight );
		cursor_scale = nDesiredHeight / (float)m_texture->contentHeight();
	}
	cursor_scale = std::max(cursor_scale, 1.0f);

	float scaledX, scaledY;
	float currentScaleRatio_x = 1.0;
	float currentScaleRatio_y = 1.0;
	int cursorOffsetX, cursorOffsetY;

	calc_scale_factor(frameInfo->eUpscaleScaler, currentScaleRatio_x, currentScaleRatio_y, sourceWidth, sourceHeight);

	cursorOffsetX = (currentOutputWidth - sourceWidth * currentScaleRatio_x) / 2.0f;
	cursorOffsetY = (currentOutputHeight - sourceHeight * currentScaleRatio_y) / 2.0f;

	// Actual point on scaled screen where the cursor hotspot should be.
	// Compositing ignores the focused window's X11 origin, so the cursor
	// must also ignore it to stay consistent with the composited output.
	bool isFocusWindow = (window == m_ctx->focus.focusWindow);
	int32_t winOriginX = isFocusWindow ? 0 : window->GetGeometry().nX;
	int32_t winOriginY = isFocusWindow ? 0 : window->GetGeometry().nY;
	scaledX = (winX - winOriginX) * currentScaleRatio_x + cursorOffsetX;
	scaledY = (winY - winOriginY) * currentScaleRatio_y + cursorOffsetY;

	if ( zoomScaleRatio != 1.0 )
	{
		scaledX += ((sourceWidth / 2) - winX) * currentScaleRatio_x;
		scaledY += ((sourceHeight / 2) - winY) * currentScaleRatio_y;
	}

	// Apply the cursor offset inside the texture using the display scale
	scaledX = scaledX - (m_hotspotX * cursor_scale);
	scaledY = scaledY - (m_hotspotY * cursor_scale);

	FrameInfo_t::Layer_t *layer = frameInfo->layers.push();
	if ( !layer )
		return;

	layer->opacity = 1.0;

	layer->scale.x = 1.0f / cursor_scale;
	layer->scale.y = 1.0f / cursor_scale;

	layer->offset.x = -scaledX;
	layer->offset.y = -scaledY;

	layer->zpos = g_zposCursor; // cursor, on top of both bottom layers
	layer->applyColorMgmt = false;

	layer->tex = m_texture;

	layer->filter = cursor_scale != 1.0f ? GamescopeUpscaleFilter::LINEAR : GamescopeUpscaleFilter::NEAREST;
	layer->blackBorder = false;
	layer->ctm = nullptr;
	layer->hdr_metadata_blob = nullptr;
	layer->colorspace = GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB;

	layer->eAlphaBlendingMode = cv_overlay_unmultiplied_alpha ? ALPHA_BLENDING_MODE_COVERAGE : ALPHA_BLENDING_MODE_PREMULTIPLIED;
}

void MouseCursor::updateCursorFeedback( bool bForce )
{
	// Can't resolve this until cursor is un-dirtied.
	if ( m_dirty && !bForce )
		return;

	bool bVisible = !isHidden();

	if ( m_bCursorVisibleFeedback == bVisible && !bForce )
		return;

	uint32_t value = bVisible ? 1 : 0;

	XChangeProperty(m_ctx->dpy, m_ctx->root, m_ctx->atoms.gamescopeCursorVisibleFeedback, XA_CARDINAL, 32, PropModeReplace,
		(unsigned char *)&value, 1 );

	XFlush(m_ctx->dpy);

	m_bCursorVisibleFeedback = bVisible;
}

static void
paint_cached_base_layer(const gamescope::Rc<commit_t>& commit, const BaseLayerInfo_t& base, struct FrameInfo_t *frameInfo, float flOpacityScale, bool bOverrideOpacity )
{
	FrameInfo_t::Layer_t *layer = frameInfo->layers.push();
	if ( !layer )
		return;

	layer->opacity = bOverrideOpacity ? flOpacityScale : base.opacity * flOpacityScale;

	layer->tex = commit->GetTexture( base.eUpscaleFilter, base.eUpscaleScaler, layer->colorspace );
	layer->filter = base.filter;
	if ( layer->tex == commit->vulkanTex )
	{
		if ( base.uOutputWidth == currentOutputWidth && base.uOutputHeight == currentOutputHeight )
		{
			layer->scale.x = base.windowScale[0];
			layer->scale.y = base.windowScale[1];
			layer->offset.x = base.windowOffset[0];
			layer->offset.y = base.windowOffset[1];
		}
		else
		{
			// The output changed size since this transform was cached, so refit
			// the texture to it rather than replaying the stale mapping.
			float flScaleX = 1.0f, flScaleY = 1.0f;
			calc_scale_factor( base.eUpscaleScaler, flScaleX, flScaleY, layer->tex->width(), layer->tex->height() );
			layer->scale.x = 1.0f / flScaleX;
			layer->scale.y = 1.0f / flScaleY;
			layer->offset.x = -( ( (int)currentOutputWidth - (int)layer->tex->width() * flScaleX ) / 2.0f );
			layer->offset.y = -( ( (int)currentOutputHeight - (int)layer->tex->height() * flScaleY ) / 2.0f );
		}
		frameInfo->focusedWindowScale = { layer->scale.x, layer->scale.y };
		frameInfo->focusedWindowOffset = { layer->offset.x, layer->offset.y };
	}
	else
	{
		// The pre-emptively upscaled image covers the output and bakes the
		// window transform into its pixels, so the pointer mapping keeps it.
		layer->scale = { 1.0f, 1.0f };
		layer->offset = { 0.0f, 0.0f };
		frameInfo->focusedWindowScale = { base.windowScale[0], base.windowScale[1] };
		frameInfo->focusedWindowOffset = { base.windowOffset[0], base.windowOffset[1] };
	}

	layer->hdr_metadata_blob = nullptr;
	if (commit->feedback)
	{
		layer->hdr_metadata_blob = commit->feedback->hdr_metadata_blob;
	}
	layer->ctm = nullptr;
	if (layer->colorspace == GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB)
		layer->ctm = s_scRGB709To2020Matrix;

	layer->eAlphaBlendingMode = base.eAlphaBlendingMode;
	layer->blackBorder = true;
}

namespace PaintWindowFlag
{
	static const uint32_t BasePlane = 1u << 0;
	static const uint32_t FadeTarget = 1u << 1;
	static const uint32_t NotificationMode = 1u << 2;
	static const uint32_t DrawBorders = 1u << 3;
	static const uint32_t NoScale = 1u << 4;
	static const uint32_t NoFilter = 1u << 5;
	static const uint32_t CoverageMode = 1u << 6;
	static const uint32_t ClampToOutput = 1u << 7;
	static const uint32_t SubpixelOffsets = 1u << 8;
	static const uint32_t SurfaceTree = 1u << 9;
}
using PaintWindowFlags = uint32_t;

wlserver_vk_swapchain_feedback* steamcompmgr_get_base_layer_swapchain_feedback()
{
	global_focus_t *pFocus = GetCurrentFocus();
	if ( !pFocus )
		return nullptr;

	if ( pFocus->HeldCommits[ HELD_COMMIT_BASE ] == nullptr )
		return nullptr;

	if ( !pFocus->HeldCommits[ HELD_COMMIT_BASE ]->feedback )
		return nullptr;

	return &(*pFocus->HeldCommits[ HELD_COMMIT_BASE ]->feedback);
}

gamescope::ConVar<bool> cv_paint_debug_pause_base_plane( "paint_debug_pause_base_plane", false, "Pause updates to the base plane." );

struct WindowTransform_t {
	vec2_t currentScaleRatio = { 1.0f, 1.0f };
	vec2_t scale = { 1.0f, 1.0f };
	vec2_t offset = { 0.0f, 0.0f };
	vec2_t focusedScale = { 1.0f, 1.0f };
	vec2_t focusedOffset = { 0.0f, 0.0f };
};

// Map a window's committed texture onto the output.
static WindowTransform_t compute_window_transform( const gamescope::Rc<commit_t> &lastCommit, steamcompmgr_win_t *w,
	steamcompmgr_win_t *scaleW, struct FrameInfo_t *frameInfo, const gamescope::Rc<CVulkanTexture> &tex,
	MouseCursor *cursor, PaintWindowFlags flags, steamcompmgr_win_t *fit )
{
	float currentScaleRatio_x = 1.0;
	float currentScaleRatio_y = 1.0;
	float baseScaleRatio_x = 1.0;
	float baseScaleRatio_y = 1.0;
	int32_t sourceWidth, sourceHeight;
	int32_t baseWidth, baseHeight;
	float drawXOffset = 0, drawYOffset = 0;

	if ( ( flags & PaintWindowFlag::NoScale ) && win_is_layer_overlay( w ) )
	{
		float flRatio, flOffsetX, flOffsetY;
		wlserver_layer_overlay_fit( currentOutputWidth, currentOutputHeight, flRatio, flOffsetX, flOffsetY );
		flOffsetX = truncf( flOffsetX + w->xdg().surface.nLayerX * flRatio );
		flOffsetY = truncf( flOffsetY + w->xdg().surface.nLayerY * flRatio );

		WindowTransform_t transform;
		transform.currentScaleRatio = { flRatio, flRatio };
		transform.scale = { 1.0f / flRatio, 1.0f / flRatio };
		transform.offset = { -flOffsetX, -flOffsetY };
		transform.focusedScale = transform.scale;
		transform.focusedOffset = transform.offset;
		return transform;
	}

	if ( flags & PaintWindowFlag::NoScale )
	{
		sourceWidth = baseWidth = currentOutputWidth;
		sourceHeight = baseHeight = currentOutputHeight;
	}
	else
	{
		// If w == scaleW, then scale the window by the committed buffer size
		// instead of the window size.
		//
		// Some games like Halo Infinite still make swapchains that are eg.
		// 3840x2160 on a 720p window if you do borderless fullscreen.
		//
		// Typically XWayland would do a blit here to avoid that, but when we
		// are using the bypass layer, we don't get that, so we need to handle
		// this case explicitly.
		if (w == scaleW) {
			sourceWidth = tex->width();
			sourceHeight = tex->height();

			baseWidth = lastCommit->vulkanTex->width();
			baseHeight = lastCommit->vulkanTex->height();
		} else {
			sourceWidth = scaleW->GetGeometry().nWidth;
			sourceHeight = scaleW->GetGeometry().nHeight;

			baseWidth = sourceWidth;
			baseHeight = sourceHeight;
		}

		if ( fit )
		{
			// If we have an override window, try to fit it in as long as it won't make our scale go below 1.0.
			int32_t fitX = fit->GetGeometry().nX - scaleW->GetGeometry().nX;
			int32_t fitY = fit->GetGeometry().nY - scaleW->GetGeometry().nY;
			sourceWidth = std::max<uint32_t>( sourceWidth, clamp<int>( fitX + fit->GetGeometry().nWidth, 0, currentOutputWidth ) );
			sourceHeight = std::max<uint32_t>( sourceHeight, clamp<int>( fitY + fit->GetGeometry().nHeight, 0, currentOutputHeight ) );

			baseWidth = std::max<uint32_t>( baseWidth, clamp<int>( fitX + fit->GetGeometry().nWidth, 0, currentOutputWidth ) );
			baseHeight = std::max<uint32_t>( baseHeight, clamp<int>( fitY + fit->GetGeometry().nHeight, 0, currentOutputHeight ) );
		}
	}

	// Compositing ignores the base window's origin, so position overrides relative to it.
	int32_t winOffsetX = w->GetGeometry().nX - scaleW->GetGeometry().nX;
	int32_t winOffsetY = w->GetGeometry().nY - scaleW->GetGeometry().nY;

	// Some clients position dropdowns slightly outside the output and close them
	// if the window manager moves them. Leave their X11 geometry alone and clamp
	// only the composited position.
	if ( flags & PaintWindowFlag::ClampToOutput )
	{
		winOffsetX = std::max( winOffsetX, 0 );
		winOffsetY = std::max( winOffsetY, 0 );
	}

	bool offset = ( ( winOffsetX || winOffsetY ) && w != scaleW );

	// A pre-emptively upscaled commit draws from an output sized texture, so the
	// window's own transform comes from the commit dimensions rather than those.
	int baseXOffset = 0, baseYOffset = 0;
	if (baseWidth != (int32_t)currentOutputWidth || baseHeight != (int32_t)currentOutputHeight || offset || globalScaleRatio != 1.0f)
	{
		calc_scale_factor(frameInfo->eUpscaleScaler, baseScaleRatio_x, baseScaleRatio_y, baseWidth, baseHeight);

		baseXOffset = ((int)currentOutputWidth - (int)baseWidth * baseScaleRatio_x) / 2.0f;
		baseYOffset = ((int)currentOutputHeight - (int)baseHeight * baseScaleRatio_y) / 2.0f;

		if ( w != scaleW )
		{
			baseXOffset += winOffsetX * baseScaleRatio_x;
			baseYOffset += winOffsetY * baseScaleRatio_y;
		}

		if ( zoomScaleRatio != 1.0 )
		{
			baseXOffset += (((int)baseWidth / 2) - (cursor ? cursor->x() : 0)) * baseScaleRatio_x;
			baseYOffset += (((int)baseHeight / 2) - (cursor ? cursor->y() : 0)) * baseScaleRatio_y;
		}
	}

	if (sourceWidth != (int32_t)currentOutputWidth || sourceHeight != (int32_t)currentOutputHeight || offset || globalScaleRatio != 1.0f)
	{
		calc_scale_factor(frameInfo->eUpscaleScaler, currentScaleRatio_x, currentScaleRatio_y, sourceWidth, sourceHeight);

		// The display keeps layers on whole pixels, a rescaled screenshot needs the fractions.
		auto snap = [flags]( float flOffset ) { return ( flags & PaintWindowFlag::SubpixelOffsets ) ? flOffset : truncf( flOffset ); };

		drawXOffset = snap( ((int)currentOutputWidth - (int)sourceWidth * currentScaleRatio_x) / 2.0f );
		drawYOffset = snap( ((int)currentOutputHeight - (int)sourceHeight * currentScaleRatio_y) / 2.0f );

		if ( w != scaleW )
		{
			drawXOffset = snap( drawXOffset + winOffsetX * currentScaleRatio_x );
			drawYOffset = snap( drawYOffset + winOffsetY * currentScaleRatio_y );
		}

		if ( zoomScaleRatio != 1.0 )
		{
			drawXOffset = snap( drawXOffset + (((int)baseWidth / 2) - (cursor ? cursor->x() : 0)) * baseScaleRatio_x );
			drawYOffset = snap( drawYOffset + (((int)baseHeight / 2) - (cursor ? cursor->y() : 0)) * baseScaleRatio_y );
		}
	}

	WindowTransform_t transform;
	transform.currentScaleRatio = { currentScaleRatio_x, currentScaleRatio_y };
	transform.scale = { float( 1.0 / currentScaleRatio_x ), float( 1.0 / currentScaleRatio_y ) };
	transform.offset = { float( -drawXOffset ), float( -drawYOffset ) };
	transform.focusedScale = { float( 1.0f / baseScaleRatio_x ), float( 1.0f / baseScaleRatio_y ) };
	transform.focusedOffset = { float( -baseXOffset ), float( -baseYOffset ) };
	return transform;
}

static void paint_surface_layer( struct wlr_surface *surface, int x, int y,
	FrameInfo_t::Layer_t *parentLayer, uint32_t zPos, struct FrameInfo_t *frameInfo )
{
	if ( frameInfo->layers.count() >= k_nMaxLayers - frameInfo->nReservedLayers )
		return;

	VulkanWlrTexture_t *tex = (VulkanWlrTexture_t *)wlr_surface_get_texture( surface );
	if ( !tex || !tex->buf )
		return;

	gamescope::PrivateRc<CVulkanTexture> pTex = s_BufferMemos.LookupVulkanTexture( tex->buf );
	if ( !pTex )
		return;

	FrameInfo_t::Layer_t *layer = frameInfo->layers.push();
	if ( !layer )
		return;

	layer->tex = pTex;
	layer->filter = parentLayer->filter;

	if ( pTex->isYcbcr() )
		layer->colorspace = GAMESCOPE_APP_TEXTURE_COLORSPACE_PASSTHRU;
	else
		layer->colorspace = VkColorSpaceToGamescopeAppTextureColorSpace(
			pTex->format(), VK_COLOR_SPACE_SRGB_NONLINEAR_KHR );

	const float scaleX = parentLayer->scale.x != 0.0f ? parentLayer->scale.x : 1.0f;
	const float scaleY = parentLayer->scale.y != 0.0f ? parentLayer->scale.y : 1.0f;
	layer->scale.x = scaleX;
	layer->scale.y = scaleY;
	layer->offset.x = parentLayer->offset.x - x / scaleX;
	layer->offset.y = parentLayer->offset.y - y / scaleY;

	layer->opacity = parentLayer->opacity;
	layer->zpos = zPos;
	layer->blackBorder = false;
	layer->applyColorMgmt = parentLayer->applyColorMgmt;
	layer->ctm = nullptr;
	layer->hdr_metadata_blob = nullptr;
	layer->eAlphaBlendingMode = ALPHA_BLENDING_MODE_PREMULTIPLIED;

	if ( wlserver_wl_surface_info *pInfo = get_wl_surface_info( surface ) )
		layer->acquirePoint = pInfo->pLastAcquirePoint;

	if ( layer->colorspace == GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB )
		layer->ctm = s_scRGB709To2020Matrix;
}

static void paint_subsurface_tree( struct wlr_subsurface *sub,
	int parentX, int parentY,
	FrameInfo_t::Layer_t *parentLayer, uint32_t zPos,
	struct FrameInfo_t *frameInfo, int depth )
{
	if ( !sub || !sub->surface->mapped )
		return;
	if ( depth >= k_nMaxLayers )
		return;

	int x = parentX + sub->current.x;
	int y = parentY + sub->current.y;

	struct wlr_subsurface *child;

	wl_list_for_each( child, &sub->surface->current.subsurfaces_below, current.link )
		paint_subsurface_tree( child, x, y, parentLayer, zPos, frameInfo, depth + 1 );

	paint_surface_layer( sub->surface, x, y, parentLayer, zPos, frameInfo );

	wl_list_for_each( child, &sub->surface->current.subsurfaces_above, current.link )
		paint_subsurface_tree( child, x, y, parentLayer, zPos, frameInfo, depth + 1 );
}

struct PopupPaintData_t {
	FrameInfo_t::Layer_t *parentLayer;
	uint32_t zPos;
	struct FrameInfo_t *frameInfo;
};

static void paint_popup_surface( struct wlr_surface *surface, int x, int y, void *data )
{
	PopupPaintData_t *popupData = (PopupPaintData_t *) data;
	paint_surface_layer( surface, x, y, popupData->parentLayer, popupData->zPos, popupData->frameInfo );
}

static FrameInfo_t::Layer_t *
paint_window_commit( const gamescope::Rc<commit_t> &lastCommit, steamcompmgr_win_t *w, steamcompmgr_win_t *scaleW, struct FrameInfo_t *frameInfo,
			  MouseCursor *cursor, PaintWindowFlags flags = 0, float flOpacityScale = 1.0f, steamcompmgr_win_t *fit = nullptr )
{
	if (!w || lastCommit == nullptr)
		return nullptr;

	// Base plane will be tex=0 if we don't have contents yet, which will make it
	// fall back to compositing.

	FrameInfo_t::Layer_t *layer = frameInfo->layers.push();
	if ( !layer )
		return nullptr;

	layer->filter = ( flags & PaintWindowFlag::NoFilter ) ? GamescopeUpscaleFilter::LINEAR : frameInfo->eUpscaleFilter;

	layer->tex = lastCommit->GetTexture( layer->filter, frameInfo->eUpscaleScaler, layer->colorspace );

	WindowTransform_t transform = compute_window_transform( lastCommit, w, scaleW, frameInfo, layer->tex, cursor, flags, fit );

	layer->opacity = ( (w->isOverlay || w->isExternalOverlay) ? w->opacity / (float)OPAQUE : 1.0f ) * flOpacityScale;

	layer->scale = transform.scale;

	layer->offset = transform.offset;

	frameInfo->focusedWindowScale = transform.focusedScale;
	frameInfo->focusedWindowOffset = transform.focusedOffset;

	layer->blackBorder = flags & PaintWindowFlag::DrawBorders;

	layer->applyColorMgmt = g_ColorMgmt.pending.enabled;
	layer->zpos = g_zposBase;

	if ( w != scaleW )
	{
		layer->zpos = g_zposOverride;
	}

	if ( w->isOverlay || w->isSteamStreamingClient )
	{
		layer->zpos = g_zposOverlay;
	}
	if ( w->isExternalOverlay )
	{
		layer->zpos = g_zposExternalOverlay;
	}

	layer->hdr_metadata_blob = nullptr;
	if (lastCommit->feedback)
	{
		layer->hdr_metadata_blob = lastCommit->feedback->hdr_metadata_blob;
	}
	layer->ctm = nullptr;
	if (layer->colorspace == GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB)
		layer->ctm = s_scRGB709To2020Matrix;

	if (layer->filter == GamescopeUpscaleFilter::PIXEL)
	{
		// Don't bother doing more expensive filtering if we are sharp + integer.
		if (float_is_integer(transform.currentScaleRatio.x) && float_is_integer(transform.currentScaleRatio.y))
			layer->filter = GamescopeUpscaleFilter::NEAREST;
	}

	layer->eAlphaBlendingMode = ( flags & PaintWindowFlag::CoverageMode ) ? ALPHA_BLENDING_MODE_COVERAGE : ALPHA_BLENDING_MODE_PREMULTIPLIED;

	return layer;
}

static void
paint_window(global_focus_t *pFocus, steamcompmgr_win_t *w, steamcompmgr_win_t *scaleW, struct FrameInfo_t *frameInfo,
			  MouseCursor *cursor, PaintWindowFlags flags = 0, float flOpacityScale = 1.0f, steamcompmgr_win_t *fit = nullptr )
{
	gamescope::Rc<commit_t> lastCommit;
	if ( w )
		get_window_last_done_commit( w, lastCommit );

	if ( flags & PaintWindowFlag::BasePlane )
	{
		if ( lastCommit == nullptr || cv_paint_debug_pause_base_plane )
		{
			// If we're the base plane and have no valid contents
			// pick up that buffer we've been holding onto if we have one.
			if ( pFocus->HeldCommits[ HELD_COMMIT_BASE ] != nullptr )
			{
				paint_cached_base_layer( pFocus->HeldCommits[ HELD_COMMIT_BASE ], pFocus->CachedPlanes[ HELD_COMMIT_BASE ], frameInfo, flOpacityScale, true );
				return;
			}
		}
		else
		{
			if ( pFocus->bPendingFade )
			{
				pFocus->uFadeOutStartTime = get_time_in_milliseconds();
				pFocus->bPendingFade = false;
			}
		}
	}

	FrameInfo_t::Layer_t *layer = paint_window_commit( lastCommit, w, scaleW, frameInfo, cursor, flags, flOpacityScale, fit );

	// Subsurfaces and popups are painted here instead of paint_all so their
	// layers are drawn above the base plane they belong to.
	if ( layer && ( flags & ( PaintWindowFlag::BasePlane | PaintWindowFlag::SurfaceTree ) ) && lastCommit )
	{
		struct wlr_surface *rootSurface = lastCommit->surf;
		if ( rootSurface )
		{
			wlserver_emit_and_wait( [&]
			{
				if ( rootSurface == w->main_surface() || rootSurface == w->override_surface() )
				{
					static bool s_bWarnedAboutBelowSubsurfaces = false;
					if ( !s_bWarnedAboutBelowSubsurfaces && !wl_list_empty( &rootSurface->current.subsurfaces_below ) )
					{
						non_toplevel_log.warnf( "ignoring below subsurfaces" );
						s_bWarnedAboutBelowSubsurfaces = true;
					}

					struct wlr_subsurface *sub;
					wl_list_for_each( sub, &rootSurface->current.subsurfaces_above, current.link )
						paint_subsurface_tree( sub, 0, 0, layer, g_zposSubsurface, frameInfo, 0 );

					if ( struct wlr_xdg_surface *xdgSurface = wlr_xdg_surface_try_from_wlr_surface( rootSurface ) )
					{
						PopupPaintData_t popupData = { layer, g_zposSubsurface, frameInfo };
						wlr_xdg_surface_for_each_popup_surface( xdgSurface, paint_popup_surface, &popupData );
					}
				}
			} );
		}
	}

	if ( layer && ( flags & PaintWindowFlag::BasePlane ) )
	{
		BaseLayerInfo_t basePlane = {};
		basePlane.windowScale[0] = frameInfo->focusedWindowScale.x;
		basePlane.windowScale[1] = frameInfo->focusedWindowScale.y;
		basePlane.windowOffset[0] = frameInfo->focusedWindowOffset.x;
		basePlane.windowOffset[1] = frameInfo->focusedWindowOffset.y;
		basePlane.opacity = layer->opacity;
		basePlane.filter = layer->filter;
		basePlane.eUpscaleFilter = frameInfo->eUpscaleFilter;
		basePlane.eUpscaleScaler = frameInfo->eUpscaleScaler;
		basePlane.uOutputWidth = currentOutputWidth;
		basePlane.uOutputHeight = currentOutputHeight;
		basePlane.eAlphaBlendingMode = layer->eAlphaBlendingMode;

		pFocus->CachedPlanes[ HELD_COMMIT_BASE ] = basePlane;
		if ( !(flags & PaintWindowFlag::FadeTarget) )
			pFocus->CachedPlanes[ HELD_COMMIT_FADE ] = basePlane;

		pFocus->ulBasePlaneCommitID = lastCommit->commitID;
		pFocus->uBasePlaneAppID = lastCommit->appID;
		pFocus->bBasePlaneIsFifo = lastCommit->IsPerfOverlayFIFO();
	}
}

bool g_bFirstFrame = true;

static bool is_fading_out( const global_focus_t *pFocus )
{
	return pFocus->uFadeOutStartTime || pFocus->bPendingFade;
}

static bool is_any_focus_fading_out()
{
	for ( const auto &iter : g_VirtualConnectorFocuses )
	{
		if ( is_fading_out( &iter.second ) )
			return true;
	}

	return false;
}

// The laser reads these, so follow the pointer's connector.
static void update_touch_scaling( const struct FrameInfo_t *frameInfo )
{
	if ( !frameInfo->layers.count() )
		return;

	focusedWindowScaleX = frameInfo->focusedWindowScale.x;
	focusedWindowScaleY = frameInfo->focusedWindowScale.y;
	focusedWindowOffsetX = frameInfo->focusedWindowOffset.x;
	focusedWindowOffsetY = frameInfo->focusedWindowOffset.y;
}

// Layer overlays are hit-tested with the transform the last frame latched.
static void refresh_overlay_pointer_target()
{
	static std::tuple<float, float, float, float, std::pair<int, int>> s_LastHitTestSpace;
	auto hitTestSpace = std::make_tuple( focusedWindowScaleX, focusedWindowScaleY, focusedWindowOffsetX, focusedWindowOffsetY, wlserver_get_layer_space() );
	if ( hitTestSpace == s_LastHitTestSpace )
		return;
	s_LastHitTestSpace = hitTestSpace;

	wlserver_emit_and_wait( [&] { wlserver_refresh_overlay_pointer_target(); } );
}

// Paint the ancestors nearest the pick that fit the layer budget, the override included.
static void
paint_override_underlays( global_focus_t *pFocus, steamcompmgr_win_t *scaleW, struct FrameInfo_t *frameInfo,
						  MouseCursor *cursor, int nReservedLayers, PaintWindowFlags flags = 0 )
{
	const int nAvailable = k_nMaxLayers - nReservedLayers - frameInfo->layers.count() - ( pFocus->overrideWindow ? 1 : 0 );
	const int nUnderlays = int( pFocus->overrideUnderlayWindows.size() );
	for ( int i = std::max( nUnderlays - nAvailable, 0 ); i < nUnderlays; i++ )
		paint_window( pFocus, pFocus->overrideUnderlayWindows[i], scaleW, frameInfo, cursor, PaintWindowFlag::NoFilter | flags, 1.0f, pFocus->overrideWindow );
}

#if HAVE_PIPEWIRE
static void pick_decoration_windows( focus_t *pFocus );
static void carry_override_underlay( focus_t *pFocus, steamcompmgr_win_t *pPreviousOverride, const std::vector<steamcompmgr_win_t*> &vecPreviousUnderlays );

// Swept on window destroy so the repick can carry its override pointers forward.
// Synthetic focus for the capture stream, connector fields never populated.
static global_focus_t s_PipewireFocus{};

static void paint_pipewire()
{
	static struct pipewire_buffer *s_pPipewireBuffer = nullptr;

	// If the stream stopped/changed, and the underlying pw_buffer was thus
	// destroyed, then destroy this buffer and grab a new one.
	if ( s_pPipewireBuffer && s_pPipewireBuffer->IsStale() )
	{
		pipewire_destroy_buffer( s_pPipewireBuffer );
		s_pPipewireBuffer = nullptr;
	}

	// Queue up a buffer with some metadata.
	if ( !s_pPipewireBuffer )
		s_pPipewireBuffer = dequeue_pipewire_buffer();

	if ( !s_pPipewireBuffer || !s_pPipewireBuffer->texture )
		return;

	struct FrameInfo_t frameInfo = {};
	frameInfo.applyOutputColorMgmt = true;
	frameInfo.outputEncodingEOTF   = EOTF_Gamma22;
	frameInfo.allowVRR             = false;
	frameInfo.bFadingOut           = false;

	const UpscaleSettings_t upscaleSettings = GetUpscaleSettings(
		GetCurrentFocus() && window_is_steam( GetCurrentFocus()->focusWindow ),
		g_wantedUpscaleFilter,
		g_wantedUpscaleScaler,
		g_upscaleFilterSharpness );
	frameInfo.eUpscaleFilter = upscaleSettings.eFilter;
	frameInfo.eUpscaleScaler = upscaleSettings.eScaler;
	frameInfo.nUpscaleSharpness = upscaleSettings.nSharpness;

	// Apply screenshot-style color management.
	for ( uint32_t nInputEOTF = 0; nInputEOTF < EOTF_Count; nInputEOTF++ )
	{
		frameInfo.lut3D[nInputEOTF]     = g_ScreenshotColorMgmtLuts[nInputEOTF].vk_lut3d;
		frameInfo.shaperLut[nInputEOTF] = g_ScreenshotColorMgmtLuts[nInputEOTF].vk_lut1d;
	}

	const uint64_t ulFocusAppId = s_pPipewireBuffer->gamescope_info.focus_appid;

	global_focus_t *pFocus = nullptr;
	if ( ulFocusAppId )
	{
		static uint64_t s_ulLastFocusAppId = 0;

		bool bAppIdChange = ulFocusAppId != s_ulLastFocusAppId;
		if ( bAppIdChange )
		{
			xwm_log.infof( "Exposing appid %lu (%u 32-bit) focus-wise on pipewire stream.", ulFocusAppId, uint32_t( ulFocusAppId ) );
			s_ulLastFocusAppId = ulFocusAppId;
		}

		if ( s_PipewireFocus.IsDirty() || bAppIdChange )
		{
			std::vector<steamcompmgr_win_t *> vecPossibleFocusWindows = GetGlobalPossibleFocusWindows();

			steamcompmgr_win_t *pPreviousOverride = s_PipewireFocus.overrideWindow;
			std::vector<steamcompmgr_win_t*> vecPreviousUnderlays = s_PipewireFocus.overrideUnderlayWindows;

			std::vector<uint32_t> vecAppIds{ uint32_t( ulFocusAppId ) };
			pick_primary_focus_and_override( &s_PipewireFocus, None, vecPossibleFocusWindows, false, vecAppIds, 0, gamescope::VirtualConnectorStrategies::SteamControlled );
			pick_decoration_windows( &s_PipewireFocus );
			carry_override_underlay( &s_PipewireFocus, pPreviousOverride, vecPreviousUnderlays );
		}
		pFocus = &s_PipewireFocus;
	}
	else
	{
		pFocus = GetCurrentFocus();
	}

	if ( !pFocus->focusWindow )
		return;

	const bool bAppIdMatches = !ulFocusAppId || pFocus->focusWindow->appID == ulFocusAppId;
	if ( !bAppIdMatches )
		return;

	steamcompmgr_win_t *pExternalOverlay = ( !ulFocusAppId && pFocus->externalOverlayWindow && pFocus->externalOverlayWindow->opacity )
		? pFocus->externalOverlayWindow : nullptr;

	uint64_t ulExternalOverlayState = 0;
	if ( !ulFocusAppId )
	{
		auto addVisible = [&]( steamcompmgr_win_t *w )
		{
			const uint64_t ulCommitId = ( w && w->opacity ) ? window_last_done_commit_id( w ) : 0;
			if ( !ulCommitId )
				return;

			ulExternalOverlayState = ( ulExternalOverlayState * 31 + w->seq ) * 31 + w->opacity;
			// X11 overlays are left out because mangoapp commits after every game frame and would flood the stream.
			if ( win_is_layer_overlay( w ) )
				ulExternalOverlayState = ulExternalOverlayState * 31 + ulCommitId;
		};
		addVisible( pFocus->externalOverlayWindow );
		for ( steamcompmgr_win_t *extra : pFocus->extraExternalOverlayWindows )
			addVisible( extra );
	}

	steamcompmgr_win_t *pOverlay = ( !ulFocusAppId && pFocus->overlayWindow && pFocus->overlayWindow->opacity )
		? pFocus->overlayWindow : nullptr;
	const uint64_t ulOverlayCommitId = window_last_done_commit_id( pOverlay );
	const uint32_t uOverlayOpacity = ulOverlayCommitId ? pOverlay->opacity : 0;

	// If the commits are the same as they were last time, don't repaint and don't push a new buffer on the stream.
	static uint64_t s_ulLastFocusCommitId = 0;
	static uint64_t s_ulLastOverrideCommitId = 0;
	static uint64_t s_ulLastUnderlayCommitId = 0;
	static uint64_t s_ulLastDecorationCommitId = 0;
	static uint64_t s_ulLastExternalOverlayState = 0;
	static uint64_t s_ulLastOverlayCommitId = 0;
	static uint32_t s_uLastOverlayOpacity = 0;

	uint64_t ulFocusCommitId = window_last_done_commit_id( pFocus->focusWindow );
	uint64_t ulOverrideCommitId = window_last_done_commit_id( pFocus->overrideWindow );
	// Combine the underlay and decoration commits so damage to any of them, or a change
	// in the set itself, pushes a new frame.
	uint64_t ulUnderlayCommitId = 0;
	for ( steamcompmgr_win_t *underlay : pFocus->overrideUnderlayWindows )
		ulUnderlayCommitId = ulUnderlayCommitId * 31 + window_last_done_commit_id( underlay );

	uint64_t ulDecorationCommitId = 0;
	for ( steamcompmgr_win_t *decoration : pFocus->decorationWindows )
		ulDecorationCommitId = ulDecorationCommitId * 31 + window_last_done_commit_id( decoration );

	if ( ulFocusCommitId == s_ulLastFocusCommitId &&
	     ulOverrideCommitId == s_ulLastOverrideCommitId &&
	     ulUnderlayCommitId == s_ulLastUnderlayCommitId &&
	     ulDecorationCommitId == s_ulLastDecorationCommitId &&
	     ulExternalOverlayState == s_ulLastExternalOverlayState &&
	     ulOverlayCommitId == s_ulLastOverlayCommitId &&
	     uOverlayOpacity == s_uLastOverlayOpacity )
		return;

	s_ulLastFocusCommitId = ulFocusCommitId;
	s_ulLastOverrideCommitId = ulOverrideCommitId;
	s_ulLastUnderlayCommitId = ulUnderlayCommitId;
	s_ulLastDecorationCommitId = ulDecorationCommitId;
	s_ulLastExternalOverlayState = ulExternalOverlayState;
	s_ulLastOverlayCommitId = ulOverlayCommitId;
	s_uLastOverlayOpacity = uOverlayOpacity;

	uint32_t uWidth = s_pPipewireBuffer->texture->width();
	uint32_t uHeight = s_pPipewireBuffer->texture->height();

	const uint32_t uCompositeDebugBackup = g_uCompositeDebug;
	const uint32_t uBackupWidth = currentOutputWidth;
	const uint32_t uBackupHeight = currentOutputHeight;

	g_uCompositeDebug = 0;
	currentOutputWidth = uWidth;
	currentOutputHeight = uHeight;

	// Paint the windows we have onto the Pipewire stream.
	steamcompmgr_win_t *fit = pFocus->overrideWindow;

	// Leave room for the overlay painted below.
	const int nReservedLayers = ( ulOverlayCommitId ? 1 : 0 ) + ( pExternalOverlay ? 1 : 0 );
	frameInfo.nReservedLayers = nReservedLayers;

	paint_window( pFocus, pFocus->focusWindow, pFocus->focusWindow, &frameInfo, nullptr, PaintWindowFlag::SurfaceTree, 1.0f, fit );

	if ( !pFocus->focusWindow->isSteamStreamingClient )
		paint_override_underlays( pFocus, pFocus->focusWindow, &frameInfo, nullptr, nReservedLayers );

	if ( pFocus->overrideWindow && !pFocus->focusWindow->isSteamStreamingClient )
		paint_window( pFocus, pFocus->overrideWindow, pFocus->focusWindow, &frameInfo, nullptr,
			PaintWindowFlag::NoFilter | PaintWindowFlag::ClampToOutput, 1.0f, fit );

	if ( !pFocus->focusWindow->isSteamStreamingClient )
	{
		for ( steamcompmgr_win_t *decoration : pFocus->decorationWindows )
		{
			if ( frameInfo.layers.count() >= k_nMaxLayers - nReservedLayers )
				break;

			if ( decoration->opacity )
				paint_window( pFocus, decoration, pFocus->focusWindow, &frameInfo, nullptr, PaintWindowFlag::NoFilter, 1.0f, decoration );
		}
	}

	auto paintExternalOverlay = [&]( steamcompmgr_win_t *w )
	{
		gamescope::Rc<commit_t> lastCommit;
		get_window_last_done_commit( w, lastCommit );

		FrameInfo_t::Layer_t *pLayer = paint_window_commit( lastCommit, w, w, &frameInfo, nullptr,
			PaintWindowFlag::NoScale | PaintWindowFlag::NoFilter | ( cv_overlay_unmultiplied_alpha ? PaintWindowFlag::CoverageMode : 0 ) );

		// NoScale is 1:1 in stream pixels while X11 overlay content is laid out in output pixels.
		if ( pLayer && !win_is_layer_overlay( w ) )
		{
			const float flScale = std::max( uBackupWidth / float( uWidth ), uBackupHeight / float( uHeight ) );
			pLayer->scale.x *= flScale;
			pLayer->scale.y *= flScale;
		}
	};

	if ( pExternalOverlay )
		paintExternalOverlay( pExternalOverlay );

	if ( !ulFocusAppId )
	{
		const int nStillReserved = nReservedLayers - ( pExternalOverlay ? 1 : 0 );
		int nVisible = 0;
		for ( steamcompmgr_win_t *extra : pFocus->extraExternalOverlayWindows )
			nVisible += external_overlay_ready( extra ) ? 1 : 0;
		int nDrop = nVisible - ( k_nMaxLayers - nStillReserved - frameInfo.layers.count() );

		for ( steamcompmgr_win_t *extra : pFocus->extraExternalOverlayWindows )
		{
			if ( !external_overlay_ready( extra ) || nDrop-- > 0 )
				continue;

			paintExternalOverlay( extra );
		}
	}

	if ( ulOverlayCommitId )
	{
		paint_window( pFocus, pOverlay, pOverlay, &frameInfo, nullptr, PaintWindowFlag::DrawBorders | PaintWindowFlag::NoFilter |
				( cv_overlay_unmultiplied_alpha ? PaintWindowFlag::CoverageMode : 0 )  );
	}

	gamescope::Rc<CVulkanTexture> pRGBTexture = s_pPipewireBuffer->texture->isYcbcr()
		? vulkan_acquire_capture_texture( uWidth, uHeight, false, vulkan_get_rgb10_capture_format() )
		: gamescope::Rc<CVulkanTexture>{ s_pPipewireBuffer->texture };

	gamescope::Rc<CVulkanTexture> pYUVTexture = s_pPipewireBuffer->texture->isYcbcr() ? s_pPipewireBuffer->texture : nullptr;


	std::optional<uint64_t> oPipewireSequence = vulkan_screenshot( &frameInfo, pRGBTexture, pYUVTexture );
	// If we ever want the fat compositing path, use this.
	//std::optional<uint64_t> oPipewireSequence = vulkan_composite( &frameInfo, s_pPipewireBuffer->texture, false, pRGBTexture, false );

	g_uCompositeDebug = uCompositeDebugBackup;

	currentOutputWidth = uBackupWidth;
	currentOutputHeight = uBackupHeight;

	if ( oPipewireSequence )
	{
		vulkan_wait( *oPipewireSequence, true );

		push_pipewire_buffer( s_pPipewireBuffer );
		s_pPipewireBuffer = nullptr;
	}
}
#endif

gamescope::ConVar<int> cv_cursor_composite{ "cursor_composite", 1, "0 = Never composite a cursor. 1 = Composite cursor when not nested. 2 = Always composite a cursor manually" };
bool ShouldDrawCursor()
{
	if ( cv_cursor_composite == 2 )
		return true;

	if ( cv_cursor_composite == 0 )
		return false;

	if ( g_bForceRelativeMouse )
		return true;

	global_focus_t *pFocus = GetCurrentFocus();
	if ( !pFocus )
		return false;

	if ( !pFocus->GetNestedHints() )
		return true;

	return pFocus->GetNestedHints()->ShouldPaintCursor();
}

static void ForwardVROverlayTargets()
{
	gamescope_xwayland_server_t *server = NULL;
	for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
	{
		for ( steamcompmgr_win_t *w = server->ctx->list; w; w = w->xwayland().next )
		{
			if ( w->oulTargetVROverlay && w->bNeedsForwarding )
			{
				gamescope::Rc<commit_t> lastCommit;
				get_window_last_done_commit( w, lastCommit );
				if ( !lastCommit )
					continue;

                gamescope::IBackendFb* pFb = lastCommit->vulkanTex->GetBackendFb();
				if ( !pFb )
					continue;

				const uint64_t ulOverlayHandle = *w->oulTargetVROverlay;
				GetBackend()->ForwardFramebuffer( w->pForwarderPlane, pFb, &ulOverlayHandle );

				w->bNeedsForwarding = false;
			}
		}
	}

	gpuvis_trace_printf( "Forward VR Overlays" );
}

gamescope::ConVar<bool> cv_paint_primary_plane{ "paint_primary_plane", true };
gamescope::ConVar<bool> cv_paint_override_redirect_plane{ "paint_override_redirect_plane", true };
gamescope::ConVar<bool> cv_paint_steam_overlay_plane{ "paint_steam_overlay_plane", true };
gamescope::ConVar<bool> cv_paint_external_overlay_plane{ "paint_external_overlay_plane", true };
gamescope::ConVar<bool> cv_paint_cursor_plane{ "paint_cursor_plane", true };
gamescope::ConVar<bool> cv_paint_mura_plane{ "paint_mura_plane", true };

static void
paint_all( global_focus_t *pFocus, bool async, bool bRepeatFrame )
{
	if ( !pFocus )
		return;

	gamescope::IBackendConnector *pConnector = pFocus->pVirtualConnector.get();
	if ( !pConnector )
		pConnector = GetBackend()->GetCurrentConnector();

	gamescope_xwayland_server_t *root_server = wlserver_get_xwayland_server(0);
	xwayland_ctx_t *root_ctx = root_server->ctx.get();

	static long long int paintID = 0;

	const uint32_t uColorMgmtSerial = g_ColorMgmt.serial;
	update_color_mgmt();

	// New LUTs need a fresh composite even when nothing was damaged.
	if ( g_ColorMgmt.serial != uColorMgmtSerial )
		bRepeatFrame = false;

	paintID++;
	gpuvis_trace_begin_ctx_printf( paintID, "paint_all" );
	steamcompmgr_win_t	*w;
	steamcompmgr_win_t	*overlay;
	steamcompmgr_win_t *externalOverlay;
	steamcompmgr_win_t	*notification;
	steamcompmgr_win_t	*override;
	steamcompmgr_win_t *input;
	steamcompmgr_win_t *fit;

	unsigned int currentTime = get_time_in_milliseconds();
	bool fadingOut = ( currentTime - pFocus->uFadeOutStartTime < g_FadeOutDuration || pFocus->bPendingFade ) && pFocus->HeldCommits[HELD_COMMIT_FADE] != nullptr;

	w = pFocus->focusWindow;
	overlay = pFocus->overlayWindow;
	externalOverlay = pFocus->externalOverlayWindow;
	notification = pFocus->notificationWindow;
	override = pFocus->overrideWindow;
	input = pFocus->inputFocusWindow;
	// Decide the fit target once so the window planes and the cursor plane agree.
	fit = override;

	if (++frameCounter == 300)
	{
		currentFrameRate = 300 * 1000.0f / (currentTime - lastSampledFrameTime);
		lastSampledFrameTime = currentTime;
		frameCounter = 0;

		stats_printf( "fps=%f\n", currentFrameRate );

		if ( window_is_steam( w ) )
		{
			stats_printf( "focus=steam\n" );
		}
		else
		{
			stats_printf( "focus=%i\n", w ? w->appID : 0 );
		}
	}

	struct FrameInfo_t frameInfo = {};
	frameInfo.applyOutputColorMgmt = g_ColorMgmt.pending.enabled;
	frameInfo.outputEncodingEOTF = g_ColorMgmt.pending.outputEncodingEOTF;
	frameInfo.allowVRR = cv_adaptive_sync;
	frameInfo.bRepeatFrame = bRepeatFrame;
	frameInfo.bFadingOut = fadingOut;
	frameInfo.eUpscaleFilter = pFocus->eUpscaleFilter;
	frameInfo.eUpscaleScaler = pFocus->eUpscaleScaler;
	frameInfo.nUpscaleSharpness = pFocus->nUpscaleSharpness;

	// Leave room for the layers painted after these, so an underlay and a pile of helper windows
	// cannot push out the Steam overlay or the cursor. The mura plane is not reserved and yields
	// when the frame is full.
	int nReservedLayers = 1; // cursor
	if ( externalOverlay && externalOverlay->opacity && cv_paint_external_overlay_plane )
		nReservedLayers++;
	if ( cv_paint_steam_overlay_plane &&
		 ( ( overlay && overlay->opacity ) ||
		   ( !GetBackend()->UsesVulkanSwapchain() && GetBackend()->IsSessionBased() ) ) )
		nReservedLayers++;
	if ( notification && notification->opacity )
		nReservedLayers++;
	frameInfo.nReservedLayers = nReservedLayers;

	// If the window we'd paint as the base layer is the streaming client,
	// find the video underlay and put it up first in the scenegraph
	if ( cv_paint_primary_plane )
	{
		if ( w )
		{
			if ( w->isSteamStreamingClient == true )
			{
				steamcompmgr_win_t *videow = NULL;
				bool bHasVideoUnderlay = false;

				gamescope_xwayland_server_t *server = NULL;
				for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
				{
					for ( videow = server->ctx->list; videow; videow = videow->xwayland().next )
					{
						if ( videow->isSteamStreamingClientVideo == true )
						{
							// TODO: also check matching AppID so we can have several pairs
							paint_window(pFocus, videow, videow, &frameInfo, pFocus->cursor, PaintWindowFlag::BasePlane | PaintWindowFlag::DrawBorders);
							bHasVideoUnderlay = true;
							break;
						}
					}
				}
				
				int nOldLayerCount = frameInfo.layers.count();

				uint32_t flags = 0;
				if ( !bHasVideoUnderlay )
					flags |= PaintWindowFlag::BasePlane;
				paint_window(pFocus, w, w, &frameInfo, pFocus->cursor, flags);
				if ( pFocus == GetCurrentMouseFocus() )
					update_touch_scaling( &frameInfo );
				
				// paint UI unless it's fully hidden, which it communicates to us through opacity=0
				// we paint it to extract scaling coefficients above, then remove the layer if one was added
				if ( w->opacity == TRANSLUCENT && bHasVideoUnderlay && nOldLayerCount < frameInfo.layers.count() )
					frameInfo.layers.pop();
			}
			else
			{
				if ( fadingOut )
				{
					float opacityScale = pFocus->bPendingFade
						? 0.0f
						: ((currentTime - pFocus->uFadeOutStartTime) / (float)g_FadeOutDuration);
			
					paint_cached_base_layer(pFocus->HeldCommits[HELD_COMMIT_FADE], pFocus->CachedPlanes[HELD_COMMIT_FADE], &frameInfo, 1.0f - opacityScale, false);
					paint_window(pFocus, w, w, &frameInfo, pFocus->cursor, PaintWindowFlag::BasePlane | PaintWindowFlag::FadeTarget | PaintWindowFlag::DrawBorders, opacityScale, fit);
				}
				else
				{
					{
						if ( pFocus->HeldCommits[HELD_COMMIT_FADE] != nullptr )
						{
							pFocus->HeldCommits[HELD_COMMIT_FADE] = nullptr;
							pFocus->bPendingFade = false;
							pFocus->uFadeOutStartTime = 0;
							pFocus->fadeWindow = None;
						}
					}
					// Just draw focused window as normal, be it Steam or the game
					paint_window(pFocus, w, w, &frameInfo, pFocus->cursor, PaintWindowFlag::BasePlane | PaintWindowFlag::DrawBorders, 1.0f, fit);

					bool needsScaling = frameInfo.layers.get( 0 ).scale.x < 0.999f && frameInfo.layers.get( 0 ).scale.y < 0.999f;
					GamescopeUpscaleFilter eLayer0Filter = ResolveUpscaleFilter( frameInfo.eUpscaleFilter, frameInfo.layers.get( 0 ).colorspace, frameInfo.layers.get( 0 ).isYcbcr() );
					frameInfo.useFSRLayer0 = eLayer0Filter == GamescopeUpscaleFilter::FSR && needsScaling;
					frameInfo.useNISLayer0 = eLayer0Filter == GamescopeUpscaleFilter::NIS && needsScaling;
					frameInfo.useSGSRLayer0 = eLayer0Filter == GamescopeUpscaleFilter::SGSR && needsScaling;
				}
				if ( pFocus == GetCurrentMouseFocus() )
					update_touch_scaling( &frameInfo );
			}
		}
		else
		{
			if ( pFocus->HeldCommits[HELD_COMMIT_BASE] != nullptr )
			{
				float opacityScale = 1.0f;
				if ( fadingOut )
				{
					opacityScale = pFocus->bPendingFade
						? 0.0f
						: ((currentTime - pFocus->uFadeOutStartTime) / (float)g_FadeOutDuration);
				}

				paint_cached_base_layer( pFocus->HeldCommits[HELD_COMMIT_BASE], pFocus->CachedPlanes[HELD_COMMIT_BASE], &frameInfo, opacityScale, true );
			}
		}
	}

	// TODO: We want to paint this at the same scale as the normal window and probably
	// with an offset.
	// Josh: No override if we're streaming video
	// as we will have too many layers. Better to be safe than sorry.
	if ( w && !w->isSteamStreamingClient && cv_paint_override_redirect_plane )
		paint_override_underlays( pFocus, w, &frameInfo, pFocus->cursor, nReservedLayers );

	if ( override && w && !w->isSteamStreamingClient && cv_paint_override_redirect_plane )
	{
		paint_window(pFocus, override, w, &frameInfo, pFocus->cursor,
			PaintWindowFlag::NoFilter | PaintWindowFlag::ClampToOutput, 1.0f, fit);
		// Don't update touch scaling for frameInfo. We don't ever make it our
		// wlserver_mousefocus window.
		//update_touch_scaling( &frameInfo );
	}

	// Decorations (eg. Xalia's highlight) paint like overrides, above them.
	if ( w && !w->isSteamStreamingClient && cv_paint_override_redirect_plane )
	{
		for ( steamcompmgr_win_t *decoration : pFocus->decorationWindows )
		{
			if ( frameInfo.layers.count() >= k_nMaxLayers - nReservedLayers )
			{
				focus_log.debugf( "Dropping remaining decoration windows, out of layers" );
				break;
			}

			if ( decoration->opacity )
				paint_window( pFocus, decoration, w, &frameInfo, pFocus->cursor, PaintWindowFlag::NoFilter, 1.0f, decoration );
		}
	}

	// If we have any layers that aren't a cursor or overlay, then we have valid contents for presentation.
	const bool bValidContents = frameInfo.layers.count() > 0;

	if ( cv_paint_external_overlay_plane )
	{
		const PaintWindowFlags uExternalOverlayFlags = PaintWindowFlag::NoScale | PaintWindowFlag::NoFilter |
			( cv_overlay_unmultiplied_alpha ? PaintWindowFlag::CoverageMode : 0 );
		int nStillReserved = nReservedLayers;

		if ( externalOverlay && externalOverlay->opacity )
		{
			paint_window( pFocus, externalOverlay, externalOverlay, &frameInfo, pFocus->cursor, uExternalOverlayFlags );
			nStillReserved--;

			if ( externalOverlay == pFocus->inputFocusWindow && pFocus == GetCurrentMouseFocus() )
				update_touch_scaling( &frameInfo );
		}

		int nVisible = 0;
		for ( steamcompmgr_win_t *extra : pFocus->extraExternalOverlayWindows )
			nVisible += external_overlay_ready( extra ) ? 1 : 0;
		int nDrop = nVisible - ( k_nMaxLayers - nStillReserved - frameInfo.layers.count() );
		if ( nDrop > 0 )
			focus_log.debugf( "Dropping %d external overlays, out of layers", nDrop );

		for ( steamcompmgr_win_t *extra : pFocus->extraExternalOverlayWindows )
		{
			if ( !external_overlay_ready( extra ) || nDrop-- > 0 )
				continue;

			paint_window( pFocus, extra, extra, &frameInfo, pFocus->cursor, uExternalOverlayFlags );
		}
	}

	if ( cv_paint_steam_overlay_plane )
	{
		if (overlay && overlay->opacity )
		{
			paint_window(pFocus, overlay, overlay, &frameInfo, pFocus->cursor, PaintWindowFlag::DrawBorders | PaintWindowFlag::NoFilter |
				( cv_overlay_unmultiplied_alpha ? PaintWindowFlag::CoverageMode : 0 )  );

			if ( overlay == pFocus->inputFocusWindow && pFocus == GetCurrentMouseFocus() )
				update_touch_scaling( &frameInfo );
		}
		else if ( !GetBackend()->UsesVulkanSwapchain() && GetBackend()->IsSessionBased() )
		{
			auto tex = vulkan_get_hacky_blank_texture();
			if ( tex != nullptr && frameInfo.layers.count() < k_nMaxLayers )
			{
				// HACK! HACK HACK HACK
				// To avoid stutter when toggling the overlay on 
				FrameInfo_t::Layer_t *layer = frameInfo.layers.push();
				assert( layer );


				layer->scale.x = g_nOutputWidth == tex->width() ? 1.0f : tex->width() / (float)g_nOutputWidth;
				layer->scale.y = g_nOutputHeight == tex->height() ? 1.0f : tex->height() / (float)g_nOutputHeight;
				layer->offset.x = 0.0f;
				layer->offset.y = 0.0f;
				layer->opacity = 1.0f; // BLAH
				layer->zpos = g_zposOverlay;
				layer->applyColorMgmt = g_ColorMgmt.pending.enabled;
				layer->eAlphaBlendingMode = cv_overlay_unmultiplied_alpha ? ALPHA_BLENDING_MODE_COVERAGE : ALPHA_BLENDING_MODE_PREMULTIPLIED;

				layer->colorspace = GAMESCOPE_APP_TEXTURE_COLORSPACE_LINEAR;
				layer->hdr_metadata_blob = nullptr;
				layer->ctm = nullptr;
				layer->tex = tex;

				layer->filter = GamescopeUpscaleFilter::NEAREST;
				layer->blackBorder = true;
			}
		}
	}
	
	if (notification)
	{
		if (notification->opacity)
		{
			paint_window(pFocus, notification, notification, &frameInfo, pFocus->cursor, PaintWindowFlag::NotificationMode | PaintWindowFlag::NoFilter);
		}
	}

	if (input)
	{
		// Make sure to un-dirty the texture before we do any painting logic.
		// We determine whether we are grabbed etc this way.
		pFocus->cursor->undirty();
	}

	// Draw cursor if we need to
	if (input && ShouldDrawCursor() && cv_paint_cursor_plane) {
		pFocus->cursor->paint(
			input, w == input ? fit : nullptr,
			&frameInfo);
	}

	if ( !bValidContents || GetBackend()->IsPaused() )
	{
		return;
	}

	unsigned int blurFadeTime = get_time_in_milliseconds() - g_BlurFadeStartTime;
	bool blurFading = blurFadeTime < g_BlurFadeDuration;
	BlurMode currentBlurMode = blurFading ? std::max(g_BlurMode, g_BlurModeOld) : g_BlurMode;

	if (currentBlurMode && !(frameInfo.layers.count() <= 1 && currentBlurMode == BLUR_MODE_COND))
	{
		frameInfo.blurLayer0 = currentBlurMode;
		frameInfo.blurRadius = g_BlurRadius;

		if (blurFading)
		{
			float ratio = blurFadeTime / (float) g_BlurFadeDuration;
			bool fadingIn = g_BlurMode > g_BlurModeOld;

			if (!fadingIn)
				ratio = 1.0 - ratio;

			frameInfo.blurRadius = ratio * g_BlurRadius;
		}

		frameInfo.useFSRLayer0 = false;
		frameInfo.useNISLayer0 = false;
		frameInfo.useSGSRLayer0 = false;
	}

	pFocus->eActiveUpscaler = GamescopeUpscaleFilter::LINEAR;
	if ( frameInfo.useFSRLayer0 )
		pFocus->eActiveUpscaler = GamescopeUpscaleFilter::FSR;
	else if ( frameInfo.useNISLayer0 )
		pFocus->eActiveUpscaler = GamescopeUpscaleFilter::NIS;
	else if ( frameInfo.useSGSRLayer0 )
		pFocus->eActiveUpscaler = GamescopeUpscaleFilter::SGSR;
	// A full blur draws layer 0 from the blurred image, so its filter never runs.
	else if ( frameInfo.layers.count() && !frameInfo.layers.get( 0 ).isScreenSize() && frameInfo.blurLayer0 != BLUR_MODE_ALWAYS )
	{
		switch ( frameInfo.layers.get( 0 ).filter )
		{
			case GamescopeUpscaleFilter::NEAREST:
			case GamescopeUpscaleFilter::PIXEL:
				pFocus->eActiveUpscaler = frameInfo.layers.get( 0 ).filter;
				break;
			default:
				break;
		}
	}
	if ( const auto& heldCommit = pFocus->HeldCommits[HELD_COMMIT_BASE];
		 heldCommit && heldCommit->upscaledTexture && frameInfo.layers.count() && frameInfo.layers.get( 0 ).tex == heldCommit->upscaledTexture->pTexture )
		pFocus->eActiveUpscaler = ResolveUpscaleFilter( heldCommit->upscaledTexture->eFilter, heldCommit->colorspace(), heldCommit->vulkanTex->isYcbcr() );

	g_bFirstFrame = false;

	update_app_target_refresh_cycle();

	const bool bSupportsDynamicRefresh = pConnector && !pConnector->GetValidDynamicRefreshRates().empty();
	if ( bSupportsDynamicRefresh )
	{
		auto rates = pConnector->GetValidDynamicRefreshRates();

		int nDynamicRefreshHz = g_nDynamicRefreshRate[GetBackend()->GetScreenType()];

		int nTargetRefreshHz = nDynamicRefreshHz && steamcompmgr_window_should_refresh_switch( pFocus->focusWindow )
			? nDynamicRefreshHz
			: int( rates[ rates.size() - 1 ] );

		uint64_t now = get_time_in_nanos();

		// The actual output hz generated by the mode, could be off by one either side, due to rounding.
		//
		// Check what we cached for the current dynamic refresh Hz we put in -- otherwise, convert
		// g_nOutputRefresh -> Hz rounded.
		int32_t nCurrentDynamicOutputHz = g_nDynamicRefreshHz
			? g_nDynamicRefreshHz
			: gamescope::ConvertmHzToHz( g_nOutputRefresh );

		if ( nCurrentDynamicOutputHz == nTargetRefreshHz )
		{
			g_uDynamicRefreshEqualityTime = now;
		}
		else if ( g_uDynamicRefreshEqualityTime + g_uDynamicRefreshDelay < now )
		{
			GetBackend()->HackTemporarySetDynamicRefresh( nTargetRefreshHz );
		}
	}

	bool bDoMuraCompensation = is_mura_correction_enabled() && frameInfo.layers.count() && frameInfo.layers.count() < k_nMaxLayers && cv_paint_mura_plane;
	if ( bDoMuraCompensation )
	{
		auto& MuraCorrectionImage = s_MuraCorrectionImage[GetBackend()->GetScreenType()];
		FrameInfo_t::Layer_t *layer = frameInfo.layers.push();
		assert( layer );

		layer->applyColorMgmt = false;
		layer->scale = vec2_t{ 1.0f, 1.0f };
		layer->blackBorder = true;
		layer->colorspace = GAMESCOPE_APP_TEXTURE_COLORSPACE_PASSTHRU;
		layer->hdr_metadata_blob = nullptr;
		layer->opacity = 1.0f;
		layer->zpos = g_zposMuraCorrection;
		layer->filter = GamescopeUpscaleFilter::NEAREST;
		layer->tex = MuraCorrectionImage;
		layer->ctm = s_MuraCTMBlob[GetBackend()->GetScreenType()];

		// Blending needs to be done in Gamma 2.2 space for mura correction to work.
		frameInfo.applyOutputColorMgmt = false;
	}

	for (uint32_t i = 0; i < EOTF_Count; i++)
	{
		if ( g_ColorMgmtLuts[i].HasLuts() )
		{
			frameInfo.shaperLut[i] = g_ColorMgmtLuts[i].vk_lut1d;
			frameInfo.lut3D[i] = g_ColorMgmtLuts[i].vk_lut3d;
		}
	}

	if ( pConnector && pConnector->Present( &frameInfo, async ) != 0 )
	{
		return;
	}

	// A torn frame can be replaced before the next vblank pass reports it.
	commit_t *pTornCommit = async && pConnector ? pFocus->HeldCommits[ HELD_COMMIT_BASE ].get() : nullptr;
	if ( pTornCommit && pTornCommit->present_timing.serial )
	{
		wlserver_emit_and_wait( [&]
		{
			wlserver_present_timing_report( pTornCommit->present_timing, pTornCommit->present_time, pTornCommit->latch_time,
				pTornCommit->predicted_present_time, pTornCommit->earliest_present_time, pTornCommit->earliest_latch_time );
		} );
	}

	std::optional<gamescope::GamescopeScreenshotInfo> oScreenshotInfo =
		gamescope::CScreenshotManager::Get().ProcessPendingScreenshot();

	if ( oScreenshotInfo )
	{
		std::filesystem::path path = std::filesystem::path{ oScreenshotInfo->szScreenshotPath };

		uint32_t drmCaptureFormat = DRM_FORMAT_INVALID;

		if ( path.extension() == ".avif" )
			drmCaptureFormat = vulkan_get_rgb10_capture_format();
		else if ( path.extension() == ".png" )
			drmCaptureFormat = DRM_FORMAT_XRGB8888;
		else if ( path.extension() == ".bin" && path.stem().extension() == ".nv12" )
			drmCaptureFormat = DRM_FORMAT_NV12;
		else
			xwm_log.errorf( "Unsupported extension for a screenshot: %s", path.extension().string().c_str() );

		// Repaint base-plane-only screenshots at the game's render resolution to preserve supersampling.
		commit_t *pFocusCommit = nullptr;
		if ( oScreenshotInfo->eScreenshotType == GAMESCOPE_CONTROL_SCREENSHOT_TYPE_BASE_PLANE_ONLY &&
			 drmCaptureFormat != DRM_FORMAT_NV12 &&
			 pFocus->focusWindow != nullptr )
			pFocusCommit = get_window_last_done_commit_peek( pFocus->focusWindow );

		const bool bRenderSizeScreenshot = pFocusCommit && pFocusCommit->vulkanTex;

		const uint32_t uScreenshotWidth = bRenderSizeScreenshot ? pFocusCommit->vulkanTex->width() : g_nOutputWidth;
		const uint32_t uScreenshotHeight = bRenderSizeScreenshot ? pFocusCommit->vulkanTex->height() : g_nOutputHeight;

		gamescope::Rc<CVulkanTexture> pScreenshotTexture;
		if ( drmCaptureFormat != DRM_FORMAT_INVALID )
			pScreenshotTexture = vulkan_acquire_screenshot_texture( uScreenshotWidth, uScreenshotHeight, false, drmCaptureFormat );

		// Logical-sized scratch keeps NV12 captures unrotated and off the live output image.
		gamescope::Rc<CVulkanTexture> pRGBTexture;
		if ( pScreenshotTexture && drmCaptureFormat == DRM_FORMAT_NV12 )
		{
			pRGBTexture = vulkan_acquire_capture_texture( g_nOutputWidth, g_nOutputHeight, false, vulkan_get_rgb10_capture_format() );
			if ( !pRGBTexture )
				pScreenshotTexture = nullptr;
		}

		if ( pScreenshotTexture )
		{
			bool bHDRScreenshot = path.extension() == ".avif" &&
								  frameInfo.layers.count() > 0 &&
								  ColorspaceIsHDR( frameInfo.layers.get( 0 ).colorspace ) &&
								  oScreenshotInfo->eScreenshotType != GAMESCOPE_CONTROL_SCREENSHOT_TYPE_SCREEN_BUFFER;

			if ( drmCaptureFormat == DRM_FORMAT_NV12 || oScreenshotInfo->eScreenshotType != GAMESCOPE_CONTROL_SCREENSHOT_TYPE_SCREEN_BUFFER )
			{
				// Basically no color mgmt applied for screenshots. (aside from being able to handle HDR content with LUTs)
				for ( uint32_t nInputEOTF = 0; nInputEOTF < EOTF_Count; nInputEOTF++ )
				{
					auto& luts = bHDRScreenshot ? g_ScreenshotColorMgmtLutsHDR : g_ScreenshotColorMgmtLuts;
					frameInfo.lut3D[nInputEOTF] = luts[nInputEOTF].vk_lut3d;
					frameInfo.shaperLut[nInputEOTF] = luts[nInputEOTF].vk_lut1d;
				}

				if ( oScreenshotInfo->eScreenshotType == GAMESCOPE_CONTROL_SCREENSHOT_TYPE_BASE_PLANE_ONLY )
				{
					// Remove everything but base planes from the screenshot.
					for (int i = 0; i < frameInfo.layers.count(); i++)
					{
						if (frameInfo.layers.get( i ).zpos >= (int)g_zposExternalOverlay)
						{
							frameInfo.layers.truncate( i );
							break;
						}
					}
				}
				else
				{
					if ( is_mura_correction_enabled() )
					{
						// Remove the last layer which is for mura...
						for (int i = 0; i < frameInfo.layers.count(); i++)
						{
							if (frameInfo.layers.get( i ).zpos >= (int)g_zposMuraCorrection)
							{
								frameInfo.layers.truncate( i );
								break;
							}
						}
					}
				}

				// Re-enable output color management (blending) if it was disabled by mura.
				frameInfo.applyOutputColorMgmt = true;
			}

			frameInfo.outputEncodingEOTF = bHDRScreenshot ? EOTF_PQ : EOTF_Gamma22;

			uint32_t uCompositeDebugBackup = g_uCompositeDebug;

			if ( oScreenshotInfo->eScreenshotType != GAMESCOPE_CONTROL_SCREENSHOT_TYPE_SCREEN_BUFFER )
			{
				g_uCompositeDebug = 0;
			}

			std::optional<uint64_t> oScreenshotSeq;
			if ( drmCaptureFormat == DRM_FORMAT_NV12 )
				oScreenshotSeq = vulkan_composite( &frameInfo, pScreenshotTexture, false, pRGBTexture );
			else if ( oScreenshotInfo->eScreenshotType == GAMESCOPE_CONTROL_SCREENSHOT_TYPE_FULL_COMPOSITION ||
					  oScreenshotInfo->eScreenshotType == GAMESCOPE_CONTROL_SCREENSHOT_TYPE_SCREEN_BUFFER )
				oScreenshotSeq = vulkan_composite( &frameInfo, nullptr, false, pScreenshotTexture );
			else if ( bRenderSizeScreenshot )
			{
				FrameInfo_t screenshotFrameInfo{};
				screenshotFrameInfo.eUpscaleScaler = frameInfo.eUpscaleScaler;
				screenshotFrameInfo.applyOutputColorMgmt = true;
				screenshotFrameInfo.outputEncodingEOTF = bHDRScreenshot ? EOTF_PQ : EOTF_Gamma22;
				for ( uint32_t nInputEOTF = 0; nInputEOTF < EOTF_Count; nInputEOTF++ )
				{
					auto& luts = bHDRScreenshot ? g_ScreenshotColorMgmtLutsHDR : g_ScreenshotColorMgmtLuts;
					screenshotFrameInfo.lut3D[nInputEOTF] = luts[nInputEOTF].vk_lut3d;
					screenshotFrameInfo.shaperLut[nInputEOTF] = luts[nInputEOTF].vk_lut1d;
				}

				paint_window( pFocus, pFocus->focusWindow, pFocus->focusWindow, &screenshotFrameInfo, nullptr, PaintWindowFlag::SubpixelOffsets | PaintWindowFlag::SurfaceTree, 1.0f, pFocus->overrideWindow );
				if ( !pFocus->focusWindow->isSteamStreamingClient )
					paint_override_underlays( pFocus, pFocus->focusWindow, &screenshotFrameInfo, nullptr, 0, PaintWindowFlag::SubpixelOffsets );
				if ( pFocus->overrideWindow && !pFocus->focusWindow->isSteamStreamingClient )
					paint_window( pFocus, pFocus->overrideWindow, pFocus->focusWindow, &screenshotFrameInfo, nullptr,
						PaintWindowFlag::NoFilter | PaintWindowFlag::ClampToOutput | PaintWindowFlag::SubpixelOffsets, 1.0f, pFocus->overrideWindow );
				if ( !pFocus->focusWindow->isSteamStreamingClient )
				{
					for ( steamcompmgr_win_t *decoration : pFocus->decorationWindows )
					{
						if ( decoration->opacity )
							paint_window( pFocus, decoration, pFocus->focusWindow, &screenshotFrameInfo, nullptr,
								PaintWindowFlag::NoFilter | PaintWindowFlag::SubpixelOffsets, 1.0f, decoration );
					}
				}

				// Scale the displayed layout so the focus buffer lands 1:1 in the capture.
				const vec2_t focusOffset = screenshotFrameInfo.layers.get( 0 ).offset;
				const vec2_t focusScale = screenshotFrameInfo.layers.get( 0 ).scale;
				for ( int i = 0; i < screenshotFrameInfo.layers.count(); i++ )
				{
					FrameInfo_t::Layer_t &layer = screenshotFrameInfo.layers.get( i );
					layer.offset.x = ( layer.offset.x - focusOffset.x ) * focusScale.x;
					layer.offset.y = ( layer.offset.y - focusOffset.y ) * focusScale.y;
					layer.scale.x /= focusScale.x;
					layer.scale.y /= focusScale.y;
				}

				const uint32_t uBackupWidth = currentOutputWidth;
				const uint32_t uBackupHeight = currentOutputHeight;
				currentOutputWidth = uScreenshotWidth;
				currentOutputHeight = uScreenshotHeight;

				oScreenshotSeq = vulkan_screenshot( &screenshotFrameInfo, pScreenshotTexture, nullptr );

				currentOutputWidth = uBackupWidth;
				currentOutputHeight = uBackupHeight;
			}
			else
				oScreenshotSeq = vulkan_screenshot( &frameInfo, pScreenshotTexture, nullptr );

			if ( oScreenshotInfo->eScreenshotType != GAMESCOPE_CONTROL_SCREENSHOT_TYPE_SCREEN_BUFFER )
			{
				g_uCompositeDebug = uCompositeDebugBackup;
			}

			if ( !oScreenshotSeq )
			{
				xwm_log.errorf("vulkan_screenshot failed");
				return;
			}

			vulkan_wait( *oScreenshotSeq, false );

			uint16_t maxCLLNits = 0;
			uint16_t maxFALLNits = 0;

			if ( bHDRScreenshot )
			{
				// Unfortunately games give us very bogus values here.
				// Thus we don't really use them.
				// Instead rely on the display it was initially tonemapped for.
				//if ( g_ColorMgmt.current.appHDRMetadata )
				//{
				//	maxCLLNits = g_ColorMgmt.current.appHDRMetadata->metadata.hdmi_metadata_type1.max_cll;
				//	maxFALLNits = g_ColorMgmt.current.appHDRMetadata->metadata.hdmi_metadata_type1.max_fall;
				//}

				if ( !maxCLLNits && !maxFALLNits )
				{
					if ( pConnector )
					{
						maxCLLNits = pConnector->GetHDRInfo().uMaxContentLightLevel;
						maxFALLNits = pConnector->GetHDRInfo().uMaxFrameAverageLuminance;
					}
				}

				if ( !maxCLLNits && !maxFALLNits )
				{
					maxCLLNits = g_ColorMgmt.pending.flInternalDisplayBrightness;
					maxFALLNits = g_ColorMgmt.pending.flInternalDisplayBrightness * 0.8f;
				}
			}

			std::thread screenshotThread = std::thread([=] {
				pthread_setname_np( pthread_self(), "gamescope-scrsh" );

				const uint8_t *mappedData = pScreenshotTexture->mappedData();
				const uint32_t width = pScreenshotTexture->width();
				const uint32_t height = pScreenshotTexture->height();

				bool bScreenshotSuccess = false;

				if ( pScreenshotTexture->format() == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
				     pScreenshotTexture->format() == VK_FORMAT_A2B10G10R10_UNORM_PACK32 )
				{
					// Make our own copy of the image to remove the alpha channel.
					constexpr uint32_t kCompCnt = 3;
					auto imageData = std::vector<uint16_t>( width * height * kCompCnt );

					// R sits at bits 20-29 for XRGB, 0-9 for XBGR. B mirrors it.
					const uint32_t uRedShift = pScreenshotTexture->format() == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ? 20 : 0;
					const uint32_t uBlueShift = 20 - uRedShift;

					for (uint32_t y = 0; y < height; y++)
					{
						for (uint32_t x = 0; x < width; x++)
						{
							uint32_t *pInPixel = (uint32_t *)&mappedData[(y * pScreenshotTexture->rowPitch()) + x * (32 / 8)];
							uint32_t uInPixel = *pInPixel;

							imageData[y * width * kCompCnt + x * kCompCnt + 0] = (uInPixel >> uRedShift)  & 0b1111111111;
							imageData[y * width * kCompCnt + x * kCompCnt + 1] = (uInPixel >> 10) & 0b1111111111;
							imageData[y * width * kCompCnt + x * kCompCnt + 2] = (uInPixel >> uBlueShift) & 0b1111111111;
						}
					}

					assert( HAVE_AVIF );
#if HAVE_AVIF
					avifResult avifResult = AVIF_RESULT_OK;

					avifImage *pAvifImage = avifImageCreate( width, height, 10, AVIF_PIXEL_FORMAT_YUV444 );
					defer( avifImageDestroy( pAvifImage ) );
					pAvifImage->yuvRange = AVIF_RANGE_FULL;
					pAvifImage->colorPrimaries = bHDRScreenshot ? AVIF_COLOR_PRIMARIES_BT2020 : AVIF_COLOR_PRIMARIES_BT709;
					pAvifImage->transferCharacteristics = bHDRScreenshot ? AVIF_TRANSFER_CHARACTERISTICS_SMPTE2084 : AVIF_TRANSFER_CHARACTERISTICS_SRGB;
					// We are not actually using YUV, but storing raw GBR (yes not RGB) data
					// This does not compress as well, but is always lossless!
					pAvifImage->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_IDENTITY;

					if ( oScreenshotInfo->eScreenshotType == GAMESCOPE_CONTROL_SCREENSHOT_TYPE_SCREEN_BUFFER )
					{
						// When dumping the screen output buffer for debugging,
						// mark the primaries as UNKNOWN as stuff has likely been transformed
						// to native if HDR on Deck OLED etc.
						// We want everything to be seen unadulterated by a viewer/image editor.
						pAvifImage->colorPrimaries = AVIF_COLOR_PRIMARIES_UNKNOWN;
					}

					if ( bHDRScreenshot )
					{
						pAvifImage->clli.maxCLL = maxCLLNits;
						pAvifImage->clli.maxPALL = maxFALLNits;
					}

					avifRGBImage rgbAvifImage{};
					avifRGBImageSetDefaults( &rgbAvifImage, pAvifImage );
					rgbAvifImage.format = AVIF_RGB_FORMAT_RGB;
					rgbAvifImage.ignoreAlpha = AVIF_TRUE;

					rgbAvifImage.pixels = (uint8_t *)imageData.data();
					rgbAvifImage.rowBytes = width * kCompCnt * sizeof( uint16_t );

					if ( ( avifResult = avifImageRGBToYUV( pAvifImage, &rgbAvifImage ) ) != AVIF_RESULT_OK ) // Not really! See Matrix Coefficients IDENTITY above.
					{
						xwm_log.errorf( "Failed to convert RGB to YUV: %u", avifResult );
						return;
					}

					avifEncoder *pEncoder = avifEncoderCreate();
					defer( avifEncoderDestroy( pEncoder ) );
					pEncoder->quality = AVIF_QUALITY_LOSSLESS;
					pEncoder->qualityAlpha = AVIF_QUALITY_LOSSLESS;
					pEncoder->speed = AVIF_SPEED_FASTEST;

					if ( ( avifResult = avifEncoderAddImage( pEncoder, pAvifImage, 1, AVIF_ADD_IMAGE_FLAG_SINGLE ) ) != AVIF_RESULT_OK )
					{
						xwm_log.errorf( "Failed to add image to avif encoder: %u", avifResult );
						return;
					}

					avifRWData avifOutput = AVIF_DATA_EMPTY;
					defer( avifRWDataFree( &avifOutput ) );
					if ( ( avifResult = avifEncoderFinish( pEncoder, &avifOutput ) ) != AVIF_RESULT_OK )
					{
						xwm_log.errorf( "Failed to finish encoder: %u", avifResult );
						return;
					}

					FILE *pScreenshotFile = nullptr;
					if ( ( pScreenshotFile = fopen( oScreenshotInfo->szScreenshotPath.c_str(), "wb" ) ) == nullptr )
					{
						xwm_log.errorf( "Failed to fopen file: %s", oScreenshotInfo->szScreenshotPath.c_str() );
						return;
					}

					fwrite( avifOutput.data, 1, avifOutput.size, pScreenshotFile );
					fclose( pScreenshotFile );

					xwm_log.infof( "Screenshot saved to %s", oScreenshotInfo->szScreenshotPath.c_str() );
					bScreenshotSuccess = true;
#endif
				}
				else if (pScreenshotTexture->format() == VK_FORMAT_B8G8R8A8_UNORM)
				{
					// Make our own copy of the image to remove the alpha channel.
					auto imageData = std::vector<uint8_t>(width * height * 4);
					const uint32_t comp = 4;
					const uint32_t pitch = width * comp;
					for (uint32_t y = 0; y < height; y++)
					{
						for (uint32_t x = 0; x < width; x++)
						{
							// BGR...
							imageData[y * pitch + x * comp + 0] = mappedData[y * pScreenshotTexture->rowPitch() + x * comp + 2];
							imageData[y * pitch + x * comp + 1] = mappedData[y * pScreenshotTexture->rowPitch() + x * comp + 1];
							imageData[y * pitch + x * comp + 2] = mappedData[y * pScreenshotTexture->rowPitch() + x * comp + 0];
							imageData[y * pitch + x * comp + 3] = 255;
						}
					}
					if ( stbi_write_png( oScreenshotInfo->szScreenshotPath.c_str(), width, height, 4, imageData.data(), pitch ) )
					{
						xwm_log.infof( "Screenshot saved to %s", oScreenshotInfo->szScreenshotPath.c_str() );
						bScreenshotSuccess = true;
					}
					else
					{
						xwm_log.errorf( "Failed to save screenshot to %s", oScreenshotInfo->szScreenshotPath.c_str() );
					}
				}
				else if (pScreenshotTexture->format() == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM)
				{
					FILE *file = fopen( oScreenshotInfo->szScreenshotPath.c_str(), "wb" );
					if (file)
					{
						fwrite(mappedData, 1, pScreenshotTexture->totalSize(), file );
						fclose(file);

						bScreenshotSuccess = true;
						xwm_log.infof("Screenshot saved to %s", oScreenshotInfo->szScreenshotPath.c_str());

#if 0
						char cmd[4096];
						sprintf(cmd, "ffmpeg -f rawvideo -pixel_format nv12 -video_size %dx%d -i %s %s_encoded.png", width, height, oScreenshotInfo->szScreenshotPath.c_str(), oScreenshotInfo->szScreenshotPath.c_str() );

						int ret = system(cmd);

						/* Above call may fail, ffmpeg returns 0 on success */
						if (ret) {
							xwm_log.infof("Ffmpeg call return status %i", ret);
							xwm_log.errorf( "Failed to save screenshot to %s", oScreenshotInfo->szScreenshotPath.c_str() );
						} else {
							xwm_log.infof("Screenshot saved to %s", oScreenshotInfo->szScreenshotPath.c_str());
						}
#endif
					}
					else
					{
						xwm_log.errorf( "Failed to save screenshot to %s", oScreenshotInfo->szScreenshotPath.c_str() );
					}
				}

				if ( oScreenshotInfo->bX11PropertyRequested )
				{
					XDeleteProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeScreenShotAtom );
					XDeleteProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeDebugScreenShotAtom );
				}

				if ( bScreenshotSuccess && oScreenshotInfo->bWaylandRequested )
				{
						wlserver_emit( [sPath = oScreenshotInfo->szScreenshotPath]
						{
							for ( const auto &control : wlserver.gamescope_controls )
							{
								gamescope_control_send_screenshot_taken( control, sPath.c_str() );
							}
						} );
				}
			});

			screenshotThread.detach();
		}
		else
		{
			if ( drmCaptureFormat != DRM_FORMAT_INVALID )
				xwm_log.errorf( "Oh no, we ran out of screenshot images. Not actually writing a screenshot." );
			if ( oScreenshotInfo->bX11PropertyRequested )
			{
				XDeleteProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeScreenShotAtom );
				XDeleteProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeDebugScreenShotAtom );
			}
		}
	}


	gpuvis_trace_end_ctx_printf( paintID, "paint_all" );
	gpuvis_trace_printf( "paint_all %i layers", (int)frameInfo.layers.count() );
}

/* Get prop from window
 *   not found: default
 *   otherwise the value
 */
__attribute__((__no_sanitize_address__)) // x11 broken, returns format 32 even when it only malloc'ed one byte. :(
static unsigned int
get_prop(xwayland_ctx_t *ctx, Window win, Atom prop, unsigned int def, bool *found = nullptr )
{
	Atom actual;
	int format;
	unsigned long n, left;

	unsigned char *data;
	int result = XGetWindowProperty(ctx->dpy, win, prop, 0L, 1L, false,
									XA_CARDINAL, &actual, &format,
								 &n, &left, &data);
	if (result == Success && data != NULL)
	{
		// A zero-element property still hands back an allocation, so we would read uninitialized memory.
		if ( n < 1 )
		{
			XFree((void *) data);
			if ( found != nullptr )
			{
				*found = false;
			}
			return def;
		}

		unsigned int i;
		memcpy(&i, data, sizeof(unsigned int));
		XFree((void *) data);
		if ( found != nullptr )
		{
			*found = true;
		}
		return i;
	}
	if ( found != nullptr )
	{
		*found = false;
	}
	return def;
}

// vectored version, return value is whether anything was found
__attribute__((__no_sanitize_address__)) // x11 broken :(
bool get_prop( xwayland_ctx_t *ctx, Window win, Atom prop, std::vector< uint32_t > &vecResult )
{
	Atom actual;
	int format;
	unsigned long n, left;

	vecResult.clear();
	uint64_t *data;
	int result = XGetWindowProperty(ctx->dpy, win, prop, 0L, ~0UL, false,
									XA_CARDINAL, &actual, &format,
									&n, &left, ( unsigned char** )&data);
	if (result == Success && data != NULL)
	{
		for ( uint32_t i = 0; i < n; i++ )
		{
			vecResult.push_back( data[ i ] );
		}
		XFree((void *) data);
		return true;
	}
	return false;
}

std::optional<uint64_t> get_u64_prop( xwayland_ctx_t *ctx, Window win, Atom prop )
{
	std::vector< uint32_t > values;
	get_prop( ctx, win, prop, values );

	if ( values.size() != 2 )
		return std::nullopt;

	return ((uint64_t)(values[0])) | (((uint64_t)values[1]) << 32ul );
}

std::string get_string_prop( xwayland_ctx_t *ctx, Window win, Atom prop )
{
	XTextProperty tp;
	if ( !XGetTextProperty( ctx->dpy, win, &tp, prop ) )
		return "";

	std::string value = reinterpret_cast<const char *>( tp.value );
	XFree( tp.value );
	return value;
}

void set_string_prop( xwayland_ctx_t *ctx, Atom prop, const std::string &value )
{
	XTextProperty text_property =
	{
		.value = ( unsigned char * )value.c_str(),
		.encoding = ctx->atoms.utf8StringAtom,
		.format = 8,
		.nitems = strlen( value.c_str() )
	};
	XSetTextProperty( ctx->dpy, ctx->root, &text_property, prop);
	XFlush( ctx->dpy );
}

void clear_prop( xwayland_ctx_t *ctx, Atom prop )
{
	XDeleteProperty( ctx->dpy, ctx->root, prop );
	XFlush( ctx->dpy );
}

static bool
win_has_game_id( steamcompmgr_win_t *w )
{
	return w->appID != 0;
}

static bool
win_is_useless( steamcompmgr_win_t *w )
{
	if ( w->isSysTrayIcon )
		return true;

	// Windows that are 1x1 are pretty useless for override redirects.
	// Just ignore them.
	// Fixes the Xbox Login in Age of Empires 2: DE.
	return w->GetGeometry().nWidth == 1 && w->GetGeometry().nHeight == 1;
}

static bool
win_is_override_redirect( steamcompmgr_win_t *w )
{
	if (w->type != steamcompmgr_win_type_t::XWAYLAND)
		return false;

	return w->xwayland().a.override_redirect && !w->ignoreOverrideRedirect && !win_is_useless( w );
}

static bool
win_skip_taskbar_and_pager( steamcompmgr_win_t *w )
{
	return w->skipTaskbar && w->skipPager;
}

static bool
win_skip_and_not_fullscreen( steamcompmgr_win_t *w )
{
	return win_skip_taskbar_and_pager( w ) && !w->isFullscreen;
}

static bool
win_maybe_a_dropdown( steamcompmgr_win_t *w )
{
	if ( w->type != steamcompmgr_win_type_t::XWAYLAND )
		return false;

	// Josh:
	// Right now we don't get enough info from Wine
	// about the true nature of windows to distringuish
	// something like the Fallout 4 Options menu from the
	// Warframe language dropdown. Until we get more stuff
	// exposed for that, there is this workaround to let that work.
	if ( w->appID == 230410 && w->maybe_a_dropdown && w->xwayland().transientFor && ( w->skipPager || w->skipTaskbar ) )
		return !win_is_useless( w );

	// Work around Antichamber splash screen until we hook up
	// the Proton window style deduction.
	if ( w->appID == 219890 )
		return false;

	// The Launcher in Witcher 2 (20920) has a clear window with WS_EX_LAYERED on top of it.
	//
	// The Age of Empires 2 Launcher also has a WS_EX_LAYERED window to separate controls
	// from its backing, which this seems to handle, although we seemingly don't handle
	// it's transparency yet, which I do not understand.
	//
	// Layered windows are windows that are meant to be transparent
	// with alpha blending + visual fx.
	// https://docs.microsoft.com/en-us/windows/win32/winmsg/window-features
	//
	// TODO: Come back to me for original Age of Empires HD launcher.
	// Does that use it? It wants blending!
	// 
	// Only do this if we have CONTROLPARENT right now. Some other apps, such as the
	// Street Fighter V (310950) Splash Screen also use LAYERED and TOOLWINDOW, and we don't
	// want that to be overlayed.
	// Ignore LAYERED if it's marked as top-level with WS_EX_APPWINDOW.
	// TODO: Find more apps using LAYERED.
	const uint32_t validLayered = WS_EX_CONTROLPARENT | WS_EX_LAYERED;
	const uint32_t invalidLayered = WS_EX_APPWINDOW;
	if ( w->hasHwndStyleEx &&
		( ( w->hwndStyleEx & validLayered   ) == validLayered ) &&
		( ( w->hwndStyleEx & invalidLayered ) == 0 ) )
		return true;

	// Forza Horizon 4 & 5 create a black background window that might incorrectly
	// be considered a valid dropdown and steal focus.
	if ( ( w->appID == 1293830 || w->appID == 1551360 ) &&
		w->maybe_a_dropdown && w->requestedWidth == 0 && w->requestedHeight == 0 )
		return false;

	// Josh:
	// The logic here is as follows. The window will be treated as a dropdown if:
	// 
	// If this window has a fixed position on the screen + static gravity:
	//  - If the window has either skipPage or skipTaskbar
	//    - If the window isn't a dialog, always treat it as a dropdown, as it's
	//      probably meant to be some form of popup.
	//    - If the window is a dialog 
	// 		- If the window has transient for, disregard it, as it is trying to redirecting us elsewhere
	//        ie. a settings menu dialog popup or something.
	//      - If the window has both skip taskbar and pager, treat it as a dialog.
	bool valid_maybe_a_dropdown =
		w->maybe_a_dropdown && ( ( !w->is_dialog || ( !w->xwayland().transientFor && win_skip_and_not_fullscreen( w ) ) ) && ( w->skipPager || w->skipTaskbar ) );
	return ( valid_maybe_a_dropdown || win_is_override_redirect( w ) ) && !win_is_useless( w );
}

static bool
win_is_click_through( steamcompmgr_win_t *w )
{
	if ( w->type != steamcompmgr_win_type_t::XWAYLAND )
		return false;

	if ( w->xwayland().bEmptyInput )
		return true;

	const uint32_t uClickThroughStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT;
	return w->hasHwndStyleEx && ( w->hwndStyleEx & uClickThroughStyle ) == uClickThroughStyle;
}

static bool
win_is_disabled( steamcompmgr_win_t *w )
{
	if ( !w->hasHwndStyle )
		return false;

	return !!(w->hwndStyle & WS_DISABLED);
}

/* Returns true if a's focus priority > b's.
 *
 * This function establishes a list of criteria to decide which window should
 * have focus. The first criteria has higher priority. If the first criteria
 * is a tie, fallback to the second one, then the third, and so on.
 *
 * The general workflow is:
 *
 *     if ( windows don't have the same criteria value )
 *         return true if a should be focused;
 *     // This is a tie, fallback to the next criteria
 */
static bool
is_focus_priority_greater( steamcompmgr_win_t *a, steamcompmgr_win_t *b )
{
	if ( win_has_game_id( a ) != win_has_game_id( b ) )
		return win_has_game_id( a );

	// We allow using an override redirect window in some cases, but if we have
	// a choice between two windows we always prefer the non-override redirect
	// one.
	if ( win_is_override_redirect( a ) != win_is_override_redirect( b ) )
		return !win_is_override_redirect( a );

	// If the window is 1x1 then prefer anything else we have.
	if ( win_is_useless( a ) != win_is_useless( b ) )
		return !win_is_useless( a );

	if ( win_is_click_through( a ) != win_is_click_through( b ) )
		return !win_is_click_through( a );

	if ( win_maybe_a_dropdown( a ) != win_maybe_a_dropdown( b ) )
		return !win_maybe_a_dropdown( a );

	if ( win_is_disabled( a ) != win_is_disabled( b ) )
		return !win_is_disabled( a );

	// Wine sets SKIP_TASKBAR and SKIP_PAGER hints for WS_EX_NOACTIVATE windows.
	// See https://github.com/Plagman/gamescope/issues/87
	if ( win_skip_and_not_fullscreen( a ) != win_skip_and_not_fullscreen( b ) )
		return !win_skip_and_not_fullscreen( a );

	if ( a->isIconic != b->isIconic )
		return !a->isIconic;

	// Prefer normal windows over dialogs
	// if we are an override redirect/dropdown window.
	if ( win_maybe_a_dropdown( a ) && win_maybe_a_dropdown( b ) &&
		a->is_dialog != b->is_dialog )
		return !a->is_dialog;

	if (a->type != steamcompmgr_win_type_t::XWAYLAND)
	{
		return true;
	}

	// Attempt to tie-break dropdowns by transient-for.
	if ( win_maybe_a_dropdown( a ) && win_maybe_a_dropdown( b ) &&
		!a->xwayland().transientFor != !b->xwayland().transientFor )
		return !a->xwayland().transientFor;

	// A newly mapped sibling menu must displace an older menu even if a focus
	// pass raised the older one between the new window's creation and mapping.
	if ( ( win_has_game_id( a ) || ( win_maybe_a_dropdown( a ) && win_maybe_a_dropdown( b ) ) ) &&
		a->xwayland().map_sequence != b->xwayland().map_sequence )
		return a->xwayland().map_sequence > b->xwayland().map_sequence;

	// The damage sequences are only relevant for game windows.
	if ( win_has_game_id( a ) && a->xwayland().damage_sequence != b->xwayland().damage_sequence )
		return a->xwayland().damage_sequence > b->xwayland().damage_sequence;

	return false;
}

static bool windows_share_app( steamcompmgr_win_t *a, steamcompmgr_win_t *b )
{
	return ( a->appID != 0 && a->appID == b->appID ) ||
		( a->steamAppID != 0 && a->steamAppID == b->steamAppID );
}

static bool is_same_app_override_decoration( steamcompmgr_win_t *candidate, steamcompmgr_win_t *focus )
{
	if ( !focus || candidate->pid == focus->pid || !windows_share_app( candidate, focus ) )
		return false;

	// Xalia's cross-process highlight is a non-interactive, transparent layered
	// popup. Keep it out of the input-bearing override slot without rejecting
	// cross-process popups such as WebView2 dropdowns.
	const uint32_t uDecorationStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT;
	return win_is_override_redirect( candidate ) && candidate->hasHwndStyleEx &&
		( candidate->hwndStyleEx & uDecorationStyle ) == uDecorationStyle;
}

static bool is_good_override_candidate( steamcompmgr_win_t *override, steamcompmgr_win_t* focus )
{
	// Some Chrome/Edge dropdowns (ie. FH5 xbox login) will automatically close themselves if you
	// focus them while they are meant to be offscreen (-1,-1 and 1x1) so check that the
	// override's position is on-screen.
	if ( !focus )
		return false;

	auto rect = override->GetGeometry();

	// Non-interactive same-app helpers get painted as decorations instead.
	// Other same-app cross-process popups still need the override's input path.
	if ( is_same_app_override_decoration( override, focus ) || win_is_click_through( override ) )
		return false;

	if ( override->pid != focus->pid && !windows_share_app( override, focus ) )
		return false;

	return override != focus && (rect.nX + rect.nWidth) > 0 && (rect.nY + rect.nHeight) > 0;
}

// Same-app override-redirect windows from another process (eg. Xalia's
// highlight overlay) are decorations, not dropdowns. Paint them on top of
// the focused window so they coexist with its popups instead of fighting
// them for the override slot.
static void pick_decoration_windows( focus_t *pFocus )
{
	pFocus->decorationWindows.clear();

	if ( !pFocus->focusWindow || pFocus->focusWindow->type != steamcompmgr_win_type_t::XWAYLAND )
		return;

	xwayland_ctx_t *pFocusCtx = pFocus->focusWindow->xwayland().ctx;
	for ( steamcompmgr_win_t *w = pFocusCtx->list; w; w = w->xwayland().next )
	{
		if ( !is_same_app_override_decoration( w, pFocus->focusWindow ) || w == pFocus->overrideWindow )
			continue;

		if ( w->isOverlay || w->isExternalOverlay )
			continue;

		if ( w->xwayland().a.map_state != IsViewable || w->xwayland().a.c_class != InputOutput ||
			 w->opacity <= TRANSLUCENT )
			continue;

		// Skip helpers parked off-screen.
		auto rect = w->GetGeometry();
		if ( rect.nX + rect.nWidth <= 0 || rect.nY + rect.nHeight <= 0 )
			continue;

		pFocus->decorationWindows.push_back( w );
	}

	// ctx->list runs top to bottom, we paint the other way.
	std::reverse( pFocus->decorationWindows.begin(), pFocus->decorationWindows.end() );
}

// A dialog should not blink out while its own popup (eg. a combo box list or a nested
// message box) takes the override slot, so keep the previous overrides painted beneath it.
// Nested menus need the whole chain, not just the last pick.
static void
carry_override_underlay( focus_t *pFocus, steamcompmgr_win_t *pPreviousOverride, const std::vector<steamcompmgr_win_t*> &vecPreviousUnderlays )
{
	auto isUnderlay = [&]( steamcompmgr_win_t *underlay )
	{
		return pFocus->overrideWindow && underlay != pFocus->overrideWindow &&
			underlay->type == steamcompmgr_win_type_t::XWAYLAND &&
			underlay->xwayland().a.map_state == IsViewable &&
			is_good_override_candidate( underlay, pFocus->focusWindow );
	};

	pFocus->overrideUnderlayWindows.clear();
	for ( steamcompmgr_win_t *underlay : vecPreviousUnderlays )
	{
		if ( isUnderlay( underlay ) )
			pFocus->overrideUnderlayWindows.push_back( underlay );
		else if ( underlay != pFocus->overrideWindow )
			focus_log.debugf( "Override underlay dropped: %s (%x)", underlay->debug_name(), underlay->id() );
	}

	if ( pPreviousOverride && pFocus->focusWindow &&
		 pPreviousOverride != pFocus->focusWindow &&
		 pPreviousOverride->pid == pFocus->focusWindow->pid &&
		 !gamescope::Algorithm::Contains( pFocus->overrideUnderlayWindows, pPreviousOverride ) &&
		 isUnderlay( pPreviousOverride ) )
	{
		pFocus->overrideUnderlayWindows.push_back( pPreviousOverride );
		focus_log.debugf( "Override underlay set: %s (%x)",
			pPreviousOverride->debug_name(), pPreviousOverride->id() );
	}
}

static bool win_treat_as_per_window( steamcompmgr_win_t *w, gamescope::VirtualConnectorStrategy eStrategy )
{
	if ( !w )
		return false;

	if ( eStrategy == gamescope::VirtualConnectorStrategies::PerWindow )
		return true;

	if ( eStrategy == gamescope::VirtualConnectorStrategies::PerAppId )
	{
		if ( w->appID == 0 )
			return true;
	}

	return false;
}

static void
handle_desktop_window(steamcompmgr_win_t *w);

static void
resize_window_to_desired_geometry( xwayland_ctx_t *ctx, steamcompmgr_win_t *w )
{
	if ( win_has_game_id( w ) )
	{
		if ( window_is_fullscreen( w ) || w->isMaximized || ctx->force_windows_fullscreen )
		{
			if ( w->isMaximized && !w->restoreWidth && !w->restoreHeight )
			{
				w->restoreWidth = w->GetGeometry().nWidth;
				w->restoreHeight = w->GetGeometry().nHeight;
			}

			bool bIsSteam = window_is_steam( w );
			int fs_width  = ctx->root_width;
			int fs_height = ctx->root_height;
			if ( bIsSteam && g_nSteamMaxHeight && ctx->root_height > g_nSteamMaxHeight )
			{
				float steam_height_scale = g_nSteamMaxHeight / (float)ctx->root_height;
				fs_height = g_nSteamMaxHeight;
				fs_width  = ctx->root_width * steam_height_scale;
			}

			if ( w->GetGeometry().nWidth != fs_width || w->GetGeometry().nHeight != fs_height || globalScaleRatio != 1.0f )
				XResizeWindow( ctx->dpy, w->xwayland().id, fs_width, fs_height );
		}
		else if ( w->restoreWidth || w->restoreHeight )
		{
			if ( (unsigned)w->GetGeometry().nWidth != w->restoreWidth ||
				 (unsigned)w->GetGeometry().nHeight != w->restoreHeight )
				XResizeWindow( ctx->dpy, w->xwayland().id, w->restoreWidth, w->restoreHeight );

			w->restoreWidth = 0;
			w->restoreHeight = 0;
		}
		else
		{
			if ( w->sizeHintsSpecified &&
				((unsigned)w->GetGeometry().nWidth != w->requestedWidth ||
				 (unsigned)w->GetGeometry().nHeight != w->requestedHeight))
			{
				XResizeWindow( ctx->dpy, w->xwayland().id, w->requestedWidth, w->requestedHeight );
			}
		}
	}
	else
	{
		handle_desktop_window( w );
	}
}

static bool
pick_primary_focus_and_override(
	focus_t *out,
	Window focusControlWindow,
	const std::vector<steamcompmgr_win_t*>& vecPossibleFocusWindows,
	bool globalFocus,
	const std::vector<uint32_t>& ctxFocusControlAppIDs,
	uint64_t ulVirtualFocusKey,
	gamescope::VirtualConnectorStrategy eStrategy )
{
	bool localGameFocused = false;
	steamcompmgr_win_t *focus = NULL, *override_focus = NULL;

	bool controlledFocus = eStrategy != gamescope::VirtualConnectorStrategies::SingleApplication || focusControlWindow != None || !ctxFocusControlAppIDs.empty();
	if ( controlledFocus )
	{
		if ( eStrategy == gamescope::VirtualConnectorStrategies::SteamControlled )
		{
			if ( focusControlWindow != None )
			{
				for ( steamcompmgr_win_t *focusable_window : vecPossibleFocusWindows )
				{
					if ( focusable_window->type != steamcompmgr_win_type_t::XWAYLAND )
						continue;

					if ( focusable_window->xwayland().id == focusControlWindow )
					{
						focus = focusable_window;
						localGameFocused = true;
						goto found;
					}
				}
			}

			for ( auto focusable_appid : ctxFocusControlAppIDs )
			{
				for ( steamcompmgr_win_t *focusable_window : vecPossibleFocusWindows )
				{
					if ( focusable_window->appID == focusable_appid )
					{
						focus = focusable_window;
						localGameFocused = true;
						goto found;
					}
				}
			}
		}
		else
		{
			for ( steamcompmgr_win_t *focusable_window : vecPossibleFocusWindows )
			{
				if ( focusable_window->GetVirtualConnectorKey( eStrategy ) == ulVirtualFocusKey )
				{
					focus = focusable_window;
					localGameFocused = true;
					goto found;
				}
			}
		}

found:;
	}

	if ( !focus && ( !globalFocus || !controlledFocus ) )
	{
		if ( !vecPossibleFocusWindows.empty() )
		{
			focus = vecPossibleFocusWindows[ 0 ];
			localGameFocused = focus->appID != 0;
		}
	}

	auto resolveTransientOverrides = [&](bool maybe)
	{
		if ( !focus || focus->type != steamcompmgr_win_type_t::XWAYLAND )
			return;

		// Do some searches to find transient links to override redirects too.
		while ( true )
		{
			bool bFoundTransient = false;

			for ( steamcompmgr_win_t *candidate : vecPossibleFocusWindows )
			{
				if ( candidate->type != steamcompmgr_win_type_t::XWAYLAND )
					continue;

				bool is_dropdown = maybe ? win_maybe_a_dropdown( candidate ) : win_is_override_redirect( candidate );
				if ( ( !override_focus || candidate != override_focus ) && candidate != focus &&
					( ( !override_focus && candidate->xwayland().transientFor == focus->xwayland().id ) || ( override_focus && candidate->xwayland().transientFor == override_focus->xwayland().id ) ) &&
					 is_dropdown && !win_is_click_through( candidate ) )
				{
					bFoundTransient = true;
					override_focus = candidate;
					break;
				}
			}

			// Hopefully we can't have transient cycles or we'll have to maintain a list of visited windows here
			if ( bFoundTransient == false )
				break;
		}
	};

	if ( focus && focus->type == steamcompmgr_win_type_t::XWAYLAND )
	{
		// Don't follow transient links for focus window when in per-window mode, or we end up duplicating
		// windows in weird ways.
		if ( !focusControlWindow && !win_treat_as_per_window( focus, eStrategy ) )
		{
			// Do some searches through game windows to follow transient links if needed
			while ( true )
			{
				bool bFoundTransient = false;

				for ( steamcompmgr_win_t *candidate : vecPossibleFocusWindows )
				{
					if ( candidate->type != steamcompmgr_win_type_t::XWAYLAND )
						continue;

					if ( candidate != focus && candidate->xwayland().transientFor == focus->xwayland().id &&
						!candidate->isIconic && !win_maybe_a_dropdown( candidate ) && !win_is_click_through( candidate ) )
					{
						bFoundTransient = true;
						focus = candidate;
						break;
					}
				}

				// Hopefully we can't have transient cycles or we'll have to maintain a list of visited windows here
				if ( bFoundTransient == false )
					break;
			}
		}

		if ( !override_focus )
		{
			if ( !ctxFocusControlAppIDs.empty() )
			{
				for ( steamcompmgr_win_t *override : vecPossibleFocusWindows )
				{
					if ( win_is_override_redirect(override) && is_good_override_candidate(override, focus) && override->appID == focus->appID ) {
						override_focus = override;
						break;
					}
				}
			}
			else if ( !vecPossibleFocusWindows.empty() )
			{
				for ( steamcompmgr_win_t *override : vecPossibleFocusWindows )
				{
					if ( win_is_override_redirect(override) && is_good_override_candidate(override, focus) ) {
						override_focus = override;
						break;
					}
				}
			}

			resolveTransientOverrides( false );
		}
	}

	if ( focus )
	{
		if ( window_has_commits( focus ) ) 
			out->focusWindow = focus;
		else
			focus->outdatedInteractiveFocus = true;

		// Always update X's idea of focus, but still dirty
		// the it being outdated so we can resolve that globally later.
		//
		// Only affecting X and not the WL idea of focus here,
		// we always want to think the window is focused.
		// but our real presenting focus and input focus can be elsewhere.
		if ( !globalFocus )
			out->focusWindow = focus;
	}

	if ( !override_focus && focus )
	{
		if ( controlledFocus )
		{
			for ( auto focusable_appid : ctxFocusControlAppIDs )
			{
				for ( steamcompmgr_win_t *fake_override : vecPossibleFocusWindows )
				{
					if ( fake_override->appID == focusable_appid )
					{
						if ( win_maybe_a_dropdown( fake_override ) && is_good_override_candidate( fake_override, focus ) && fake_override->appID == focus->appID )
						{
							override_focus = fake_override;
							goto found2;
						}
					}
				}
			}
		}
		else
		{
			for ( steamcompmgr_win_t *fake_override : vecPossibleFocusWindows )
			{
				if ( win_maybe_a_dropdown( fake_override ) && is_good_override_candidate( fake_override, focus ) )
				{
					override_focus = fake_override;
					goto found2;
				}
			}	
		}
		
		found2:;
		resolveTransientOverrides( true );
	}

	out->overrideWindow = override_focus;

	return localGameFocused;
}

 std::vector< steamcompmgr_win_t* > xwayland_ctx_t::GetPossibleFocusWindows()
 {
	std::vector<steamcompmgr_win_t*> vecPossibleFocusWindows;

	for (steamcompmgr_win_t *w = this->list; w; w = w->xwayland().next)
	{
		// Always skip system tray icons and overlays
		if ( w->isSysTrayIcon || w->isOverlay || w->isExternalOverlay )
		{
			continue;
		}

		// Skip overlay targets
		if ( w->oulTargetVROverlay && !cv_vr_show_forwarded_overlays )
		{
			continue;
		}

		// Skip streaming client video window
		if ( w->isSteamStreamingClientVideo )
		{
			continue;
		}

		if ( gamescope::cv_backend_virtual_connector_strategy == gamescope::VirtualConnectorStrategies::SteamControlled )
		{
			if ( !( win_has_game_id( w ) || window_is_steam( w ) || w->isSteamStreamingClient ) )	
				continue;
		}

		if ( w->xwayland().a.map_state == IsViewable && w->xwayland().a.c_class == InputOutput &&
			 (w->opacity > TRANSLUCENT || w->isSteamStreamingClient ) )
		{
			vecPossibleFocusWindows.push_back( w );
		}
	}

	std::stable_sort( vecPossibleFocusWindows.begin(), vecPossibleFocusWindows.end(), is_focus_priority_greater );

	return vecPossibleFocusWindows;
 }

static void set_wm_state( xwayland_ctx_t *ctx, steamcompmgr_win_t *w, uint32_t state )
{
	w->isIconic = ( state == ICCCM_ICONIC_STATE );
	unsigned long wmState[] = { state, None };
	XChangeProperty(ctx->dpy, w->xwayland().id, ctx->atoms.WMStateAtom, ctx->atoms.WMStateAtom, 32,
				PropModeReplace, (unsigned char *)wmState,
				sizeof(wmState) / sizeof(wmState[0]));
}

static Bool match_our_property_notify( Display *dpy, XEvent *ev, XPointer arg )
{
	xwayland_ctx_t *ctx = reinterpret_cast<xwayland_ctx_t *>( arg );
	return ev->type == PropertyNotify &&
		   ev->xproperty.window == ctx->ourWindow &&
		   ev->xproperty.atom == ctx->atoms.wm_take_focus;
}

static Time get_server_time( xwayland_ctx_t *ctx )
{
	XChangeProperty( ctx->dpy, ctx->ourWindow, ctx->atoms.wm_take_focus, XA_ATOM, 32,
					 PropModeReplace, nullptr, 0 );
	XEvent ev;
	XIfEvent( ctx->dpy, &ev, match_our_property_notify, reinterpret_cast<XPointer>( ctx ) );
	return ev.xproperty.time;
}

static void send_wm_take_focus( xwayland_ctx_t *ctx, steamcompmgr_win_t *w )
{
	if ( !w || w->xwayland().a.override_redirect || !w->supportsTakeFocus )
		return;

	XEvent event = {0};
	event.xclient.type = ClientMessage;
	event.xclient.window = w->xwayland().id;
	event.xclient.message_type = ctx->atoms.wm_protocols;
	event.xclient.format = 32;
	event.xclient.data.l[0] = ctx->atoms.wm_take_focus;
	event.xclient.data.l[1] = get_server_time( ctx );
	XSendEvent( ctx->dpy, w->xwayland().id, False, NoEventMask, &event );
}

// How long _NET_ACTIVE_WINDOW stays bounced on ourWindow after refusing to
// iconify the sole focused window, giving Wine and Chromium/NW.js time to
// observe the inactive edge before reactivating.
static constexpr uint64_t k_ulIconicReactivateDelayNs = 50'000'000ull;

static void update_pending_reactivate_timer();

static gamescope::CTimerFunction g_PendingReactivateTimer{ []
{
	uint64_t ulNowNs = get_time_in_nanos();
	gamescope_xwayland_server_t *server = NULL;
	for ( size_t i = 0; ( server = wlserver_get_xwayland_server( i ) ); i++ )
	{
		if ( server->ctx->pendingReactivateWindow == None ||
			 ulNowNs < server->ctx->pendingReactivateTimeNs )
			continue;

		Window targetWin = server->ctx->pendingReactivateWindow;
		server->ctx->pendingReactivateWindow = None;
		server->ctx->pendingReactivateTimeNs = 0;

		if ( server->ctx->activeWindow == targetWin )
		{
			XChangeProperty( server->ctx->dpy, server->ctx->root, server->ctx->atoms.netActiveWindowAtom,
							 XA_WINDOW, 32, PropModeReplace, (unsigned char *)&targetWin, 1 );
			send_wm_take_focus( server->ctx.get(), find_win( server->ctx.get(), targetWin, false ) );
			XFlush( server->ctx->dpy );
			if ( server->ctx->HasQueuedEvents() )
			{
				server->ctx->Dispatch();
				ulNowNs = get_time_in_nanos();
			}
		}
	}

	update_pending_reactivate_timer();
}};

static void update_pending_reactivate_timer()
{
	uint64_t ulNextNs = UINT64_MAX;
	gamescope_xwayland_server_t *server = NULL;
	for ( size_t i = 0; ( server = wlserver_get_xwayland_server( i ) ); i++ )
	{
		if ( server->ctx->pendingReactivateWindow != None )
			ulNextNs = std::min( ulNextNs, server->ctx->pendingReactivateTimeNs );
	}

	if ( ulNextNs != UINT64_MAX )
		g_PendingReactivateTimer.ArmTimer( ulNextNs );
	else
		g_PendingReactivateTimer.DisarmTimer();
}

static void clear_pending_reactivate( xwayland_ctx_t *ctx )
{
	if ( ctx->pendingReactivateWindow == None )
		return;

	ctx->pendingReactivateWindow = None;
	ctx->pendingReactivateTimeNs = 0;
	update_pending_reactivate_timer();
}

void xwayland_ctx_t::DetermineAndApplyFocus( std::vector< steamcompmgr_win_t* > vecPossibleFocusWindows )
{
	xwayland_ctx_t *ctx = this;
	// Input threads can dirty focus while this pass runs.
	uint64_t ulFocusSerial = GetFocusSerial();

	steamcompmgr_win_t *inputFocus = NULL;

	steamcompmgr_win_t *prevFocusWindow = ctx->focus.focusWindow;
	ctx->focus.overlayWindow = nullptr;
	ctx->focus.notificationWindow = nullptr;
	ctx->focus.overrideWindow = nullptr;
	ctx->focus.externalOverlayWindow = nullptr;

	unsigned int maxOpacity = 0;
	unsigned int maxOpacityExternal = 0;
	for (steamcompmgr_win_t *w = ctx->list; w; w = w->xwayland().next)
	{
		if (w->isOverlay)
		{
			// The interactive overlay (Steam/QAM) spans the full root window width or asks for input.
			if ((w->GetGeometry().nWidth >= ctx->root_width || w->inputFocusMode) && w->opacity >= maxOpacity)
			{
				ctx->focus.overlayWindow = w;
				maxOpacity = w->opacity;
			}
			else
			{
				ctx->focus.notificationWindow = w;
			}

			// Steam stays a focus candidate while it is an overlay for a toast or the touch keyboard.
			if ( w == prevFocusWindow && window_is_steam( w ) && w->xwayland().a.map_state == IsViewable )
				vecPossibleFocusWindows.push_back( w );
		}

		// The per-ctx pick only serves untagged (legacy) mangoapps.
		if (w->isExternalOverlay && w->uMangoappMsgType == 0)
		{
			if (w->opacity > maxOpacityExternal)
			{
				ctx->focus.externalOverlayWindow = w;
				maxOpacityExternal = w->opacity;
			}
		}

		if ( gamescope::VirtualConnectorIsSingleOutput() )
		{
			if ( w->isOverlay && w->inputFocusMode )
			{
				inputFocus = w;
			}
		}
	}

	gamescope::VirtualConnectorStrategy eStrategy = gamescope::VirtualConnectorStrategies::PerWindow;
	gamescope::VirtualConnectorKey_t ulKey = 0;

	// SteamControlled ignores the connector key, so it can't split a shared Xwayland.
	if ( ctx->xwayland_server->get_index() != 0 && gamescope::VirtualConnectorIsSingleOutput() )
	{
		eStrategy = gamescope::VirtualConnectorStrategies::SteamControlled;
		ulKey = 0;
	}
	else if ( GetBackend() && GetBackend()->GetCurrentConnector() )
	{
		eStrategy = gamescope::cv_backend_virtual_connector_strategy;
		ulKey = GetBackend()->GetCurrentConnector()->GetVirtualConnectorKey();
	}

	pick_primary_focus_and_override( &ctx->focus, ctx->focusControlWindow, vecPossibleFocusWindows, false, vecFocuscontrolAppIDs, ulKey, eStrategy );

	// The VR mouse connector path below may pick a different mouse override.
	ctx->focus.overrideWindowMouse = ctx->focus.overrideWindow;

	if ( inputFocus == NULL )
	{
		inputFocus = ctx->focus.focusWindow;
	}

	if ( ctx->focus.focusWindow )
	{
		if ( prevFocusWindow != ctx->focus.focusWindow )
		{
			if ( prevFocusWindow && prevFocusWindow->isIconic )
			{
				xwm_log.debugf( "Faking WM_CHANGE_STATE to ICONIC for window 0x%lx", prevFocusWindow->xwayland().id );
				set_wm_state( ctx, prevFocusWindow, ICCCM_ICONIC_STATE );
			}

			Window id = ctx->focus.focusWindow->xwayland().id;

			/* Some games (e.g. DOOM Eternal) don't react well to being marked
			 * iconic on focus loss, so only honor explicit WM_CHANGE_STATE
			 * requests above and always restore NormalState on focus gain. */
			set_wm_state( ctx, ctx->focus.focusWindow, ICCCM_NORMAL_STATE );

			gpuvis_trace_printf( "determine_and_apply_focus focus %lu", id );

			if ( debugFocus == true )
			{
				xwm_log.debugf( "determine_and_apply_focus focus %lu", id );
				char buf[512];
				char *display = XDisplayString( ctx->dpy );
				sprintf( buf,  "xwininfo -d %s -id 0x%lx; xprop -d %s -id 0x%lx; xwininfo -d %s -root -tree", display, id, display, id, display );
				system( buf );
			}
		}
		else if ( ctx->focus.focusWindow->isIconic )
		{
			xwm_log.debugf( "Refusing WM_CHANGE_STATE to ICONIC for sole focus window 0x%lx", ctx->focus.focusWindow->xwayland().id );
			set_wm_state( ctx, ctx->focus.focusWindow, ICCCM_NORMAL_STATE );
			if ( ctx->activeWindow == ctx->focus.focusWindow->xwayland().id &&
				 !ctx->focus.focusWindow->xwayland().a.override_redirect )
			{
				// Wine ignores _NET_ACTIVE_WINDOW = None and skips deactivation on
				// FocusOut while _NET_ACTIVE_WINDOW is supported. Bounce through
				// ourWindow to force an inactive -> active edge after un-iconify.
				Window tempWin = ctx->ourWindow;
				XChangeProperty( ctx->dpy, ctx->root, ctx->atoms.netActiveWindowAtom,
								 XA_WINDOW, 32, PropModeReplace, (unsigned char *)&tempWin, 1 );
				ctx->pendingReactivateWindow = ctx->focus.focusWindow->xwayland().id;
				ctx->pendingReactivateTimeNs = get_time_in_nanos() + k_ulIconicReactivateDelayNs;
				update_pending_reactivate_timer();
			}
		}
	}

	steamcompmgr_win_t *keyboardFocusWin = inputFocus;
	steamcompmgr_win_t *mouseBaseWindow = nullptr;

	if ( gamescope::VirtualConnectorIsSingleOutput() )
	{
		if ( inputFocus && inputFocus->inputFocusMode == 2 )
			keyboardFocusWin = ctx->focus.focusWindow;
	}
	else
	{
		// Handle mouse focus being totally disjoint from KB in VR.
		if ( GetBackend() && GetBackend()->GetCurrentMouseConnector() )
		{
			gamescope::VirtualConnectorKey_t ulMouseKey = GetBackend()->GetCurrentMouseConnector()->GetVirtualConnectorKey();
			
			focus_t mouse_focus{};
			pick_primary_focus_and_override( &mouse_focus, ctx->focusControlWindow, vecPossibleFocusWindows, false, vecFocuscontrolAppIDs, ulMouseKey, eStrategy );

			if ( mouse_focus.overrideWindow || mouse_focus.focusWindow )
			{
				inputFocus = mouse_focus.overrideWindow ? mouse_focus.overrideWindow : mouse_focus.focusWindow;
				ctx->focus.overrideWindowMouse = mouse_focus.overrideWindow;
				mouseBaseWindow = mouse_focus.focusWindow;
			}
		}

		uint64_t ulFocusedKeyboardOverlayVR = g_FocusedVROverlayKeyboard;
		uint64_t ulFocusedMouseOverlayVR = g_FocusedVROverlayMouse;

		if ( ulFocusedKeyboardOverlayVR || ulFocusedMouseOverlayVR )
		{
			for ( steamcompmgr_win_t *queryWindow = ctx->list; queryWindow; queryWindow = queryWindow->xwayland().next )
			{
				if ( queryWindow->oulTargetVROverlay && *queryWindow->oulTargetVROverlay == ulFocusedKeyboardOverlayVR )
				{
					focus_log.debugf( "[XWL] Overriding keyboard focus window with VR forwarder overlay! Overlay: 0x%lx XWindow: 0x%x Title: %s", ulFocusedKeyboardOverlayVR, queryWindow->id(), queryWindow->debug_name() );

					keyboardFocusWin = queryWindow;
					ctx->focus.focusWindow = queryWindow;

					// No support for overrides with this VR path!
					ctx->focus.overrideWindow = nullptr;
					ctx->focus.overrideWindowMouse = nullptr;
				}

				if ( queryWindow->oulTargetVROverlay && *queryWindow->oulTargetVROverlay == ulFocusedMouseOverlayVR )
				{
					// Fall back to the forwarded view when this context has no app input target.
					if ( !inputFocus )
						inputFocus = queryWindow;
				}
			}
		}
	}

	if ( !ctx->focus.focusWindow )
	{
		return;
	}

	if ( !inputFocus )
	{
		inputFocus = ctx->focus.focusWindow;
	}

	Window keyboardFocusWindow = keyboardFocusWin ? keyboardFocusWin->xwayland().id : None;

	// If the top level parent of our current keyboard window is the same as our target (top level) input focus window
	// then keep focus on that and don't yank it away to the top level input focus window.
	// Fixes dropdowns in Steam CEF.
	if ( keyboardFocusWindow && ctx->currentKeyboardFocusWindow && find_win( ctx, ctx->currentKeyboardFocusWindow ) == keyboardFocusWin )
		keyboardFocusWindow = ctx->currentKeyboardFocusWindow;

	bool bInputFocusChanged = ctx->focus.inputFocusWindow != inputFocus ||
		ctx->focus.inputFocusMode != inputFocus->inputFocusMode;
	bool bKeyboardFocusChanged = ctx->currentKeyboardFocusWindow != keyboardFocusWindow;

	if ( bInputFocusChanged || bKeyboardFocusChanged )
	{
		if ( debugFocus == true )
		{
			xwm_log.debugf( "determine_and_apply_focus inputFocus %lu", inputFocus->xwayland().id );
		}

		// Only apply X11 keyboard focus when the target window changes, not on inputFocusMode flips.
		if ( bKeyboardFocusChanged && ( !ctx->focus.overrideWindow || ctx->focus.overrideWindow != keyboardFocusWin ) )
		{
			Window realFocus = None;
			int nRealRevert = 0;
			XGetInputFocus( ctx->dpy, &realFocus, &nRealRevert );

			// Preserve live focus if it is already inside the target toplevel.
			if ( find_win( ctx, realFocus ) == keyboardFocusWin )
			{
				keyboardFocusWindow = realFocus;
			}
			else
			{
				XSetInputFocus(ctx->dpy, keyboardFocusWindow, RevertToNone, CurrentTime);
			}

			// wine >= 10.0 treats _NET_ACTIVE_WINDOW as foreground, so it must track real keyboard focus.
			Window activeWindow = keyboardFocusWin->xwayland().id;
			XChangeProperty(ctx->dpy, ctx->root, ctx->atoms.netActiveWindowAtom,
							XA_WINDOW, 32, PropModeReplace, (unsigned char *)&activeWindow, 1);
			ctx->activeWindow = activeWindow;
			clear_pending_reactivate( ctx );

			if ( keyboardFocusWindow == keyboardFocusWin->xwayland().id )
				send_wm_take_focus( ctx, keyboardFocusWin );
		}

		if ( bInputFocusChanged )
		{
			// If the window doesn't want focus when hidden, move it away
			// as we are going to hide it straight after.
			// otherwise, if we switch from wanting it to not
			// (steam -> game)
			// put us back in the centre of the screen.
			if (window_wants_no_focus_when_mouse_hidden(inputFocus))
				ctx->focus.bResetToCorner = true;
			else if ( window_wants_no_focus_when_mouse_hidden(inputFocus) != window_wants_no_focus_when_mouse_hidden(ctx->focus.inputFocusWindow) )
				ctx->focus.bResetToCenter = true;

			// cursor is likely not interactable anymore in its original context, hide
			// don't care if we change kb focus window due to that happening when
			// going from override -> focus and we don't want to hide then as it's probably a dropdown.
			ctx->cursor->hide();
		}

		ctx->focus.inputFocusWindow = inputFocus;
		ctx->focus.inputFocusMode = inputFocus->inputFocusMode;
		ctx->currentKeyboardFocusWindow = keyboardFocusWindow;
	}

	steamcompmgr_win_t *w;
	w = ctx->focus.focusWindow;

	if ( inputFocus == ctx->focus.focusWindow && ctx->focus.overrideWindowMouse )
		inputFocus = ctx->focus.overrideWindowMouse;

	// Raising over a click-through window gains nothing and can loop.
	auto isRouted = []( steamcompmgr_win_t *pWindow )
	{
		return pWindow->xwayland().a.map_state == IsViewable && !pWindow->xwayland().bEmptyInput;
	};

	size_t nWindowCount = 0;
	steamcompmgr_win_t *pFirstRouted = nullptr;
	for ( steamcompmgr_win_t *pWindow = ctx->list; pWindow; pWindow = pWindow->xwayland().next )
	{
		++nWindowCount;
		if ( !pFirstRouted && ( pWindow == inputFocus || isRouted( pWindow ) ) )
			pFirstRouted = pWindow;
	}

	// Raise the mouse pick together with its menus, preserving the parent menu
	// above the base when a submenu takes the pick.
	if ( mouseBaseWindow && mouseBaseWindow != inputFocus )
	{

		auto isMenu = [&]( steamcompmgr_win_t *candidate )
		{
			// Bound the transient walk so malformed cycles cannot hang the focus pass.
			steamcompmgr_win_t *ancestor = candidate;
			for ( size_t remaining = nWindowCount; remaining && ancestor &&
				ancestor->xwayland().a.map_state == IsViewable && win_maybe_a_dropdown( ancestor ) &&
				is_good_override_candidate( ancestor, mouseBaseWindow ); --remaining )
			{
				if ( ancestor->xwayland().transientFor == mouseBaseWindow->xwayland().id )
					return true;
				// No hint means app ownership. Explicit links elsewhere still win.
				if ( !ancestor->xwayland().transientFor )
					return true;
				ancestor = find_win( ctx, ancestor->xwayland().transientFor, false );
			}
			return false;
		};

		bool bNeedsRestack = pFirstRouted != inputFocus;
		bool bSeenBase = false;
		for ( steamcompmgr_win_t *pWindow = ctx->list; !bNeedsRestack && pWindow; pWindow = pWindow->xwayland().next )
		{
			if ( !isRouted( pWindow ) || pWindow == inputFocus )
				continue;
			if ( pWindow == mouseBaseWindow )
				bSeenBase = true;
			else if ( isMenu( pWindow ) == bSeenBase )
				bNeedsRestack = true; // A non-menu window is above the base, or a menu is below it.
		}

		if ( bNeedsRestack && mouseBaseWindow->xwayland().a.map_state == IsViewable &&
			inputFocus->xwayland().a.map_state == IsViewable )
		{
			std::vector<Window> order{ inputFocus->xwayland().id };
			for ( steamcompmgr_win_t *pWindow = ctx->list; pWindow; pWindow = pWindow->xwayland().next )
			{
				if ( pWindow != inputFocus && pWindow != mouseBaseWindow && isMenu( pWindow ) )
					order.push_back( pWindow->xwayland().id );
			}
			order.push_back( mouseBaseWindow->xwayland().id );
			inputFocus->Raise();
			XRestackWindows( ctx->dpy, order.data(), order.size() );
		}
	}
	else if ( pFirstRouted != inputFocus )
		inputFocus->Raise();

	bool bDragging = false;
	wlserver_emit_and_wait( [&] { bDragging = wlserver.drag_anchor.surface && wlserver.drag_anchor.surface == w->main_surface(); } );

	// X confines the pointer to the screen, so clamp the focus window into it
	// once, per axis, unless a client may still be dragging it. An axis the
	// window does not fit on stays put, clients center those to keep the
	// middle reachable. Override redirect windows sit where the client wants
	// them, and the cached geometry can trail a granted move, so read live.
	XWindowAttributes placeAttr;
	if ( !w->placed && !bDragging && !win_is_override_redirect( w ) &&
	     XGetWindowAttributes( ctx->dpy, w->xwayland().id, &placeAttr ) )
	{
		const focus_placement_t place = focus_placement( placeAttr.x, placeAttr.y, placeAttr.width, placeAttr.height, ctx->root_width, ctx->root_height );

		xwm_log.debugf( "placement: win 0x%x at %d,%d %dx%d on %dx%d -> %d,%d",
				w->id(), placeAttr.x, placeAttr.y, placeAttr.width, placeAttr.height,
				ctx->root_width, ctx->root_height, place.x, place.y );

		if ( place.x != placeAttr.x || place.y != placeAttr.y )
			XMoveWindow(ctx->dpy, w->xwayland().id, place.x, place.y);

		w->placed = true;
	}

	resize_window_to_desired_geometry( ctx, w );

	Window	    root_return = None, parent_return = None;
	Window	    *children = NULL;
	unsigned int    nchildren = 0;
	unsigned int    i = 0;

	XQueryTree(ctx->dpy, w->xwayland().id, &root_return, &parent_return, &children, &nchildren);

	while (i < nchildren)
	{
		XSelectInput( ctx->dpy, children[i], FocusChangeMask );
		i++;
	}

	XFree(children);

	ctx->focus.ulCurrentFocusSerial = ulFocusSerial;
}

wlr_surface *win_surface(steamcompmgr_win_t *window)
{
	if (!window)
		return nullptr;

	return window->main_surface();
}

const char *get_win_display_name(steamcompmgr_win_t *window)
{
	if ( window->type == steamcompmgr_win_type_t::XWAYLAND )
		return window->xwayland().ctx->xwayland_server->get_nested_display_name();
	else if ( window->type == steamcompmgr_win_type_t::XDG )
		return wlserver_get_wl_display_name();
	else
		return "";
}


static std::vector< steamcompmgr_win_t* >
steamcompmgr_xdg_get_possible_focus_windows()
{
	std::vector< steamcompmgr_win_t* > windows;
	for ( auto &win : g_steamcompmgr_xdg_wins )
	{
		// Always skip system tray icons and overlays
		if ( win->isSysTrayIcon || win->isOverlay || win->isExternalOverlay )
		{
			continue;
		}

		windows.emplace_back( win.get() );
	}
	return windows;
}

static std::vector< steamcompmgr_win_t* > GetGlobalPossibleFocusWindows()
{
	std::vector< steamcompmgr_win_t* > vecPossibleFocusWindows;

	{
		gamescope_xwayland_server_t *server = NULL;
		for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
		{
			std::vector< steamcompmgr_win_t* > vecLocalPossibleFocusWindows = server->ctx->GetPossibleFocusWindows();
			vecPossibleFocusWindows.insert( vecPossibleFocusWindows.end(), vecLocalPossibleFocusWindows.begin(), vecLocalPossibleFocusWindows.end() );
		}
	}

	{
		std::vector< steamcompmgr_win_t* > vecLocalPossibleFocusWindows = steamcompmgr_xdg_get_possible_focus_windows();
		vecPossibleFocusWindows.insert( vecPossibleFocusWindows.end(), vecLocalPossibleFocusWindows.begin(), vecLocalPossibleFocusWindows.end() );
	}

	// Determine global primary focus
	std::stable_sort( vecPossibleFocusWindows.begin(), vecPossibleFocusWindows.end(), is_focus_priority_greater );

	return vecPossibleFocusWindows;
}

static void
steamcompmgr_xdg_determine_and_apply_focus( const std::vector< steamcompmgr_win_t* > &vecPossibleFocusWindows )
{
	g_steamcompmgr_xdg_focus.overlayWindow = nullptr;
	g_steamcompmgr_xdg_focus.externalOverlayWindow = nullptr;

	for ( auto &window : g_steamcompmgr_xdg_wins )
	{
		if (window->isOverlay)
			g_steamcompmgr_xdg_focus.overlayWindow = window.get();

		if (window->isExternalOverlay && window->xdg().surface.mapped)
			g_steamcompmgr_xdg_focus.externalOverlayWindow = window.get();
	}

	gamescope::VirtualConnectorStrategy eStrategy = gamescope::cv_backend_virtual_connector_strategy == gamescope::VirtualConnectorStrategies::SteamControlled
		? gamescope::VirtualConnectorStrategies::SteamControlled
		: gamescope::VirtualConnectorStrategies::PerWindow;

	pick_primary_focus_and_override( &g_steamcompmgr_xdg_focus, None, vecPossibleFocusWindows, false, vecFocuscontrolAppIDs, 0, eStrategy );
}

uint32_t g_focusedBaseAppId = 0;

static void
DumpFocusInfo()
{
	global_focus_t *pFocus = GetCurrentFocus();
	if ( !pFocus )
		return;

	auto dump_win = []( const char *pszRole, steamcompmgr_win_t *w )
	{
		if ( w )
			focus_log.infof( "%s: 0x%x (%s) appID=%u", pszRole, w->id(), w->debug_name(), w->appID );
		else
			focus_log.infof( "%s: none", pszRole );
	};

	dump_win( "Global focus window", pFocus->focusWindow );
	dump_win( "Global input focus window", pFocus->inputFocusWindow );
	dump_win( "Global keyboard focus window", pFocus->keyboardFocusWindow );
	dump_win( "Global override window", pFocus->overrideWindow );
	dump_win( "Global overlay window", pFocus->overlayWindow );

	// Only the current connector's focus gets published to Steam, so dump
	// every connector's focus next to the current key.
	gamescope::IBackendConnector *pCurrentConnector = GetBackend()->GetCurrentConnector();
	gamescope::VirtualConnectorKey_t ulCurrentKey = pCurrentConnector ? pCurrentConnector->GetVirtualConnectorKey() : 0;
	std::string_view svStrategy = gamescope::VirtualConnectorStrategyToString( gamescope::cv_backend_virtual_connector_strategy );
	focus_log.infof( "Virtual connector strategy: %.*s, current key: 0x%" PRIx64,
		(int)svStrategy.size(), svStrategy.data(), ulCurrentKey );

	for ( auto &[ ulKey, focus ] : g_VirtualConnectorFocuses )
	{
		steamcompmgr_win_t *w = focus.focusWindow;
		focus_log.infof( "  Connector 0x%" PRIx64 "%s: focus window %s appID=%u", ulKey,
			ulKey == ulCurrentKey ? " (current)" : "",
			w ? w->debug_name() : "none", w ? w->appID : 0 );
	}

	xwayland_ctx_t *root_ctx = wlserver_get_xwayland_server( 0 )->ctx.get();
	focus_log.infof( "Focused app property: %u", get_prop( root_ctx, root_ctx->root, root_ctx->atoms.gamescopeFocusedAppAtom, 0 ) );
	focus_log.infof( "Focused window property: 0x%x", get_prop( root_ctx, root_ctx->root, root_ctx->atoms.gamescopeFocusedWindowAtom, 0 ) );

	gamescope_xwayland_server_t *server = NULL;
	for ( size_t i = 0; ( server = wlserver_get_xwayland_server( i ) ); i++ )
	{
		xwayland_ctx_t *ctx = server->ctx.get();
		Window realFocus = None;
		int nRevertMode = 0;
		XGetInputFocus( ctx->dpy, &realFocus, &nRevertMode );
		steamcompmgr_win_t *realWin = find_win( ctx, realFocus );
		focus_log.infof( "Server %zu keyboard focus: 0x%lx (%s) revert=%d wanted=0x%lx", i,
			realFocus, realWin ? realWin->debug_name() : "untracked", nRevertMode, ctx->currentKeyboardFocusWindow );
		dump_win( "  Focus window", ctx->focus.focusWindow );
		dump_win( "  Input focus window", ctx->focus.inputFocusWindow );
		dump_win( "  Override window", ctx->focus.overrideWindow );
	}
}

static std::vector<steamcompmgr_win_t *>
layer_overlays_top_down( global_focus_t *pFocus )
{
	std::vector<steamcompmgr_win_t *> overlays;

	auto add = [&]( steamcompmgr_win_t *w )
	{
		if ( win_is_layer_overlay( w ) && w->xdg().surface.mapped && w->opacity )
			overlays.push_back( w );
	};
	for ( auto iter = pFocus->extraExternalOverlayWindows.rbegin(); iter != pFocus->extraExternalOverlayWindows.rend(); ++iter )
		add( *iter );
	add( pFocus->externalOverlayWindow );
	return overlays;
}

static bool
steam_overlay_has_input( const global_focus_t *pFocus )
{
	return pFocus->overlayWindow && pFocus->inputFocusWindow == pFocus->overlayWindow;
}

static void
determine_and_apply_focus( global_focus_t *pFocus )
{
	gamescope_xwayland_server_t *root_server = wlserver_get_xwayland_server(0);
	xwayland_ctx_t *root_ctx = root_server->ctx.get();
	global_focus_t previousLocalFocus = *pFocus;
	// Input threads can dirty focus while this pass runs.
	uint64_t ulFocusSerial = GetFocusSerial();
	// Reset the pick, the rest of the focus belongs to the connector.
	static_cast<focus_t &>( *pFocus ) = focus_t{};
	pFocus->keyboardFocusWindow = nullptr;
	pFocus->focusWindow = previousLocalFocus.focusWindow;
	pFocus->cursor = root_ctx->cursor.get();
	gameFocused = false;

	focus_log.debugf( "Rerolling global focus..." );

	std::vector< unsigned long > focusable_appids;
	std::vector< unsigned long > focusable_windows;

	// Apply focus to the XWayland contexts.
	{
		gamescope_xwayland_server_t *server = NULL;
		for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
		{
			std::vector< steamcompmgr_win_t* > vecLocalPossibleFocusWindows = server->ctx->GetPossibleFocusWindows();
			if ( server->ctx->focus.IsDirty() )
				server->ctx->DetermineAndApplyFocus( vecLocalPossibleFocusWindows );
		}
	}

	// Apply focus to XDG contexts (TODO merge me with some nice abstraction of "environments")
	{
		std::vector< steamcompmgr_win_t* > vecLocalPossibleFocusWindows = steamcompmgr_xdg_get_possible_focus_windows();
		if ( g_steamcompmgr_xdg_focus.IsDirty() )
			steamcompmgr_xdg_determine_and_apply_focus( vecLocalPossibleFocusWindows );
	}

	// Determine local context focuses
	std::vector<steamcompmgr_win_t *> vecPossibleFocusWindows = GetGlobalPossibleFocusWindows();

	for ( steamcompmgr_win_t *focusable_window : vecPossibleFocusWindows )
	{
		if ( focusable_window->type != steamcompmgr_win_type_t::XWAYLAND )
			continue;

		// Exclude windows that are useless (1x1), click-through, skip taskbar + pager or override redirect windows
		// from the reported focusable windows to Steam.
		if ( win_is_useless( focusable_window ) ||
			win_is_click_through( focusable_window ) ||
			win_skip_and_not_fullscreen( focusable_window ) ||
			focusable_window->xwayland().a.override_redirect )
			continue;

		unsigned int unAppID = focusable_window->appID;
		if ( unAppID != 0 )
		{
			unsigned long j;
			for( j = 0; j < focusable_appids.size(); j++ )
			{
				if ( focusable_appids[ j ] == unAppID )
				{
					break;
				}
			}
			if ( j == focusable_appids.size() )
			{
				focusable_appids.push_back( unAppID );
			}
		}

		// list of [window, appid, pid] triplets
		focusable_windows.push_back( focusable_window->xwayland().id );
		focusable_windows.push_back( focusable_window->appID );
		focusable_windows.push_back( focusable_window->pid );
	}

	XChangeProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeFocusableAppsAtom, XA_CARDINAL, 32, PropModeReplace,
					 (unsigned char *)focusable_appids.data(), focusable_appids.size() );

	XChangeProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeFocusableWindowsAtom, XA_CARDINAL, 32, PropModeReplace,
					 (unsigned char *)focusable_windows.data(), focusable_windows.size() );

	gameFocused = pick_primary_focus_and_override( pFocus, root_ctx->focusControlWindow, vecPossibleFocusWindows, true, vecFocuscontrolAppIDs,
		pFocus->ulVirtualFocusKey,
		gamescope::cv_backend_virtual_connector_strategy );

	if ( pFocus->overrideWindow != previousLocalFocus.overrideWindow )
	{
		if ( pFocus->overrideWindow )
			focus_log.debugf( "Override pick: %s (%x) override_redirect=%d pid=%d",
				pFocus->overrideWindow->debug_name(), pFocus->overrideWindow->id(),
				(int)win_is_override_redirect( pFocus->overrideWindow ), pFocus->overrideWindow->pid );
		else
			focus_log.debugf( "Override pick: none" );
	}

	carry_override_underlay( pFocus, previousLocalFocus.overrideWindow, previousLocalFocus.overrideUnderlayWindows );

	// Pick overlay/notifications from root ctx
	pFocus->overlayWindow = root_ctx->focus.overlayWindow;
	pFocus->externalOverlayWindow = nullptr;
	if ( uint32_t uMsgType = mangoapp_msg_type_for_key( pFocus->ulVirtualFocusKey ) )
	{
		for ( steamcompmgr_win_t *w = root_ctx->list; w; w = w->xwayland().next )
		{
			if ( w->isExternalOverlay && w->uMangoappMsgType == uMsgType )
			{
				pFocus->externalOverlayWindow = w;
				break;
			}
		}
	}
	if ( !pFocus->externalOverlayWindow )
		pFocus->externalOverlayWindow = root_ctx->focus.externalOverlayWindow;
	pFocus->notificationWindow = root_ctx->focus.notificationWindow;

	if ( !pFocus->overlayWindow )
	{
		pFocus->overlayWindow = g_steamcompmgr_xdg_focus.overlayWindow;
	}

	// Clients aim an untagged overlay at the app we report as focused.
	const bool bUseUntaggedOverlays = pFocus == GetCurrentFocus();

	auto isOwnLayerOverlay = [&]( steamcompmgr_win_t *w )
	{
		return win_is_layer_overlay( w ) && pFocus->focusWindow && w->pid > 0 && w->pid == pFocus->focusWindow->pid;
	};

	if ( !pFocus->externalOverlayWindow && bUseUntaggedOverlays && !isOwnLayerOverlay( g_steamcompmgr_xdg_focus.externalOverlayWindow ) )
	{
		pFocus->externalOverlayWindow = g_steamcompmgr_xdg_focus.externalOverlayWindow;
	}

	pFocus->extraExternalOverlayWindows.clear();
	if ( bUseUntaggedOverlays )
	{
		auto addExtraExternalOverlay = [&]( steamcompmgr_win_t *w )
		{
			if ( !w->isExternalOverlay || w->uMangoappMsgType != 0 || w == pFocus->externalOverlayWindow )
				return;
			// Unmapped windows retain their last commit.
			if ( w->type == steamcompmgr_win_type_t::XWAYLAND && w->xwayland().a.map_state != IsViewable )
				return;
			if ( w->type == steamcompmgr_win_type_t::XDG && !w->xdg().surface.mapped )
				return;
			if ( isOwnLayerOverlay( w ) )
				return;
			pFocus->extraExternalOverlayWindows.push_back( w );
		};
		for ( steamcompmgr_win_t *w = root_ctx->list; w; w = w->xwayland().next )
			addExtraExternalOverlay( w );
		for ( const auto &window : g_steamcompmgr_xdg_wins )
			addExtraExternalOverlay( window.get() );
		std::sort( pFocus->extraExternalOverlayWindows.begin(), pFocus->extraExternalOverlayWindows.end(),
			[]( steamcompmgr_win_t *a, steamcompmgr_win_t *b ) { return a->seq < b->seq; } );
	}

	pick_decoration_windows( pFocus );

	bool bUseOverlay = gamescope::VirtualConnectorIsSingleOutput() || gamescope::VirtualConnectorKeyIsSteam( pFocus->ulVirtualFocusKey );
	if ( !bUseOverlay )
	{
		pFocus->overlayWindow = nullptr;
		pFocus->notificationWindow = nullptr;
	}

	// Pick inputFocusWindow
	if ( gamescope::VirtualConnectorIsSingleOutput() &&
	     pFocus->overlayWindow && pFocus->overlayWindow->inputFocusMode )
	{
		pFocus->inputFocusWindow = pFocus->overlayWindow;
		pFocus->keyboardFocusWindow = pFocus->overlayWindow;
	}
	else
	{
		pFocus->inputFocusWindow = pFocus->focusWindow;
		pFocus->keyboardFocusWindow = pFocus->overrideWindow ? pFocus->overrideWindow : pFocus->focusWindow;
	}

	if ( !gamescope::VirtualConnectorIsSingleOutput() )
	{
		uint64_t ulFocusedKeyboardOverlayVR = g_FocusedVROverlayKeyboard;
		uint64_t ulFocusedMouseOverlayVR = g_FocusedVROverlayMouse;

		focus_log.debugf( "Current focus VR overlays: keyboard 0x%lx | mouse 0x%lx", ulFocusedKeyboardOverlayVR, ulFocusedMouseOverlayVR );

		if ( ulFocusedKeyboardOverlayVR )
		{
			for ( steamcompmgr_win_t *queryWindow = root_ctx->list; queryWindow; queryWindow = queryWindow->xwayland().next )
			{
				if ( queryWindow->oulTargetVROverlay && *queryWindow->oulTargetVROverlay == ulFocusedKeyboardOverlayVR )
				{
					focus_log.debugf( "[WL GLOBAL] Overriding keyboard focus window with VR forwarder overlay! Overlay: 0x%lx XWindow: 0x%x Title: %s", ulFocusedKeyboardOverlayVR, queryWindow->id(), queryWindow->debug_name() );
					pFocus->keyboardFocusWindow = queryWindow;

					pFocus->overrideWindow = nullptr;
					pFocus->overrideUnderlayWindows.clear();
					pFocus->decorationWindows.clear();
				}
			}
		}
	}

	// After the VR forwarder has had its say, since it clears both.
	if ( pFocus->decorationWindows != previousLocalFocus.decorationWindows ||
		 pFocus->overrideUnderlayWindows != previousLocalFocus.overrideUnderlayWindows ||
		 pFocus->extraExternalOverlayWindows != previousLocalFocus.extraExternalOverlayWindows )
		hasRepaintNonBasePlane = true;

	// Pick cursor from our input focus window

	// Initially pick cursor from the ctx of our input focus.
	if (pFocus->inputFocusWindow)
	{
		if (pFocus->inputFocusWindow->type == steamcompmgr_win_type_t::XWAYLAND)
			pFocus->cursor = pFocus->inputFocusWindow->xwayland().ctx->cursor.get();
		else
		{
			// TODO XDG:
			// Implement cursor support.
			// Probably want some form of abstraction here for
			// wl cursor vs x11 cursor given we have virtual cursors.
			// wlserver should update wl cursor pos xy directly.
			static bool s_once = false;
			if (!s_once)
			{
				xwm_log.errorf("NO CURSOR IMPL XDG");
				s_once = true;
			}
		}
	}

	if (pFocus->inputFocusWindow)
		pFocus->inputFocusMode = pFocus->inputFocusWindow->inputFocusMode;

	if ( gamescope::VirtualConnectorIsSingleOutput() &&
	     pFocus->inputFocusMode == 2 )
	{
		pFocus->keyboardFocusWindow = pFocus->overrideWindow
			? pFocus->overrideWindow
			: pFocus->focusWindow;
	}

	// Steam's touch keyboard (mode 2) types into what is beneath it.
	if ( pFocus == GetCurrentFocus() && ( !steam_overlay_has_input( pFocus ) || pFocus->inputFocusMode == 2 ) )
	{
		wlserver_emit_and_wait( [&]
		{
			struct wlr_surface *pClicked = wlserver.clicked_overlay;
			std::vector<steamcompmgr_win_t *> overlays = layer_overlays_top_down( pFocus );
			auto iter = std::find_if( overlays.begin(), overlays.end(),
				[]( steamcompmgr_win_t *w ) { return w->xdg().surface.uLayerInputFocusMode == 1; } );
			if ( iter == overlays.end() && pClicked )
			{
				iter = std::find_if( overlays.begin(), overlays.end(),
					[pClicked]( steamcompmgr_win_t *w ) { return w->xdg().surface.uLayerInputFocusMode == 2 && w->main_surface() == pClicked; } );
			}
			if ( iter != overlays.end() )
				pFocus->keyboardFocusWindow = *iter;
		} );
	}

	// TODO(strategy): multi-seat on Wayland side
	if ( pFocus == GetCurrentFocus() )
	{
		static gamescope::VirtualConnectorKey_t s_ulPreviousGlobalFocusKey;

		// Tell wlserver about our keyboard/mouse focus.
		if (pFocus->keyboardFocusWindow != previousLocalFocus.keyboardFocusWindow ||
			pFocus->ulVirtualFocusKey   != s_ulPreviousGlobalFocusKey )
		{
			wlserver_emit_and_wait( [&]
			{
				if ( win_surface(pFocus->keyboardFocusWindow) != nullptr )
				{
					wlserver_keyboardfocus( pFocus->keyboardFocusWindow->main_surface() );
					focus_log.debugf( "Setting keyboard focus to: %s (%x)", pFocus->keyboardFocusWindow->debug_name(), pFocus->keyboardFocusWindow->id() );
				}
				else
				{
					wlserver_release_layer_keyboard_focus();
				}
			} );
		}

		s_ulPreviousGlobalFocusKey = pFocus->ulVirtualFocusKey;
	}

	if ( pFocus == GetCurrentMouseFocus() )
	{
		static gamescope::VirtualConnectorKey_t s_ulPreviousGlobalFocusKey;

		// Surface destruction clears these pointers on the Wayland thread.
		wlserver_emit_and_wait( [&]
		{
			// The Steam overlay paints above layer overlays.
			std::vector<struct wlr_surface *> pointerOverlays;
			if ( !steam_overlay_has_input( pFocus ) )
			{
				for ( steamcompmgr_win_t *w : layer_overlays_top_down( pFocus ) )
				{
					if ( w->main_surface() )
						pointerOverlays.push_back( w->main_surface() );
				}
			}
			wlserver.steam_overlay_has_input = gamescope::VirtualConnectorIsSingleOutput() && steam_overlay_has_input( pFocus );
			wlserver_set_pointer_overlays( std::move( pointerOverlays ) );
		} );

		// Tell wlserver about our keyboard/mouse focus.
		if ( pFocus->inputFocusWindow   != previousLocalFocus.inputFocusWindow ||
			pFocus->overrideWindow      != previousLocalFocus.overrideWindow ||
			pFocus->ulVirtualFocusKey   != s_ulPreviousGlobalFocusKey )
		{
			if ( win_surface(pFocus->inputFocusWindow) != nullptr )
			{
				wlserver_emit_and_wait( [&]
				{
					wlserver_clear_dropdowns();
					if ( win_surface( pFocus->overrideWindow ) != nullptr )
					{
						// Relative to the focus window's origin, matching the cursor's coordinate space.
						int32_t nBaseX = pFocus->focusWindow ? pFocus->focusWindow->GetGeometry().nX : 0;
						int32_t nBaseY = pFocus->focusWindow ? pFocus->focusWindow->GetGeometry().nY : 0;
						wlserver_notify_dropdown( pFocus->overrideWindow->main_surface(),
												  pFocus->overrideWindow->xwayland().a.x - nBaseX,
												  pFocus->overrideWindow->xwayland().a.y - nBaseY );
					}

					if ( gamescope::VirtualConnectorInSteamPerAppState() && pFocus->inputFocusWindow )
					{
						if ( pFocus->inputFocusWindow->type == steamcompmgr_win_type_t::XWAYLAND )
						{
							xwayland_ctx_t *ctx = pFocus->inputFocusWindow->xwayland().ctx;
							bool bTouchPointerEmulation = gamescope::VirtualConnectorKeyIsNonSteamWindow( pFocus->ulVirtualFocusKey );

							if ( !ctx->obTouchPointerEmulation || *ctx->obTouchPointerEmulation != bTouchPointerEmulation )
							{
								xwm_log.infof( "Changing touch pointer emulation for display %u to %s\n", ctx->xwayland_server->get_index(), bTouchPointerEmulation ? "true" : "false" );

								uint32_t uValue = bTouchPointerEmulation ? 1 : 0;
								XChangeProperty( ctx->dpy, ctx->root, ctx->atoms.steamosTouchPointerEmulation, XA_CARDINAL, 32, PropModeReplace,
												(unsigned char *)&uValue, 1 );
								ctx->obTouchPointerEmulation = bTouchPointerEmulation;
							}
						}
					}

					if ( win_surface(pFocus->inputFocusWindow) != nullptr && pFocus->cursor )
					{
						wlserver_mousefocus( pFocus->inputFocusWindow->main_surface(), pFocus->cursor->x(), pFocus->cursor->y() );
						focus_log.debugf( "Setting mouse focus to: %s (%x)", pFocus->inputFocusWindow->debug_name(), pFocus->inputFocusWindow->id() );
					}
				} );
			}

			// Hide cursor on transitioning between xwaylands
			// We already do this when transitioning input focus inside of an
			// xwayland ctx.
			// don't care if we change kb focus window due to that happening when
			// going from override -> focus and we don't want to hide then as it's probably a dropdown.
			if ( pFocus->cursor && pFocus->inputFocusWindow != previousLocalFocus.inputFocusWindow )
				pFocus->cursor->hide();
		}

		if ( pFocus->inputFocusWindow )
		{
			// Cannot simply XWarpPointer here as we immediately go on to
			// do wlserver_mousefocus and need to update m_x and m_y of the cursor.
			if ( pFocus->inputFocusWindow->GetFocus()->bResetToCorner )
			{
				wlserver_emit_and_wait( [&]
				{
					wlserver_mousewarp( pFocus->inputFocusWindow->GetGeometry().nWidth / 2, pFocus->inputFocusWindow->GetGeometry().nHeight / 2, 0, true );
					wlserver_fake_mouse_pos( pFocus->inputFocusWindow->GetGeometry().nWidth - 1, pFocus->inputFocusWindow->GetGeometry().nHeight - 1 );
				} );
			}
			else if ( pFocus->inputFocusWindow->GetFocus()->bResetToCenter )
			{
				wlserver_emit_and_wait( [&]
				{
					wlserver_mousewarp( pFocus->inputFocusWindow->GetGeometry().nWidth / 2, pFocus->inputFocusWindow->GetGeometry().nHeight / 2, 0, true );
				} );
			}

			pFocus->inputFocusWindow->GetFocus()->bResetToCorner = false;
			pFocus->inputFocusWindow->GetFocus()->bResetToCenter = false;
		}

		s_ulPreviousGlobalFocusKey = pFocus->ulVirtualFocusKey;
	}

	pid_t newFocusedWindowPID = pFocus->focusWindow ? pFocus->focusWindow->pid : 0;
	if (sdFocusWindow_pid != newFocusedWindowPID) {
		const char *unfocusedWindowCGroup = cgroupPathFromPID(sdFocusWindow_pid);
		const char *focusedWindowCGroup = cgroupPathFromPID(newFocusedWindowPID);
		bool sameUnit = unfocusedWindowCGroup && focusedWindowCGroup && !strcmp(unfocusedWindowCGroup, focusedWindowCGroup);

		if (unfocusedWindowCGroup && !sameUnit)
			setDMemMemoryLow(unfocusedWindowCGroup, false);
		if (focusedWindowCGroup && !sameUnit)
			setDMemMemoryLow(focusedWindowCGroup, true);
	}

	if ( pFocus->pVirtualConnector && pFocus->inputFocusWindow )
	{
		pFocus->pVirtualConnector->SetProperty( gamescope::ConnectorProperty::IsFileBrowser, pFocus->inputFocusWindow->bIsDolphin );
	}

	if ( pFocus->pVirtualConnector )
	{
		bool bHasNestedPopup = pFocus->overrideWindow && !pFocus->overrideUnderlayWindows.empty();
		pFocus->pVirtualConnector->SetProperty( gamescope::ConnectorProperty::HasNestedPopup, bHasNestedPopup );
	}

	// Backchannel to Steam
	unsigned long focusedWindow = 0;
	unsigned long focusedAppId = 0;
	unsigned long focusedBaseAppId = 0;
	const char *focused_display = root_ctx->xwayland_server->get_nested_display_name();
	const char *focused_keyboard_display = root_ctx->xwayland_server->get_nested_display_name();
	const char *focused_mouse_display = root_ctx->xwayland_server->get_nested_display_name();

	// Steam should keep seeing the app beneath an overlay with the keyboard.
	steamcompmgr_win_t *pKeyboardWindowForSteam = pFocus->keyboardFocusWindow;
	if ( win_is_layer_overlay( pKeyboardWindowForSteam ) )
		pKeyboardWindowForSteam = pFocus->overrideWindow ? pFocus->overrideWindow : pFocus->focusWindow;

	if ( pFocus->focusWindow )
	{
		focusedWindow = (unsigned long)pFocus->focusWindow->id();
		focusedBaseAppId = pFocus->focusWindow->appID;
		// A focus window does not guarantee an input focus window.
		if ( pFocus->inputFocusWindow )
			focusedAppId = pFocus->inputFocusWindow->appID;
		focused_display = get_win_display_name(pFocus->focusWindow);
		sdFocusWindow_pid = pFocus->focusWindow->pid;
	}

	g_focusedBaseAppId = (uint32_t)focusedAppId;

	if ( pFocus->inputFocusWindow )
	{
		focused_mouse_display = get_win_display_name(pFocus->inputFocusWindow);
	}

	if ( pKeyboardWindowForSteam )
	{
		focused_keyboard_display = get_win_display_name( pKeyboardWindowForSteam );
	}

	if ( pFocus == GetCurrentFocus() )
	{
		if ( steamMode )
		{
			XChangeProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeFocusedAppAtom, XA_CARDINAL, 32, PropModeReplace,
							(unsigned char *)&focusedAppId, focusedAppId != 0 ? 1 : 0 );

			XChangeProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeFocusedAppGfxAtom, XA_CARDINAL, 32, PropModeReplace,
							(unsigned char *)&focusedBaseAppId, focusedBaseAppId != 0 ? 1 : 0 );
		}

		XChangeProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeFocusedWindowAtom, XA_CARDINAL, 32, PropModeReplace,
						(unsigned char *)&focusedWindow, focusedWindow != 0 ? 1 : 0 );

		XChangeProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeFocusDisplay, XA_CARDINAL, 32, PropModeReplace,
						(unsigned char *)focused_display, strlen(focused_display) + 1 );

		XChangeProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeMouseFocusDisplay, XA_CARDINAL, 32, PropModeReplace,
						(unsigned char *)focused_mouse_display, strlen(focused_mouse_display) + 1 );

		XChangeProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeKeyboardFocusDisplay, XA_CARDINAL, 32, PropModeReplace,
						(unsigned char *)focused_keyboard_display, strlen(focused_keyboard_display) + 1 );

		XFlush( root_ctx->dpy );
	}

	// Sort out fading.
	if (pFocus->focusWindow && previousLocalFocus.focusWindow != pFocus->focusWindow)
	{
		bool bDoFade = win_has_game_id( pFocus->focusWindow );

		if ( g_FadeOutDuration != 0 && !g_bFirstFrame && bDoFade )
		{
			if ( pFocus->HeldCommits[ HELD_COMMIT_FADE ] == nullptr )
			{
				pFocus->fadeWindow = previousLocalFocus.focusWindow;
				pFocus->HeldCommits[ HELD_COMMIT_FADE ] = pFocus->HeldCommits[ HELD_COMMIT_BASE ];
				pFocus->bPendingFade = true;
			}
			else
			{
				// If we end up fading back to what we were going to fade to, cancel the fade.
				if ( pFocus->fadeWindow != nullptr && pFocus->focusWindow == pFocus->fadeWindow )
				{
					pFocus->HeldCommits[ HELD_COMMIT_FADE ] = nullptr;
					pFocus->bPendingFade = false;
					pFocus->uFadeOutStartTime = 0;
					pFocus->fadeWindow = nullptr;
				}
			}
		}
	}

	if ( !cv_paint_debug_pause_base_plane )
	{
		// Update last focus commit
		if ( pFocus->focusWindow &&
			previousLocalFocus.focusWindow != pFocus->focusWindow &&
			!pFocus->focusWindow->isSteamStreamingClient )
		{
			get_window_last_done_commit( pFocus->focusWindow, pFocus->HeldCommits[ HELD_COMMIT_BASE ] );
		}
	}

	// Set SDL window title
	if ( pFocus->GetNestedHints() )
	{
		if ( pFocus->focusWindow )
		{
			pFocus->GetNestedHints()->SetVisible( true );
			if ( previousLocalFocus.focusWindow != pFocus->focusWindow )
			{
				pFocus->GetNestedHints()->SetTitle( pFocus->focusWindow->title );
				pFocus->GetNestedHints()->SetIcon( pFocus->focusWindow->icon );
			}
		}
		else
		{
			pFocus->GetNestedHints()->SetVisible( false );
		}
	}

	// Some games such as Disgaea PC (405900) don't take controller input until
	// the window is first clicked on despite it having focus.
	if ( pFocus->inputFocusWindow && pFocus->inputFocusWindow->appID == 405900 )
	{
		auto now = get_time_in_milliseconds();

		wlserver_emit( [now]
		{
			wlserver_touchdown( 0.5, 0.5, 0, now );
			wlserver_touchup( 0, now + 1 );
			wlserver_touchframe();
			wlserver_mousehide();
		} );
	}

	pFocus->ulCurrentFocusSerial = ulFocusSerial;
}

static void
get_win_type(xwayland_ctx_t *ctx, steamcompmgr_win_t *w)
{
	w->is_dialog = !!w->xwayland().transientFor;

	std::vector<unsigned int> atoms;
	if ( get_prop( ctx, w->xwayland().id, ctx->atoms.winTypeAtom, atoms ) )
	{
		for ( unsigned int atom : atoms )
		{
			if ( atom == ctx->atoms.winDialogAtom )
			{
				w->is_dialog = true;
			}
			if ( atom == ctx->atoms.winNormalAtom )
			{
				w->is_dialog = false;
			}
		}
	}
}

static void
get_size_hints(xwayland_ctx_t *ctx, steamcompmgr_win_t *w)
{
	XSizeHints hints = {};
	long hintsSupplied = 0;

	// Xlib's supplied mask lists the fields the property can hold, not the ones the client set.
	XGetWMNormalHints(ctx->dpy, w->xwayland().id, &hints, &hintsSupplied);
	const long hintsSpecified = hints.flags;

	const bool bHasPositionAndGravityHints = ( hintsSpecified & ( PPosition | PWinGravity ) ) == ( PPosition | PWinGravity );
	if ( bHasPositionAndGravityHints &&
		 hints.x >= 0 && hints.y >= 0 && hints.win_gravity == StaticGravity )
	{
		w->maybe_a_dropdown = true;
	}
	else
	{
		w->maybe_a_dropdown = false;
	}

	if (hintsSpecified & (PMaxSize | PMinSize) &&
		hints.max_width && hints.max_height && hints.min_width && hints.min_height &&
		hints.max_width == hints.min_width && hints.min_height == hints.max_height)
	{
		w->requestedWidth = hints.max_width;
		w->requestedHeight = hints.max_height;

		w->sizeHintsSpecified = true;
	}
	else
	{
		w->sizeHintsSpecified = false;

		// Below block checks for a pattern that matches old SDL fullscreen applications;
		// SDL creates a fullscreen override-redirect window and reparents the game
		// window under it, centered. We get rid of the modeswitch and also want that
		// black border gone.
		if (w->xwayland().a.override_redirect)
		{
			Window	    root_return = None, parent_return = None;
			Window	    *children = NULL;
			unsigned int    nchildren = 0;

			XQueryTree(ctx->dpy, w->xwayland().id, &root_return, &parent_return, &children, &nchildren);

			if (nchildren == 1)
			{
				XWindowAttributes attribs;

				XGetWindowAttributes(ctx->dpy, children[0], &attribs);

				// If we have a unique children that isn't override-redirect that is
				// contained inside this fullscreen window, it's probably it.
				// GTK4 popups carry a 1x1 InputOnly child, which is not a game window.
				if (attribs.override_redirect == false &&
					attribs.c_class == InputOutput &&
					( attribs.width > 1 || attribs.height > 1 ) &&
					attribs.width <= w->GetGeometry().nWidth &&
					attribs.height <= w->GetGeometry().nHeight)
				{
					w->sizeHintsSpecified = true;

					w->requestedWidth = attribs.width;
					w->requestedHeight = attribs.height;

					XMoveWindow(ctx->dpy, children[0], 0, 0);

					w->ignoreOverrideRedirect = true;
				}
			}

			XFree(children);
		}
	}
}

static void
get_win_title(xwayland_ctx_t *ctx, steamcompmgr_win_t *w, Atom atom)
{
	assert(atom == XA_WM_NAME || atom == ctx->atoms.netWMNameAtom);

	// Allocates a title we are meant to free,
	// let's re-use this allocation for w->title :)
	XTextProperty tp;
	XGetTextProperty( ctx->dpy, w->xwayland().id, &tp, atom );

	bool is_utf8;
	if (tp.encoding == ctx->atoms.utf8StringAtom) {
		is_utf8 = true;
	} else if (tp.encoding == XA_STRING) {
		is_utf8 = false;
	} else {
		return;
	}

	if (!is_utf8 && w->utf8_title) {
		/* Clients usually set both the non-UTF8 title and the UTF8 title
		 * properties. If the client has set the UTF8 title prop, ignore the
		 * non-UTF8 one. */
		return;
	}

	if (tp.nitems > 0) {
		// Ride off the allocation from XGetTextProperty.
		w->title = std::make_shared<std::string>((const char *)tp.value);
	} else {
		w->title = NULL;
	}
	w->utf8_title = is_utf8;
}

static void
get_net_wm_state(xwayland_ctx_t *ctx, steamcompmgr_win_t *w)
{
	Atom type;
	int format;
	unsigned long nitems;
	unsigned long bytesAfter;
	unsigned char *data;
	if (XGetWindowProperty(ctx->dpy, w->xwayland().id, ctx->atoms.netWMStateAtom, 0, 2048, false,
			AnyPropertyType, &type, &format, &nitems, &bytesAfter, &data) != Success) {
		return;
	}

	Atom *props = (Atom *)data;
	for (size_t i = 0; i < nitems; i++) {
		if (props[i] == ctx->atoms.netWMStateFullscreenAtom) {
			w->isFullscreen = true;
		} else if (props[i] == ctx->atoms.netWMStateMaximizedHorzAtom ||
			   props[i] == ctx->atoms.netWMStateMaximizedVertAtom) {
			w->isMaximized = true;
		} else if (props[i] == ctx->atoms.netWMStateSkipTaskbarAtom) {
			w->skipTaskbar = true;
		} else if (props[i] == ctx->atoms.netWMStateSkipPagerAtom) {
			w->skipPager = true;
		} else {
			xwm_log.debugf("Unhandled initial NET_WM_STATE property: %s", XGetAtomName(ctx->dpy, props[i]));
		}
	}

	XFree(data);
}

static void
get_wm_protocols( xwayland_ctx_t *ctx, steamcompmgr_win_t *w )
{
	w->supportsTakeFocus = false;

	Atom *protocols = nullptr;
	int count = 0;
	if ( XGetWMProtocols( ctx->dpy, w->xwayland().id, &protocols, &count ) && protocols )
	{
		for ( int i = 0; i < count; i++ )
		{
			if ( protocols[i] == ctx->atoms.wm_take_focus )
			{
				w->supportsTakeFocus = true;
				break;
			}
		}
		XFree( protocols );
	}
}

static void
get_win_icon(xwayland_ctx_t* ctx, steamcompmgr_win_t* w)
{
	w->icon = std::make_shared<std::vector<uint32_t>>();
	get_prop(ctx, w->xwayland().id, ctx->atoms.netWMIcon, *w->icon.get());
}

static void
handle_desktop_window(steamcompmgr_win_t *w)
{
	if ( !w )
		return;

	if ( win_has_game_id( w ) || w->bIsSteamPid || w->bIsSteamWebHelperPid || w->bIsVRWebHelperPid )
		return;

	if ( w->type != steamcompmgr_win_type_t::XWAYLAND )
		return;

	if ( w->xwayland().a.override_redirect || ( w->oulTargetVROverlay && !cv_vr_show_forwarded_overlays ) )
		return;

	if ( win_maybe_a_dropdown( w ) || win_is_useless( w ) )
		return;

	xwayland_ctx_t *ctx = w->xwayland().ctx;

	if ( w->sizeHintsSpecified && !(window_is_fullscreen( w ) || ctx->force_windows_fullscreen) )
	{
		if ((unsigned)w->GetGeometry().nWidth != w->requestedWidth || (unsigned)w->GetGeometry().nHeight != w->requestedHeight)
		{
			XResizeWindow(ctx->dpy, w->xwayland().id, w->requestedWidth, w->requestedHeight);
		}
	}
	else
	{
		int fs_width  = ctx->root_width;
		int fs_height = ctx->root_height;

		if ( w->GetGeometry().nWidth != fs_width || w->GetGeometry().nHeight != fs_height )
		{
			XResizeWindow(ctx->dpy, w->xwayland().id, fs_width, fs_height);
		}
	}
}

static void
get_win_wm_class( xwayland_ctx_t *ctx, steamcompmgr_win_t *w )
{
	XClassHint hint = {};
	w->wmClass.clear();
	if ( !XGetClassHint( ctx->dpy, w->xwayland().id, &hint ) )
		return;

	if ( hint.res_class )
		w->wmClass = hint.res_class;
	XFree( hint.res_name );
	XFree( hint.res_class );
}

static bool
win_has_steam_app_class( steamcompmgr_win_t *w )
{
	return w->wmClass.starts_with( "steam_app_" );
}

// Proton classes all of a game's windows steam_app_<id>, so siblings can share the resolved appID.
static uint32_t
get_inherited_app_id( xwayland_ctx_t *ctx, steamcompmgr_win_t *w )
{
	if ( !win_has_steam_app_class( w ) )
		return 0;

	for ( steamcompmgr_win_t *other = ctx->list; other; other = other->xwayland().next )
	{
		if ( other != w && other->appID != 0 && !other->isExternalOverlay && other->wmClass == w->wmClass )
			return other->appID;
	}

	return 0;
}

static void
share_app_id_with_siblings( xwayland_ctx_t *ctx, steamcompmgr_win_t *w )
{
	if ( !win_has_steam_app_class( w ) )
		return;

	for ( steamcompmgr_win_t *other = ctx->list; other; other = other->xwayland().next )
	{
		if ( other == w || other->steamAppID != 0 || other->appID != 0 || other->isExternalOverlay )
			continue;
		if ( other->wmClass != w->wmClass )
			continue;

		other->appID = w->appID;
	}
}

// Launchers stamp Wine helper windows that never map, so map_win never sees them.
static void
update_unmapped_win_identity( xwayland_ctx_t *ctx, steamcompmgr_win_t *w )
{
	get_win_wm_class( ctx, w );
	if ( !win_has_steam_app_class( w ) )
		return;

	w->steamAppID = get_prop( ctx, w->xwayland().id, ctx->atoms.gameAtom, 0 );
	if ( w->steamAppID == 0 )
		return;

	w->appID = w->steamAppID;
	share_app_id_with_siblings( ctx, w );
	MakeFocusDirty();
}

static void
map_win(xwayland_ctx_t* ctx, Window id, unsigned long sequence)
{
	steamcompmgr_win_t		*w = find_win(ctx, id);

	if (!w)
		return;

	w->xwayland().a.map_state = IsViewable;
	w->bHasMapped = true;

	/* This needs to be here or else we lose transparency messages */
	XSelectInput(ctx->dpy, id, PropertyChangeMask | SubstructureNotifyMask |
		LeaveWindowMask | FocusChangeMask);
	XShapeSelectInput(ctx->dpy, id, ShapeNotifyMask);
	int nInputRects = 0, nOrdering = 0;
	if (XRectangle *pInputRects = XShapeGetRectangles(ctx->dpy, id, ShapeInput, &nInputRects, &nOrdering))
		XFree(pInputRects);
	w->xwayland().bEmptyInput = nInputRects == 0;

	XFlush(ctx->dpy);

	/* This needs to be here since we don't get PropertyNotify when unmapped */
	w->opacity = get_prop(ctx, w->xwayland().id, ctx->atoms.opacityAtom, OPAQUE);

	w->isSteamLegacyBigPicture = get_prop(ctx, w->xwayland().id, ctx->atoms.steamAtom, 0);

	/* First try to read the UTF8 title prop, then fallback to the non-UTF8 one */
	get_win_title( ctx, w, ctx->atoms.netWMNameAtom );
	get_win_title( ctx, w, XA_WM_NAME );
	get_win_icon( ctx, w );

	w->inputFocusMode = get_prop(ctx, w->xwayland().id, ctx->atoms.steamInputFocusAtom, 0);

	w->isSteamStreamingClient = get_prop(ctx, w->xwayland().id, ctx->atoms.steamStreamingClientAtom, 0);
	w->isSteamStreamingClientVideo = get_prop(ctx, w->xwayland().id, ctx->atoms.steamStreamingClientVideoAtom, 0);
	w->steamAppID = get_prop(ctx, w->xwayland().id, ctx->atoms.gameAtom, 0);

	if ( steamMode == true )
	{
		get_win_wm_class( ctx, w );

		uint32_t appID = w->steamAppID;
		if ( appID == 0 && w->appID == 0 )
			appID = get_inherited_app_id( ctx, w );

		if ( w->appID != 0 && appID != 0 && w->appID != appID )
		{
			xwm_log.errorf( "appid clash was %u now %u", w->appID, appID );
		}
		// Let the appID property be authoritative for now
		if ( appID != 0 )
		{
			w->appID = appID;
		}
	}
	else
	{
		w->appID = w->xwayland().id;
	}

	if ( w->isSteamLegacyBigPicture )
		w->appID = 769;
	
	w->isOverlay = get_prop(ctx, w->xwayland().id, ctx->atoms.overlayAtom, 0);
	w->isExternalOverlay = get_prop(ctx, w->xwayland().id, ctx->atoms.externalOverlayAtom, 0, &w->bHasExternalOverlayProp);
	w->uMangoappMsgType = get_prop(ctx, w->xwayland().id, ctx->atoms.mangoappMsgTypeAtom, 0);

	// misyl: Disable appID for overlay types, as parts of the code don't expect that focus-wise.
	// Fixes mangoapp usage when nested, and not in SteamOS.
	if ( w->isExternalOverlay )
		w->appID = 0;
	else if ( steamMode && w->appID != 0 )
		share_app_id_with_siblings( ctx, w );

	w->oulTargetVROverlay = get_u64_prop(ctx, w->xwayland().id, ctx->atoms.steamGamescopeVROverlayTarget);
	if ( w->oulTargetVROverlay )
	{
		g_bUpdateForwardedVROverlays = true;
		w->bNeedsForwarding = true;
	}
	w->pForwarderPlane = nullptr;

	get_size_hints(ctx, w);

	get_net_wm_state(ctx, w);

	get_wm_protocols(ctx, w);

	XWMHints *wmHints = XGetWMHints( ctx->dpy, w->xwayland().id );

	if ( wmHints != nullptr )
	{
		if ( wmHints->flags & (InputHint | StateHint ) && wmHints->input == true && wmHints->initial_state == NormalState )
			w->Raise();

		XFree( wmHints );
	}

	Window transientFor = None;
	if ( XGetTransientForHint( ctx->dpy, w->xwayland().id, &transientFor ) )
	{
		w->xwayland().transientFor = transientFor;
	}
	else
	{
		w->xwayland().transientFor = None;
	}

	get_win_type( ctx, w );

	w->hwndStyle = get_prop( ctx, w->xwayland().id, ctx->atoms.wineHwndStyle, 0, &w->hasHwndStyle );
	w->hwndStyleEx = get_prop( ctx, w->xwayland().id, ctx->atoms.wineHwndStyleEx, 0, &w->hasHwndStyleEx );

	w->xwayland().damage_sequence = 0;
	w->xwayland().map_sequence = sequence;

	if ( w == ctx->focus.inputFocusWindow || w->xwayland().id == ctx->currentKeyboardFocusWindow )
	{
		XSetInputFocus(ctx->dpy, w->xwayland().id, RevertToNone, CurrentTime);
	}

	handle_desktop_window( w );

	MakeFocusDirty();

	set_wm_state( ctx, w, ICCCM_NORMAL_STATE );
}

static void
finish_unmap_win(xwayland_ctx_t *ctx, steamcompmgr_win_t *w)
{
	// TODO clear done commits here?

	/* don't care about properties anymore */
	XSelectInput(ctx->dpy, w->xwayland().id, 0);

	ctx->clipChanged = true;
}

static void
unmap_win(xwayland_ctx_t *ctx, Window id, bool fade)
{
	steamcompmgr_win_t *w = find_win(ctx, id);
	if (!w)
		return;
	w->xwayland().a.map_state = IsUnmapped;

	MakeFocusDirty();

	if ( ctx->activeWindow == id )
		ctx->activeWindow = None;

	if ( ctx->pendingReactivateWindow == id )
		clear_pending_reactivate( ctx );

	finish_unmap_win(ctx, w);
	set_wm_state( ctx, w, ICCCM_WITHDRAWN_STATE );
}

std::string
get_name_from_pid( pid_t pid )
{
	std::string procNameStr;

	char filename[256];

	snprintf( filename, sizeof( filename ), "/proc/%i/stat", pid );
	std::ifstream proc_stat_file( filename );

	if (!proc_stat_file.is_open() || proc_stat_file.bad())
		return "";

	std::string proc_stat;

	std::getline( proc_stat_file, proc_stat );

	char *procName = nullptr;
	char *lastParens = nullptr;

	for ( uint32_t i = 0; i < proc_stat.length(); i++ )
	{
		if ( procName == nullptr && proc_stat[ i ] == '(' )
		{
			procName = &proc_stat[ i + 1 ];
		}

		if ( proc_stat[ i ] == ')' )
		{
			lastParens = &proc_stat[ i ];
		}
	}

	if (!lastParens)
		return "";

	*lastParens = '\0';

	if ( procName )
		procNameStr = procName;

	return procNameStr;
}

static pid_t
get_win_pid(xwayland_ctx_t *ctx, Window id)
{
	XResClientIdSpec client_spec = {
		.client = id,
		.mask = XRES_CLIENT_ID_PID_MASK,
	};
	long num_ids = 0;
	XResClientIdValue *client_ids = NULL;
	XResQueryClientIds(ctx->dpy, 1, &client_spec, &num_ids, &client_ids);

	pid_t pid = -1;
	for (long i = 0; i < num_ids; i++) {
		pid = XResGetClientPid(&client_ids[i]);
		if (pid > 0)
			break;
	}
	XResClientIdsDestroy(num_ids, client_ids);
	if (pid <= 0)
		xwm_log.errorf("Failed to find PID for window 0x%lx", id);
	return pid;
}

static void
add_win(xwayland_ctx_t *ctx, Window id, Window prev, unsigned long sequence)
{
	if ( find_win( ctx, id, false ) )
		return;

	steamcompmgr_win_t				*new_win = new steamcompmgr_win_t{};
	steamcompmgr_win_t				**p;

	if (!new_win)
		return;

	new_win->seq = ++g_lastWinSeq;
	new_win->type = steamcompmgr_win_type_t::XWAYLAND;
	new_win->_window_types.emplace<steamcompmgr_xwayland_win_t>();

	if (prev)
	{
		for (p = &ctx->list; *p; p = &(*p)->xwayland().next)
			if ((*p)->xwayland().id == prev)
				break;
	}
	else
		p = &ctx->list;
	new_win->xwayland().id = id;
	if (!XGetWindowAttributes(ctx->dpy, id, &new_win->xwayland().a))
	{
		delete new_win;
		return;
	}

	new_win->xwayland().ctx = ctx;
	new_win->xwayland().damage_sequence = 0;
	new_win->xwayland().map_sequence = 0;
	if (new_win->xwayland().a.c_class == InputOnly)
		new_win->xwayland().damage = None;
	else
	{
		new_win->xwayland().damage = XDamageCreate(ctx->dpy, id, XDamageReportRawRectangles);
	}
	new_win->opacity = OPAQUE;

	if ( useXRes == true )
	{
		new_win->pid = get_win_pid(ctx, id);
	}
	else
	{
		new_win->pid = -1;
	}

	new_win->isOverlay = false;
	new_win->isExternalOverlay = false;
	new_win->isSteamLegacyBigPicture = false;
	new_win->isSteamStreamingClient = false;
	new_win->isSteamStreamingClientVideo = false;
	new_win->inputFocusMode = 0;
	new_win->is_dialog = false;
	new_win->maybe_a_dropdown = false;

	new_win->hasHwndStyle = false;
	new_win->hwndStyle = 0;
	new_win->hasHwndStyleEx = false;
	new_win->hwndStyleEx = 0;

	if ( steamMode == true )
	{
		if ( new_win->pid != -1 )
		{
			new_win->appID = gamescope::Process::GetAppIdFromPid( new_win->pid );
		}
		else
		{
			new_win->appID = 0;
		}
	}
	else
	{
		new_win->appID = id;
	}

	if ( new_win->isExternalOverlay )
		new_win->appID = 0;

	std::string pid_name = get_name_from_pid( new_win->pid );
	new_win->pid_name = pid_name;
	if ( pid_name == "steam" )
		new_win->bIsSteamPid = true;
	if ( pid_name == "steamwebhelper" )
		new_win->bIsSteamWebHelperPid = true;
	if ( pid_name == "vrwebhelper" )
		new_win->bIsVRWebHelperPid = true;
	if ( pid_name == "dolphin" )
		new_win->bIsDolphin = true;

	Window transientFor = None;
	if ( XGetTransientForHint( ctx->dpy, id, &transientFor ) )
	{
		new_win->xwayland().transientFor = transientFor;
	}
	else
	{
		new_win->xwayland().transientFor = None;
	}

	get_win_type( ctx, new_win );

	new_win->title = NULL;
	new_win->utf8_title = false;

	new_win->isFullscreen = false;
	new_win->isSysTrayIcon = false;
	new_win->sizeHintsSpecified = false;
	new_win->skipTaskbar = false;
	new_win->skipPager = false;
	new_win->requestedWidth = 0;
	new_win->requestedHeight = 0;
	new_win->placed = false;
	new_win->ignoreOverrideRedirect = false;

	wlserver_x11_surface_info_init( &new_win->xwayland().surface, ctx->xwayland_server, id );

	{
		std::unique_lock lock( ctx->list_mutex );
		new_win->xwayland().next = *p;
		*p = new_win;
	}
	if (new_win->xwayland().a.map_state == IsViewable)
		map_win(ctx, id, sequence);
	else if ( steamMode )
	{
		// Select before reading so a stamp landing in between still arrives as an event.
		XSelectInput( ctx->dpy, id, PropertyChangeMask );
		update_unmapped_win_identity( ctx, new_win );
	}

	handle_wl_surface_id( ctx, new_win, 0 );

	MakeFocusDirty();
}

static void
restack_win(xwayland_ctx_t *ctx, steamcompmgr_win_t *w, Window new_above)
{
	Window  old_above;

	if (w->xwayland().next)
		old_above = w->xwayland().next->xwayland().id;
	else
		old_above = None;
	if (old_above != new_above)
	{
		std::unique_lock lock( ctx->list_mutex );

		steamcompmgr_win_t **prev;

		/* unhook */
		for (prev = &ctx->list; *prev; prev = &(*prev)->xwayland().next)
		{
			if ((*prev) == w)
				break;
		}
		*prev = w->xwayland().next;

		/* rehook */
		for (prev = &ctx->list; *prev; prev = &(*prev)->xwayland().next)
		{
			if ((*prev)->xwayland().id == new_above)
				break;
		}

		w->xwayland().next = *prev;
		*prev = w;
		MakeFocusDirty();
	}
}

static void
configure_win(xwayland_ctx_t *ctx, XConfigureEvent *ce)
{
	if ( ce->send_event )
		return;

	steamcompmgr_win_t		    *w = find_win(ctx, ce->window);

	if (!w || w->xwayland().id != ce->window)
	{
		if (ce->window == ctx->root)
		{
			ctx->root_width = ce->width;
			ctx->root_height = ce->height;
			MakeFocusDirty();

			// Screen-sized is relative to the screen, re-arm every placement.
			for ( steamcompmgr_win_t *pWindow = ctx->list; pWindow; pWindow = pWindow->xwayland().next )
				pWindow->placed = false;

			gamescope_xwayland_server_t *root_server = wlserver_get_xwayland_server(0);
			xwayland_ctx_t *root_ctx = root_server->ctx.get();
			XDeleteProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeXWaylandModeControl );
			XFlush( root_ctx->dpy );
		}
		return;
	}

	// Resizing re-arms the placement. A move does not, configure_request
	// handles a drag.
	if ( ce->width != w->xwayland().a.width || ce->height != w->xwayland().a.height )
		w->placed = false;

	w->xwayland().a.x = ce->x;
	w->xwayland().a.y = ce->y;
	w->xwayland().a.width = ce->width;
	w->xwayland().a.height = ce->height;
	w->xwayland().a.border_width = ce->border_width;
	w->xwayland().a.override_redirect = ce->override_redirect;
	restack_win(ctx, w, ce->above);

	MakeFocusDirty();
}

static void
circulate_win(xwayland_ctx_t *ctx, XCirculateEvent *ce)
{
	steamcompmgr_win_t	    *w = find_win(ctx, ce->window);
	Window  new_above;

	if (!w || w->xwayland().id != ce->window)
		return;

	if (ce->place == PlaceOnTop)
		new_above = ctx->list->xwayland().id;
	else
		new_above = None;
	restack_win(ctx, w, new_above);
	ctx->clipChanged = true;
}

static void map_request(xwayland_ctx_t *ctx, XMapRequestEvent *mapRequest)
{
	XMapWindow( ctx->dpy, mapRequest->window );
}

static void configure_request(xwayland_ctx_t *ctx, XConfigureRequestEvent *configureRequest)
{
	XWindowChanges changes =
	{
		.x = configureRequest->x,
		.y = configureRequest->y,
		.width = configureRequest->width,
		.height = configureRequest->height,
		.border_width = configureRequest->border_width,
		.sibling = configureRequest->above,
		.stack_mode = configureRequest->detail
	};

	// Take a client's own drag out of the pointer position so it does not chase itself.
	steamcompmgr_win_t *w = find_win( ctx, configureRequest->window, false );
	if ( w && ( configureRequest->value_mask & ( CWX | CWY ) ) && w->xwayland().a.map_state == IsViewable )
	{
		// Any window moved during a press may be the drag target, the anchor only applies under the pointer.
		wlserver_emit_and_wait( [&]
		{
			struct wlr_surface *pSurface = w->main_surface();
			if ( pSurface && wlserver_input_held() )
			{
				// An axis the request leaves out falls back to where the anchor last saw it.
				bool bTracked = wlserver.drag_anchor.surface == pSurface;
				int nGrantX = ( configureRequest->value_mask & CWX ) ? changes.x : ( bTracked ? wlserver.drag_anchor.last_x : w->xwayland().a.x );
				int nGrantY = ( configureRequest->value_mask & CWY ) ? changes.y : ( bTracked ? wlserver.drag_anchor.last_y : w->xwayland().a.y );

				xwm_log.debugf( "drag anchor: win 0x%x moved to %d,%d during a press", w->id(), nGrantX, nGrantY );
				wlserver_drag_anchor_move( pSurface, nGrantX, nGrantY, w->xwayland().a.x, w->xwayland().a.y );
				w->placed = false;
			}
			else if ( pSurface && pSurface == wlserver.drag_settle_surface )
			{
				// A client keeps moving until it sees the release, the budget bounds one that never stops.
				if ( --wlserver.drag_settle_budget <= 0 )
					wlserver.drag_settle_surface = nullptr;

				int nGrantX = ( configureRequest->value_mask & CWX ) ? changes.x : w->xwayland().a.x;
				int nGrantY = ( configureRequest->value_mask & CWY ) ? changes.y : w->xwayland().a.y;

				xwm_log.debugf( "drag anchor: win 0x%x re-asserted %d,%d after its drag", w->id(), nGrantX, nGrantY );
				w->placed = false;
				MakeFocusDirty();
			}
		} );
	}

	// Cached geometry and stacking lag behind in-flight resizes and restacks.
	XWindowAttributes curAttr{};
	bool bSendSynthetic = false;
	Window aboveWindow = None;
	if ( w &&
		XGetWindowAttributes( ctx->dpy, configureRequest->window, &curAttr ) &&
		!curAttr.override_redirect )
	{
		const unsigned long mask = configureRequest->value_mask;
		bool bSameX = !( mask & CWX ) || changes.x == curAttr.x;
		bool bSameY = !( mask & CWY ) || changes.y == curAttr.y;
		bool bSameW = !( mask & CWWidth ) || changes.width == curAttr.width;
		bool bSameH = !( mask & CWHeight ) || changes.height == curAttr.height;
		bool bSameBorder = !( mask & CWBorderWidth ) || changes.border_width == curAttr.border_width;

		if ( bSameX && bSameY && bSameW && bSameH && bSameBorder )
		{
			Window rootRet = None, parentRet = None;
			Window *children = nullptr;
			unsigned int nchildren = 0;
			if ( XQueryTree( ctx->dpy, ctx->root, &rootRet, &parentRet, &children, &nchildren ) && children )
			{
				for ( unsigned int i = 0; i < nchildren; i++ )
				{
					if ( children[i] != configureRequest->window )
						continue;

					// Children are listed bottom to top, and above names the window just below.
					aboveWindow = i > 0 ? children[i - 1] : None;
					if ( !( mask & CWStackMode ) )
					{
						bSendSynthetic = true;
					}
					else if ( !( mask & CWSibling ) )
					{
						bSendSynthetic = ( changes.stack_mode == Above && i == nchildren - 1 ) ||
							( changes.stack_mode == Below && i == 0 );
					}
					else
					{
						bSendSynthetic = ( changes.stack_mode == Above && i > 0 && children[i - 1] == changes.sibling ) ||
							( changes.stack_mode == Below && i + 1 < nchildren && children[i + 1] == changes.sibling );
					}
					break;
				}
				XFree( children );
			}
		}
	}

	XConfigureWindow( ctx->dpy, configureRequest->window, configureRequest->value_mask, &changes );

	// ICCCM 4.1.5: X does not emit ConfigureNotify for a no-op ConfigureWindow,
	// so send a synthetic one or clients like Wine stay stuck waiting on the serial.
	if ( bSendSynthetic )
	{
		XEvent ev = {0};
		ev.xconfigure.type = ConfigureNotify;
		ev.xconfigure.event = configureRequest->window;
		ev.xconfigure.window = configureRequest->window;
		ev.xconfigure.x = curAttr.x;
		ev.xconfigure.y = curAttr.y;
		ev.xconfigure.width = curAttr.width;
		ev.xconfigure.height = curAttr.height;
		ev.xconfigure.border_width = curAttr.border_width;
		ev.xconfigure.above = aboveWindow;
		ev.xconfigure.override_redirect = False;
		XSendEvent( ctx->dpy, configureRequest->window, False, StructureNotifyMask, &ev );
	}
}

static void circulate_request( xwayland_ctx_t *ctx, XCirculateRequestEvent *circulateRequest )
{
	XCirculateSubwindows( ctx->dpy, circulateRequest->window, circulateRequest->place );
}

static void
finish_destroy_win(xwayland_ctx_t *ctx, Window id, bool gone)
{
	steamcompmgr_win_t	**prev, *w;

	for (prev = &ctx->list; (w = *prev); prev = &w->xwayland().next)
		if (w->xwayland().id == id)
		{
			if (gone)
				finish_unmap_win (ctx, w);
			else
				XSelectInput(ctx->dpy, id, 0);
			
			{
				std::unique_lock lock( ctx->list_mutex );
				*prev = w->xwayland().next;
			}
			if (w->xwayland().damage != None)
			{
				XDamageDestroy(ctx->dpy, w->xwayland().damage);
				w->xwayland().damage = None;
			}

			if (gone)
			{
				// release all commits now we are closed.
                w->commit_queue.clear();
			}

			wlserver_emit_and_wait( [&] { wlserver_x11_surface_info_finish( &w->xwayland().surface ); } );
			delete w;
			break;
		}
}

static void
destroy_win(xwayland_ctx_t *ctx, Window id, bool gone, bool fade)
{
	// Context
	if (x11_win(ctx->focus.focusWindow) == id && gone)
		ctx->focus.focusWindow = nullptr;
	if (x11_win(ctx->focus.inputFocusWindow) == id && gone)
		ctx->focus.inputFocusWindow = nullptr;
	if (x11_win(ctx->focus.overlayWindow) == id && gone)
		ctx->focus.overlayWindow = nullptr;
	if (x11_win(ctx->focus.externalOverlayWindow) == id && gone)
		ctx->focus.externalOverlayWindow = nullptr;
	if (x11_win(ctx->focus.notificationWindow) == id && gone)
		ctx->focus.notificationWindow = nullptr;
	if (x11_win(ctx->focus.overrideWindow) == id && gone)
		ctx->focus.overrideWindow = nullptr;
	if (x11_win(ctx->focus.overrideWindowMouse) == id && gone)
		ctx->focus.overrideWindowMouse = nullptr;
	if (ctx->currentKeyboardFocusWindow == id && gone)
		ctx->currentKeyboardFocusWindow = None;
	if (ctx->activeWindow == id && gone)
		ctx->activeWindow = None;
	if (ctx->pendingReactivateWindow == id && gone)
		clear_pending_reactivate( ctx );

	for ( auto &iter : g_VirtualConnectorFocuses )
	{
		global_focus_t *pFocus = &iter.second;
		// Global Focus
		if (x11_win(pFocus->focusWindow) == id && gone)
			pFocus->focusWindow = nullptr;
		if (x11_win(pFocus->inputFocusWindow) == id && gone)
			pFocus->inputFocusWindow = nullptr;
		if (x11_win(pFocus->overlayWindow) == id && gone)
			pFocus->overlayWindow = nullptr;
		if (x11_win(pFocus->externalOverlayWindow) == id && gone)
			pFocus->externalOverlayWindow = nullptr;
		if (x11_win(pFocus->notificationWindow) == id && gone)
			pFocus->notificationWindow = nullptr;
		// These are dereferenced on a later focus pass, and finish_destroy_win frees the window
		// whether or not it is gone, so clear them either way.
		if (x11_win(pFocus->overrideWindow) == id)
			pFocus->overrideWindow = nullptr;
		if (x11_win(pFocus->fadeWindow) == id)
			pFocus->fadeWindow = nullptr;
		std::erase_if(pFocus->overrideUnderlayWindows, [id](steamcompmgr_win_t *w) { return x11_win(w) == id; });
		std::erase_if(pFocus->decorationWindows, [id](steamcompmgr_win_t *w) { return x11_win(w) == id; });
		std::erase_if(pFocus->extraExternalOverlayWindows, [id](steamcompmgr_win_t *w) { return x11_win(w) == id; });
	}

#if HAVE_PIPEWIRE
	// The pipewire repick can retain the old focus when no candidates remain.
	if (x11_win(s_PipewireFocus.focusWindow) == id)
		s_PipewireFocus.focusWindow = nullptr;
	if (x11_win(s_PipewireFocus.overrideWindow) == id)
		s_PipewireFocus.overrideWindow = nullptr;
	std::erase_if(s_PipewireFocus.overrideUnderlayWindows, [id](steamcompmgr_win_t *w) { return x11_win(w) == id; });
#endif

	MakeFocusDirty();

	finish_destroy_win(ctx, id, gone);
}

static void
damage_win(xwayland_ctx_t *ctx, XDamageNotifyEvent *de)
{
	steamcompmgr_win_t	*w = find_win(ctx, de->drawable);
	steamcompmgr_win_t *focus = ctx->focus.focusWindow;

	if (!w)
		return;

	if (w->IsAnyOverlay() && !w->opacity)
		return;

	bool bHasAppID = w->appID != 0;

	if ( gamescope::cv_backend_virtual_connector_strategy != gamescope::VirtualConnectorStrategies::SteamControlled )
	{
		bHasAppID = true;
	}

	bool bCareAboutWindow = true;

	if ( win_is_useless( w ) || w->IsAnyOverlay() ||
	    ( w->oulTargetVROverlay && !cv_vr_show_forwarded_overlays ) || w->isSysTrayIcon ||
		w->xwayland().a.map_state != IsViewable )
	{
		bCareAboutWindow = false;
	}

	// First damage event we get, compute focus; we only want to focus damaged
	// windows to have meaningful frames.
	/// FIXME APPID FOCUS STRATERGY FOR 
	if (bHasAppID && bCareAboutWindow && w->xwayland().damage_sequence == 0)
		MakeFocusDirty();

	w->xwayland().damage_sequence = damageSequence++;

	// If we just passed the focused window, we might be eliglible to take over
	if ( focus && focus != w && bHasAppID && bCareAboutWindow &&
		w->xwayland().damage_sequence > focus->xwayland().damage_sequence)
		MakeFocusDirty();

	// Josh: This will sometimes cause a BadDamage error.
	// I looked around at different compositors to see what
	// they do here and they just seem to ignore it.
	if (w->xwayland().damage)
	{
		XDamageSubtract(ctx->dpy, w->xwayland().damage, None, None);
	}

	gpuvis_trace_printf( "damage_win win %lx appID %u", w->xwayland().id, w->appID );
}

static void
handle_wl_surface_id(xwayland_ctx_t *ctx, steamcompmgr_win_t *w, uint32_t surfaceID)
{
	struct wlr_surface *current_surface = NULL;
	struct wlr_surface *main_surface = NULL;

	wlserver_emit_and_wait( [&]
	{
		if ( surfaceID )
		{
			ctx->xwayland_server->set_wl_id( &w->xwayland().surface, surfaceID );
		}
		else
		{
			ctx->xwayland_server->link_override( &w->xwayland().surface );
		}

		current_surface = w->xwayland().surface.current_surface();
		main_surface = w->xwayland().surface.main_surface;
		if ( current_surface == NULL )
			return;

		global_focus_t *pCurrentFocus = GetCurrentFocus();
		if ( pCurrentFocus )
		{
			// If we already focused on our side and are handling this late,
			// let wayland know now.
			if ( w == pCurrentFocus->inputFocusWindow )
				wlserver_mousefocus( main_surface, INT32_MAX, INT32_MAX );

			steamcompmgr_win_t *keyboardFocusWindow = pCurrentFocus->inputFocusWindow;

			if ( gamescope::VirtualConnectorIsSingleOutput() &&
			     keyboardFocusWindow && keyboardFocusWindow->inputFocusMode == 2 )
				keyboardFocusWindow = pCurrentFocus->focusWindow;

			// The focus pass won't hand the keyboard back to an overlay that still holds it.
			if ( w == keyboardFocusWindow && !win_is_layer_overlay( pCurrentFocus->keyboardFocusWindow ) )
				wlserver_keyboardfocus( main_surface );
		}

		// Pull the first buffer out of that window, if needed
		xwayland_surface_commit( current_surface );
	} );
}

static void
update_net_wm_state(uint32_t action, bool *value)
{
	switch (action) {
	case NET_WM_STATE_REMOVE:
		*value = false;
		break;
	case NET_WM_STATE_ADD:
		*value = true;
		break;
	case NET_WM_STATE_TOGGLE:
		*value = !*value;
		break;
	default:
		xwm_log.debugf("Unknown NET_WM_STATE action: %" PRIu32, action);
	}
}

static void
handle_net_wm_state(xwayland_ctx_t *ctx, steamcompmgr_win_t *w, XClientMessageEvent *ev)
{
	uint32_t action = (uint32_t)ev->data.l[0];
	Atom *props = (Atom *)&ev->data.l[1];
	bool fullscreenChanged = false;
	bool skipTaskbarChanged = false;
	bool skipPagerChanged = false;
	bool maximizedChanged = false;
	bool bHandledMaximized = false;
	for (size_t i = 0; i < 2; i++) {
		if (props[i] == ctx->atoms.netWMStateFullscreenAtom) {
			bool wasFullscreen = w->isFullscreen;
			update_net_wm_state(action, &w->isFullscreen);
			fullscreenChanged |= w->isFullscreen != wasFullscreen;
			MakeFocusDirty();
		} else if (props[i] == ctx->atoms.netWMStateMaximizedHorzAtom ||
			   props[i] == ctx->atoms.netWMStateMaximizedVertAtom) {
			// A message may carry both directions, which must only toggle once.
			if (bHandledMaximized)
				continue;
			bHandledMaximized = true;
			bool wasMaximized = w->isMaximized;
			update_net_wm_state(action, &w->isMaximized);
			maximizedChanged |= w->isMaximized != wasMaximized;
			MakeFocusDirty();
		} else if (props[i] == ctx->atoms.netWMStateSkipTaskbarAtom) {
			bool wasSkipTaskbar = w->skipTaskbar;
			update_net_wm_state(action, &w->skipTaskbar);
			skipTaskbarChanged |= w->skipTaskbar != wasSkipTaskbar;
			MakeFocusDirty();
		} else if (props[i] == ctx->atoms.netWMStateSkipPagerAtom) {
			bool wasSkipPager = w->skipPager;
			update_net_wm_state(action, &w->skipPager);
			skipPagerChanged |= w->skipPager != wasSkipPager;
			MakeFocusDirty();
		} else if (props[i] != None) {
			xwm_log.debugf("Unhandled NET_WM_STATE property change: %s", XGetAtomName(ctx->dpy, props[i]));
		}
	}

	if (fullscreenChanged || maximizedChanged)
		resize_window_to_desired_geometry( ctx, w );

	if (!fullscreenChanged && !skipTaskbarChanged && !skipPagerChanged && !maximizedChanged)
		return;

	Atom type;
	int format;
	unsigned long nitems;
	unsigned long bytesAfter;
	unsigned char *data = nullptr;
	std::vector<Atom> atoms;
	if (XGetWindowProperty(ctx->dpy, w->xwayland().id, ctx->atoms.netWMStateAtom,
			0, 2048, false, AnyPropertyType, &type, &format, &nitems, &bytesAfter,
			&data) == Success && data) {
		if (type == XA_ATOM)
			atoms.assign((Atom *)data, (Atom *)data + nitems);
		XFree(data);
	}

	std::erase_if(atoms, [&](Atom atom) {
		return atom == ctx->atoms.netWMStateFullscreenAtom ||
			   atom == ctx->atoms.netWMStateMaximizedHorzAtom ||
			   atom == ctx->atoms.netWMStateMaximizedVertAtom ||
			   atom == ctx->atoms.netWMStateSkipTaskbarAtom ||
			   atom == ctx->atoms.netWMStateSkipPagerAtom;
	});

	if (w->isFullscreen) atoms.push_back(ctx->atoms.netWMStateFullscreenAtom);
	if (w->isMaximized) {
		// We fill the output in both directions, so always advertise both
		// atoms even when only one was requested.
		atoms.push_back(ctx->atoms.netWMStateMaximizedHorzAtom);
		atoms.push_back(ctx->atoms.netWMStateMaximizedVertAtom);
	}
	if (w->skipTaskbar) atoms.push_back(ctx->atoms.netWMStateSkipTaskbarAtom);
	if (w->skipPager) atoms.push_back(ctx->atoms.netWMStateSkipPagerAtom);

	if (atoms.empty()) {
		XDeleteProperty(ctx->dpy, w->xwayland().id, ctx->atoms.netWMStateAtom);
	} else {
		XChangeProperty(ctx->dpy, w->xwayland().id, ctx->atoms.netWMStateAtom,
				XA_ATOM, 32, PropModeReplace, (unsigned char*)atoms.data(), atoms.size());
	}
}

bool g_bLowLatency = false;

static void
handle_system_tray_opcode(xwayland_ctx_t *ctx, XClientMessageEvent *ev)
{
	long opcode = ev->data.l[1];

	switch (opcode) {
		case SYSTEM_TRAY_REQUEST_DOCK: {
			Window embed_id = ev->data.l[2];

			/* At this point we're supposed to initiate the XEmbed lifecycle by
			 * sending XEMBED_EMBEDDED_NOTIFY. However we don't actually need to
			 * render the systray, we just want to recognize and blacklist these
			 * icons. So for now do nothing. */

			steamcompmgr_win_t *w = find_win(ctx, embed_id);
			if (w) {
				w->isSysTrayIcon = true;
			}
			break;
		}
		default:
			xwm_log.debugf("Unhandled _NET_SYSTEM_TRAY_OPCODE %ld", opcode);
	}
}

/* See http://tronche.com/gui/x/icccm/sec-4.html#s-4.1.4 */
static void
handle_wm_change_state(xwayland_ctx_t *ctx, steamcompmgr_win_t *w, XClientMessageEvent *ev)
{
	long state = ev->data.l[0];

	if (state == ICCCM_ICONIC_STATE) {
		if ( w == ctx->focus.focusWindow )
		{
			// Defer WM_STATE to DetermineAndApplyFocus so focus selection decides
			// whether another window can take focus or iconic must be refused.
			w->isIconic = true;
			MakeFocusDirty();
		}
		else
		{
			xwm_log.debugf("Faking WM_CHANGE_STATE to ICONIC for window 0x%lx", w->xwayland().id);
			set_wm_state( ctx, w, ICCCM_ICONIC_STATE );
		}
	} else {
		xwm_log.debugf("Unhandled WM_CHANGE_STATE to %ld for window 0x%lx", state, w->xwayland().id);
	}
}

static void
handle_client_message(xwayland_ctx_t *ctx, XClientMessageEvent *ev)
{
	if (ev->window == ctx->ourWindow && ev->message_type == ctx->atoms.netSystemTrayOpcodeAtom)
	{
		handle_system_tray_opcode( ctx, ev );
		return;
	}

	steamcompmgr_win_t *w = find_win(ctx, ev->window);
	if (w)
	{
		if (ev->message_type == ctx->atoms.WLSurfaceIDAtom)
		{
			handle_wl_surface_id( ctx, w, uint32_t(ev->data.l[0]));
		}
		else if ( ev->message_type == ctx->atoms.netActiveWindowAtom )
		{
			w->Raise();
			if ( ctx->activeWindow != None && ctx->pendingReactivateWindow == None )
			{
				XChangeProperty( ctx->dpy, ctx->root, ctx->atoms.netActiveWindowAtom,
								 XA_WINDOW, 32, PropModeReplace, (unsigned char *)&ctx->activeWindow, 1 );
			}
		}
		else if ( ev->message_type == ctx->atoms.netWMStateAtom )
		{
			handle_net_wm_state( ctx, w, ev );
		}
		else if ( ev->message_type == ctx->atoms.WMChangeStateAtom )
		{
			handle_wm_change_state( ctx, w, ev );
		}
		else if ( ev->message_type != 0 )
		{
			xwm_log.debugf( "Unhandled client message: %s", XGetAtomName( ctx->dpy, ev->message_type ) );
		}
	}
}

static void x11_set_selection_owner(xwayland_ctx_t *ctx, std::string contents, GamescopeSelection eSelectionTarget)
{
	Atom target;
	if (eSelectionTarget == GAMESCOPE_SELECTION_CLIPBOARD)
	{
		target = ctx->atoms.clipboard;
	}
	else if (eSelectionTarget == GAMESCOPE_SELECTION_PRIMARY)
	{
		target = ctx->atoms.primarySelection;
	}
	else
	{
		return;
	}

	XSetSelectionOwner(ctx->dpy, target, ctx->ourWindow, CurrentTime);
}

static void gamescope_set_x11_selection(std::string contents, GamescopeSelection eSelection)
{
	if (eSelection == GAMESCOPE_SELECTION_CLIPBOARD)
	{
		clipboard = contents;
	}
	else if (eSelection == GAMESCOPE_SELECTION_PRIMARY)
	{
		primarySelection = contents;
	}

	gamescope_xwayland_server_t *server = NULL;
	for (int i = 0; (server = wlserver_get_xwayland_server(i)); i++)
	{
		xwayland_ctx_t *ctx = server->ctx.get();

		if (ctx)
			x11_set_selection_owner(ctx, contents, eSelection);
	}
}

// Text a Wayland client copied that the steamcompmgr thread has yet to apply.
static std::atomic<std::shared_ptr<std::string>> s_pWaylandSelection;

void gamescope_set_selection(std::string contents, GamescopeSelection eSelection)
{
	gamescope_set_x11_selection(contents, eSelection);

	// Offer it to Wayland clients too.
	if (eSelection == GAMESCOPE_SELECTION_CLIPBOARD)
		wlserver_set_clipboard(contents);
}

void gamescope_set_selection_from_wayland(std::shared_ptr<std::string> contents)
{
	// Called on the Wayland thread, X11 and the backend are left to the steamcompmgr thread.
	s_pWaylandSelection = contents;
	if (contents)
		nudge_steamcompmgr();
}

static void apply_wayland_selection()
{
	std::shared_ptr<std::string> contents = s_pWaylandSelection.exchange(nullptr);
	if (!contents)
		return;

	// The Wayland client already owns the seat selection, only X11 and the host need it.
	gamescope_set_x11_selection(*contents, GAMESCOPE_SELECTION_CLIPBOARD);

	gamescope_xwayland_server_t *server = NULL;
	for (int i = 0; (server = wlserver_get_xwayland_server(i)); i++)
	{
		xwayland_ctx_t *ctx = server->ctx.get();
		if (ctx)
			XFlush(ctx->dpy);
	}

	gamescope::INestedHints *hints = nullptr;
	if (auto connector = GetBackend()->GetCurrentConnector())
		hints = connector->GetNestedHints();

	if (hints)
		hints->SetSelection(contents, GAMESCOPE_SELECTION_CLIPBOARD);
}

void gamescope_set_reshade_effect(std::string effect_path)
{
	gamescope_xwayland_server_t *server = wlserver_get_xwayland_server(0);
	set_string_prop(server->ctx.get(), server->ctx->atoms.gamescopeReshadeEffect, effect_path);
}

void gamescope_clear_reshade_effect() {
	gamescope_xwayland_server_t *server = wlserver_get_xwayland_server(0);
	clear_prop(server->ctx.get(), server->ctx->atoms.gamescopeReshadeEffect);
}

static void
handle_selection_request(xwayland_ctx_t *ctx, XSelectionRequestEvent *ev)
{
	std::string *selection = ev->selection == ctx->atoms.primarySelection ? &primarySelection : &clipboard;

	const char *targetString = XGetAtomName(ctx->dpy, ev->target);

	XEvent response;
	response.xselection.type = SelectionNotify;
	response.xselection.selection = ev->selection;
	response.xselection.requestor = ev->requestor;
	response.xselection.time = ev->time;
	response.xselection.property = None;
	response.xselection.target = None;

	if (ev->requestor == ctx->ourWindow)
	{
		return;
	}

	if (ev->target == ctx->atoms.targets)
	{
		Atom targetList[] = {
			ctx->atoms.targets,
			ctx->atoms.utf8StringAtom,
		};

		XChangeProperty(ctx->dpy, ev->requestor, ev->property, XA_ATOM, 32, PropModeReplace,
				(unsigned char *)&targetList, sizeof(targetList) / sizeof(targetList[0]));
		response.xselection.property = ev->property;
		response.xselection.target = ev->target;
	}
	else if (!strcmp(targetString, "text/plain;charset=utf-8") ||
		!strcmp(targetString, "text/plain") ||
		!strcmp(targetString, "TEXT") ||
		!strcmp(targetString, "UTF8_STRING") ||
		!strcmp(targetString, "STRING"))
	{

		XChangeProperty(ctx->dpy, ev->requestor, ev->property, ev->target, 8, PropModeReplace,
				(unsigned char *)selection->c_str(), selection->length());
		response.xselection.property = ev->property;
		response.xselection.target = ev->target;
	}
	else
	{
		xwm_log.debugf("Unsupported clipboard type: %s.  Ignoring", targetString);
	}

	XSendEvent(ctx->dpy, ev->requestor, False, NoEventMask, &response);
	XFlush(ctx->dpy);
}

static void
handle_selection_notify(xwayland_ctx_t *ctx, XSelectionEvent *ev)
{
	Atom actual_type;
	int actual_format;
	unsigned long nitems;
	unsigned long bytes_after;
	unsigned char *data = NULL;

	XGetWindowProperty(ctx->dpy, ev->requestor, ev->property, 0, 0, False, AnyPropertyType,
			&actual_type, &actual_format, &nitems, &bytes_after, &data);
	if (data) {
		XFree(data);
	}

	if (actual_type == ctx->atoms.utf8StringAtom && actual_format == 8) {
		XGetWindowProperty(ctx->dpy, ev->requestor, ev->property, 0, bytes_after, False, AnyPropertyType,
				&actual_type, &actual_format, &nitems, &bytes_after, &data);
		if (data) {
			const char *contents = (const char *) data;
			auto szContents = std::make_shared<std::string>(contents);
			defer( XFree( data ); );

			gamescope::INestedHints *hints = nullptr;
			if (auto connector = GetBackend()->GetCurrentConnector())
				hints = connector->GetNestedHints();

			if (ev->selection == ctx->atoms.clipboard)
			{
				if ( hints )
				{
					hints->SetSelection( szContents, GAMESCOPE_SELECTION_CLIPBOARD );
					// The host may not echo this back, offer it to Wayland clients ourselves.
					wlserver_set_clipboard( *szContents );
				}
				else
				{
					gamescope_set_selection( contents, GAMESCOPE_SELECTION_CLIPBOARD );
				}
			}
			else if (ev->selection == ctx->atoms.primarySelection)
			{
				if ( hints )
				{
					hints->SetSelection( szContents, GAMESCOPE_SELECTION_PRIMARY );
				}
				else
				{
					gamescope_set_selection( contents, GAMESCOPE_SELECTION_PRIMARY );
				}
			}
			else
			{
				xwm_log.errorf( "Selection '%s' not supported.  Ignoring", XGetAtomName(ctx->dpy, ev->selection) );
			}
		}
	}
}

template<typename T, typename J>
T bit_cast(const J& src) {
	T dst;
	memcpy(&dst, &src, sizeof(T));
	return dst;
}

static void
update_runtime_info()
{
	uint32_t limiter_enabled = g_nSteamCompMgrTargetFPS != 0 ? 1 : 0;

	// The file is a legacy fallback for clients without gamescope_limiter.
	wlserver_set_frame_limiter_state( limiter_enabled );

	if ( g_nRuntimeInfoFd < 0 )
		return;

	pwrite( g_nRuntimeInfoFd, &limiter_enabled, sizeof( limiter_enabled ), 0 );
}

static void
init_runtime_info()
{
	const char *path = getenv( "GAMESCOPE_LIMITER_FILE" );
	if ( path )
		g_nRuntimeInfoFd = open( path, O_CREAT | O_RDWR , 0644 );

	update_runtime_info();
}

// How early a VRR limiter pass may release a frame callback.
static constexpr uint64_t k_ulVRRScheduleFudge = 200'000; // 0.2ms

static void
steamcompmgr_flush_frame_done( steamcompmgr_win_t *w )
{
	assert( wlserver_is_command_thread() );

	wlr_surface *current_surface = w->current_surface();
	if ( current_surface && w->unlockedForFrameCallback && w->receivedDoneCommit )
	{
		// TODO: Look into making this _RAW
		// wlroots, seems to just use normal MONOTONIC
		// all over so this may be problematic to just change.
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);

		w->unlockedForFrameCallback = false;
		w->receivedDoneCommit = false;

		// Step from the schedule a pass met, so wakeup latency does not accumulate into the limited rate.
		const uint64_t ulNow = timespec_to_nanos( now );
		const uint64_t ulSchedule = w->last_commit_first_latch_time + g_SteamCompMgrLimitedAppRefreshCycle;
		const bool bOnSchedule = ulNow + k_ulVRRScheduleFudge >= ulSchedule && ulNow < ulSchedule + g_SteamCompMgrAppRefreshCycle;
		w->last_commit_first_latch_time = bOnSchedule ? ulSchedule : ulNow;

		// Acknowledge commit once.
		wlr_surface *main_surface = w->main_surface();
		if ( main_surface != nullptr )
		{
			// Subsurfaces and popups commit independently of their toplevel.
			wlr_surface_for_each_surface( main_surface,
				[]( struct wlr_surface *surf, int, int, void *data ) {
					wlserver_send_frame_done( surf, static_cast<const struct timespec *>( data ) );
				}, &now );

			wlserver_wl_surface_info *wl_info = get_wl_surface_info( main_surface );
			if ( wl_info && wl_info->xdg_surface && wl_info->xdg_surface->xdg_surface )
			{
				wlr_xdg_surface_for_each_popup_surface(
					wl_info->xdg_surface->xdg_surface,
					[]( struct wlr_surface *surf, int, int, void *data ) {
						wlserver_send_frame_done( surf, static_cast<const struct timespec *>( data ) );
					}, &now );
			}
		}

		if ( current_surface != nullptr && main_surface != current_surface )
		{
			wlserver_send_frame_done(current_surface, &now);
		}
	}
}

static std::optional<uint64_t> s_oLowestFPSLimitScheduleVRR;

// Display vblank index of the previous vblank pass. The limiter opens when a pass crosses a divisor boundary.
static uint64_t s_ulPrevVBlankIdx = 0;

static bool steamcompmgr_should_vblank_window( bool bShouldLimitFPS, uint64_t vblank_idx, steamcompmgr_win_t *w = nullptr, uint64_t now = 0 )
{
	bool bSendCallback = true;

	int nRefreshHz = gamescope::ConvertmHzToHz( g_nNestedRefresh ? g_nNestedRefresh : g_nOutputRefresh );
	int nTargetFPS = g_nSteamCompMgrTargetFPS;

	if ( GetBackend()->GetCurrentConnector() && GetBackend()->GetCurrentConnector()->IsVRRActive() )
	{
		bool bCloseEnough = std::abs( g_nSteamCompMgrTargetFPS - nRefreshHz ) < 2;

		if ( g_nSteamCompMgrTargetFPS && bShouldLimitFPS && w && !bCloseEnough )
		{
			uint64_t schedule = w->last_commit_first_latch_time + g_SteamCompMgrLimitedAppRefreshCycle;

			if ( now + k_ulVRRScheduleFudge < schedule )
			{
				bSendCallback = false;

				if ( !s_oLowestFPSLimitScheduleVRR )
					s_oLowestFPSLimitScheduleVRR = schedule;
				else
					s_oLowestFPSLimitScheduleVRR = std::min( *s_oLowestFPSLimitScheduleVRR, schedule );
			}
		}
	}
	else
	{
		if ( g_nSteamCompMgrTargetFPS && bShouldLimitFPS && nRefreshHz > nTargetFPS )
		{
			int nVblankDivisor = nRefreshHz / nTargetFPS;

			if ( vblank_idx / nVblankDivisor == s_ulPrevVBlankIdx / nVblankDivisor )
				bSendCallback = false;
		}
	}

	return bSendCallback;
}

static bool steamcompmgr_should_vblank_window( steamcompmgr_win_t *w, uint64_t vblank_idx, uint64_t now )
{
	return steamcompmgr_should_vblank_window( steamcompmgr_window_should_limit_fps( w ), vblank_idx, w, now );
}

static void
steamcompmgr_latch_frame_done( steamcompmgr_win_t *w, uint64_t vblank_idx, uint64_t now )
{
	if ( steamcompmgr_should_vblank_window( w, vblank_idx, now ) )
	{
		w->unlockedForFrameCallback = true;
	}
}

static inline float santitize_float( float f )
{
#ifndef __FAST_MATH__
	return ( std::isfinite( f ) ? f : 0.f );
#else
	return f;
#endif
}

static void
handle_property_notify(xwayland_ctx_t *ctx, XPropertyEvent *ev)
{
	// map_win reads everything else, and the overlay pick must not see it before then.
	if ( steamcompmgr_win_t *w = steamMode ? find_win( ctx, ev->window, false ) : nullptr;
		 w && !w->bHasMapped )
	{
		if ( ev->atom == ctx->atoms.gameAtom || ev->atom == XA_WM_CLASS )
			update_unmapped_win_identity( ctx, w );
		return;
	}

	/* check if Trans property was changed */
	if (ev->atom == ctx->atoms.opacityAtom)
	{
		/* reset mode and redraw window */
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if ( w != nullptr )
		{
			unsigned int newOpacity = get_prop(ctx, w->xwayland().id, ctx->atoms.opacityAtom, OPAQUE);

			if (newOpacity != w->opacity)
			{
				w->opacity = newOpacity;

				if ( gameFocused && ( w == ctx->focus.overlayWindow || w == ctx->focus.notificationWindow ) )
				{
					hasRepaintNonBasePlane = true;
				}
				if ( w->isExternalOverlay )
				{
					hasRepaint = true;
				}
			}

			unsigned int maxOpacity = 0;
			unsigned int maxOpacityExternal = 0;

			for (w = ctx->list; w; w = w->xwayland().next)
			{
				if (w->isOverlay)
				{
					if ((w->GetGeometry().nWidth >= ctx->root_width || w->inputFocusMode) && w->opacity >= maxOpacity)
					{
						ctx->focus.overlayWindow = w;
						maxOpacity = w->opacity;
					}
				}
				if (w->isExternalOverlay && w->uMangoappMsgType == 0)
				{
					if (w->opacity >= maxOpacityExternal)
					{
						ctx->focus.externalOverlayWindow = w;
						maxOpacityExternal = w->opacity;
					}
				}
			}
		}
	}
	if (ev->atom == ctx->atoms.steamAtom)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			w->isSteamLegacyBigPicture = get_prop(ctx, w->xwayland().id, ctx->atoms.steamAtom, 0);
			if ( w->isSteamLegacyBigPicture )
				w->appID = 769;
			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.steamInputFocusAtom )
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			w->inputFocusMode = get_prop(ctx, w->xwayland().id, ctx->atoms.steamInputFocusAtom, 0);
			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.steamTouchClickModeAtom )
	{
		gamescope::cv_touch_click_mode = (gamescope::TouchClickMode) get_prop(ctx, ctx->root, ctx->atoms.steamTouchClickModeAtom, 0u );
	}
	if (ev->atom == ctx->atoms.steamStreamingClientAtom)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			w->isSteamStreamingClient = get_prop(ctx, w->xwayland().id, ctx->atoms.steamStreamingClientAtom, 0);
			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.steamStreamingClientVideoAtom)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			w->isSteamStreamingClientVideo = get_prop(ctx, w->xwayland().id, ctx->atoms.steamStreamingClientVideoAtom, 0);
			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.steamGamescopeVROverlayTarget)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			w->oulTargetVROverlay = get_u64_prop(ctx, w->xwayland().id, ctx->atoms.steamGamescopeVROverlayTarget);
			w->pForwarderPlane = nullptr;
			MakeFocusDirty();
			hasRepaint = true;
			g_bUpdateForwardedVROverlays = true;
			w->bNeedsForwarding = true;
		}
	}
	if (ev->atom == ctx->atoms.gamescopeCtrlAppIDAtom )
	{
		get_prop( ctx, ctx->root, ctx->atoms.gamescopeCtrlAppIDAtom, vecFocuscontrolAppIDs );
		MakeFocusDirty();
	}
	if (ev->atom == ctx->atoms.gamescopeCtrlWindowAtom )
	{
		ctx->focusControlWindow = get_prop( ctx, ctx->root, ctx->atoms.gamescopeCtrlWindowAtom, None );
		MakeFocusDirty();
	}
	if ( ev->atom == ctx->atoms.gamescopeScreenShotAtom )
	{
		if ( ev->state == PropertyNewValue )
		{
			gamescope::CScreenshotManager::Get().TakeScreenshot( gamescope::GamescopeScreenshotInfo
			{
				.szScreenshotPath = "/tmp/gamescope.png",
				.eScreenshotType = (gamescope_control_screenshot_type) get_prop( ctx, ctx->root, ctx->atoms.gamescopeScreenShotAtom, None ),
				.uScreenshotFlags = 0,
				.bX11PropertyRequested = true,
			} );
		}
	}
	if ( ev->atom == ctx->atoms.gamescopeDebugScreenShotAtom )
	{
		if ( ev->state == PropertyNewValue )
		{
			gamescope::CScreenshotManager::Get().TakeScreenshot( gamescope::GamescopeScreenshotInfo
			{
				.szScreenshotPath = "/tmp/gamescope.png",
				.eScreenshotType = (gamescope_control_screenshot_type) get_prop( ctx, ctx->root, ctx->atoms.gamescopeDebugScreenShotAtom, None ),
				.uScreenshotFlags = 0,
				.bX11PropertyRequested = true,
			} );
		}
	}
	if (ev->atom == ctx->atoms.gameAtom)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			uint32_t appID = get_prop(ctx, w->xwayland().id, ctx->atoms.gameAtom, 0);
			w->steamAppID = appID;

			if ( w->appID != 0 && appID != 0 && w->appID != appID )
			{
				xwm_log.errorf( "appid clash was %u now %u", w->appID, appID );
			}
			w->appID = appID;
			if ( w->isExternalOverlay )
				w->appID = 0;
			else if ( steamMode && w->appID != 0 )
				share_app_id_with_siblings( ctx, w );

			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.overlayAtom)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			w->isOverlay = get_prop(ctx, w->xwayland().id, ctx->atoms.overlayAtom, 0);
			if ( w->isExternalOverlay )
				w->appID = 0;
			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.externalOverlayAtom)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			w->isExternalOverlay = get_prop(ctx, w->xwayland().id, ctx->atoms.externalOverlayAtom, 0, &w->bHasExternalOverlayProp);
			if ( w->isExternalOverlay )
				w->appID = 0;
			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.mangoappMsgTypeAtom)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			w->uMangoappMsgType = get_prop(ctx, w->xwayland().id, ctx->atoms.mangoappMsgTypeAtom, 0);
			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.winTypeAtom)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			get_win_type(ctx, w);
			MakeFocusDirty();
		}		
	}
	if (ev->atom == ctx->atoms.sizeHintsAtom)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			// GTK4 rewrites WM_NORMAL_HINTS on every relayout, hover included.
			bool bSpecified = w->sizeHintsSpecified;
			bool bIgnoreOverride = w->ignoreOverrideRedirect;
			bool bMaybeDropdown = w->maybe_a_dropdown;
			unsigned int uWidth = w->requestedWidth;
			unsigned int uHeight = w->requestedHeight;

			get_size_hints(ctx, w);

			if ( bSpecified != w->sizeHintsSpecified || bIgnoreOverride != w->ignoreOverrideRedirect ||
				 bMaybeDropdown != w->maybe_a_dropdown ||
				 uWidth != w->requestedWidth || uHeight != w->requestedHeight )
				MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.gamesRunningAtom)
	{
		gamesRunningCount = get_prop(ctx, ctx->root, ctx->atoms.gamesRunningAtom, 0);

		MakeFocusDirty();
	}
	if (ev->atom == ctx->atoms.screenScaleAtom)
	{
		overscanScaleRatio = get_prop(ctx, ctx->root, ctx->atoms.screenScaleAtom, 0xFFFFFFFF) / (double)0xFFFFFFFF;

		globalScaleRatio = overscanScaleRatio * zoomScaleRatio;

		for ( auto &iter : g_VirtualConnectorFocuses )
		{
			global_focus_t *pFocus = &iter.second;
			if (pFocus->focusWindow)
			{
				hasRepaint = true;
			}
		}

		MakeFocusDirty();
	}
	if (ev->atom == ctx->atoms.screenZoomAtom)
	{
		zoomScaleRatio = get_prop(ctx, ctx->root, ctx->atoms.screenZoomAtom, 0xFFFF) / (double)0xFFFF;

		globalScaleRatio = overscanScaleRatio * zoomScaleRatio;

		for ( auto &iter : g_VirtualConnectorFocuses )
		{
			global_focus_t *pFocus = &iter.second;
			if (pFocus->focusWindow)
			{
				hasRepaint = true;
			}
		}

		MakeFocusDirty();
	}
	if (ev->atom == ctx->atoms.WMTransientForAtom)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			Window transientFor = None;
			if ( XGetTransientForHint( ctx->dpy, ev->window, &transientFor ) )
			{
				w->xwayland().transientFor = transientFor;
			}
			else
			{
				w->xwayland().transientFor = None;
			}
			get_win_type( ctx, w );

			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.wm_protocols)
	{
		steamcompmgr_win_t *w = find_win(ctx, ev->window);
		if (w)
			get_wm_protocols(ctx, w);
	}
	if (ev->atom == XA_WM_NAME || ev->atom == ctx->atoms.netWMNameAtom)
	{
		steamcompmgr_win_t *w = find_win(ctx, ev->window);

		if (w)
		{
			get_win_title(ctx, w, ev->atom);

			for ( auto &iter : g_VirtualConnectorFocuses )
			{
				global_focus_t *pFocus = &iter.second;
				if (ev->window == x11_win(pFocus->focusWindow))
				{
					if ( pFocus->GetNestedHints() )
						pFocus->GetNestedHints()->SetTitle( w->title );
				}
			}
		}
	}
	if (ev->atom == ctx->atoms.netWMIcon)
	{
		steamcompmgr_win_t *w = find_win(ctx, ev->window);

		if (w)
		{
			get_win_icon(ctx, w);

			for ( auto &iter : g_VirtualConnectorFocuses )
			{
				global_focus_t *pFocus = &iter.second;
				if (ev->window == x11_win(pFocus->focusWindow))
				{
					if ( pFocus->GetNestedHints() )
						pFocus->GetNestedHints()->SetIcon( w->icon );
				}
			}
		}
	}
#if 0
	if ( ev->atom == ctx->atoms.gamescopeTuneableVBlankRedZone )
	{
		g_uVblankDrawBufferRedZoneNS = (uint64_t)get_prop( ctx, ctx->root, ctx->atoms.gamescopeTuneableVBlankRedZone, g_uDefaultVBlankRedZone );
	}
	if ( ev->atom == ctx->atoms.gamescopeTuneableRateOfDecay )
	{
		g_uVBlankRateOfDecayPercentage = (uint64_t)get_prop( ctx, ctx->root, ctx->atoms.gamescopeTuneableRateOfDecay, g_uDefaultVBlankRateOfDecayPercentage );
	}
#endif
	if ( ev->atom == ctx->atoms.gamescopeScalingFilter )
	{
		int nScalingMode = get_prop( ctx, ctx->root, ctx->atoms.gamescopeScalingFilter, 0 );
		switch ( nScalingMode )
		{
		default:
		case 0:
			g_wantedUpscaleScaler = GamescopeUpscaleScaler::AUTO;
			g_wantedUpscaleFilter = GamescopeUpscaleFilter::LINEAR;
			break;
		case 1:
			g_wantedUpscaleScaler = GamescopeUpscaleScaler::AUTO;
			g_wantedUpscaleFilter = GamescopeUpscaleFilter::NEAREST;
			break;
		case 2:
			g_wantedUpscaleScaler = GamescopeUpscaleScaler::INTEGER;
			g_wantedUpscaleFilter = GamescopeUpscaleFilter::NEAREST;
			break;
		case 3:
			g_wantedUpscaleScaler = GamescopeUpscaleScaler::AUTO;
			g_wantedUpscaleFilter = GamescopeUpscaleFilter::FSR;
			break;
		case 4:
			g_wantedUpscaleScaler = GamescopeUpscaleScaler::AUTO;
			g_wantedUpscaleFilter = GamescopeUpscaleFilter::NIS;
			break;
		}
		hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeFSRSharpness || ev->atom == ctx->atoms.gamescopeSharpness )
	{
		g_upscaleFilterSharpness = (int)clamp( get_prop( ctx, ctx->root, ev->atom, 2 ), 0u, 20u );
		if ( UpscaleFilterUsesSharpness( g_wantedUpscaleFilter ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeXWaylandModeControl )
	{
		std::vector< uint32_t > xwayland_mode_ctl;
		bool hasModeCtrl = get_prop( ctx, ctx->root, ctx->atoms.gamescopeXWaylandModeControl, xwayland_mode_ctl );
		if ( hasModeCtrl && xwayland_mode_ctl.size() == 4 )
		{
			size_t server_idx = size_t{ xwayland_mode_ctl[ 0 ] };
			int width = xwayland_mode_ctl[ 1 ];
			int height = xwayland_mode_ctl[ 2 ];
			bool allowSuperRes = !!xwayland_mode_ctl[ 3 ];

			if ( !allowSuperRes )
			{
				width = std::min<int>(width, currentOutputWidth);
				height = std::min<int>(height, currentOutputHeight);
			}

			gamescope_xwayland_server_t *server = wlserver_get_xwayland_server( server_idx );
			if ( server )
			{
				bool root_size_identical = server->ctx->root_width == width && server->ctx->root_height == height;

				wlserver_emit_and_wait( [&] { wlserver_set_xwayland_server_mode( server_idx, width, height, g_nOutputRefresh ); } );

				if ( root_size_identical )
				{
					gamescope_xwayland_server_t *root_server = wlserver_get_xwayland_server(0);
					xwayland_ctx_t *root_ctx = root_server->ctx.get();
					XDeleteProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeXWaylandModeControl );
					XFlush( root_ctx->dpy );
				}
			}
		}
	}
	if ( ev->atom == ctx->atoms.gamescopeFPSLimit )
	{
		g_nSteamCompMgrTargetFPS = get_prop( ctx, ctx->root, ctx->atoms.gamescopeFPSLimit, 0 );
		update_runtime_info();
	}
	for (int i = 0; i < gamescope::GAMESCOPE_SCREEN_TYPE_COUNT; i++)
	{
		if ( ev->atom == ctx->atoms.gamescopeDynamicRefresh[i] )
		{
			g_nDynamicRefreshRate[i] = get_prop( ctx, ctx->root, ctx->atoms.gamescopeDynamicRefresh[i], 0 );
		}
	}
	if ( ev->atom == ctx->atoms.gamescopeLowLatency )
	{
		g_bLowLatency = !!get_prop( ctx, ctx->root, ctx->atoms.gamescopeLowLatency, 0 );
	}
	if ( ev->atom == ctx->atoms.gamescopeBlurMode )
	{
		BlurMode newBlur = (BlurMode)get_prop( ctx, ctx->root, ctx->atoms.gamescopeBlurMode, 0 );
		if (newBlur < BLUR_MODE_OFF || newBlur > BLUR_MODE_ALWAYS)
			newBlur = BLUR_MODE_OFF;

		if (newBlur != g_BlurMode) {
			g_BlurFadeStartTime = get_time_in_milliseconds();
			g_BlurModeOld = g_BlurMode;
			g_BlurMode = newBlur;
			hasRepaint = true;
		}
	}
	if ( ev->atom == ctx->atoms.gamescopeBlurRadius )
	{
		unsigned int pixel = get_prop( ctx, ctx->root, ctx->atoms.gamescopeBlurRadius, 0 );
		g_BlurRadius = (int)clamp((pixel / 2) + 1, 1u, kMaxBlurRadius - 1);
		if ( g_BlurMode )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeBlurFadeDuration )
	{
		g_BlurFadeDuration = get_prop( ctx, ctx->root, ctx->atoms.gamescopeBlurFadeDuration, 0 );
	}
	if ( ev->atom == ctx->atoms.gamescopeCompositeForce )
	{
		cv_composite_force = !!get_prop( ctx, ctx->root, ctx->atoms.gamescopeCompositeForce, 0 );
		hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeCompositeDebug )
	{
		cv_composite_debug = get_prop( ctx, ctx->root, ctx->atoms.gamescopeCompositeDebug, 0 );

		hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeAllowTearing )
	{
		cv_tearing_enabled = !!get_prop( ctx, ctx->root, ctx->atoms.gamescopeAllowTearing, 0 );
	}
	if ( ev->atom == ctx->atoms.gamescopeSteamMaxHeight )
	{
		g_nSteamMaxHeight = get_prop( ctx, ctx->root, ctx->atoms.gamescopeSteamMaxHeight, 0 );
		MakeFocusDirty();
	}
	if ( ev->atom == ctx->atoms.gamescopeVRREnabled )
	{
		bool enabled = !!get_prop( ctx, ctx->root, ctx->atoms.gamescopeVRREnabled, 0 );
		cv_adaptive_sync = enabled;
	}
	if ( ev->atom == ctx->atoms.gamescopeDisplayForceInternal )
	{
		g_bForceInternal = !!get_prop( ctx, ctx->root, ctx->atoms.gamescopeDisplayForceInternal, 0 );
		GetBackend()->DirtyState();
	}
	if ( ev->atom == ctx->atoms.gamescopeDisplayModeNudge )
	{
		GetBackend()->DirtyState( true );
		XDeleteProperty( ctx->dpy, ctx->root, ctx->atoms.gamescopeDisplayModeNudge );
	}
	if ( ev->atom == ctx->atoms.gamescopeNewScalingFilter )
	{
		uint32_t uScalingFilter = get_prop( ctx, ctx->root, ctx->atoms.gamescopeNewScalingFilter, 0 );

		if ( uScalingFilter > uint32_t( GamescopeUpscaleFilter::SGSR ) )
			xwm_log.errorf( "Unknown scaling filter %u, keeping %u", uScalingFilter, uint32_t( g_wantedUpscaleFilter ) );
		else if ( g_wantedUpscaleFilter != GamescopeUpscaleFilter( uScalingFilter ) )
		{
			g_wantedUpscaleFilter = GamescopeUpscaleFilter( uScalingFilter );
			hasRepaint = true;
		}
	}
	if ( ev->atom == ctx->atoms.gamescopeNewScalingScaler )
	{
		uint32_t uScalingScaler = get_prop( ctx, ctx->root, ctx->atoms.gamescopeNewScalingScaler, 0 );
		if ( uScalingScaler > uint32_t( GamescopeUpscaleScaler::STRETCH ) )
			xwm_log.errorf( "Unknown scaling scaler %u, keeping %u", uScalingScaler, uint32_t( g_wantedUpscaleScaler ) );
		else if ( g_wantedUpscaleScaler != GamescopeUpscaleScaler( uScalingScaler ) )
		{
			g_wantedUpscaleScaler = GamescopeUpscaleScaler( uScalingScaler );
			hasRepaint = true;
		}
	}
	if ( ev->atom == ctx->atoms.gamescopeDisplayHDREnabled )
	{
		cv_hdr_enabled = !!get_prop( ctx, ctx->root, ctx->atoms.gamescopeDisplayHDREnabled, 0 );
		hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeDebugForceHDR10Output )
	{
		g_bForceHDR10OutputDebug = !!get_prop( ctx, ctx->root, ctx->atoms.gamescopeDebugForceHDR10Output, 0 );
		hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeDebugForceHDRSupport )
	{
		g_bForceHDRSupportDebug = !!get_prop( ctx, ctx->root, ctx->atoms.gamescopeDebugForceHDRSupport, 0 );
		GetBackend()->HackUpdatePatchedEdid();
		hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeDebugHDRHeatmap )
	{
		uint32_t heatmap = get_prop( ctx, ctx->root, ctx->atoms.gamescopeDebugHDRHeatmap, 0 );
		cv_composite_debug &= ~CompositeDebugFlag::Heatmap;
		cv_composite_debug &= ~CompositeDebugFlag::Heatmap_MSWCG;
		cv_composite_debug &= ~CompositeDebugFlag::Heatmap_Hard;
		if (heatmap != 0)
			cv_composite_debug |= CompositeDebugFlag::Heatmap;
		if (heatmap == 2)
			cv_composite_debug |= CompositeDebugFlag::Heatmap_MSWCG;
		if (heatmap == 3)
			cv_composite_debug |= CompositeDebugFlag::Heatmap_Hard;
		hasRepaint = true;
	}

	if ( ev->atom == ctx->atoms.gamescopeHDRTonemapOperator )
	{
		g_ColorMgmt.pending.hdrTonemapOperator = (ETonemapOperator) get_prop( ctx, ctx->root, ctx->atoms.gamescopeHDRTonemapOperator, 0 );
		hasRepaint = true;
	}

	if ( ev->atom == ctx->atoms.gamescopeHDRTonemapDisplayMetadata )
	{
		std::vector< uint32_t > user_vec;
		if ( get_prop( ctx, ctx->root, ctx->atoms.gamescopeHDRTonemapDisplayMetadata, user_vec ) && user_vec.size() >= 2 )
		{
			g_ColorMgmt.pending.hdrTonemapDisplayMetadata.flBlackPointNits = bit_cast<float>( user_vec[0] );
			g_ColorMgmt.pending.hdrTonemapDisplayMetadata.flWhitePointNits = bit_cast<float>( user_vec[1] );
		}
		else
		{
			g_ColorMgmt.pending.hdrTonemapDisplayMetadata.reset();
		}
		hasRepaint = true;
	}

	if ( ev->atom == ctx->atoms.gamescopeHDRTonemapSourceMetadata )
	{
		std::vector< uint32_t > user_vec;
		if ( get_prop( ctx, ctx->root, ctx->atoms.gamescopeHDRTonemapSourceMetadata, user_vec ) && user_vec.size() >= 2 )
		{
			g_ColorMgmt.pending.hdrTonemapSourceMetadata.flBlackPointNits = bit_cast<float>( user_vec[0] );
			g_ColorMgmt.pending.hdrTonemapSourceMetadata.flWhitePointNits = bit_cast<float>( user_vec[1] );
		}
		else
		{
			g_ColorMgmt.pending.hdrTonemapSourceMetadata.reset();
		}
		hasRepaint = true;
	}

	if ( ev->atom == ctx->atoms.gamescopeSDROnHDRContentBrightness )
	{
		uint32_t val = get_prop( ctx, ctx->root, ctx->atoms.gamescopeSDROnHDRContentBrightness, 0 );
		if ( set_sdr_on_hdr_brightness( bit_cast<float>(val) ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeHDRItmEnable )
	{
		g_bHDRItmEnable = !!get_prop( ctx, ctx->root, ctx->atoms.gamescopeHDRItmEnable, 0 );
		hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeHDRItmSDRNits )
	{
		g_flHDRItmSdrNits = get_prop( ctx, ctx->root, ctx->atoms.gamescopeHDRItmSDRNits, 0 );
		if ( g_flHDRItmSdrNits < 1.f )
			g_flHDRItmSdrNits = 100.f;
		else if ( g_flHDRItmSdrNits > 1000.f)
			g_flHDRItmSdrNits = 1000.f;
		hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeHDRItmTargetNits )
	{
		g_flHDRItmTargetNits = get_prop( ctx, ctx->root, ctx->atoms.gamescopeHDRItmTargetNits, 0 );
		if ( g_flHDRItmTargetNits < 1.f )
			g_flHDRItmTargetNits = 1000.f;
		else if ( g_flHDRItmTargetNits > 10000.f)
			g_flHDRItmTargetNits = 10000.f;
		hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeKeyboardLayout )
	{
		std::string sLayout = get_string_prop( ctx, ctx->root, ctx->atoms.gamescopeKeyboardLayout );

		wlserver_emit( [sLayout] { wlserver_set_keyboard_layout( sLayout.c_str() ); } );
	}
	if ( ev->atom == ctx->atoms.gamescopeColorLookPQ )
	{
		std::string path = get_string_prop( ctx, ctx->root, ctx->atoms.gamescopeColorLookPQ );
		if ( set_color_look_pq( path.c_str() ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeColorLookG22 )
	{
		std::string path = get_string_prop( ctx, ctx->root, ctx->atoms.gamescopeColorLookG22 );
		if ( set_color_look_g22( path.c_str() ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeColorOutputVirtualWhite )
	{
		std::vector< uint32_t > user_vec;
		if ( get_prop( ctx, ctx->root, ctx->atoms.gamescopeColorOutputVirtualWhite, user_vec ) && user_vec.size() >= 2 )
		{
			g_ColorMgmt.pending.outputVirtualWhite.x = santitize_float( bit_cast<float>( user_vec[0] ) );
			g_ColorMgmt.pending.outputVirtualWhite.y = santitize_float( bit_cast<float>( user_vec[1] ) );
		}
		else
		{
			g_ColorMgmt.pending.outputVirtualWhite.x = 0.f;
			g_ColorMgmt.pending.outputVirtualWhite.y = 0.f;
		}
		hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeHDRInputGain )
	{
		uint32_t val = get_prop( ctx, ctx->root, ctx->atoms.gamescopeHDRInputGain, 0 );
		if ( set_hdr_input_gain( bit_cast<float>(val) ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeSDRInputGain )
	{
		uint32_t val = get_prop( ctx, ctx->root, ctx->atoms.gamescopeSDRInputGain, 0 );
		if ( set_sdr_input_gain( bit_cast<float>(val) ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeForceWindowsFullscreen )
	{
		ctx->force_windows_fullscreen = !!get_prop( ctx, ctx->root, ctx->atoms.gamescopeForceWindowsFullscreen, 0 );
		MakeFocusDirty();
	}
	if ( ev->atom == ctx->atoms.gamescopeColorLut3DOverride )
	{
		std::string path = get_string_prop( ctx, ctx->root, ctx->atoms.gamescopeColorLut3DOverride );
		if ( set_color_3dlut_override( path.c_str() ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeColorShaperLutOverride )
	{
		std::string path = get_string_prop( ctx, ctx->root, ctx->atoms.gamescopeColorShaperLutOverride );
		if ( set_color_shaperlut_override( path.c_str() ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeColorSDRGamutWideness )
	{
		uint32_t val = get_prop(ctx, ctx->root, ctx->atoms.gamescopeColorSDRGamutWideness, 0);
		if ( set_color_sdr_gamut_wideness( bit_cast<float>(val) ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeColorNightMode )
	{
		std::vector< uint32_t > user_vec;
		bool bHasVec = get_prop( ctx, ctx->root, ctx->atoms.gamescopeColorNightMode, user_vec );

		// identity
		float vec[3] = { 0.0f, 0.0f, 0.0f };
		if ( bHasVec && user_vec.size() == 3 )
		{
			for (int i = 0; i < 3; i++)
				vec[i] = bit_cast<float>( user_vec[i] );
		}

		nightmode_t nightmode;
		nightmode.amount = vec[0];
		nightmode.hue = vec[1];
		nightmode.saturation = vec[2];

		if ( set_color_nightmode( nightmode ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeColorManagementDisable )
	{
		uint32_t val = get_prop(ctx, ctx->root, ctx->atoms.gamescopeColorManagementDisable, 0);
		if ( set_color_mgmt_enabled( !val ) )
			hasRepaint = true;
	}
	if ( ev->atom == ctx->atoms.gamescopeColorSliderInUse )
	{
		uint32_t val = get_prop(ctx, ctx->root, ctx->atoms.gamescopeColorSliderInUse, 0);
		g_bColorSliderInUse = !!val;
	}
	if ( ev->atom == ctx->atoms.gamescopeColorChromaticAdaptationMode )
	{
		uint32_t val = get_prop(ctx, ctx->root, ctx->atoms.gamescopeColorChromaticAdaptationMode, 0);
		g_ColorMgmt.pending.chromaticAdaptationMode = ( EChromaticAdaptationMethod ) val;
	}
	// TODO: Hook up gamescopeColorMuraCorrectionImage for external.
	if ( ev->atom == ctx->atoms.gamescopeColorMuraCorrectionImage[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] )
	{
		std::string path = get_string_prop( ctx, ctx->root, ctx->atoms.gamescopeColorMuraCorrectionImage[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] );
		if ( set_mura_overlay( path.c_str() ) )
			hasRepaint = true;
	}
	// TODO: Hook up gamescopeColorMuraScale for external.
	if ( ev->atom == ctx->atoms.gamescopeColorMuraScale[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] )
	{
		uint32_t val = get_prop(ctx, ctx->root, ctx->atoms.gamescopeColorMuraScale[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL], 0);
		float new_scale = bit_cast<float>(val);
		if ( set_mura_scale( new_scale ) )
			hasRepaint = true;
	}
	// TODO: Hook up gamescopeColorMuraCorrectionDisabled for external.
	if ( ev->atom == ctx->atoms.gamescopeColorMuraCorrectionDisabled[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] )
	{
		bool disabled = !!get_prop(ctx, ctx->root, ctx->atoms.gamescopeColorMuraCorrectionDisabled[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL], 0);
		if ( g_bMuraCompensationDisabled != disabled ) {
			g_bMuraCompensationDisabled = disabled;
			hasRepaint = true;
		}
	}
	if (ev->atom == ctx->atoms.gamescopeCreateXWaylandServer)
	{
		uint32_t identifier = get_prop(ctx, ctx->root, ctx->atoms.gamescopeCreateXWaylandServer, 0);
		if (identifier)
		{
			wlserver_emit_and_wait( [&]
			{
				uint32_t server_id = (uint32_t)wlserver_make_new_xwayland_server();
				assert(server_id != ~0u);
				gamescope_xwayland_server_t *server = wlserver_get_xwayland_server(server_id);
				init_xwayland_ctx(server_id, server);
				char propertyString[256];
				snprintf(propertyString, sizeof(propertyString), "%u %u %s", identifier, server_id, server->get_nested_display_name());
				XTextProperty text_property =
				{
					.value = (unsigned char *)propertyString,
					.encoding = ctx->atoms.utf8StringAtom,
					.format = 8,
					.nitems = strlen(propertyString),
				};
				g_SteamCompMgrWaiter.AddWaitable( server->ctx.get() );
				XSetTextProperty( ctx->dpy, ctx->root, &text_property, ctx->atoms.gamescopeCreateXWaylandServerFeedback );
			} );
		}
	}
	if (ev->atom == ctx->atoms.gamescopeDestroyXWaylandServer)
	{
		uint32_t server_id = get_prop(ctx, ctx->root, ctx->atoms.gamescopeDestroyXWaylandServer, 0);

		gamescope_xwayland_server_t *server = wlserver_get_xwayland_server(server_id);
		if (server)
		{
			for ( auto &iter : g_VirtualConnectorFocuses )
			{
				global_focus_t *pFocus = &iter.second;
				if (pFocus->focusWindow &&
					pFocus->focusWindow->type == steamcompmgr_win_type_t::XWAYLAND &&
					pFocus->focusWindow->xwayland().ctx == server->ctx.get())
					pFocus->focusWindow = nullptr;

				if (pFocus->inputFocusWindow &&
					pFocus->inputFocusWindow->type == steamcompmgr_win_type_t::XWAYLAND &&
					pFocus->inputFocusWindow->xwayland().ctx == server->ctx.get())
					pFocus->inputFocusWindow = nullptr;

				if (pFocus->overlayWindow &&
					pFocus->overlayWindow->type == steamcompmgr_win_type_t::XWAYLAND &&
					pFocus->overlayWindow->xwayland().ctx == server->ctx.get())
					pFocus->overlayWindow = nullptr;

				if (pFocus->externalOverlayWindow &&
					pFocus->externalOverlayWindow->type == steamcompmgr_win_type_t::XWAYLAND &&
					pFocus->externalOverlayWindow->xwayland().ctx == server->ctx.get())
					pFocus->externalOverlayWindow = nullptr;

				if (pFocus->notificationWindow &&
					pFocus->notificationWindow->type == steamcompmgr_win_type_t::XWAYLAND &&
					pFocus->notificationWindow->xwayland().ctx == server->ctx.get())
					pFocus->notificationWindow = nullptr;

				if (pFocus->overrideWindow &&
					pFocus->overrideWindow->type == steamcompmgr_win_type_t::XWAYLAND &&
					pFocus->overrideWindow->xwayland().ctx == server->ctx.get())
					pFocus->overrideWindow = nullptr;

				std::erase_if(pFocus->overrideUnderlayWindows, [&](steamcompmgr_win_t *pUnderlay)
				{
					return pUnderlay->type == steamcompmgr_win_type_t::XWAYLAND &&
						pUnderlay->xwayland().ctx == server->ctx.get();
				});

				std::erase_if(pFocus->decorationWindows, [&](steamcompmgr_win_t *pDecoration)
				{
					return pDecoration->type == steamcompmgr_win_type_t::XWAYLAND &&
						pDecoration->xwayland().ctx == server->ctx.get();
				});

				std::erase_if(pFocus->extraExternalOverlayWindows, [&](steamcompmgr_win_t *pOverlay)
				{
					return pOverlay->type == steamcompmgr_win_type_t::XWAYLAND &&
						pOverlay->xwayland().ctx == server->ctx.get();
				});

				if (pFocus->keyboardFocusWindow &&
					pFocus->keyboardFocusWindow->type == steamcompmgr_win_type_t::XWAYLAND &&
					pFocus->keyboardFocusWindow->xwayland().ctx == server->ctx.get())
					pFocus->keyboardFocusWindow = nullptr;

				if (pFocus->fadeWindow &&
					pFocus->fadeWindow->type == steamcompmgr_win_type_t::XWAYLAND &&
					pFocus->fadeWindow->xwayland().ctx == server->ctx.get())
					pFocus->fadeWindow = nullptr;

				if (pFocus->cursor &&
					pFocus->cursor->getCtx() == server->ctx.get())
					pFocus->cursor = nullptr;
			}

#if HAVE_PIPEWIRE
			if (s_PipewireFocus.focusWindow &&
				s_PipewireFocus.focusWindow->type == steamcompmgr_win_type_t::XWAYLAND &&
				s_PipewireFocus.focusWindow->xwayland().ctx == server->ctx.get())
				s_PipewireFocus.focusWindow = nullptr;

			if (s_PipewireFocus.overrideWindow &&
				s_PipewireFocus.overrideWindow->type == steamcompmgr_win_type_t::XWAYLAND &&
				s_PipewireFocus.overrideWindow->xwayland().ctx == server->ctx.get())
				s_PipewireFocus.overrideWindow = nullptr;

			std::erase_if(s_PipewireFocus.overrideUnderlayWindows, [&](steamcompmgr_win_t *pUnderlay)
			{
				return pUnderlay->type == steamcompmgr_win_type_t::XWAYLAND &&
					pUnderlay->xwayland().ctx == server->ctx.get();
			});
#endif

			clear_pending_reactivate( server->ctx.get() );

			wlserver_emit_and_wait( [&]
			{
				g_SteamCompMgrWaiter.RemoveWaitable( server->ctx.get() );
				wlserver_destroy_xwayland_server(server);
			} );

			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.gamescopeReshadeTechniqueIdx)
	{
		uint32_t technique_idx = get_prop(ctx, ctx->root, ctx->atoms.gamescopeReshadeTechniqueIdx, 0);
		g_reshade_technique_idx = technique_idx;
	}
	if (ev->atom == ctx->atoms.gamescopeReshadeEffect)
	{
		std::string path = get_string_prop( ctx, ctx->root, ctx->atoms.gamescopeReshadeEffect );
		g_reshade_effect = path;
	}
	if (ev->atom == ctx->atoms.gamescopeDisplayDynamicRefreshBasedOnGamePresence)
	{
		g_bChangeDynamicRefreshBasedOnGameOpenRatherThanActive = !!get_prop(ctx, ctx->root, ctx->atoms.gamescopeDisplayDynamicRefreshBasedOnGamePresence, 0);
	}
	if (ev->atom == ctx->atoms.wineHwndStyle)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			w->hasHwndStyle = true;
			w->hwndStyle = get_prop(ctx, w->xwayland().id, ctx->atoms.wineHwndStyle, 0);
			MakeFocusDirty();
		}
	}
	if (ev->atom == ctx->atoms.wineHwndStyleEx)
	{
		steamcompmgr_win_t * w = find_win(ctx, ev->window);
		if (w)
		{
			w->hasHwndStyleEx = true;
			w->hwndStyleEx = get_prop(ctx, w->xwayland().id, ctx->atoms.wineHwndStyleEx, 0);
			MakeFocusDirty();
		}
	}
}

static int
error(Display *dpy, XErrorEvent *ev)
{
	// Do nothing. XErrors are usually benign.
	return 0;
}

#if HAVE_SYSTEMD
void logind_sleep_stop();
#endif

static void
steamcompmgr_exit(void)
{
	g_ImageWaiter.Shutdown();

#if HAVE_SYSTEMD
	logind_sleep_stop();
#endif

	// Clean up any commits.
	{
		gamescope_xwayland_server_t *server = NULL;
		for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
		{
			for ( steamcompmgr_win_t *w = server->ctx->list; w; w = w->xwayland().next )
				w->commit_queue.clear();
		}
	}
	g_steamcompmgr_xdg_wins.clear();

	for ( auto &lut : g_ColorMgmtLuts ) lut.shutdown();
	for ( auto &lut : g_ColorMgmtLutsOverride ) lut.shutdown();
	for ( auto &lut : g_ScreenshotColorMgmtLuts ) lut.shutdown();
	for ( auto &lut : g_ScreenshotColorMgmtLutsHDR ) lut.shutdown();

	if ( statsThreadRun == true )
	{
		statsThreadRun = false;
		statsThreadSem.signal();
	}

	{
		g_ColorMgmt.pending.appHDRMetadata = nullptr;
		g_ColorMgmt.current.appHDRMetadata = nullptr;

		s_scRGB709To2020Matrix = nullptr;
		for (int i = 0; i < gamescope::GAMESCOPE_SCREEN_TYPE_COUNT; i++)
		{
			s_MuraCorrectionImage[i] = nullptr;
			s_MuraCTMBlob[i] = nullptr;
		}
	}

	g_VirtualConnectorFocuses.clear();

	vulkan_present_wait_shutdown();

    gamescope::IBackend::Set( nullptr );

    wlserver_shutdown();
}

[[noreturn]] static int
handle_io_error(Display *dpy)
{
	// A group-wide interrupt reaches Xwayland at the same moment it reaches us, so give
	// an in-flight shutdown up to 100ms to announce itself before calling this fatal.
	for ( int i = 0; g_bRun && i < 20; i++ )
		sleep_for_nanos( 5'000'000ul );

	if ( !g_bRun )
	{
		xwm_log.infof("X11 I/O error while shutting down, exiting.");
		_exit(0);
	}

	xwm_log.errorf("X11 I/O error! This is fatal. Aborting...");
	abort();
}

static bool
register_cm(xwayland_ctx_t *ctx)
{
	Window w;
	Atom a;
	static char net_wm_cm[] = "_NET_WM_CM_Sxx";

	snprintf(net_wm_cm, sizeof(net_wm_cm), "_NET_WM_CM_S%d", ctx->scr);
	a = XInternAtom(ctx->dpy, net_wm_cm, false);

	w = XGetSelectionOwner(ctx->dpy, a);
	if (w != None)
	{
		XTextProperty tp;
		char **strs;
		int count;
		Atom winNameAtom = XInternAtom(ctx->dpy, "_NET_WM_NAME", false);

		if (!XGetTextProperty(ctx->dpy, w, &tp, winNameAtom) &&
			!XGetTextProperty(ctx->dpy, w, &tp, XA_WM_NAME))
		{
			xwm_log.errorf("Another composite manager is already running (0x%lx)", (unsigned long) w);
			return false;
		}
		if (XmbTextPropertyToTextList(ctx->dpy, &tp, &strs, &count) == Success)
		{
			xwm_log.errorf("Another composite manager is already running (%s)", strs[0]);

			XFreeStringList(strs);
		}

		XFree(tp.value);

		return false;
	}

	w = XCreateSimpleWindow(ctx->dpy, RootWindow(ctx->dpy, ctx->scr), 0, 0, 1, 1, 0, None,
							 None);

	Xutf8SetWMProperties(ctx->dpy, w, "steamcompmgr", "steamcompmgr", NULL, 0, NULL, NULL,
						  NULL);

	Atom atomWmCheck = XInternAtom(ctx->dpy, "_NET_SUPPORTING_WM_CHECK", false);
	XChangeProperty(ctx->dpy, ctx->root, atomWmCheck,
					XA_WINDOW, 32, PropModeReplace, (unsigned char *)&w, 1);
	XChangeProperty(ctx->dpy, w, atomWmCheck,
					XA_WINDOW, 32, PropModeReplace, (unsigned char *)&w, 1);


	Atom supportedAtoms[] = {
		XInternAtom(ctx->dpy, "_NET_WM_STATE", false),
		XInternAtom(ctx->dpy, "_NET_WM_STATE_FULLSCREEN", false),
		XInternAtom(ctx->dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", false),
		XInternAtom(ctx->dpy, "_NET_WM_STATE_MAXIMIZED_VERT", false),
		XInternAtom(ctx->dpy, "_NET_WM_STATE_SKIP_TASKBAR", false),
		XInternAtom(ctx->dpy, "_NET_WM_STATE_SKIP_PAGER", false),
		XInternAtom(ctx->dpy, "_NET_ACTIVE_WINDOW", false),
	};

	XChangeProperty(ctx->dpy, ctx->root, XInternAtom(ctx->dpy, "_NET_SUPPORTED", false),
					XA_ATOM, 32, PropModeAppend, (unsigned char *)supportedAtoms,
					sizeof(supportedAtoms) / sizeof(supportedAtoms[0]));

	XSelectInput( ctx->dpy, w, PropertyChangeMask );
	XSetSelectionOwner(ctx->dpy, a, w, 0);

	ctx->ourWindow = w;

	return true;
}

static void
register_systray(xwayland_ctx_t *ctx)
{
	static char net_system_tray_name[] = "_NET_SYSTEM_TRAY_Sxx";

	snprintf(net_system_tray_name, sizeof(net_system_tray_name),
			 "_NET_SYSTEM_TRAY_S%d", ctx->scr);
	Atom net_system_tray = XInternAtom(ctx->dpy, net_system_tray_name, false);

	XSetSelectionOwner(ctx->dpy, net_system_tray, ctx->ourWindow, 0);
}

// Scanout the next latch lands on. Written once per steamcompmgr loop
// iteration, before any done commit is handled.
static uint64_t s_PredictedPresentTime = 0;
static uint64_t s_PredictedTearingPresentTime = 0;
// Vblank spacing of those predictions, zero under VRR.
static uint64_t s_PredictedRefreshGrid = 0;

static uint64_t predicted_present_time( const commit_t &commit )
{
	return commit.async && cv_tearing_enabled && GetBackend()->SupportsTearing()
		? s_PredictedTearingPresentTime : s_PredictedPresentTime;
}

static uint64_t window_refresh_cycle( steamcompmgr_win_t *w )
{
	return g_nSteamCompMgrTargetFPS && steamcompmgr_window_should_limit_fps( w )
		? g_SteamCompMgrLimitedAppRefreshCycle : g_SteamCompMgrAppRefreshCycle;
}

static bool hold_done_commit( CommitDoneEntry_t &entry, steamcompmgr_win_t *w, const commit_t &commit, uint64_t now )
{
	const uint64_t predicted = predicted_present_time( commit );
	const bool first = !entry.earliestLatchTime;
	if ( first )
	{
		entry.earliestPresentTime = predicted;
		entry.earliestLatchTime = now;
		entry.presentAnchor = entry.timingFlags & gamescope::k_uPresentTimingRelative && entry.route
			? entry.route->last_expected_present_time : 0;
		entry.presentAnchorGrid = entry.presentAnchor ? entry.route->last_expected_refresh_grid : 0;
		entry.desiredPresentTime = gamescope::ResolvePresentTarget( entry.desiredPresentTime,
			entry.timingFlags, entry.presentAnchor );
	}

	// Only FIFO is paced by the limiter, mailbox frames can land on any vblank.
	const uint64_t cycle = entry.fifo ? window_refresh_cycle( w ) : g_SteamCompMgrAppRefreshCycle;
	uint64_t target = gamescope::PresentTargetThreshold( entry.desiredPresentTime, entry.timingFlags, cycle );
	if ( gamescope::PresentTargetReached( target, predicted, entry.presentAnchor, entry.presentAnchorGrid, s_PredictedRefreshGrid ) )
		return false;

	// A pass that does not hold latches the commit, so log only the first.
	if ( first )
		present_timing_log.debugf( "hold commit %lu until %lu, next scanout %lu", entry.commitID, target, predicted );

	if ( !s_PredictedRefreshGrid )
	{
		auto wake = gamescope::PresentTargetWake( target, GetVBlankTimer().VRRWakeupOffset() );
		if ( wake && ( !s_oLowestFPSLimitScheduleVRR || *wake < *s_oLowestFPSLimitScheduleVRR ) )
			s_oLowestFPSLimitScheduleVRR = wake;
	}
	return true;
}

static gamescope::CommitQueue::SelectionResult handle_done_commit( steamcompmgr_win_t *w, CommitDoneEntry_t &entry, uint64_t now )
{
	const auto [status, selected] = gamescope::CommitQueue::Select( w->commit_queue, entry.commitID );
	if ( status != gamescope::CommitQueue::SelectionResult::Ready )
		return status;
	if ( hold_done_commit( entry, w, **selected, now ) )
		return gamescope::CommitQueue::SelectionResult::Blocked;

	(*selected)->done = true;
	for ( auto iter = w->commit_queue.begin(); iter != selected + 1; ++iter )
	{
		if ( (*iter)->feedback.has_value() )
			w->engineName = (*iter)->feedback->vk_engine_name;
	}

	gpuvis_trace_printf( "commit %lu done", (*selected)->commitID );
	(*selected)->earliest_present_time = entry.earliestPresentTime;
	(*selected)->earliest_latch_time = entry.earliestLatchTime;
	(*selected)->latch_time = now;
	(*selected)->predicted_present_time = predicted_present_time( **selected );
	if ( entry.route )
	{
		entry.route->last_expected_present_time = (*selected)->predicted_present_time;
		entry.route->last_expected_refresh_grid = s_PredictedRefreshGrid;
	}

	// Window just got a new available commit, determine if that's worth a repaint

	// If this is a forwarded vr plane, repaint
	if ( w->oulTargetVROverlay )
	{
		g_bUpdateForwardedVROverlays = true;
		w->bNeedsForwarding = true;
	}

	for ( auto &iter : g_VirtualConnectorFocuses )
	{
		global_focus_t *pFocus = &iter.second;

		// If this is an overlay that we're presenting, repaint
		if ( w == pFocus->overlayWindow && w->opacity != TRANSLUCENT )
		{
			hasRepaintNonBasePlane = true;
		}

		if ( w == pFocus->notificationWindow && w->opacity != TRANSLUCENT )
		{
			hasRepaintNonBasePlane = true;
		}

		// matt: the performance overlay in Steam will interfere with VRR if we let this repaint.
		// This has been broken since the logic for external overlay repaints was moved out of
		// outdatedInteractiveFocus. It can cause displays to jump between the focused app's
		// refresh rate and the maximum panel refresh rate when presenting any type of overlay,
		// creating noticeable VRR flicker in the process.
		// TODO: fix this properly for all overlays, including Steam notifications and QAM
		// HACK: If VRR is active, prevent external overlays, i.e. mangoapp, from repainting the base plane
		if ( ( ( w == pFocus->externalOverlayWindow || gamescope::Algorithm::Contains( pFocus->extraExternalOverlayWindows, w ) ) && w->opacity != TRANSLUCENT ) &&
		     ( GetBackend()->GetCurrentConnector() && !GetBackend()->GetCurrentConnector()->IsVRRActive() ) )
		{
			hasRepaintNonBasePlane = true;
		}

		// If this is the main plane, repaint
		if ( w == pFocus->focusWindow && !w->isSteamStreamingClient )
		{
			if ( !cv_paint_debug_pause_base_plane )
				pFocus->HeldCommits[ HELD_COMMIT_BASE ] = (*selected);
			hasRepaint = true;

			pFocus->pFocusWindowEngine = w->engineName;
			pFocus->nFocusWindowPid = w->pid;
		}

		if ( w == pFocus->overrideWindow ||
			 gamescope::Algorithm::Contains( pFocus->overrideUnderlayWindows, w ) ||
			 gamescope::Algorithm::Contains( pFocus->decorationWindows, w ) )
		{
			hasRepaintNonBasePlane = true;
		}

		if ( w->isSteamStreamingClientVideo && pFocus->focusWindow && pFocus->focusWindow->isSteamStreamingClient )
		{
			if ( !cv_paint_debug_pause_base_plane )
				pFocus->HeldCommits[ HELD_COMMIT_BASE ] = (*selected);
			hasRepaint = true;
		}
	}

	if ( w->outdatedInteractiveFocus )
	{
		MakeFocusDirty();
		w->outdatedInteractiveFocus = false;
	}

	w->commit_queue.erase( w->commit_queue.begin(), selected );
	w->receivedDoneCommit = true;
	return gamescope::CommitQueue::SelectionResult::Ready;
}

// TODO: Merge these two functions.
void handle_done_commits_xwayland( xwayland_ctx_t *ctx, bool vblank, uint64_t vblank_idx )
{
	std::lock_guard<std::mutex> lock( ctx->doneCommits->listCommitsDoneLock );

	// commits that were not ready to be presented based on their display timing.
	static std::vector< CommitDoneEntry_t > commits_before_their_time;
	commits_before_their_time.clear();
	commits_before_their_time.reserve( 32 );

	// windows in FIFO mode we got a new frame to present for this vblank
	static std::unordered_set< uint64_t > fifo_win_seqs;
	fifo_win_seqs.clear();
	fifo_win_seqs.reserve( 32 );

	uint64_t now = get_time_in_nanos();

	// very fast loop yes
	for ( auto& entry : ctx->doneCommits->listCommitsDone )
	{
		steamcompmgr_win_t *entry_win = nullptr;
		for ( steamcompmgr_win_t *w = ctx->list; w; w = w->xwayland().next )
		{
			if (w->seq != entry.winSeq)
				continue;

			entry_win = w;
			break;
		}

		if ( !entry_win )
			continue;

		// Only pace windows the FPS limiter covers.
		const bool entry_vblank = vblank && steamcompmgr_should_vblank_window( entry_win, vblank_idx, now );

		if (entry.fifo && (!entry_vblank || fifo_win_seqs.count(entry.winSeq) > 0))
		{
			commits_before_their_time.push_back( entry );
			continue;
		}

		const auto result = handle_done_commit( entry_win, entry, now );
		if ( result == gamescope::CommitQueue::SelectionResult::Blocked )
			commits_before_their_time.push_back( entry );
		else if ( result == gamescope::CommitQueue::SelectionResult::Ready && entry.fifo )
			fifo_win_seqs.insert(entry.winSeq);
	}

	ctx->doneCommits->listCommitsDone.swap( commits_before_their_time );
}

void handle_done_commits_xdg( bool vblank, uint64_t vblank_idx )
{
	std::lock_guard<std::mutex> lock( g_steamcompmgr_xdg_done_commits->listCommitsDoneLock );

	// commits that were not ready to be presented based on their display timing.
	static std::vector< CommitDoneEntry_t > commits_before_their_time;
	commits_before_their_time.clear();
	commits_before_their_time.reserve( 32 );

	// windows in FIFO mode we got a new frame to present for this vblank
	static std::unordered_set< uint64_t > fifo_win_seqs;
	fifo_win_seqs.clear();
	fifo_win_seqs.reserve( 32 );

	uint64_t now = get_time_in_nanos();

	// very fast loop yes
	for ( auto& entry : g_steamcompmgr_xdg_done_commits->listCommitsDone )
	{
		steamcompmgr_win_t *entry_win = nullptr;
		for (const auto& xdg_win : g_steamcompmgr_xdg_wins)
		{
			if (xdg_win->seq != entry.winSeq)
				continue;

			entry_win = xdg_win.get();
			break;
		}

		if ( !entry_win )
			continue;

		// Only pace windows the FPS limiter covers.
		const bool entry_vblank = vblank && steamcompmgr_should_vblank_window( entry_win, vblank_idx, now );

		if (entry.fifo && (!entry_vblank || fifo_win_seqs.count(entry.winSeq) > 0))
		{
			commits_before_their_time.push_back( entry );
			continue;
		}
		
		const auto result = handle_done_commit( entry_win, entry, now );
		if ( result == gamescope::CommitQueue::SelectionResult::Blocked )
			commits_before_their_time.push_back( entry );
		else if ( result == gamescope::CommitQueue::SelectionResult::Ready && entry.fifo )
			fifo_win_seqs.insert(entry.winSeq);
	}

	g_steamcompmgr_xdg_done_commits->listCommitsDone.swap( commits_before_their_time );
}

gamescope::ConVar<bool> cv_mangoapp_use_output_timing{ "mangoapp_use_output_timing", true };
// A mangoapp that ignores MANGOAPP_MSG_TYPE needs this off, several of those would split one stream.
gamescope::ConVar<bool> cv_mangoapp_per_connector{ "mangoapp_per_connector", true, "Spawn one mangoapp per virtual connector, each with its own stat stream" };

// An untagged mangoapp reads the legacy stream, whoever spawned it.
static bool has_legacy_mangoapp_reader()
{
	// The pick skips a hidden mangoapp, which needs a frame from this stream to show again.
	for ( steamcompmgr_win_t *w = wlserver_get_xwayland_server( 0 )->ctx->list; w; w = w->xwayland().next )
	{
		// Other external overlays never read the legacy stream, which would fill the queue every mangoapp shares.
		if ( w->bHasExternalOverlayProp && w->uMangoappMsgType == 0 && ( w->pid_name.empty() || w->pid_name == "mangoapp" ) )
			return true;
	}
	return false;
}

void handle_presented_for_window( steamcompmgr_win_t* w )
{
	// On the Wayland thread.

	uint64_t next_refresh_time = g_SteamCompMgrVBlankTime.schedule.ulTargetVBlank;

	uint64_t refresh_cycle = window_refresh_cycle( w );
	bool vrr = GetBackend()->GetCurrentConnector() && GetBackend()->GetCurrentConnector()->IsVRRActive();
	uint64_t refresh_interval = vrr ? UINT64_MAX : g_SteamCompMgrAppRefreshCycle;

	commit_t *lastCommit = get_window_last_done_commit_peek(w);
	if (lastCommit)
	{
		if ( !cv_mangoapp_use_output_timing )
		{
			// We might present the same commit multiple times. In these cases
			// there will be no frametime delta as the last frame was just re-used.
			uint64_t frametime_ns = lastCommit->present_time - w->last_commit_present_time;
			if ( frametime_ns > 0 )
			{
				if ( w->appID > 0 )
					wlserver_app_presented( w->appID, frametime_ns );

				w->last_commit_present_time = lastCommit->present_time;
			}
		}

		// The timing report must reach the client before its present-wait feedback.
		wlserver_present_timing_report( lastCommit->present_timing, lastCommit->present_time, lastCommit->latch_time,
			lastCommit->predicted_present_time, lastCommit->earliest_present_time, lastCommit->earliest_latch_time );
		if ( !lastCommit->presentation_feedbacks.empty() )
		{
			wlserver_presentation_feedback_presented( lastCommit->presentation_feedbacks,
				next_refresh_time, refresh_cycle, ++w->presentation_sequence );
		}
	}

	if (struct wlr_surface *surface = w->current_surface())
	{
		auto info = get_wl_surface_info(surface);
		if ( info && ( info->last_refresh_cycle != refresh_cycle || info->last_refresh_interval != refresh_interval ) )
		{
			info->last_refresh_cycle = refresh_cycle;
			info->last_refresh_interval = refresh_interval;
			wlserver_refresh_cycle( surface, refresh_cycle, refresh_interval );
		}
	}
}

void handle_presented_xwayland( xwayland_ctx_t *ctx )
{
	for ( steamcompmgr_win_t *w = ctx->list; w; w = w->xwayland().next )
	{
		handle_presented_for_window(w);
	}
}

void handle_presented_xdg()
{
	for (const auto& xdg_win : g_steamcompmgr_xdg_wins)
	{
		handle_presented_for_window(xdg_win.get());
	}
}

void nudge_steamcompmgr( void )
{
	g_SteamCompMgrWaiter.Nudge();
}

void force_repaint( void )
{
	g_bForceRepaint = true;
	nudge_steamcompmgr();
}

static void ClearUpscaleImages( global_focus_t *pFocus )
{
	pFocus->UpscaleImages.clear();
	pFocus->uNextUpscaleImage = 0;
}

static constexpr size_t k_uMaxPooledImages = 8;

static PooledImage_t *GetPooledImage( std::vector<PooledImage_t> &images, size_t &uNextImage, uint32_t uWidth, uint32_t uHeight, uint32_t uDrmFormat, const CVulkanTexture::createFlags &imageFlags, const char *pszName )
{
	if ( images.size() )
	{
		// Mixing and matching sizes to only do the min required would be nice
		// but massively complicates caching.
		if ( images[0].pTexture->width() != uWidth ||
			 images[0].pTexture->height() != uHeight ||
			 images[0].pTexture->drmFormat() != uDrmFormat )
		{
			images.clear();
			uNextImage = 0;
		}
	}

	// Round robin so a slot rests as long as possible, SteamVR can still be sampling a freed one.
	for ( size_t i = 0; i < images.size(); i++ )
	{
		size_t uIndex = ( uNextImage + i ) % images.size();
		PooledImage_t &image = images[ uIndex ];
		if ( !image.pTexture->IsInUse() )
		{
			uNextImage = ( uIndex + 1 ) % images.size();
			return &image;
		}
	}

	if ( images.size() >= k_uMaxPooledImages )
	{
		xwm_log.warnf( "No %s images free!", pszName );
		return nullptr;
	}

	std::shared_ptr<gamescope::CTimeline> pTimeline = gamescope::CTimeline::Create();
	if ( !pTimeline )
		return nullptr;

	gamescope::PrivateRc<CVulkanTexture> pTexture = new CVulkanTexture();
	if ( !pTexture->BInit( uWidth, uHeight, 1, uDrmFormat, imageFlags ) )
		return nullptr;

	return &images.emplace_back( std::move( pTexture ), std::move( pTimeline ) );
}

static PooledImage_t *GetTempUpscaleImage( global_focus_t *pFocus, uint32_t uWidth, uint32_t uHeight, uint32_t uDrmFormat )
{
	CVulkanTexture::createFlags imageFlags;
	imageFlags.bSampled = true;
	imageFlags.bStorage = true;
	imageFlags.bFlippable = true;
	return GetPooledImage( pFocus->UpscaleImages, pFocus->uNextUpscaleImage, uWidth, uHeight, uDrmFormat, imageFlags, "upscale" );
}

static PooledImage_t *GetOverrideBlitImage( steamcompmgr_win_t *w, CVulkanTexture *pLike )
{
	CVulkanTexture::createFlags imageFlags;
	imageFlags.bSampled = true;
	imageFlags.bTransferSrc = true;
	imageFlags.bTransferDst = true;
	imageFlags.bFlippable = !GetBackend()->UsesModifiers() || GetBackend()->SupportsFormat( pLike->drmFormat() );
	return GetPooledImage( w->overrideBlitImages, w->uNextOverrideBlitImage, pLike->width(), pLike->height(), pLike->drmFormat(), imageFlags, "override blit" );
}

static std::optional<VulkanTimelinePoint_t> GetBufferWait( PooledImage_t &image, const std::shared_ptr<gamescope::CAcquireTimelinePoint> &pAcquirePoint, struct wlr_buffer *pBuffer )
{
	if ( pAcquirePoint )
		return VulkanTimelinePoint_t{ pAcquirePoint->GetTimeline()->ToVkSemaphore(), pAcquirePoint->GetPoint() };

	struct wlr_dmabuf_attributes dmabuf = {0};
	if ( !wlr_buffer_get_dmabuf( pBuffer, &dmabuf ) )
		return VulkanTimelinePoint_t{};

	const uint64_t ulPoint = ++image.ulLastPoint;
	if ( !image.pReleaseTimeline->ImportDmabufFences( dmabuf.fd[0], ulPoint ) )
		return std::nullopt;

	return VulkanTimelinePoint_t{ image.pReleaseTimeline->ToVkSemaphore(), ulPoint };
}

static gamescope::Rc<commit_t> NewestOverrideFrame( steamcompmgr_win_t *w )
{
	for ( auto it = w->commit_queue.rbegin(); it != w->commit_queue.rend(); ++it )
	{
		if ( (*it)->bOverrideContent )
			return *it;
	}
	return nullptr;
}

static void AppendPendingDamage( std::vector<pixman_box32_t> &pendingDamage, const std::vector<pixman_box32_t> &damage )
{
	pendingDamage.insert( pendingDamage.end(), damage.begin(), damage.end() );
	if ( pendingDamage.size() < 256 )
		return;

	pixman_region32_t region;
	pixman_region32_init_rects( &region, pendingDamage.data(), int( pendingDamage.size() ) );
	int nRects = 0;
	const pixman_box32_t *pRects = pixman_region32_rectangles( &region, &nRects );
	pendingDamage.assign( pRects, pRects + nRects );
	pixman_region32_fini( &region );
}

static std::optional<uint64_t> MergeBlitsOverOverride( steamcompmgr_win_t *w, commit_t *pCommit, commit_t *pBase, const ResListEntry_t &entry )
{
	if ( entry.damage.empty() )
		return std::nullopt;

	std::vector<pixman_box32_t> &pendingDamage = w->overrideBlitPendingDamage;
	AppendPendingDamage( pendingDamage, entry.damage );

	gamescope::Rc<CVulkanTexture> pBlits = pCommit->vulkanTex;
	if ( pBlits->format() != pBase->vulkanTex->format() || !pBlits->transferSrc() || !pBase->vulkanTex->transferSrc() )
		return std::nullopt;

	// The layer only bypasses a child within 2px of its toplevel.
	if ( std::abs( int32_t( pBlits->width() ) - int32_t( pBase->vulkanTex->width() ) ) > 2 ||
		 std::abs( int32_t( pBlits->height() ) - int32_t( pBase->vulkanTex->height() ) ) > 2 )
		return std::nullopt;

	PooledImage_t *pImage = GetOverrideBlitImage( w, pBase->vulkanTex.get() );
	if ( !pImage )
		return std::nullopt;

	std::optional<VulkanTimelinePoint_t> oBaseWait = GetBufferWait( *pImage, pBase->pAcquirePoint, pBase->buf );
	std::optional<VulkanTimelinePoint_t> oBlitWait = GetBufferWait( *pImage, entry.pAcquirePoint, entry.buf );
	if ( !oBaseWait || !oBlitWait )
		return std::nullopt;

	gamescope::Rc<CVulkanTexture> pTarget = pImage->pTexture;
	std::unique_ptr<CVulkanCmdBuffer> pCmdBuffer = g_device.commandBuffer();
	if ( oBaseWait->pTimelineSemaphore )
		pCmdBuffer->AddDependency( oBaseWait->pTimelineSemaphore, oBaseWait->ulPoint );
	if ( oBlitWait->pTimelineSemaphore )
		pCmdBuffer->AddDependency( oBlitWait->pTimelineSemaphore, oBlitWait->ulPoint );

	pCmdBuffer->copyImage( pBase->vulkanTex, pTarget );

	pixman_region32_t damage;
	pixman_region32_init_rects( &damage, pendingDamage.data(), int( pendingDamage.size() ) );
	pixman_region32_intersect_rect( &damage, &damage, 0, 0, std::min( pBlits->width(), pTarget->width() ), std::min( pBlits->height(), pTarget->height() ) );
	pendingDamage.clear();

	int nRects = 0;
	const pixman_box32_t *pRects = pixman_region32_rectangles( &damage, &nRects );
	std::vector<VkImageCopy> regions;
	regions.reserve( nRects );
	for ( int i = 0; i < nRects; i++ )
	{
		const pixman_box32_t &box = pRects[i];
		regions.push_back( VkImageCopy
		{
			.srcSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
			.srcOffset = { box.x1, box.y1, 0 },
			.dstSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
			.dstOffset = { box.x1, box.y1, 0 },
			.extent = { uint32_t( box.x2 - box.x1 ), uint32_t( box.y2 - box.y1 ), 1 },
		} );
	}
	pixman_region32_fini( &damage );
	if ( !regions.empty() )
		pCmdBuffer->copyImageRegions( pBlits, pTarget, regions );

	const uint64_t ulPoint = ++pImage->ulLastPoint;
	pCmdBuffer->AddSignal( pImage->pReleaseTimeline->ToVkSemaphore(), ulPoint );
	if ( entry.pReleasePoint )
		pCmdBuffer->AddReleasePoint( entry.pReleasePoint );
	const uint64_t ulSeqNo = g_device.submit( std::move( pCmdBuffer ) );

	pCommit->vulkanTex = std::move( pTarget );
	pCommit->bOverrideContent = true;
	pCommit->pAcquirePoint = std::make_shared<gamescope::CAcquireTimelinePoint>( pImage->pReleaseTimeline, ulPoint );
	return ulSeqNo;
}

gamescope::ConVar<bool> cv_surface_update_force_only_current_surface( "surface_update_force_only_current_surface", false, "Force updates to apply only to the current surface, ignoring commits for other surfaces." );

void update_wayland_res(const std::shared_ptr<CommitDoneList_t> &doneCommits, steamcompmgr_win_t *w, ResListEntry_t& reslistentry)
{
	struct wlr_buffer *buf = reslistentry.buf;

	if ( w == nullptr )
	{
		wlserver_emit( [timing = std::move( reslistentry.present_timing ), feedbacks = std::move( reslistentry.presentation_feedbacks ), buf]() mutable
		{
			wlserver_present_timing_discard( timing );
			wlserver_presentation_feedback_discard( feedbacks );
			wlr_buffer_unlock( buf );
		} );
		xwm_log.errorf( "waylandres but no win" );
		return;
	}

	// If we ever use HDR on the surface, only ever accept flip commits from the WSI layer.
	if ( reslistentry.feedback && reslistentry.feedback->vk_colorspace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR )
	{
		w->bHasHadNonSRGBColorSpace = true;
	}

	// If there are random commits that are really thin/small when we have the WSI layer active ever,
	// let's just ignore these as they are probably bogus commits from glamor.
	bool bPossiblyBogus = reslistentry.buf->width <= 2 || reslistentry.buf->height <= 2;

	// If the buffer has no damage, always prefer our override surface.
	bool bHasDamage = ( reslistentry.damageExtents.x2 - reslistentry.damageExtents.x1 ) > 2 &&
					  ( reslistentry.damageExtents.y2 - reslistentry.damageExtents.y1 ) > 2;

	// If we have an override surface, make sure this commit is for the current surface
	// or if the commit is probably bogus.
	bool bOnlyCurrentSurface = w->bHasHadNonSRGBColorSpace || bPossiblyBogus || !bHasDamage || cv_surface_update_force_only_current_surface;

	bool for_current_surface = !w->override_surface() || w->current_surface() == reslistentry.surf;

	if ( !w->override_surface() )
	{
		w->overrideBlitImages.clear();
		w->uNextOverrideBlitImage = 0;
		w->overrideBlitPendingDamage.clear();
	}

	if ( !for_current_surface )
	{
		xwm_log.debugf( "Got commit not for current surface." );
	}

	if ( bOnlyCurrentSurface && !for_current_surface )
	{
		wlserver_emit( [timing = std::move( reslistentry.present_timing ), feedbacks = std::move( reslistentry.presentation_feedbacks ), buf]() mutable
		{
			wlserver_present_timing_discard( timing );
			wlserver_presentation_feedback_discard( feedbacks );
			wlr_buffer_unlock( buf );
		} );
		w->receivedDoneCommit = true;
		return;
	}

	bool already_exists = false;
	for ( const auto& existing_commit : w->commit_queue )
	{
		if (existing_commit->buf == buf)
			already_exists = true;
	}

	if ( already_exists && !reslistentry.feedback && reslistentry.presentation_feedbacks.empty() && !reslistentry.present_timing.serial )
	{
		wlserver_emit( [buf] { wlr_buffer_unlock( buf ); } );
		xwm_log.debugf( "got the same buffer committed twice, ignoring." );

		// If we have a duplicated commit + frame callback, ensure that is signalled.
		// This matches Mutter and Weston behavior, so it's plausible that some application relies on forward progress.
		// We're essentially discarding the commit here, so consider it complete right away.
		w->receivedDoneCommit = true;
		return;
	}

	gamescope::Rc<commit_t> newCommit = import_commit(
		w,
		reslistentry.surf,
		buf,
		reslistentry.async,
		std::move(reslistentry.feedback),
		std::move(reslistentry.presentation_feedbacks),
		std::move( reslistentry.present_timing ),
		reslistentry.fifo );


	if ( newCommit == nullptr )
	{
		// Import failed to import, early exit.
		return;
	}

	newCommit->bOverrideContent = reslistentry.surf == w->override_surface();
	newCommit->pAcquirePoint = reslistentry.pAcquirePoint;
	if ( newCommit->bOverrideContent )
		w->overrideBlitPendingDamage.clear();

	std::optional<uint64_t> oTextureSeqNo;
	if ( gamescope::Rc<commit_t> pBase = for_current_surface ? nullptr : NewestOverrideFrame( w ) )
		oTextureSeqNo = MergeBlitsOverOverride( w, newCommit.get(), pBase.get(), reslistentry );
	const bool bMerged = oTextureSeqNo.has_value();

	int fence = -1;
	global_focus_t *pCurrentFocus = GetCurrentFocus();

	static bool bMangoappSocketDisable = env_to_bool( getenv( "GAMESCOPE_MANGOAPP_SOCKET_DISABLE" ));

	// Only send the legacy stream while an untagged mangoapp is there to drain it.
	const bool bHasLegacyReader = !GetBackend()->UsesVirtualConnectors() || has_legacy_mangoapp_reader();
	const bool mango_nudge = pCurrentFocus && ( ( w == pCurrentFocus->focusWindow && !w->isSteamStreamingClient ) ||
								( pCurrentFocus->focusWindow && pCurrentFocus->focusWindow->isSteamStreamingClient && w->isSteamStreamingClientVideo ) )
								&& !bMangoappSocketDisable && bHasLegacyReader;

	// The window's own connector, not whichever one is current.
	global_focus_t *pUpscaleFocus = GetFocusForWindow( w );

	// Typed stream of the window's own connector, only while a tagged
	// mangoapp is there to drain it.
	uint32_t uMangoMsgType = 0;
	if ( !bMangoappSocketDisable )
	{
		global_focus_t *pMangoFocus = nullptr;
		if ( pUpscaleFocus && !w->isSteamStreamingClient )
			pMangoFocus = pUpscaleFocus;
		else if ( w->isSteamStreamingClientVideo )
		{
			// The streaming video plane feeds the connector focusing its client.
			for ( auto &iter : g_VirtualConnectorFocuses )
			{
				if ( iter.second.focusWindow && iter.second.focusWindow->isSteamStreamingClient )
				{
					pMangoFocus = &iter.second;
					break;
				}
			}
		}
		if ( pMangoFocus && pMangoFocus->externalOverlayWindow )
			uMangoMsgType = pMangoFocus->externalOverlayWindow->uMangoappMsgType;
	}

	bool bValidPreemptiveScale = newCommit->pAcquirePoint && pUpscaleFocus && cv_upscale_preemptive;
	bool bPreemptiveUpscale = bValidPreemptiveScale && newCommit->ShouldPreemptivelyUpscale( pUpscaleFocus->eUpscaleFilter, pUpscaleFocus->eUpscaleScaler );

	bool bKnownReady = false;

	std::pair<int32_t, bool> eventFd = gamescope::CAcquireTimelinePoint::k_InvalidEvent;

	if ( bPreemptiveUpscale )
	{
		FrameInfo_t upscaledFrameInfo{};
		upscaledFrameInfo.applyOutputColorMgmt = true;
		upscaledFrameInfo.outputEncodingEOTF = ( newCommit->colorspace() == GAMESCOPE_APP_TEXTURE_COLORSPACE_LINEAR || newCommit->colorspace() == GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB )
			? EOTF_Gamma22
			: EOTF_PQ;

		float flOldGlobalScale = globalScaleRatio;
		float flOldZoomScale = zoomScaleRatio;
		float flOldOverscanScale = overscanScaleRatio;
		overscanScaleRatio = 1.0f;
		zoomScaleRatio = 1.0f;
		globalScaleRatio = 1.0f;
		upscaledFrameInfo.eUpscaleFilter = pUpscaleFocus->eUpscaleFilter;
		upscaledFrameInfo.eUpscaleScaler = pUpscaleFocus->eUpscaleScaler;
		upscaledFrameInfo.nUpscaleSharpness = pUpscaleFocus->nUpscaleSharpness;
		paint_window_commit( newCommit, w, w, &upscaledFrameInfo, nullptr );
		GamescopeUpscaleFilter eLayer0Filter = ResolveUpscaleFilter( upscaledFrameInfo.eUpscaleFilter, upscaledFrameInfo.layers.get( 0 ).colorspace, upscaledFrameInfo.layers.get( 0 ).isYcbcr() );
		upscaledFrameInfo.useFSRLayer0 = eLayer0Filter == GamescopeUpscaleFilter::FSR;
		upscaledFrameInfo.useNISLayer0 = eLayer0Filter == GamescopeUpscaleFilter::NIS;
		upscaledFrameInfo.useSGSRLayer0 = eLayer0Filter == GamescopeUpscaleFilter::SGSR;
		globalScaleRatio = flOldGlobalScale;
		zoomScaleRatio = flOldZoomScale;
		overscanScaleRatio = flOldOverscanScale;

		PooledImage_t *pTempImage = GetTempUpscaleImage( pUpscaleFocus, g_nOutputWidth, g_nOutputHeight, g_output.uOutputFormat );
		if ( pTempImage )
		{
			const uint64_t ulNextReleasePoint = ++pTempImage->ulLastPoint;

			std::unique_ptr<CVulkanCmdBuffer> pCommandBuffer = g_device.commandBuffer();
			
			pCommandBuffer->AddDependency( newCommit->pAcquirePoint->GetTimeline()->ToVkSemaphore(), newCommit->pAcquirePoint->GetPoint() );
			pCommandBuffer->AddSignal( pTempImage->pReleaseTimeline->ToVkSemaphore(), ulNextReleasePoint );

			if ( pUpscaleFocus->oLastPreemptiveUpscaleSeqNo )
			{
				vulkan_wait( *pUpscaleFocus->oLastPreemptiveUpscaleSeqNo, true );
			}

			std::optional<uint64_t> seqNo = vulkan_composite( &upscaledFrameInfo, nullptr, false, pTempImage->pTexture, false, std::move( pCommandBuffer ) );

			if ( cv_upscale_preemptive_debug_force_sync )
			{
				vulkan_wait( *seqNo, true );
			}

			pUpscaleFocus->oLastPreemptiveUpscaleSeqNo = seqNo;
			oTextureSeqNo = seqNo;

			newCommit->upscaledTexture = std::optional<UpscaledTexture_t>
			{
				std::in_place_t{},
				upscaledFrameInfo.eUpscaleFilter,
				upscaledFrameInfo.eUpscaleScaler,
				g_nOutputWidth,
				g_nOutputHeight,
				pTempImage->pTexture,
				upscaledFrameInfo.outputEncodingEOTF == EOTF_Gamma22 ? VK_COLOR_SPACE_SRGB_NONLINEAR_KHR : VK_COLOR_SPACE_HDR10_ST2084_EXT,
			};

			// Manifest a new acquire timeline point with this inline work.
			eventFd = gamescope::CAcquireTimelinePoint( pTempImage->pReleaseTimeline, ulNextReleasePoint ).CreateEventFd();

			//xwm_log.infof( "Pre-emptively upscaling!" );
		}
		else
		{
			bPreemptiveUpscale = false;
		}
	}
	
	if ( !bPreemptiveUpscale )
	{
		if ( bValidPreemptiveScale )
		{
			ClearUpscaleImages( pUpscaleFocus );
		}

		if ( newCommit->pAcquirePoint )
		{
			eventFd = newCommit->pAcquirePoint->CreateEventFd();
		}
	}

	if ( gamescope::IBackendFb *pBackendFb = bMerged ? nullptr : newCommit->vulkanTex->GetBackendFb() )
	{
		if ( reslistentry.pReleasePoint )
			pBackendFb->SetReleasePoint( reslistentry.pReleasePoint );
		else
			pBackendFb->SetBuffer( buf );
	}

	if ( eventFd != gamescope::CAcquireTimelinePoint::k_InvalidEvent )
	{
		fence = eventFd.first;
		bKnownReady = eventFd.second;
	}
	else if ( oTextureSeqNo )
	{
		vulkan_wait( *oTextureSeqNo, true );
		bKnownReady = true;
	}
	else
	{
		struct wlr_dmabuf_attributes dmabuf = {0};
		if ( wlr_buffer_get_dmabuf( buf, &dmabuf ) )
		{
			fence = dup( dmabuf.fd[0] );
		}
		else
		{
			fence = newCommit->vulkanTex->memoryFence();
		}
	}

	gpuvis_trace_printf( "pushing wait for commit %lu win %lx", newCommit->commitID, w->type == steamcompmgr_win_type_t::XWAYLAND ? w->xwayland().id : 0 );
	{
		newCommit->SetFence( fence, mango_nudge, uMangoMsgType, doneCommits );
		if ( bKnownReady )
			newCommit->Signal();
		else if ( !g_ImageWaiter.AddWaitable( newCommit.get() ) )
		{
			// A cached framebuffer can retain its release point until recommit.
			w->receivedDoneCommit = true;
			// A commit that cannot signal would block later FIFO commits on its surface.
			return;
		}
	}

	w->commit_queue.push_back( std::move(newCommit) );
}

void check_new_xwayland_res(xwayland_ctx_t *ctx)
{
	// When importing buffer, we'll potentially need to wait on the Wayland
	// thread (e.g. wlr_buffer_lock). We can't do this with a
	// wayland_commit_queue lock because that thread takes it to queue commits.
	std::vector<ResListEntry_t>& tmp_queue = ctx->xwayland_server->retrieve_commits();

	for ( uint32_t i = 0; i < tmp_queue.size(); i++ )
	{
		steamcompmgr_win_t	*w = find_win( ctx, tmp_queue[ i ].surf );
		update_wayland_res( ctx->doneCommits, w, tmp_queue[ i ]);
	}
}

static struct wlr_surface *surface_commit_root( struct wlr_surface *surface )
{
	if ( !surface )
		return nullptr;

	while ( struct wlr_xdg_surface *xdgSurface = wlr_xdg_surface_try_from_wlr_surface( surface ) )
	{
		if ( xdgSurface->role != WLR_XDG_SURFACE_ROLE_POPUP )
			break;

		surface = xdgSurface->popup->parent;
	}

	return wlr_surface_get_root_surface( surface );
}

static void check_new_non_toplevel_res()
{
	struct NonToplevelImport_t {
		std::shared_ptr<struct wlr_buffer> buf;
		std::shared_ptr<gamescope::CReleaseTimelinePoint> pReleasePoint;
	};

	std::vector<NonToplevelImport_t> imports;

	// Saves waiting on the Wayland thread every pass.
	{
		std::lock_guard<std::mutex> lock( wlserver.non_toplevel_commit_lock );
		if ( wlserver.non_toplevel_commit_queue.empty() )
			return;
	}

	wlserver_emit_and_wait( [&]
	{
		std::vector<ResListEntry_t> queue = wlserver_non_toplevel_commit_queue();
		std::vector<NonToplevelCommit_t> &deferred = wlserver_non_toplevel_deferred_commits();
		imports.reserve( queue.size() );

		for ( auto &entry : queue )
		{
			NonToplevelCommit_t commit = {};
			commit.surf = entry.surf;
			commit.buf = std::shared_ptr<struct wlr_buffer>( entry.buf,
				[]( struct wlr_buffer *pBuffer ) { wlr_buffer_unlock( pBuffer ); } );
			commit.root = surface_commit_root( entry.surf );

			steamcompmgr_win_t *pRootWin = nullptr;
			for ( const auto &xdg_win : g_steamcompmgr_xdg_wins )
			{
				if ( commit.root && xdg_win->xdg().surface.main_surface == commit.root )
				{
					pRootWin = xdg_win.get();
					xdg_win->receivedDoneCommit = true;
					break;
				}
			}

			if ( !entry.presentation_feedbacks.empty() && pRootWin )
				commit.sequence = ++pRootWin->presentation_sequence;

			commit.presentation_feedbacks = std::move( entry.presentation_feedbacks );
			commit.pReleasePoint = std::move( entry.pReleasePoint );

			imports.push_back( NonToplevelImport_t{ commit.buf, commit.pReleasePoint } );
			deferred.push_back( std::move( commit ) );
		}
	} );

	if ( imports.empty() )
		return;

	hasRepaint = true;

	// paint_surface_layer only looks textures up by buffer, so a commit whose
	// texture has not been imported yet would not be drawn at all.
	for ( auto &import : imports )
	{
		if ( !s_BufferMemos.LookupVulkanTexture( import.buf.get() ) )
		{
			struct wlr_dmabuf_attributes dmabuf = {};
			gamescope::PrivateRc<gamescope::IBackendFb> pBackendFb;
			if ( wlr_buffer_get_dmabuf( import.buf.get(), &dmabuf ) )
				pBackendFb = GetBackend()->ImportDmabufToBackend( &dmabuf );

			gamescope::PrivateRc<CVulkanTexture> pTex =
				vulkan_create_texture_from_wlr_buffer( import.buf.get(), std::move( pBackendFb ) );
			if ( pTex )
				s_BufferMemos.MemoizeBuffer( import.buf.get(), std::move( pTex ) );
		}

		if ( import.pReleasePoint )
		{
			if ( gamescope::PrivateRc<CVulkanTexture> pTex = s_BufferMemos.LookupVulkanTexture( import.buf.get() ) )
			{
				if ( gamescope::IBackendFb *pBackendFb = pTex->GetBackendFb() )
					pBackendFb->SetReleasePoint( import.pReleasePoint );
			}
		}
	}
}

void check_new_xdg_res()
{
	std::vector<ResListEntry_t> tmp_queue = wlserver_xdg_commit_queue();
	for ( auto &entry : tmp_queue )
	{
		steamcompmgr_win_t *w = nullptr;
		for ( const auto &xdg_win : g_steamcompmgr_xdg_wins )
		{
			if ( xdg_win->xdg().surface.main_surface == entry.surf )
			{
				w = xdg_win.get();
				break;
			}
		}
		update_wayland_res( g_steamcompmgr_xdg_done_commits, w, entry );
	}
}


static void
handle_xfixes_selection_notify( xwayland_ctx_t *ctx, XFixesSelectionNotifyEvent *event )
{
	if (event->owner == ctx->ourWindow)
	{
		return;
	}

	XConvertSelection(ctx->dpy, event->selection, ctx->atoms.utf8StringAtom, event->selection, ctx->ourWindow, CurrentTime);
	XFlush(ctx->dpy);
}

void xwayland_ctx_t::Dispatch()
{
	xwayland_ctx_t *ctx = this;

	MouseCursor *cursor = ctx->cursor.get();
	bool bSetFocus = false;

	while (XPending(ctx->dpy))
	{
		XEvent ev;
		int ret = XNextEvent(ctx->dpy, &ev);
		if (ret != 0)
		{
			xwm_log.errorf("XNextEvent failed");
			break;
		}
		if (debugEvents)
		{
			gpuvis_trace_printf("event %d", ev.type);
			printf("event %d\n", ev.type);
		}
		switch (ev.type) {
			case CreateNotify:
				if (ev.xcreatewindow.parent == ctx->root)
					add_win(ctx, ev.xcreatewindow.window, 0, ev.xcreatewindow.serial);
				break;
			case ConfigureNotify:
				configure_win(ctx, &ev.xconfigure);
				break;
			case DestroyNotify:
			{
				steamcompmgr_win_t * w = find_win(ctx, ev.xdestroywindow.window);

				if (w && w->xwayland().id == ev.xdestroywindow.window)
					destroy_win(ctx, ev.xdestroywindow.window, true, true);
				break;
			}
			case MapNotify:
			{
				steamcompmgr_win_t * w = find_win(ctx, ev.xmap.window);

				if (w && w->xwayland().id == ev.xmap.window)
				{
					// Wine flips override-redirect while unmapped and the flip itself sends no event.
					w->xwayland().a.override_redirect = ev.xmap.override_redirect;
					map_win(ctx, ev.xmap.window, ev.xmap.serial);
				}
				break;
			}
			case UnmapNotify:
			{
				steamcompmgr_win_t * w = find_win(ctx, ev.xunmap.window);

				if (w && w->xwayland().id == ev.xunmap.window)
					unmap_win(ctx, ev.xunmap.window, true);
				break;
			}
			case FocusOut:
			{
				steamcompmgr_win_t *w = find_win( ctx, ev.xfocus.window );
				steamcompmgr_win_t *desired = w ? find_win( ctx, ctx->currentKeyboardFocusWindow ) : nullptr;

				// Track FocusOut from any subwindow of the desired toplevel so deeper CEF focus moves stay current.
				if ( w && w == desired )
				{
					Window newKeyboardFocus = None;
					int nRevertMode = 0;
					XGetInputFocus( ctx->dpy, &newKeyboardFocus, &nRevertMode );

					// Find window or its toplevel parent
					steamcompmgr_win_t *kbw = find_win( ctx, newKeyboardFocus );

					if ( kbw )
					{
						if ( kbw == desired )
						{
							// focus stayed within the same toplevel, keep track of it
							ctx->currentKeyboardFocusWindow = newKeyboardFocus;
							bSetFocus = false;
						}
						else
						{
							// focus went elsewhere, correct it
							bSetFocus = true;
						}
					}
					else if ( newKeyboardFocus == None )
					{
						// focus dropped to None, take it back
						bSetFocus = true;
					}
				}

				break;
			}
			case ReparentNotify:
				if (ev.xreparent.parent == ctx->root)
					add_win(ctx, ev.xreparent.window, 0, ev.xreparent.serial);
				else
				{
					steamcompmgr_win_t * w = find_win(ctx, ev.xreparent.window);

					if (w && w->xwayland().id == ev.xreparent.window)
					{
						destroy_win(ctx, ev.xreparent.window, false, true);
					}
					else
					{
						// If something got reparented _to_ a toplevel window,
						// go check for the fullscreen workaround again.
						w = find_win(ctx, ev.xreparent.parent);
						if (w)
						{
							get_size_hints(ctx, w);
							MakeFocusDirty();
						}
					}
				}
				break;
			case CirculateNotify:
				circulate_win(ctx, &ev.xcirculate);
				break;
			case MapRequest:
				map_request(ctx, &ev.xmaprequest);
				break;
			case ConfigureRequest:
				configure_request(ctx, &ev.xconfigurerequest);
				break;
			case CirculateRequest:
				circulate_request(ctx, &ev.xcirculaterequest);
				break;
			case Expose:
				break;
			case PropertyNotify:
				handle_property_notify(ctx, &ev.xproperty);
				break;
			case ClientMessage:
				handle_client_message(ctx, &ev.xclient);
				break;
			case LeaveNotify:
				break;
			case SelectionNotify:
				handle_selection_notify(ctx, &ev.xselection);
				break;
			case SelectionRequest:
				handle_selection_request(ctx, &ev.xselectionrequest);
				break;

			default:
				if (ev.type == ctx->damage_event + XDamageNotify)
				{
					damage_win(ctx, (XDamageNotifyEvent *) &ev);
				}
				else if (ev.type == ctx->xfixes_event + XFixesCursorNotify)
				{
					cursor->setDirty();
				}
				else if (ev.type == ctx->xfixes_event + XFixesSelectionNotify)
				{
					handle_xfixes_selection_notify(ctx, (XFixesSelectionNotifyEvent *) &ev);
				}
				else if (ev.type == ctx->xshape_event + ShapeNotify)
				{
					XShapeEvent *pShapeEvent = (XShapeEvent *) &ev;
					steamcompmgr_win_t *w = pShapeEvent->kind == ShapeInput ? find_win(ctx, pShapeEvent->window, false) : nullptr;
					bool bEmptyInput = pShapeEvent->shaped && !pShapeEvent->width;
					if (w && w->xwayland().bEmptyInput != bEmptyInput)
					{
						w->xwayland().bEmptyInput = bEmptyInput;
						MakeFocusDirty();
					}
				}
				break;
		}
		XFlush(ctx->dpy);
	}

	if ( bSetFocus && ctx->currentKeyboardFocusWindow != None )
	{
		// A subwindow reverts to its parent so it can't strand focus on None.
		bool bToplevel = find_win( ctx, ctx->currentKeyboardFocusWindow, false ) != nullptr;
		XSetInputFocus(ctx->dpy, ctx->currentKeyboardFocusWindow, bToplevel ? RevertToNone : RevertToParent, CurrentTime);
	}
}

struct rgba_t
{
	uint8_t r,g,b,a;
};

static bool
load_mouse_cursor( MouseCursor *cursor, const char *path, int hx, int hy )
{
	int w, h, channels;
	rgba_t *data = (rgba_t *) stbi_load(path, &w, &h, &channels, STBI_rgb_alpha);
	if (!data)
	{
		xwm_log.errorf("Failed to open/load cursor file");
		return false;
	}

	std::transform(data, data + w * h, data, [](rgba_t x) {
		if (x.a == 0)
			return rgba_t{};
		return rgba_t{
			uint8_t((x.b * x.a) / 255),
			uint8_t((x.g * x.a) / 255),
			uint8_t((x.r * x.a) / 255),
			x.a };
	});

	// Data is freed by XDestroyImage in setCursorImage.
	return cursor->setCursorImage((char *)data, w, h, hx, hy);
}

const char* g_customCursorPath = nullptr;
int g_customCursorHotspotX = 0;
int g_customCursorHotspotY = 0;

xwayland_ctx_t g_ctx;

static bool setup_error_handlers = false;

void init_xwayland_ctx(uint32_t serverId, gamescope_xwayland_server_t *xwayland_server)
{
	assert(!xwayland_server->ctx);
	xwayland_server->ctx = std::make_unique<xwayland_ctx_t>();
	xwayland_ctx_t *ctx = xwayland_server->ctx.get();

	int	composite_major, composite_minor;
	int	xres_major, xres_minor;

	ctx->xwayland_server = xwayland_server;
	ctx->dpy = xwayland_server->get_xdisplay();
	if (!ctx->dpy)
	{
		xwm_log.errorf("Can't open display");
		exit(1);
	}

	if (!setup_error_handlers)
	{
		XSetErrorHandler(error);
		XSetIOErrorHandler(handle_io_error);
		setup_error_handlers = true;
	}

	if (synchronize)
		XSynchronize(ctx->dpy, 1);

	ctx->scr = DefaultScreen(ctx->dpy);
	ctx->root = RootWindow(ctx->dpy, ctx->scr);

	if (!XRenderQueryExtension(ctx->dpy, &ctx->render_event, &ctx->render_error))
	{
		xwm_log.errorf("No render extension");
		exit(1);
	}
	if (!XQueryExtension(ctx->dpy, COMPOSITE_NAME, &ctx->composite_opcode,
		&ctx->composite_event, &ctx->composite_error))
	{
		xwm_log.errorf("No composite extension");
		exit(1);
	}
	XCompositeQueryVersion(ctx->dpy, &composite_major, &composite_minor);

	if (!XDamageQueryExtension(ctx->dpy, &ctx->damage_event, &ctx->damage_error))
	{
		xwm_log.errorf("No damage extension");
		exit(1);
	}
	if (!XFixesQueryExtension(ctx->dpy, &ctx->xfixes_event, &ctx->xfixes_error))
	{
		xwm_log.errorf("No XFixes extension");
		exit(1);
	}
	if (!XShapeQueryExtension(ctx->dpy, &ctx->xshape_event, &ctx->xshape_error))
	{
		xwm_log.errorf("No XShape extension");
		exit(1);
	}
	if (!XFixesQueryExtension(ctx->dpy, &ctx->xfixes_event, &ctx->xfixes_error))
	{
		xwm_log.errorf("No XFixes extension");
		exit(1);
	}
	if (!XResQueryVersion(ctx->dpy, &xres_major, &xres_minor))
	{
		xwm_log.errorf("No XRes extension");
		exit(1);
	}
	if (xres_major != 1 || xres_minor < 2)
	{
		xwm_log.errorf("Unsupported XRes version: have %d.%d, want 1.2", xres_major, xres_minor);
		exit(1);
	}
    if (!XQueryExtension(ctx->dpy,
                        "XInputExtension",
                        &ctx->xinput_opcode,
                        &ctx->xinput_event,
                        &ctx->xinput_error))
	{
		xwm_log.errorf("No XInput extension");
		exit(1);
	}
	int xi_major = 2;
	int xi_minor = 0;
	XIQueryVersion(ctx->dpy, &xi_major, &xi_minor);

	if (!register_cm(ctx))
	{
		exit(1);
	}

	register_systray(ctx);

	/* get atoms */
	ctx->atoms.steamAtom = XInternAtom(ctx->dpy, STEAM_PROP, false);
	ctx->atoms.steamInputFocusAtom = XInternAtom(ctx->dpy, "STEAM_INPUT_FOCUS", false);
	ctx->atoms.steamTouchClickModeAtom = XInternAtom(ctx->dpy, "STEAM_TOUCH_CLICK_MODE", false);
	ctx->atoms.gameAtom = XInternAtom(ctx->dpy, GAME_PROP, false);
	ctx->atoms.overlayAtom = XInternAtom(ctx->dpy, OVERLAY_PROP, false);
	ctx->atoms.externalOverlayAtom = XInternAtom(ctx->dpy, EXTERNAL_OVERLAY_PROP, false);
	ctx->atoms.mangoappMsgTypeAtom = XInternAtom(ctx->dpy, MANGOAPP_MSG_TYPE_PROP, false);
	ctx->atoms.opacityAtom = XInternAtom(ctx->dpy, OPACITY_PROP, false);
	ctx->atoms.gamesRunningAtom = XInternAtom(ctx->dpy, GAMES_RUNNING_PROP, false);
	ctx->atoms.screenScaleAtom = XInternAtom(ctx->dpy, SCREEN_SCALE_PROP, false);
	ctx->atoms.screenZoomAtom = XInternAtom(ctx->dpy, SCREEN_MAGNIFICATION_PROP, false);
	ctx->atoms.winTypeAtom = XInternAtom(ctx->dpy, "_NET_WM_WINDOW_TYPE", false);
	ctx->atoms.winDesktopAtom = XInternAtom(ctx->dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", false);
	ctx->atoms.winDockAtom = XInternAtom(ctx->dpy, "_NET_WM_WINDOW_TYPE_DOCK", false);
	ctx->atoms.winToolbarAtom = XInternAtom(ctx->dpy, "_NET_WM_WINDOW_TYPE_TOOLBAR", false);
	ctx->atoms.winMenuAtom = XInternAtom(ctx->dpy, "_NET_WM_WINDOW_TYPE_MENU", false);
	ctx->atoms.winUtilAtom = XInternAtom(ctx->dpy, "_NET_WM_WINDOW_TYPE_UTILITY", false);
	ctx->atoms.winSplashAtom = XInternAtom(ctx->dpy, "_NET_WM_WINDOW_TYPE_SPLASH", false);
	ctx->atoms.winDialogAtom = XInternAtom(ctx->dpy, "_NET_WM_WINDOW_TYPE_DIALOG", false);
	ctx->atoms.winNormalAtom = XInternAtom(ctx->dpy, "_NET_WM_WINDOW_TYPE_NORMAL", false);
	ctx->atoms.sizeHintsAtom = XInternAtom(ctx->dpy, "WM_NORMAL_HINTS", false);
	ctx->atoms.netWMStateFullscreenAtom = XInternAtom(ctx->dpy, "_NET_WM_STATE_FULLSCREEN", false);
	ctx->atoms.netActiveWindowAtom = XInternAtom(ctx->dpy, "_NET_ACTIVE_WINDOW", false);
	ctx->atoms.netWMStateAtom = XInternAtom(ctx->dpy, "_NET_WM_STATE", false);
	ctx->atoms.WMTransientForAtom = XInternAtom(ctx->dpy, "WM_TRANSIENT_FOR", false);
	ctx->atoms.netWMStateHiddenAtom = XInternAtom(ctx->dpy, "_NET_WM_STATE_HIDDEN", false);
	ctx->atoms.netWMStateFocusedAtom = XInternAtom(ctx->dpy, "_NET_WM_STATE_FOCUSED", false);
	ctx->atoms.netWMStateSkipTaskbarAtom = XInternAtom(ctx->dpy, "_NET_WM_STATE_SKIP_TASKBAR", false);
	ctx->atoms.netWMStateSkipPagerAtom = XInternAtom(ctx->dpy, "_NET_WM_STATE_SKIP_PAGER", false);
	ctx->atoms.netWMStateMaximizedHorzAtom = XInternAtom(ctx->dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", false);
	ctx->atoms.netWMStateMaximizedVertAtom = XInternAtom(ctx->dpy, "_NET_WM_STATE_MAXIMIZED_VERT", false);
	ctx->atoms.WLSurfaceIDAtom = XInternAtom(ctx->dpy, "WL_SURFACE_ID", false);
	ctx->atoms.WMStateAtom = XInternAtom(ctx->dpy, "WM_STATE", false);
	ctx->atoms.utf8StringAtom = XInternAtom(ctx->dpy, "UTF8_STRING", false);
	ctx->atoms.netWMNameAtom = XInternAtom(ctx->dpy, "_NET_WM_NAME", false);
	ctx->atoms.netWMIcon = XInternAtom(ctx->dpy, "_NET_WM_ICON", false);
	ctx->atoms.netSystemTrayOpcodeAtom = XInternAtom(ctx->dpy, "_NET_SYSTEM_TRAY_OPCODE", false);
	ctx->atoms.steamStreamingClientAtom = XInternAtom(ctx->dpy, "STEAM_STREAMING_CLIENT", false);
	ctx->atoms.steamStreamingClientVideoAtom = XInternAtom(ctx->dpy, "STEAM_STREAMING_CLIENT_VIDEO", false);
	ctx->atoms.steamGamescopeVROverlayTarget = XInternAtom(ctx->dpy, "STEAM_GAMESCOPE_VROVERLAY_TARGET", false);
	ctx->atoms.gamescopePid = XInternAtom(ctx->dpy, "GAMESCOPE_PID", false);
	ctx->atoms.gamescopeVROverlayForwarding = XInternAtom(ctx->dpy, "GAMESCOPE_VROVERLAY_FORWARDING", false);
	ctx->atoms.gamescopeFocusableAppsAtom = XInternAtom(ctx->dpy, "GAMESCOPE_FOCUSABLE_APPS", false);
	ctx->atoms.gamescopeFocusableWindowsAtom = XInternAtom(ctx->dpy, "GAMESCOPE_FOCUSABLE_WINDOWS", false);
	ctx->atoms.gamescopeFocusedAppAtom = XInternAtom( ctx->dpy, "GAMESCOPE_FOCUSED_APP", false );
	ctx->atoms.gamescopeFocusedAppGfxAtom = XInternAtom( ctx->dpy, "GAMESCOPE_FOCUSED_APP_GFX", false );
	ctx->atoms.gamescopeFocusedWindowAtom = XInternAtom( ctx->dpy, "GAMESCOPE_FOCUSED_WINDOW", false );
	ctx->atoms.gamescopeCtrlAppIDAtom = XInternAtom(ctx->dpy, "GAMESCOPECTRL_BASELAYER_APPID", false);
	ctx->atoms.gamescopeCtrlWindowAtom = XInternAtom(ctx->dpy, "GAMESCOPECTRL_BASELAYER_WINDOW", false);
	ctx->atoms.WMChangeStateAtom = XInternAtom(ctx->dpy, "WM_CHANGE_STATE", false);
	ctx->atoms.gamescopeInputCounterAtom = XInternAtom(ctx->dpy, "GAMESCOPE_INPUT_COUNTER", false);
	ctx->atoms.gamescopeScreenShotAtom = XInternAtom( ctx->dpy, "GAMESCOPECTRL_REQUEST_SCREENSHOT", false );
	ctx->atoms.gamescopeDebugScreenShotAtom = XInternAtom( ctx->dpy, "GAMESCOPECTRL_DEBUG_REQUEST_SCREENSHOT", false );

	ctx->atoms.gamescopeFocusDisplay = XInternAtom(ctx->dpy, "GAMESCOPE_FOCUS_DISPLAY", false);
	ctx->atoms.gamescopeMouseFocusDisplay = XInternAtom(ctx->dpy, "GAMESCOPE_MOUSE_FOCUS_DISPLAY", false);
	ctx->atoms.gamescopeKeyboardFocusDisplay = XInternAtom( ctx->dpy, "GAMESCOPE_KEYBOARD_FOCUS_DISPLAY", false );

	// In nanoseconds...
	ctx->atoms.gamescopeTuneableVBlankRedZone = XInternAtom( ctx->dpy, "GAMESCOPE_TUNEABLE_VBLANK_REDZONE", false );
	ctx->atoms.gamescopeTuneableRateOfDecay = XInternAtom( ctx->dpy, "GAMESCOPE_TUNEABLE_VBLANK_RATE_OF_DECAY_PERCENTAGE", false );

	ctx->atoms.gamescopeScalingFilter = XInternAtom( ctx->dpy, "GAMESCOPE_SCALING_FILTER", false );
	ctx->atoms.gamescopeFSRSharpness = XInternAtom( ctx->dpy, "GAMESCOPE_FSR_SHARPNESS", false );
	ctx->atoms.gamescopeSharpness = XInternAtom( ctx->dpy, "GAMESCOPE_SHARPNESS", false );

	ctx->atoms.gamescopeXWaylandModeControl = XInternAtom( ctx->dpy, "GAMESCOPE_XWAYLAND_MODE_CONTROL", false );
	ctx->atoms.gamescopeFPSLimit = XInternAtom( ctx->dpy, "GAMESCOPE_FPS_LIMIT", false );
	ctx->atoms.gamescopeKeyboardLayout = XInternAtom( ctx->dpy, "GAMESCOPE_KEYBOARD_LAYOUT", false );
	ctx->atoms.gamescopeLimiterFeedback = XInternAtom( ctx->dpy, "GAMESCOPE_LIMITER_FEEDBACK", false );
	ctx->atoms.gamescopeDynamicRefresh[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] = XInternAtom( ctx->dpy, "GAMESCOPE_DYNAMIC_REFRESH", false );
	ctx->atoms.gamescopeDynamicRefresh[gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL] = XInternAtom( ctx->dpy, "GAMESCOPE_DYNAMIC_REFRESH_EXTERNAL", false );
	ctx->atoms.gamescopeLowLatency = XInternAtom( ctx->dpy, "GAMESCOPE_LOW_LATENCY", false );

	ctx->atoms.gamescopeFSRFeedback = XInternAtom( ctx->dpy, "GAMESCOPE_FSR_FEEDBACK", false );

	ctx->atoms.gamescopeBlurMode = XInternAtom( ctx->dpy, "GAMESCOPE_BLUR_MODE", false );
	ctx->atoms.gamescopeBlurRadius = XInternAtom( ctx->dpy, "GAMESCOPE_BLUR_RADIUS", false );
	ctx->atoms.gamescopeBlurFadeDuration = XInternAtom( ctx->dpy, "GAMESCOPE_BLUR_FADE_DURATION", false );

	ctx->atoms.gamescopeCompositeForce = XInternAtom( ctx->dpy, "GAMESCOPE_COMPOSITE_FORCE", false );
	ctx->atoms.gamescopeCompositeDebug = XInternAtom( ctx->dpy, "GAMESCOPE_COMPOSITE_DEBUG", false );

	ctx->atoms.gamescopeAllowTearing = XInternAtom( ctx->dpy, "GAMESCOPE_ALLOW_TEARING", false );

	ctx->atoms.gamescopeDisplayForceInternal = XInternAtom( ctx->dpy, "GAMESCOPE_DISPLAY_FORCE_INTERNAL", false );
	ctx->atoms.gamescopeDisplayModeNudge = XInternAtom( ctx->dpy, "GAMESCOPE_DISPLAY_MODE_NUDGE", false );

	ctx->atoms.gamescopeDisplayIsExternal = XInternAtom( ctx->dpy, "GAMESCOPE_DISPLAY_IS_EXTERNAL", false );
	ctx->atoms.gamescopeDisplayModeListExternal = XInternAtom( ctx->dpy, "GAMESCOPE_DISPLAY_MODE_LIST_EXTERNAL", false );

	ctx->atoms.gamescopeCursorVisibleFeedback = XInternAtom( ctx->dpy, "GAMESCOPE_CURSOR_VISIBLE_FEEDBACK", false );

	ctx->atoms.gamescopeSteamMaxHeight = XInternAtom( ctx->dpy, "GAMESCOPE_STEAM_MAX_HEIGHT", false );
	ctx->atoms.gamescopeVRREnabled = XInternAtom( ctx->dpy, "GAMESCOPE_VRR_ENABLED", false );
	ctx->atoms.gamescopeVRRCapable = XInternAtom( ctx->dpy, "GAMESCOPE_VRR_CAPABLE", false );
	ctx->atoms.gamescopeVRRInUse = XInternAtom( ctx->dpy, "GAMESCOPE_VRR_FEEDBACK", false );

	ctx->atoms.gamescopeNewScalingFilter = XInternAtom( ctx->dpy, "GAMESCOPE_NEW_SCALING_FILTER", false );
	ctx->atoms.gamescopeNewScalingScaler = XInternAtom( ctx->dpy, "GAMESCOPE_NEW_SCALING_SCALER", false );

	ctx->atoms.gamescopeDisplayEdidPath = XInternAtom( ctx->dpy, "GAMESCOPE_DISPLAY_EDID_PATH", false );
	ctx->atoms.gamescopeXwaylandServerId = XInternAtom( ctx->dpy, "GAMESCOPE_XWAYLAND_SERVER_ID", false );

	ctx->atoms.gamescopeDisplaySupportsHDR = XInternAtom( ctx->dpy, "GAMESCOPE_DISPLAY_SUPPORTS_HDR", false );
	ctx->atoms.gamescopeDisplayHDREnabled = XInternAtom( ctx->dpy, "GAMESCOPE_DISPLAY_HDR_ENABLED", false );
	ctx->atoms.gamescopeDebugForceHDR10Output = XInternAtom( ctx->dpy, "GAMESCOPE_DEBUG_FORCE_HDR10_PQ_OUTPUT", false );
	ctx->atoms.gamescopeDebugForceHDRSupport = XInternAtom( ctx->dpy, "GAMESCOPE_DEBUG_FORCE_HDR_SUPPORT", false );
	ctx->atoms.gamescopeDebugHDRHeatmap = XInternAtom( ctx->dpy, "GAMESCOPE_DEBUG_HDR_HEATMAP", false );
	ctx->atoms.gamescopeHDROutputFeedback = XInternAtom( ctx->dpy, "GAMESCOPE_HDR_OUTPUT_FEEDBACK", false );
	ctx->atoms.gamescopeSDROnHDRContentBrightness = XInternAtom( ctx->dpy, "GAMESCOPE_SDR_ON_HDR_CONTENT_BRIGHTNESS", false );
	ctx->atoms.gamescopeHDRInputGain = XInternAtom( ctx->dpy, "GAMESCOPE_HDR_INPUT_GAIN", false );
	ctx->atoms.gamescopeSDRInputGain = XInternAtom( ctx->dpy, "GAMESCOPE_SDR_INPUT_GAIN", false );
	ctx->atoms.gamescopeHDRItmEnable = XInternAtom( ctx->dpy, "GAMESCOPE_HDR_ITM_ENABLE", false );
	ctx->atoms.gamescopeHDRItmSDRNits = XInternAtom( ctx->dpy, "GAMESCOPE_HDR_ITM_SDR_NITS", false );
	ctx->atoms.gamescopeHDRItmTargetNits = XInternAtom( ctx->dpy, "GAMESCOPE_HDR_ITM_TARGET_NITS", false );
	ctx->atoms.gamescopeColorLookPQ = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_LOOK_PQ", false );
	ctx->atoms.gamescopeColorLookG22 = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_LOOK_G22", false );
	ctx->atoms.gamescopeColorOutputVirtualWhite = XInternAtom( ctx->dpy, "GAMESCOPE_DISPLAY_VIRTUAL_WHITE", false );
	ctx->atoms.gamescopeHDRTonemapDisplayMetadata = XInternAtom( ctx->dpy, "GAMESCOPE_HDR_TONEMAP_DISPLAY_METADATA", false );
	ctx->atoms.gamescopeHDRTonemapSourceMetadata = XInternAtom( ctx->dpy, "GAMESCOPE_HDR_TONEMAP_SOURCE_METADATA", false );
	ctx->atoms.gamescopeHDRTonemapOperator = XInternAtom( ctx->dpy, "GAMESCOPE_HDR_TONEMAP_OPERATOR", false );

	ctx->atoms.gamescopeForceWindowsFullscreen = XInternAtom( ctx->dpy, "GAMESCOPE_FORCE_WINDOWS_FULLSCREEN", false );

	ctx->atoms.gamescopeColorLut3DOverride = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_3DLUT_OVERRIDE", false );
	ctx->atoms.gamescopeColorShaperLutOverride = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_SHAPERLUT_OVERRIDE", false );
	ctx->atoms.gamescopeColorSDRGamutWideness = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_SDR_GAMUT_WIDENESS", false );
	ctx->atoms.gamescopeColorNightMode = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_NIGHT_MODE", false );
	ctx->atoms.gamescopeColorManagementDisable = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_MANAGEMENT_DISABLE", false );
	ctx->atoms.gamescopeColorAppWantsHDRFeedback = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_APP_WANTS_HDR_FEEDBACK", false );
	ctx->atoms.gamescopeColorAppHDRMetadataFeedback = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_APP_HDR_METADATA_FEEDBACK", false );
	ctx->atoms.gamescopeColorSliderInUse = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_MANAGEMENT_CHANGING_HINT", false );
	ctx->atoms.gamescopeColorChromaticAdaptationMode = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_CHROMATIC_ADAPTATION_MODE", false );
	ctx->atoms.gamescopeColorMuraCorrectionImage[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_MURA_CORRECTION_IMAGE", false );
	ctx->atoms.gamescopeColorMuraCorrectionImage[gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL] = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_MURA_CORRECTION_IMAGE_EXTERNAL", false );
	ctx->atoms.gamescopeColorMuraScale[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_MURA_SCALE", false );
	ctx->atoms.gamescopeColorMuraScale[gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL] = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_MURA_SCALE_EXTERNAL", false );
	ctx->atoms.gamescopeColorMuraCorrectionDisabled[gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL] = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_MURA_CORRECTION_DISABLED", false );
	ctx->atoms.gamescopeColorMuraCorrectionDisabled[gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL] = XInternAtom( ctx->dpy, "GAMESCOPE_COLOR_MURA_CORRECTION_DISABLED_EXTERNAL", false );

	ctx->atoms.gamescopeCreateXWaylandServer = XInternAtom( ctx->dpy, "GAMESCOPE_CREATE_XWAYLAND_SERVER", false );
	ctx->atoms.gamescopeCreateXWaylandServerFeedback = XInternAtom( ctx->dpy, "GAMESCOPE_CREATE_XWAYLAND_SERVER_FEEDBACK", false );
	ctx->atoms.gamescopeDestroyXWaylandServer = XInternAtom( ctx->dpy, "GAMESCOPE_DESTROY_XWAYLAND_SERVER", false );

	ctx->atoms.gamescopeReshadeEffect = XInternAtom( ctx->dpy, "GAMESCOPE_RESHADE_EFFECT", false );
	ctx->atoms.gamescopeReshadeTechniqueIdx = XInternAtom( ctx->dpy, "GAMESCOPE_RESHADE_TECHNIQUE_IDX", false );

	ctx->atoms.gamescopeDisplayRefreshRateFeedback = XInternAtom( ctx->dpy, "GAMESCOPE_DISPLAY_REFRESH_RATE_FEEDBACK", false );
	ctx->atoms.gamescopeDisplayDynamicRefreshBasedOnGamePresence = XInternAtom( ctx->dpy, "GAMESCOPE_DISPLAY_DYNAMIC_REFRESH_BASED_ON_GAME_PRESENCE", false );

	ctx->atoms.gamescopeMainSteamVROverlay = XInternAtom( ctx->dpy, "GAMESCOPE_MAIN_STEAMVR_OVERLAY", false );
	ctx->atoms.steamosTouchPointerEmulation = XInternAtom( ctx->dpy, "_STEAMOS_TOUCH_POINTER_EMULATION", false );

	ctx->atoms.wineHwndStyle = XInternAtom( ctx->dpy, "_WINE_HWND_STYLE", false );
	ctx->atoms.wineHwndStyleEx = XInternAtom( ctx->dpy, "_WINE_HWND_EXSTYLE", false );

	ctx->atoms.clipboard = XInternAtom(ctx->dpy, "CLIPBOARD", false);
	ctx->atoms.primarySelection = XInternAtom(ctx->dpy, "PRIMARY", false);
	ctx->atoms.targets = XInternAtom(ctx->dpy, "TARGETS", false);

	ctx->atoms.wm_protocols = XInternAtom(ctx->dpy, "WM_PROTOCOLS", false);
	ctx->atoms.wm_delete_window = XInternAtom(ctx->dpy, "WM_DELETE_WINDOW", false);
	ctx->atoms.wm_take_focus = XInternAtom(ctx->dpy, "WM_TAKE_FOCUS", false);

	ctx->root_width = DisplayWidth(ctx->dpy, ctx->scr);
	ctx->root_height = DisplayHeight(ctx->dpy, ctx->scr);

	ctx->allDamage = None;
	ctx->clipChanged = true;

	XChangeProperty(ctx->dpy, ctx->root, ctx->atoms.gamescopeXwaylandServerId, XA_CARDINAL, 32, PropModeReplace,
		(unsigned char *)&serverId, 1 );

	uint32_t unPid = getpid();
	XChangeProperty(ctx->dpy, ctx->root, ctx->atoms.gamescopePid, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&unPid, 1 );

	uint32_t unVROverlayForwardingSupported = GetBackend()->SupportsVROverlayForwarding() ? 3 : 0;
	XChangeProperty(ctx->dpy, ctx->root, ctx->atoms.gamescopeVROverlayForwarding, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&unVROverlayForwardingSupported, 1 );

	uint32_t uLimiterFeedback = wlserver_get_frame_limiter_state();
	XChangeProperty(ctx->dpy, ctx->root, ctx->atoms.gamescopeLimiterFeedback, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&uLimiterFeedback, 1 );

	XGrabServer(ctx->dpy);

	XCompositeRedirectSubwindows(ctx->dpy, ctx->root, CompositeRedirectManual);

	Window			root_return, parent_return;
	Window			*children;
	unsigned int	nchildren;

	XSelectInput(ctx->dpy, ctx->root,
				  SubstructureNotifyMask|
				  ExposureMask|
				  StructureNotifyMask|
				  SubstructureRedirectMask|
				  FocusChangeMask|
				  PointerMotionMask|
				  LeaveWindowMask|
				  PropertyChangeMask);
	XShapeSelectInput(ctx->dpy, ctx->root, ShapeNotifyMask);
	XFixesSelectCursorInput(ctx->dpy, ctx->root, XFixesDisplayCursorNotifyMask);
	XFixesSelectSelectionInput(ctx->dpy, ctx->root, ctx->atoms.clipboard, XFixesSetSelectionOwnerNotifyMask);
	XFixesSelectSelectionInput(ctx->dpy, ctx->root, ctx->atoms.primarySelection, XFixesSetSelectionOwnerNotifyMask);
	XQueryTree(ctx->dpy, ctx->root, &root_return, &parent_return, &children, &nchildren);
	for (uint32_t i = 0; i < nchildren; i++)
		add_win(ctx, children[i], i ? children[i-1] : None, 0);
	XFree(children);

	XUngrabServer(ctx->dpy);

	XF86VidModeLockModeSwitch(ctx->dpy, ctx->scr, true);

	ctx->cursor = std::make_unique<MouseCursor>(ctx);
	if (g_customCursorPath)
	{
		if (!load_mouse_cursor(ctx->cursor.get(), g_customCursorPath, g_customCursorHotspotX, g_customCursorHotspotY))
			xwm_log.errorf("Failed to load mouse cursor: %s", g_customCursorPath);
	}
	else
	{
		if ( std::shared_ptr<gamescope::INestedHints::CursorInfo> pHostCursor = gamescope::GetX11HostCursor() )
		{
			ctx->cursor->setCursorImage(
				reinterpret_cast<char *>( pHostCursor->pPixels.data() ),
				pHostCursor->uWidth,
				pHostCursor->uHeight,
				pHostCursor->uXHotspot,
				pHostCursor->uYHotspot );
		}
		else
		{
			xwm_log.infof( "Embedded, no cursor set. Using left_ptr by default." );
			if ( !ctx->cursor->setCursorImageByName( "left_ptr" ) )
				xwm_log.errorf( "Failed to load mouse cursor: left_ptr" );
		}
	}

	ctx->cursor->undirty();

	XFlush(ctx->dpy);
}

void update_vrr_atoms(xwayland_ctx_t *root_ctx, bool force, bool* needs_flush = nullptr)
{
	bool capable = GetBackend()->GetCurrentConnector() && GetBackend()->GetCurrentConnector()->SupportsVRR();
	if ( capable != g_bVRRCapable_CachedValue || force )
	{
		uint32_t capable_value = capable ? 1 : 0;
		XChangeProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeVRRCapable, XA_CARDINAL, 32, PropModeReplace,
			(unsigned char *)&capable_value, 1 );
		g_bVRRCapable_CachedValue = capable;
		if (needs_flush)
			*needs_flush = true;
	}

	bool HDR = GetBackend()->GetCurrentConnector() && GetBackend()->GetCurrentConnector()->SupportsHDR();
	if ( HDR != g_bSupportsHDR_CachedValue || force )
	{
		uint32_t hdr_value = HDR ? 1 : 0;
		XChangeProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeDisplaySupportsHDR, XA_CARDINAL, 32, PropModeReplace,
			(unsigned char *)&hdr_value, 1 );
		g_bSupportsHDR_CachedValue = HDR;
		if (needs_flush)
			*needs_flush = true;
	}

	bool in_use = GetBackend()->GetCurrentConnector() && GetBackend()->GetCurrentConnector()->IsVRRActive();
	if ( in_use != g_bVRRInUse_CachedValue || force )
	{
		uint32_t in_use_value = in_use ? 1 : 0;
		XChangeProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeVRRInUse, XA_CARDINAL, 32, PropModeReplace,
			(unsigned char *)&in_use_value, 1 );
		g_bVRRInUse_CachedValue = in_use;
		if (needs_flush)
			*needs_flush = true;
	}

	if ( g_nOutputRefresh != g_nCurrentRefreshRate_CachedValue || force )
	{
		int32_t nRefresh = gamescope::ConvertmHzToHz( g_nOutputRefresh );
		XChangeProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeDisplayRefreshRateFeedback, XA_CARDINAL, 32, PropModeReplace,
			(unsigned char *)&nRefresh, 1 );
		g_nCurrentRefreshRate_CachedValue = g_nOutputRefresh;
		if (needs_flush)
			*needs_flush = true;
	}

	// Don't update this in-sync with DRM vrr usage.
	// Keep this as a preference, starting with off.
	if ( force )
	{
        bool wants_vrr = cv_adaptive_sync;
		uint32_t enabled_value = wants_vrr ? 1 : 0;
		XChangeProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeVRREnabled, XA_CARDINAL, 32, PropModeReplace,
			(unsigned char *)&enabled_value, 1 );
		if (needs_flush)
			*needs_flush = true;
	}
}

static uint32_t g_uLimiterFeedback_CachedValue = 0;

void update_limiter_atoms(xwayland_ctx_t *root_ctx, bool force, bool* needs_flush = nullptr)
{
	uint32_t uLimiterFeedback = wlserver_get_frame_limiter_state();
	if ( uLimiterFeedback == g_uLimiterFeedback_CachedValue && !force )
		return;

	g_uLimiterFeedback_CachedValue = uLimiterFeedback;

	gamescope_xwayland_server_t *server = NULL;
	for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
	{
		XChangeProperty(server->ctx->dpy, server->ctx->root, server->ctx->atoms.gamescopeLimiterFeedback, XA_CARDINAL, 32, PropModeReplace,
			(unsigned char *)&uLimiterFeedback, 1 );

		if (server->ctx.get() == root_ctx)
		{
			if (needs_flush)
				*needs_flush = true;
		}
		else
		{
			XFlush(server->ctx->dpy);
		}
	}
}

void update_mode_atoms(xwayland_ctx_t *root_ctx, bool* needs_flush = nullptr)
{
	if (needs_flush)
		*needs_flush = true;

	if ( GetBackend()->GetCurrentConnector() && GetBackend()->GetCurrentConnector()->GetScreenType() == gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL )
	{
		XDeleteProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeDisplayModeListExternal);

		uint32_t zero = 0;
		XChangeProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeDisplayIsExternal, XA_CARDINAL, 32, PropModeReplace,
			(unsigned char *)&zero, 1 );
		return;
	}

	if ( !GetBackend()->GetCurrentConnector() )
		return;

	auto connectorModes = GetBackend()->GetCurrentConnector()->GetModes();

	char modes[4096] = "";
	int remaining_size = sizeof(modes) - 1;
	int len = 0;
	for (int i = 0; remaining_size > 0 && i < (int)connectorModes.size(); i++)
	{
		const auto& mode = connectorModes[i];
		int mode_len = snprintf(&modes[len], remaining_size, "%s%dx%d@%d",
			i == 0 ? "" : " ",
			int(mode.uWidth), int(mode.uHeight), int(mode.uRefresh));
		len += mode_len;
		remaining_size -= mode_len;
	}
	XChangeProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeDisplayModeListExternal, XA_STRING, 8, PropModeReplace,
		(unsigned char *)modes, strlen(modes) + 1 );
	
	uint32_t one = 1;
	XChangeProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeDisplayIsExternal, XA_CARDINAL, 32, PropModeReplace,
		(unsigned char *)&one, 1 );
}

extern int g_nPreferredOutputWidth;
extern int g_nPreferredOutputHeight;

static bool g_bWasFSRActive = false;

bool g_bAppWantsHDRCached = false;

void steamcompmgr_check_xdg(bool vblank, uint64_t vblank_idx)
{
	if (wlserver_xdg_dirty())
	{
		for ( auto &iter : g_VirtualConnectorFocuses )
		{
			global_focus_t *pFocus = &iter.second;
			if (pFocus->focusWindow && pFocus->focusWindow->type == steamcompmgr_win_type_t::XDG)
				pFocus->focusWindow = nullptr;
			if (pFocus->inputFocusWindow && pFocus->inputFocusWindow->type == steamcompmgr_win_type_t::XDG)
				pFocus->inputFocusWindow = nullptr;
			if (pFocus->overlayWindow && pFocus->overlayWindow->type == steamcompmgr_win_type_t::XDG)
				pFocus->overlayWindow = nullptr;
			if (pFocus->externalOverlayWindow && pFocus->externalOverlayWindow->type == steamcompmgr_win_type_t::XDG)
				pFocus->externalOverlayWindow = nullptr;
			std::erase_if(pFocus->extraExternalOverlayWindows, [](steamcompmgr_win_t *w) { return w->type == steamcompmgr_win_type_t::XDG; });
			if (pFocus->notificationWindow && pFocus->notificationWindow->type == steamcompmgr_win_type_t::XDG)
				pFocus->notificationWindow = nullptr;
			if (pFocus->overrideWindow && pFocus->overrideWindow->type == steamcompmgr_win_type_t::XDG)
				pFocus->overrideWindow = nullptr;
			std::erase_if(pFocus->overrideUnderlayWindows, [](steamcompmgr_win_t *w) { return w->type == steamcompmgr_win_type_t::XDG; });
			if (pFocus->fadeWindow && pFocus->fadeWindow->type == steamcompmgr_win_type_t::XDG)
				pFocus->fadeWindow = nullptr;
			if (pFocus->keyboardFocusWindow && pFocus->keyboardFocusWindow->type == steamcompmgr_win_type_t::XDG)
				pFocus->keyboardFocusWindow = nullptr;
		}
#if HAVE_PIPEWIRE
		if (s_PipewireFocus.focusWindow && s_PipewireFocus.focusWindow->type == steamcompmgr_win_type_t::XDG)
			s_PipewireFocus.focusWindow = nullptr;
#endif
		g_steamcompmgr_xdg_wins = wlserver_get_xdg_shell_windows();
		MakeFocusDirty();
	}

	check_new_non_toplevel_res();
	check_new_xdg_res();

	handle_done_commits_xdg( vblank, vblank_idx );
}

void update_edid_prop()
{
	const char *filename = gamescope::GetPatchedEdidPath();
	if (!filename)
		return;

	// Headless: present the virtual screen's identity, not the last display's.
	if (GetBackend()->GetCurrentConnector() && GetBackend()->GetCurrentConnector()->IsHeadless())
	{
		const char *pszVirtualEdid = gamescope::EnsureVirtualEdid();
		if (pszVirtualEdid)
			filename = pszVirtualEdid;
	}

	gamescope_xwayland_server_t *server = NULL;
	for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
	{
		XTextProperty text_property =
		{
			.value = (unsigned char *)filename,
			.encoding = server->ctx->atoms.utf8StringAtom,
			.format = 8,
			.nitems = strlen(filename),
		};

		XSetTextProperty( server->ctx->dpy, server->ctx->root, &text_property, server->ctx->atoms.gamescopeDisplayEdidPath );
	}
}

extern bool g_bLaunchMangoapp;

static bool mangoapp_per_connector()
{
	return g_bLaunchMangoapp && GetBackend()->UsesVirtualConnectors() && cv_mangoapp_per_connector;
}

extern void ShutdownGamescope();

gamescope::ConVar<bool> cv_shutdown_on_primary_child_death( "shutdown_on_primary_child_death", true, "Should gamescope shutdown when the primary application launched in it was shut down?" );
static LogScope s_LaunchLogScope( "launch" );

static std::vector<uint32_t> s_uRelativeMouseFilteredAppids;

// Games that hide the cursor and constrain the pointer like a relative mouse
// game, but still want absolute mouse input.
static constexpr uint32_t k_uRelativeMouseFilterDefaultAppids[] =
{
	8400,   // Geometry Wars: Retro Evolved
	741140, // Baldr Sky
};

static std::string RelativeMouseFilterDefaults()
{
	std::string sAppIds;
	for ( uint32_t uAppId : k_uRelativeMouseFilterDefaultAppids )
	{
		if ( !sAppIds.empty() )
			sAppIds += ",";
		sAppIds += std::to_string( uAppId );
	}
	return sAppIds;
}

static gamescope::ConVar<std::string> cv_mouse_relative_filter_appids( "mouse_relative_filter_appids",
RelativeMouseFilterDefaults(),
"Comma separated appids to filter out using relative mouse mode for.",
[]( gamescope::ConVar<std::string> &cvar )
{
	std::vector<std::string_view> sFilterAppids = gamescope::Split( cvar, "," );
	std::vector<uint32_t> uFilterAppids;
	uFilterAppids.reserve( sFilterAppids.size() );
	for ( auto &sFilterAppid : sFilterAppids )
	{
		std::optional<uint32_t> ouFilterAppid = gamescope::Parse<uint32_t>( sFilterAppid );
		uFilterAppids.push_back( *ouFilterAppid );
	}

	s_uRelativeMouseFilteredAppids = std::move( uFilterAppids );
}, true);

void LaunchNestedChildren( char **ppPrimaryChildArgv )
{
	// We could just run this inside the child process,
	// but we might as well just run it here at this point.
	// and affect all future child processes.
	{
		// We draw the overlay ourselves when we present with a swapchain, otherwise the game does.
		if ( !gamescope::Process::RestoreSteamOverlayPreload() && GetBackend()->UsesVulkanSwapchain() )
			gamescope::Process::RemoveSteamOverlayFromPreload();

		unsetenv( "ENABLE_VKBASALT" );
		// Enable Gamescope WSI by default for nested.
		setenv( "ENABLE_GAMESCOPE_WSI", "1", 0 );

		// Unset this to avoid it leaking to Proton apps, etc.
		unsetenv( "SDL_VIDEODRIVER" );
		// SDL3...
		unsetenv( "SDL_VIDEO_DRIVER" );
	}

	// Gamescope itself does not set itself as a subreaper anymore.
	// It launches direct children that do, and manage that they kill themselves
	// when Gamescope dies.
	// This allows us to launch stuff alongside Gamescope if we ever wanted -- rather
	// than being under it. (eg. if we wanted a drm janitor or something.)

	if ( ppPrimaryChildArgv && *ppPrimaryChildArgv )
	{
		pid_t nPrimaryChildPid = gamescope::Process::SpawnProcessInWatchdog( ppPrimaryChildArgv, false );

		std::thread waitThread([ nPrimaryChildPid ]()
		{
			pthread_setname_np( pthread_self(), "gamescope-wait" );

			gamescope::Process::WaitForChild( nPrimaryChildPid );
			s_LaunchLogScope.infof( "Primary child shut down!" );

			if ( cv_shutdown_on_primary_child_death )
				ShutdownGamescope();
		});
		waitThread.detach();
	}

	if ( g_bLaunchMangoapp && !mangoapp_per_connector() )
	{
		char *ppMangoappArgv[] = { (char *)"mangoapp", NULL };
		// The Steam overlay would latch onto mangoapp's own swapchain as if it were the game.
		gamescope::Process::SpawnProcessInWatchdog( ppMangoappArgv, true, gamescope::Process::RemoveSteamOverlayFromPreload );
	}
}

static gamescope::CTimerFunction g_FPSLimitVRRTimer{ []
{
	g_FPSLimitVRRTimer.DisarmTimer();
}};

struct MangoappInstance_t
{
	uint32_t uMsgType = 0;
	pid_t nReaperPid = -1;
	uint64_t ulUnwantedSinceNs = 0;
};

gamescope::ConVar<int> cv_mangoapp_teardown_grace_ms{ "mangoapp_teardown_grace_ms", 10000, "Keep a per-connector mangoapp this long after it stops being wanted" };

// Key -> spawned mangoapp. Steamcompmgr thread only.
static std::unordered_map<gamescope::VirtualConnectorKey_t, MangoappInstance_t> s_MangoappInstances;
static uint32_t s_uNextMangoappMsgType = k_uMangoappFirstConnectorMsgType;
// Msg type -> last base plane commit id and when it landed, for the visible frametime.
static std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>> s_LastBasePlanes;

static uint32_t mangoapp_msg_type_for_key( gamescope::VirtualConnectorKey_t ulKey )
{
	auto iter = s_MangoappInstances.find( ulKey );
	return iter != s_MangoappInstances.end() ? iter->second.uMsgType : 0;
}

// Steam toggles the overlay by rewriting MANGOHUD_CONFIGFILE, a hidden instance still costs a GL context and a swapchain.
static std::filesystem::path s_MangoappConfigPath;
static bool s_bMangoappConfigVisible = true;
// mangohudctl can show or hide without touching the file, until the next reload.
static std::optional<bool> s_obMangoappControlVisible;
// A mangohudctl logging session, mangoapp logs hidden and a reload stops it.
static bool s_bMangoappLogging = false;
static std::unique_ptr<gamescope::CFunctionWaitable> s_pMangoappConfigWaitable;

static void ReadMangoappConfig()
{
	std::string sConfig;
	if ( !s_MangoappConfigPath.empty() )
	{
		std::ifstream file( s_MangoappConfigPath );
		// Steam may be between a delete and a rewrite, keep what we had.
		if ( !file )
			return;
		sConfig.assign( std::istreambuf_iterator<char>( file ), std::istreambuf_iterator<char>() );
	}

	const char *pszEnvConfig = getenv( "MANGOHUD_CONFIG" );
	bool bVisible = mangoapp_config_visible( sConfig, pszEnvConfig ? pszEnvConfig : "" );
	if ( bVisible != s_bMangoappConfigVisible )
		xwm_log.infof( "mangoapp config now %s the overlay", bVisible ? "shows" : "hides" );
	s_bMangoappConfigVisible = bVisible;
	// A reload puts every instance back on the file's state and stops its logging.
	s_obMangoappControlVisible.reset();
	s_bMangoappLogging = false;
}

static void WatchMangoappConfig()
{
	// Not the convar, the watch has to outlive a runtime flip of it.
	if ( !g_bLaunchMangoapp || !GetBackend()->UsesVirtualConnectors() || !steamMode )
		return;

	const char *pszConfigPath = getenv( "MANGOHUD_CONFIGFILE" );
	if ( pszConfigPath && *pszConfigPath )
		s_MangoappConfigPath = pszConfigPath;
	ReadMangoappConfig();

	if ( s_MangoappConfigPath.empty() )
		return;

	int nFD = inotify_init1( IN_NONBLOCK | IN_CLOEXEC );
	if ( nFD < 0 )
	{
		xwm_log.errorf_errno( "inotify_init1 failed, mangoapp visibility will not follow the config" );
		return;
	}

	// The directory, so a rewrite by rename is seen, without IN_MODIFY so a half-written file is not.
	std::filesystem::path dir = s_MangoappConfigPath.parent_path();
	if ( dir.empty() )
		dir = ".";
	if ( inotify_add_watch( nFD, dir.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE ) < 0 )
	{
		xwm_log.errorf_errno( "Failed to watch %s", dir.c_str() );
		close( nFD );
		return;
	}

	s_pMangoappConfigWaitable = std::make_unique<gamescope::CFunctionWaitable>( nFD, [ nFD ]()
	{
		alignas( struct inotify_event ) char buf[ 4096 ];
		bool bChanged = false;
		for (;;)
		{
			ssize_t nRead = read( nFD, buf, sizeof( buf ) );
			if ( nRead <= 0 )
				break;
			for ( ssize_t nOffset = 0; nOffset < nRead; )
			{
				const struct inotify_event *pEvent = reinterpret_cast<const struct inotify_event *>( buf + nOffset );
				// An overflow may have eaten ours, a re-read is cheap.
				if ( pEvent->mask & IN_Q_OVERFLOW )
					bChanged = true;
				else if ( pEvent->len && s_MangoappConfigPath.filename().native() == pEvent->name )
					bChanged = true;
				nOffset += sizeof( *pEvent ) + pEvent->len;
			}
		}
		if ( bChanged )
			ReadMangoappConfig();
	});
	g_SteamCompMgrWaiter.AddWaitable( s_pMangoappConfigWaitable.get() );
}

static bool mangoapp_overlay_visible()
{
	return s_obMangoappControlVisible.value_or( s_bMangoappConfigVisible );
}

// Only where Steam drives the overlay. Elsewhere mangoapp's own keybinds are how it comes back, and they need it running.
static bool mangoapp_instances_wanted()
{
	if ( !steamMode )
		return true;

	// Hidden, a logging instance still has work to do.
	return mangoapp_overlay_visible() || s_bMangoappLogging;
}

static void UpdateMangoappInstances()
{
	if ( !mangoapp_per_connector() )
		return;

	const bool bWanted = mangoapp_instances_wanted();

	static bool s_bLoggedSpawnFail = false;
	for ( const auto &iter : g_VirtualConnectorFocuses )
	{
		// Steam draws its own overlays, an instance here would have nowhere to appear.
		if ( gamescope::VirtualConnectorKeyIsSteam( iter.first ) )
			continue;

		// Nothing to overlay yet. Key 0 under PerAppId never gets a window at all.
		if ( !iter.second.focusWindow )
			continue;

		if ( !bWanted || s_MangoappInstances.contains( iter.first ) )
			continue;

		// The control type is the stream type plus one, so types go in pairs.
		uint32_t uMsgType = s_uNextMangoappMsgType;

		// A previous run may have left messages on these types.
		mangoapp_drop_stream( uMsgType );

		char *ppMangoappArgv[] = { (char *)"mangoapp", NULL };
		pid_t nPid = gamescope::Process::SpawnProcessInWatchdog( ppMangoappArgv, true, [ uMsgType ]()
		{
			gamescope::Process::RemoveSteamOverlayFromPreload();
			char szMsgType[ 16 ];
			snprintf( szMsgType, sizeof( szMsgType ), "%u", uMsgType );
			setenv( "MANGOAPP_MSG_TYPE", szMsgType, 1 );
		});
		if ( nPid < 0 )
		{
			// The key stays unmapped and the types unclaimed, so the next pass tries again.
			if ( !s_bLoggedSpawnFail )
				s_LaunchLogScope.errorf( "Failed to spawn mangoapp for virtual connector key 0x%" PRIx64, iter.first );
			s_bLoggedSpawnFail = true;
			continue;
		}
		s_bLoggedSpawnFail = false;

		s_uNextMangoappMsgType += 2;
		s_MangoappInstances[ iter.first ] = MangoappInstance_t{ .uMsgType = uMsgType, .nReaperPid = nPid };

		// The new instance starts on the file, so hand it what mangohudctl asked since.
		uint8_t uNoDisplay = 0;
		if ( mangoapp_overlay_visible() != s_bMangoappConfigVisible )
			uNoDisplay = mangoapp_overlay_visible() ? 2 : 1;
		if ( uNoDisplay || s_bMangoappLogging )
			mangoapp_post_control( uMsgType, uNoDisplay, s_bMangoappLogging );
	}

	const uint64_t ulNow = get_time_in_nanos();
	for ( auto iter = s_MangoappInstances.begin(); iter != s_MangoappInstances.end(); )
	{
		const bool bGone = !g_VirtualConnectorFocuses.contains( iter->first );
		if ( !bGone )
		{
			// A stopped logging session is still writing its files, and a quick flip back is free.
			if ( bWanted )
				iter->second.ulUnwantedSinceNs = 0;
			else if ( !iter->second.ulUnwantedSinceNs )
				iter->second.ulUnwantedSinceNs = ulNow;
		}
		const uint64_t ulGraceNs = uint64_t( std::max( 0, int( cv_mangoapp_teardown_grace_ms ) ) ) * 1'000'000ul;
		const bool bExpired = iter->second.ulUnwantedSinceNs && ulNow - iter->second.ulUnwantedSinceNs >= ulGraceNs;

		if ( bGone || bExpired )
		{
			pid_t nReaperPid = iter->second.nReaperPid;
			gamescope::Process::KillProcess( nReaperPid, SIGTERM );
			std::thread reapThread([ nReaperPid ]()
			{
				pthread_setname_np( pthread_self(), "gamescope-reap" );
				gamescope::Process::WaitForChild( nReaperPid );
			});
			reapThread.detach();

			// Nothing drains this type once its instance is gone.
			mangoapp_drop_stream( iter->second.uMsgType );
			s_LastBasePlanes.erase( iter->second.uMsgType );
			iter = s_MangoappInstances.erase( iter );
		}
		else
		{
			++iter;
		}
	}
}

// mangoapp_update also runs on the image waiter thread, so publish plain
// globals here rather than have it walk the focus.
static void publish_mangoapp_snapshot()
{
	global_focus_t *pFocus = GetCurrentFocus();
	if ( !pFocus )
		return;

	g_eActiveUpscaler = pFocus->eActiveUpscaler;
	g_eWantedUpscaler = g_wantedUpscaleFilter;
	g_nActiveUpscaleSharpness = pFocus->nUpscaleSharpness;
	focusWindow_pid = pFocus->nFocusWindowPid;
	focusWindow_engine = pFocus->pFocusWindowEngine;
	g_uCurrentBasePlaneCommitID = pFocus->ulBasePlaneCommitID;
	g_uCurrentBasePlaneAppID = pFocus->uBasePlaneAppID;
	g_bCurrentBasePlaneIsFifo = pFocus->bBasePlaneIsFifo;
}

static void publish_mangoapp_connector_snapshots()
{
	if ( !GetBackend()->UsesVirtualConnectors() )
		return;

	std::unordered_map<uint32_t, MangoappSnapshot_t> snapshots;
	for ( auto &iter : g_VirtualConnectorFocuses )
	{
		uint32_t uMsgType = mangoapp_msg_type_for_key( iter.first );
		if ( !uMsgType )
			continue;

		// The output fields are global, no connector exposes a mode of its own.
		global_focus_t *pFocus = &iter.second;
		snapshots[ uMsgType ] = MangoappSnapshot_t
		{
			.nPid = pFocus->nFocusWindowPid,
			.eActiveUpscaler = pFocus->eActiveUpscaler,
			.eWantedUpscaler = g_wantedUpscaleFilter,
			.uFSRSharpness = (uint8_t) pFocus->nUpscaleSharpness,
			.pEngineName = pFocus->pFocusWindowEngine,
			.bSteamFocused = window_is_steam( pFocus->inputFocusWindow ),
			.bAppWantsHDR = g_bAppWantsHDRCached,
			.uOutputWidth = g_nOutputWidth,
			.uOutputHeight = g_nOutputHeight,
			.nOutputRefreshmHz = g_nOutputRefresh,
		};
	}
	mangoapp_set_connector_snapshots( std::move( snapshots ) );

	// mangoapp only repaints on a visible frametime, which no flip path sends here.
	uint64_t ulNow = get_time_in_nanos();
	for ( auto &iter : g_VirtualConnectorFocuses )
	{
		uint32_t uMsgType = iter.second.externalOverlayWindow ? iter.second.externalOverlayWindow->uMangoappMsgType : 0;
		// The window of a torn-down instance lingers a few frames, its type is gone.
		if ( !uMsgType || uMsgType != mangoapp_msg_type_for_key( iter.first ) )
			continue;

		auto &lastBasePlane = s_LastBasePlanes[ uMsgType ];
		if ( lastBasePlane.first == iter.second.ulBasePlaneCommitID )
			continue;

		if ( lastBasePlane.second && ulNow > lastBasePlane.second )
			mangoapp_update( ulNow - lastBasePlane.second, uint64_t(~0ull), uint64_t(~0ull), uMsgType );
		lastBasePlane = { iter.second.ulBasePlaneCommitID, ulNow };
	}
}

// mangohudctl posts one control message for every instance to act on.
static void relay_mangoapp_control()
{
	if ( !mangoapp_per_connector() )
		return;

	// Every spawned instance, one still starting finds the message when it reads.
	std::vector<uint32_t> msgTypes;
	msgTypes.reserve( s_MangoappInstances.size() );
	for ( const auto &iter : s_MangoappInstances )
		msgTypes.push_back( iter.second.uMsgType );

	// Sends that did not fit go out whether or not the drain below runs, an untagged reader waits on them too.
	static bool s_bLoggedHeldBack = false;
	uint32_t uHeldBack = mangoapp_flush_control( msgTypes );
	if ( uHeldBack && !s_bLoggedHeldBack )
		xwm_log.warnf( "Holding back %u mangoapp control message(s), the queue is full", uHeldBack );
	s_bLoggedHeldBack = uHeldBack != 0;
	if ( uHeldBack )
		return;

	// An untagged mangoapp reads the control type itself, so leave the queue alone.
	if ( has_legacy_mangoapp_reader() )
		return;

	// One tag is enough to know these instances read a control type at all. A hidden one is unmapped, so look at every window.
	bool bAnyTagged = false;
	gamescope_xwayland_server_t *server = NULL;
	for (size_t i = 0; !bAnyTagged && (server = wlserver_get_xwayland_server(i)); i++)
	{
		for ( steamcompmgr_win_t *w = server->ctx->list; w; w = w->xwayland().next )
		{
			if ( w->uMangoappMsgType )
			{
				bAnyTagged = true;
				break;
			}
		}
	}
	// With no instance there is nothing to mistake, and a show has to be seen to spawn one.
	if ( !bAnyTagged && !s_MangoappInstances.empty() )
		return;

	// Drained messages are folded even when their fan-out is held back, they are off the shared type now.
	MangoappControlRelay_t relay = mangoapp_relay_control( msgTypes );
	if ( relay.uHeldBack && !s_bLoggedHeldBack )
		xwm_log.warnf( "Holding back %u mangoapp control message(s), the queue is full", relay.uHeldBack );
	s_bLoggedHeldBack = relay.uHeldBack != 0;

	// Same order mangoapp applies them, the reload first and then no_display on top.
	if ( relay.bReloadConfig )
		ReadMangoappConfig();
	if ( relay.obHide )
		s_obMangoappControlVisible = !*relay.obHide;
	else if ( relay.bToggle )
		s_obMangoappControlVisible = !mangoapp_overlay_visible();
	if ( relay.obLogging )
		s_bMangoappLogging = *relay.obLogging;
	else if ( relay.bToggleLogging )
		s_bMangoappLogging = !s_bMangoappLogging;
}

void
steamcompmgr_main(int argc, char **argv)
{
	int	readyPipeFD = -1;

	// Reset getopt() state
	optind = 1;

	int o;
	int opt_index = -1;
	bool bForceWindowsFullscreen = false;
	while ((o = getopt_long(argc, argv, gamescope_optstring, gamescope_options, &opt_index)) != -1)
	{
		const char *opt_name;
		switch (o) {
			case 'R':
				readyPipeFD = open( optarg, O_WRONLY | O_CLOEXEC );
				break;
			case 'T':
				statsThreadPath = optarg;
				{
					statsThreadRun = true;
					std::thread statsThreads( statsThreadMain );
					statsThreads.detach();
				}
				break;
			case 'C':
				cursorHideTime = uint64_t( atoi( optarg ) ) * 1'000'000ul;
				break;
			case 'v':
				drawDebugInfo = true;
				break;
			case 'c':
				cv_composite_force = true;
				break;
			case 'x':
				useXRes = false;
				break;
			case 0: // long options without a short option
				opt_name = gamescope_options[opt_index].name;
				if (strcmp(opt_name, "debug-focus") == 0) {
					debugFocus = true;
				} else if (strcmp(opt_name, "synchronous-x11") == 0) {
					synchronize = true;
				} else if (strcmp(opt_name, "debug-events") == 0) {
					debugEvents = true;
				} else if (strcmp(opt_name, "cursor") == 0) {
					g_customCursorPath = optarg;
				} else if (strcmp(opt_name, "cursor-hotspot") == 0) {
					sscanf(optarg, "%d,%d", &g_customCursorHotspotX, &g_customCursorHotspotY);
				} else if (strcmp(opt_name, "fade-out-duration") == 0) {
					g_FadeOutDuration = atoi(optarg);
				} else if (strcmp(opt_name, "force-windows-fullscreen") == 0) {
					bForceWindowsFullscreen = true;
				} else if (strcmp(opt_name, "hdr-enabled") == 0 || strcmp(opt_name, "hdr-enable") == 0) {
					cv_hdr_enabled = true;
				} else if (strcmp(opt_name, "hdr-debug-force-support") == 0) {
					g_bForceHDRSupportDebug = true;
 				} else if (strcmp(opt_name, "hdr-debug-force-output") == 0) {
					g_bForceHDR10OutputDebug = true;
				} else if (strcmp(opt_name, "hdr-itm-enabled") == 0 || strcmp(opt_name, "hdr-itm-enable") == 0) {
					g_bHDRItmEnable = true;
				} else if (strcmp(opt_name, "sdr-gamut-wideness") == 0) {
					g_ColorMgmt.pending.sdrGamutWideness = atof(optarg);
				} else if (strcmp(opt_name, "hdr-sdr-content-nits") == 0) {
					g_ColorMgmt.pending.flSDROnHDRBrightness = atof(optarg);
				} else if (strcmp(opt_name, "hdr-itm-sdr-nits") == 0) {
					g_flHDRItmSdrNits = atof(optarg);
				} else if (strcmp(opt_name, "hdr-itm-target-nits") == 0) {
					g_flHDRItmTargetNits = atof(optarg);
				} else if (strcmp(opt_name, "framerate-limit") == 0) {
					g_nSteamCompMgrBaseTargetFPS = g_nSteamCompMgrTargetFPS = atoi(optarg);
				} else if (strcmp(opt_name, "reshade-effect") == 0) {
					g_reshade_effect = optarg;
				} else if (strcmp(opt_name, "reshade-technique-idx") == 0) {
					g_reshade_technique_idx = atoi(optarg);
				} else if (strcmp(opt_name, "mura-map") == 0) {
					set_mura_overlay(optarg);
				}
				break;
			case '?':
				assert(false); // unreachable
		}
	}

	int subCommandArg = -1;
	if ( optind < argc )
	{
		subCommandArg = optind;
	}

	const char *pchEnableVkBasalt = getenv( "ENABLE_VKBASALT" );
	if ( pchEnableVkBasalt != nullptr && pchEnableVkBasalt[0] == '1' )
	{
		cv_composite_force = true;
	}

	// Enable color mgmt by default.
	g_ColorMgmt.pending.enabled = true;

	currentOutputWidth = g_nPreferredOutputWidth;
	currentOutputHeight = g_nPreferredOutputHeight;

	init_runtime_info();

	std::unique_lock<std::mutex> xwayland_server_guard(g_SteamCompMgrXWaylandServerMutex);

	// Initialize any xwayland ctxs we have
	{
		gamescope_xwayland_server_t *server = NULL;
		for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
			init_xwayland_ctx(i, server);
	}

	gamescope_xwayland_server_t *root_server = wlserver_get_xwayland_server(0);
	xwayland_ctx_t *root_ctx = root_server->ctx.get();

	gamesRunningCount = get_prop(root_ctx, root_ctx->root, root_ctx->atoms.gamesRunningAtom, 0);
	overscanScaleRatio = get_prop(root_ctx, root_ctx->root, root_ctx->atoms.screenScaleAtom, 0xFFFFFFFF) / (double)0xFFFFFFFF;
	zoomScaleRatio = get_prop(root_ctx, root_ctx->root, root_ctx->atoms.screenZoomAtom, 0xFFFF) / (double)0xFFFF;

	globalScaleRatio = overscanScaleRatio * zoomScaleRatio;

	static constexpr uint64_t k_unSingleOutputVirtualConnectorKey = 0;
	g_VirtualConnectorFocuses[ k_unSingleOutputVirtualConnectorKey ] = global_focus_t
	{
		.ulVirtualFocusKey = k_unSingleOutputVirtualConnectorKey,
		.pVirtualConnector = GetBackend()->UsesVirtualConnectors() ? GetBackend()->CreateVirtualConnector( k_unSingleOutputVirtualConnectorKey ) : nullptr,
	};

	for ( auto &iter : g_VirtualConnectorFocuses )
	{
		global_focus_t *pFocus = &iter.second;
		if ( pFocus->IsDirty() )
			determine_and_apply_focus( pFocus );
	}

	if ( readyPipeFD != -1 )
	{
		dprintf( readyPipeFD, "%s %s\n", root_ctx->xwayland_server->get_nested_display_name(), wlserver_get_wl_display_name() );
		close( readyPipeFD );
		readyPipeFD = -1;
	}

	g_SteamCompMgrWaiter.AddWaitable( &GetVBlankTimer() );
	g_SteamCompMgrWaiter.AddWaitable( &g_FPSLimitVRRTimer );
	g_SteamCompMgrWaiter.AddWaitable( &g_PendingReactivateTimer );
	GetVBlankTimer().ArmNextVBlank( true );
	WatchMangoappConfig();

	if ( g_BacklightWatcher.Init() )
		g_SteamCompMgrWaiter.AddWaitable( &g_BacklightWatcher, EPOLLPRI );

	{
		gamescope_xwayland_server_t *pServer = NULL;
		for (size_t i = 0; (pServer = wlserver_get_xwayland_server(i)); i++)
		{
			xwayland_ctx_t *pXWaylandCtx = pServer->ctx.get();
			g_SteamCompMgrWaiter.AddWaitable( pXWaylandCtx );

			pServer->ctx->force_windows_fullscreen = bForceWindowsFullscreen;
		}
	}

	update_vrr_atoms(root_ctx, true);
	update_limiter_atoms(root_ctx, true);
	update_mode_atoms(root_ctx);
	XFlush(root_ctx->dpy);

	if ( !GetBackend()->PostInit() )
		return;

	if ( g_pVROverlayKey )
	{
		set_string_prop( root_ctx, root_ctx->atoms.gamescopeMainSteamVROverlay, *g_pVROverlayKey );
	}

	update_edid_prop();

	update_screenshot_color_mgmt();

	LaunchNestedChildren( subCommandArg >= 0 ? &argv[ subCommandArg ] : nullptr );

	// Transpose to get this 3x3 matrix into the right state for applying as a 3x4
	// on DRM + the Vulkan side.
	// ie. color.rgb = color.rgba * u_ctm[offsetLayerIdx];
	s_scRGB709To2020Matrix = GetBackend()->CreateBackendBlob( glm::mat3x4( glm::transpose( k_2020_from_709 ) ) );

	FILE *sysfs_caps = fopen("/sys/fs/cgroup/dmem.capacity", "r");
	if (sysfs_caps != nullptr) {
		char *line = NULL;
		size_t size = 0;
		while (getline(&line, &size, sysfs_caps) >= 0) {
			char *capacity = strstr(line, " ");
			if (capacity)
				++capacity;
			else
				continue;
			uint64_t vramSize = strtoull(capacity, NULL, 10);
			std::string idString = std::string(line, (capacity - 1) - line);
			g_vramCapacities.emplace(idString, vramSize);
		}
	}

	for (;;)
	{
		{
			gamescope_xwayland_server_t *server = NULL;
			for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
			{
				assert(server->ctx);
				if (server->ctx->HasQueuedEvents())
					server->ctx->Dispatch();
			}
		}

		g_SteamCompMgrWaiter.PollEvents();

		apply_wayland_selection();

		bool vblank = false;
		if ( std::optional<gamescope::VBlankTime> pendingVBlank = GetVBlankTimer().ProcessVBlank() )
		{
			g_SteamCompMgrVBlankTime = *pendingVBlank;
			vblank = true;
		}

		if ( g_bRun == false )
		{
			break;
		}

		// If this is from the timer or not.
		// Consider this to also be "is this vblank, the fastest refresh cycle after our last commit?"
		// as a question.
		const bool bIsVBlankFromTimer = vblank;

		// We can always vblank if VRR.
		const bool bVRR = GetBackend()->GetCurrentConnector() && GetBackend()->GetCurrentConnector()->IsVRRActive();

		// Timer vblanks are scheduled with the same lead as the ready check,
		// so they always count as flip-ready.
		bool bVRRCanFlip = bVRR;
		if ( bVRRCanFlip && cv_adaptive_sync_uncapped && !bIsVBlankFromTimer )
			bVRRCanFlip = GetVBlankTimer().IsVRRFlipReady();

		if ( bVRR )
			vblank = vblank || bVRRCanFlip;

		bool flush_root = false;

		if ( inputCounter != lastPublishedInputCounter )
		{
			XChangeProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeInputCounterAtom, XA_CARDINAL, 32, PropModeReplace,
							 (unsigned char *)&inputCounter, 1 );

			lastPublishedInputCounter = inputCounter;
			flush_root = true;
		}

		if ( const bool bFSRActive = g_eActiveUpscaler == GamescopeUpscaleFilter::FSR; bFSRActive != g_bWasFSRActive )
		{
			uint32_t active = bFSRActive ? 1 : 0;
			XChangeProperty( root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeFSRFeedback, XA_CARDINAL, 32, PropModeReplace,
					(unsigned char *)&active, 1 );

			g_bWasFSRActive = bFSRActive;
			flush_root = true;
		}

		bool bBackendJustInitted = GetBackend()->NewlyInitted();

		static gamescope::VirtualConnectorStrategy s_eLastVirtualConnectorStrategy = gamescope::cv_backend_virtual_connector_strategy;
		gamescope::VirtualConnectorStrategy eVirtualConnectorStrategy = gamescope::cv_backend_virtual_connector_strategy;

		if ( eVirtualConnectorStrategy != s_eLastVirtualConnectorStrategy || bBackendJustInitted )
		{
			// If our virtual connector strategy changes, clear out our virtual connector
			// global focuses.
			g_VirtualConnectorFocuses.clear();
			s_eLastVirtualConnectorStrategy = eVirtualConnectorStrategy;

			xwm_log.infof( "Late init of virtual connector stuff." );

			// misyl: Make the virtual connector up-front if we are in a single-output mode.
			// So we don't delay in getting display/output info to the game
			static constexpr uint64_t k_unSingleOutputVirtualConnectorKey = 0;

			g_VirtualConnectorFocuses[ k_unSingleOutputVirtualConnectorKey ] = global_focus_t
			{
				.ulVirtualFocusKey = k_unSingleOutputVirtualConnectorKey,
				.pVirtualConnector = GetBackend()->UsesVirtualConnectors() ? GetBackend()->CreateVirtualConnector( k_unSingleOutputVirtualConnectorKey ) : nullptr,
			};

			hasRepaint = true;
		}

#if 0
		bool bDirtyFocuses = false;
		for ( auto &iter : g_VirtualConnectorFocuses )
		{
			global_focus_t *pFocus = &iter.second;
			if ( pFocus->IsDirty() )
			{
				bDirtyFocuses = true;
				break;
			}
		}
#endif

		std::vector<gamescope::VirtualConnectorKey_t> keysToClose;
		{
			std::unique_lock lock{ s_KeysToCloseMutex };
			keysToClose = std::move( s_KeysToClose );
			s_KeysToClose.clear();
		}

		// XXX: Need to look into why this doesn't work.
		//	if ( bDirtyFocuses )
		{
			// TODO(misyl): Improve this situation, it's kind of a mess.
			// We could/should make this event driven rather than solving
			// per-frame.

			if ( !gamescope::VirtualConnectorIsSingleOutput() )
			{
				std::vector<gamescope::VirtualConnectorKey_t> newKeys;

				auto focusWindows = GetGlobalPossibleFocusWindows();
				for ( steamcompmgr_win_t *pWindow : focusWindows )
				{
					// Exclude windows that are useless (1x1), or override redirect windows
					if ( win_is_useless( pWindow ) ||
						( pWindow->type == steamcompmgr_win_type_t::XWAYLAND && pWindow->xwayland().a.override_redirect &&
						 !pWindow->isSteamLegacyBigPicture ) ) // bootstrapper is override redirect :(
					{
						continue;
					}

					gamescope::VirtualConnectorKey_t ulKey = pWindow->GetVirtualConnectorKey( eVirtualConnectorStrategy );

					if ( gamescope::Algorithm::Contains( keysToClose, ulKey ) )
					{
						if ( pWindow->type == steamcompmgr_win_type_t::XWAYLAND )
						{
							XEvent event = {0};
							event.xclient.type = ClientMessage;
							event.xclient.window = pWindow->xwayland().id;
							event.xclient.message_type = pWindow->xwayland().ctx->atoms.wm_protocols;
							event.xclient.format = 32;
							event.xclient.data.l[0] = pWindow->xwayland().ctx->atoms.wm_delete_window;
							event.xclient.data.l[1] = CurrentTime;

							XSendEvent(pWindow->xwayland().ctx->dpy, pWindow->xwayland().id, False, NoEventMask, &event);
						}
						else
						{
							xwm_log.errorf( "Closing Wayland windows not supported yet." );
						}
					}

					if ( !gamescope::Algorithm::Contains( newKeys, ulKey ) )
						newKeys.emplace_back( ulKey );
				}
				std::sort( newKeys.begin(), newKeys.end() );

				std::vector<gamescope::VirtualConnectorKey_t> oldKeys;
				for ( const auto &iter : g_VirtualConnectorFocuses )
					oldKeys.emplace_back( iter.first );
				std::sort( oldKeys.begin(), oldKeys.end() );

				std::vector<gamescope::VirtualConnectorKey_t> diffKeys;

				std::set_symmetric_difference(oldKeys.begin(), oldKeys.end(),
									newKeys.begin(), newKeys.end(),
									std::back_inserter(diffKeys),
									[](auto& a, auto& b) { return a < b; });

				for ( gamescope::VirtualConnectorKey_t ulKey : diffKeys )	
				{
					bool bIsSteam = gamescope::VirtualConnectorKeyIsSteam( ulKey );
					bool bIsBaseKey = ulKey == 0;

					if ( gamescope::Algorithm::Contains( newKeys, ulKey ) )
					{
						g_VirtualConnectorFocuses[ulKey] = global_focus_t
						{
							.ulVirtualFocusKey = ulKey,
							.pVirtualConnector = GetBackend()->UsesVirtualConnectors() ? GetBackend()->CreateVirtualConnector( ulKey ) : nullptr,
						};
					}
					else if ( !bIsSteam && !bIsBaseKey ) // Never remove Steam's virtual connector or the 0th connector.
					{
						g_VirtualConnectorFocuses.erase( ulKey );
					}
				}
			}

			UpdateMangoappInstances();

			for ( auto &iter : g_VirtualConnectorFocuses )
			{
				global_focus_t *pFocus = &iter.second;
				if ( pFocus->IsDirty() )
				{
					determine_and_apply_focus( pFocus );
					hasRepaint = true;
				}
			}
		}

		// If our DRM state is out-of-date, refresh it. This might update
		// the output size.
		if ( GetBackend()->PollState() )
		{
			hasRepaint = true;

			update_mode_atoms(root_ctx, &flush_root);
			update_edid_prop();
		}

		g_uCompositeDebug = cv_composite_debug;

		// Capability is advertised to clients regardless of the live "active"
		// state below, so games can request HDR while the panel is idling in SDR.
		const bool bOutputHDRCapable = (g_bSupportsHDR_CachedValue || g_bForceHDR10OutputDebug) && cv_hdr_enabled;

		{
			gamescope::IBackendConnector *pConn = GetBackend()->GetCurrentConnector();
			const bool bContentDriven = bOutputHDRCapable && !g_bForceHDR10OutputDebug &&
				( cv_hdr_content_driven ||
				  ( pConn && pConn->GetHDRInfo().bContentDrivenHDR ) );

			bool bOutputHDRActive = bOutputHDRCapable;
			if ( bContentDriven )
			{
				// Track any live window, not just the focused one, so browsing the
				// Steam UI over a running HDR game does not bounce the panel through
				// a modeset on every focus change.
				bOutputHDRActive = false;
				for ( steamcompmgr_win_t *pWin : GetGlobalPossibleFocusWindows() )
				{
					commit_t *pCommit = get_window_last_done_commit_peek( pWin );
					if ( pCommit && ColorspaceIsHDR( pCommit->colorspace() ) )
					{
						bOutputHDRActive = true;
						break;
					}
				}
			}
			if ( bOutputHDRActive != g_bOutputHDREnabled )
				xwm_log.infof( "HDR output %s%s", bOutputHDRActive ? "enabled" : "disabled", bContentDriven ? " (hdr_content_driven)" : "" );
			g_bOutputHDREnabled = bOutputHDRActive;
		}

		// Pick our width/height for this potential frame, regardless of how it might change later
		// At some point we might even add proper locking so we get real updates atomically instead
		// of whatever jumble of races the below might cause over a couple of frames
		if ( currentOutputWidth != g_nOutputWidth ||
			 currentOutputHeight != g_nOutputHeight ||
			 currentOutputRefresh != g_nOutputRefresh ||
			 currentOutputRotation != g_uOutputRotation ||
			 currentHDROutput != g_bOutputHDREnabled ||
			 currentHDRCapable != bOutputHDRCapable ||
			 currentHDRForce != g_bForceHDRSupportDebug )
		{
			if ( g_nXWaylandCount > 1 )
			{
				g_nNestedHeight = ( g_nNestedWidth * g_nOutputHeight ) / g_nOutputWidth;
				wlserver_emit_and_wait( [&]
				{
					// Update only Steam, the root ctx, with the new output size for now
					wlserver_set_xwayland_server_mode( 0, g_nOutputWidth, g_nOutputHeight, g_nOutputRefresh );
				} );
			}

			// XXX(JoshA): Remake this. It sucks.
			if ( GetBackend()->UsesVulkanSwapchain() )
			{
				vulkan_remake_swapchain();

				while ( !acquire_next_image() )
					vulkan_remake_swapchain();
			}
			else
			{
				vulkan_remake_output_images();
			}


			{
				gamescope_xwayland_server_t *server = NULL;
				for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
				{
					uint32_t hdr_value = ( bOutputHDRCapable || g_bForceHDRSupportDebug ) ? 1 : 0;
					XChangeProperty(server->ctx->dpy, server->ctx->root, server->ctx->atoms.gamescopeHDROutputFeedback, XA_CARDINAL, 32, PropModeReplace,
						(unsigned char *)&hdr_value, 1 );

					server->ctx->cursor->setDirty();

					if (server->ctx.get() == root_ctx)
					{
						flush_root = true;
					}
					else
					{
						XFlush(server->ctx->dpy);
					}
				}
			}

			currentOutputWidth = g_nOutputWidth;
			currentOutputHeight = g_nOutputHeight;
			currentOutputRefresh = g_nOutputRefresh;
			currentOutputRotation = g_uOutputRotation;
			currentHDROutput = g_bOutputHDREnabled;
			currentHDRCapable = bOutputHDRCapable;
			currentHDRForce = g_bForceHDRSupportDebug;

#if HAVE_PIPEWIRE
			nudge_pipewire();
#endif
		}

		if ( vblank )
		{
			int nRealRefreshmHz = g_nNestedRefresh ? g_nNestedRefresh : g_nOutputRefresh;
			g_SteamCompMgrAppRefreshCycle = gamescope::mHzToRefreshCycle( nRealRefreshmHz );
			g_SteamCompMgrLimitedAppRefreshCycle = g_SteamCompMgrAppRefreshCycle;
			if ( g_nSteamCompMgrTargetFPS )
			{
				int nRealRefreshHz = gamescope::ConvertmHzToHz( nRealRefreshmHz );
				int nTargetFPS = g_nSteamCompMgrTargetFPS;
				nTargetFPS = std::min<int>( nTargetFPS, nRealRefreshHz );

				if ( GetBackend()->GetCurrentConnector() && GetBackend()->GetCurrentConnector()->IsVRRActive() )
				{
					g_SteamCompMgrLimitedAppRefreshCycle = gamescope::mHzToRefreshCycle( gamescope::ConvertHztomHz( nTargetFPS ) );
				}
				else
				{
					int nVblankDivisor = nRealRefreshHz / nTargetFPS;

					g_SteamCompMgrLimitedAppRefreshCycle = g_SteamCompMgrAppRefreshCycle * nVblankDivisor;
				}
			}
		}

		uint64_t ulNow = get_time_in_nanos();
		const gamescope::VBlankScheduleTime &schedule = g_SteamCompMgrVBlankTime.schedule;
		s_PredictedTearingPresentTime = gamescope::PredictFixedPresentTime( ulNow,
			schedule.ulTargetVBlank, g_SteamCompMgrAppRefreshCycle );
		// A fence wake lands in the armed pass until it runs, then misses that vblank's flip.
		const std::optional<gamescope::VBlankScheduleTime> armed = bIsVBlankFromTimer ? std::nullopt : GetVBlankTimer().GetArmedSchedule();
		const gamescope::VBlankScheduleTime &latch = armed ? *armed : schedule;
		s_PredictedPresentTime = gamescope::PredictFixedLatchPresentTime( ulNow, latch.ulTargetVBlank,
			latch.ulScheduledWakeupPoint, g_SteamCompMgrAppRefreshCycle, bIsVBlankFromTimer || armed );
		// The armed schedule can carry a new refresh before this loop's cycles catch up.
		s_PredictedRefreshGrid = bVRR ? 0 : latch.ulRefreshCycle ? latch.ulRefreshCycle : g_SteamCompMgrAppRefreshCycle;
		if ( bVRR )
			s_PredictedPresentTime = s_PredictedTearingPresentTime = gamescope::PredictPresentTime( ulNow,
				GetVBlankTimer().VRRWakeupOffset(), GetVBlankTimer().GetLastVBlank(),
				gamescope::mHzToRefreshCycle( GetVBlankTimer().GetRefresh() ) );

		// Ask for a new surface every vblank
		// When we observe a new commit being complete for a surface, we ask for a new frame.
		// This ensures that FIFO works properly, since otherwise we might ask for a new frame
		// application can commit a new frame that completes before we ever displayed
		// the current pending commit.
		static uint64_t vblank_idx = 0;
		if ( vblank )
		{
			// Count display vblanks, so a skipped or repeated pass cannot shift the limiter's phase.
			static uint64_t s_ulLastPassVBlank = 0;
			const uint64_t ulPassVBlank = g_SteamCompMgrVBlankTime.schedule.ulTargetVBlank;
			s_ulPrevVBlankIdx = vblank_idx;
			if ( ulPassVBlank > s_ulLastPassVBlank )
				vblank_idx += ( ulPassVBlank - s_ulLastPassVBlank + g_SteamCompMgrAppRefreshCycle / 2 ) / g_SteamCompMgrAppRefreshCycle;
			s_ulLastPassVBlank = ulPassVBlank;

			{
				uint64_t now = get_time_in_nanos();

				steamcompmgr_update_vr_session_state();

				gamescope_xwayland_server_t *server = NULL;
				for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
				{
					for (steamcompmgr_win_t *w = server->ctx->list; w; w = w->xwayland().next)
					{
						steamcompmgr_latch_frame_done( w, vblank_idx, now );
					}
				}

				for ( const auto& xdg_win : g_steamcompmgr_xdg_wins )
				{
					steamcompmgr_latch_frame_done( xdg_win.get(), vblank_idx, now );
				}
			}
		}

		{
			gamescope_xwayland_server_t *server = NULL;
			for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
			{
				// Import can add ready commits to the done list.
				check_new_xwayland_res(server->ctx.get());
				handle_done_commits_xwayland(server->ctx.get(), vblank, vblank_idx);
			}
		}

		steamcompmgr_check_xdg(vblank, vblank_idx);

		if ( s_oLowestFPSLimitScheduleVRR )
		{
			// Only holds schedule wakes when the limiter was skipped, keep its earlier pending wake.
			static uint64_t s_ulFPSLimitVRRArmedTime = 0;
			const uint64_t ulWake = *s_oLowestFPSLimitScheduleVRR;
			if ( vblank || s_ulFPSLimitVRRArmedTime <= get_time_in_nanos() || ulWake < s_ulFPSLimitVRRArmedTime )
			{
				g_FPSLimitVRRTimer.ArmTimer( ulWake );
				s_ulFPSLimitVRRArmedTime = ulWake;
			}
			s_oLowestFPSLimitScheduleVRR = std::nullopt;
		}

		// Handle presentation-time stuff
		//
		// Notes:
		//
		// We send the presented event just after the latest latch time possible so PresentWait in Vulkan
		// still returns pretty optimally. The extra 2ms or so can be "display latency"
		// We still provide the predicted TTL refresh time in the presented event though.
		//
		// We ignore or lie most of the flags because they aren't particularly useful for a client
		// to know anyway and it would delay us sending this at an optimal time.
		// (particularly for DXGI frame latency handles under Proton.)
		//
		// The boat is still out as to whether we should do latest latch or pageflip/ttl for the event.
		// For now, going to keep this, and if we change our minds later, it's no big deal.
		//
		// It's a little strange, but we return `presented` for any window not visible
		// and `presented` for anything visible. It's a little disingenuous because we didn't
		// actually show a window if it wasn't visible, but we could! And that is the first
		// opportunity it had. It's confusing but we need this for forward progress.

		if ( vblank )
		{
			// One wait a vblank covers every window's frame callbacks and feedback.
			wlserver_emit_and_wait( [&]
			{
				gamescope_xwayland_server_t *server = NULL;

				// When we have observed both a complete commit and a VBlank, we should request a new frame.
				for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
				{
					for (steamcompmgr_win_t *w = server->ctx->list; w; w = w->xwayland().next)
						steamcompmgr_flush_frame_done(w);
				}

				for ( const auto& xdg_win : g_steamcompmgr_xdg_wins )
					steamcompmgr_flush_frame_done(xdg_win.get());

				handle_presented_xdg();

				// The deferred entries own their buffer lock, so dropping them releases it.
				for ( auto &commit : wlserver_non_toplevel_deferred_commits() )
				{
					if ( !commit.presentation_feedbacks.empty() )
						wlserver_presentation_feedback_presented(
							commit.presentation_feedbacks,
							g_SteamCompMgrVBlankTime.schedule.ulTargetVBlank, g_SteamCompMgrAppRefreshCycle,
							commit.sequence );
				}
				wlserver_non_toplevel_deferred_commits().clear();

				for (size_t i = 0; (server = wlserver_get_xwayland_server(i)); i++)
					handle_presented_xwayland( server->ctx.get() );
			} );
		}

		//

		{
			GamescopeAppTextureColorspace current_app_colorspace = GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB;
			std::shared_ptr<gamescope::BackendBlob> app_hdr_metadata = nullptr;
			global_focus_t *pCurrentFocus = GetCurrentFocus();
			if ( pCurrentFocus && pCurrentFocus->HeldCommits[HELD_COMMIT_BASE] != nullptr )
			{
				current_app_colorspace = pCurrentFocus->HeldCommits[HELD_COMMIT_BASE]->colorspace();
				if (pCurrentFocus->HeldCommits[HELD_COMMIT_BASE]->feedback)
					app_hdr_metadata = pCurrentFocus->HeldCommits[HELD_COMMIT_BASE]->feedback->hdr_metadata_blob;
			}

			bool app_wants_hdr = ColorspaceIsHDR( current_app_colorspace );

			if ( app_wants_hdr != g_bAppWantsHDRCached )
			{
				uint32_t app_wants_hdr_prop = app_wants_hdr ? 1 : 0;

				XChangeProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeColorAppWantsHDRFeedback, XA_CARDINAL, 32, PropModeReplace,
						(unsigned char *)&app_wants_hdr_prop, 1 );

				g_bAppWantsHDRCached = app_wants_hdr;
				flush_root = true;
			}

			if ( app_hdr_metadata != g_ColorMgmt.pending.appHDRMetadata )
			{
				if ( app_hdr_metadata )
				{
					std::vector<uint32_t> app_hdr_metadata_blob;
					app_hdr_metadata_blob.resize((sizeof(hdr_metadata_infoframe) + (sizeof(uint32_t) - 1)) / sizeof(uint32_t));
					memset(app_hdr_metadata_blob.data(), 0, sizeof(uint32_t) * app_hdr_metadata_blob.size());
					memcpy(app_hdr_metadata_blob.data(), &app_hdr_metadata->View<hdr_output_metadata>().hdmi_metadata_type1, sizeof(hdr_metadata_infoframe));

					XChangeProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeColorAppHDRMetadataFeedback, XA_CARDINAL, 32, PropModeReplace,
							(unsigned char *)app_hdr_metadata_blob.data(), (int)app_hdr_metadata_blob.size() );
				}
				else
				{
					XDeleteProperty(root_ctx->dpy, root_ctx->root, root_ctx->atoms.gamescopeColorAppHDRMetadataFeedback);
				}

				g_ColorMgmt.pending.appHDRMetadata	 = app_hdr_metadata;
				flush_root = true;
			}
		}

		// Handles if we got a commit for the window we want to focus
		// to switch to it for painting (outdatedInteractiveFocus)
		// Doesn't realllly matter but avoids an extra frame of being on the wrong window.
		for ( auto &iter : g_VirtualConnectorFocuses )
		{
			global_focus_t *pFocus = &iter.second;
			if ( pFocus->IsDirty() )
			{
				determine_and_apply_focus( pFocus );
				hasRepaint = true;
			}
		}

		if ( g_bPendingFocusInfo.exchange( false ) )
			DumpFocusInfo();

		ApplyPendingUpscaleSettings();

		g_bSteamIsActiveWindow = GetCurrentFocus() && window_is_steam( GetCurrentFocus()->focusWindow );

		// If we're in the middle of a fade, then keep us
		// as needing a repaint.
		if ( is_any_focus_fading_out() )
			hasRepaint = true;

		bool bPainted = false;

		static int nIgnoredOverlayRepaints = 0;
		static uint64_t s_ulLastContentPaintTime = 0;

		// Taken before the position is sampled, so a move during the paint asks for the next frame.
		const bool bCursorRepaint = hasCursorRepaint.exchange( false );

		if ( !hasRepaintNonBasePlane )
			nIgnoredOverlayRepaints = 0;

		if ( cv_adaptive_sync_ignore_overlay )
			nIgnoredOverlayRepaints = 0;

		for ( auto &iter : g_VirtualConnectorFocuses )
		{
			global_focus_t *pPaintFocus = &iter.second;
			bool bRepeatFrame = false;

			const UpscaleSettings_t upscaleSettings = GetUpscaleSettings(
				window_is_steam( pPaintFocus->focusWindow ),
				g_wantedUpscaleFilter,
				g_wantedUpscaleScaler,
				g_upscaleFilterSharpness );
			pPaintFocus->eUpscaleFilter = upscaleSettings.eFilter;
			pPaintFocus->eUpscaleScaler = upscaleSettings.eScaler;
			pPaintFocus->nUpscaleSharpness = upscaleSettings.nSharpness;

			if ( vblank )
			{
				if ( pPaintFocus->cursor )
					pPaintFocus->cursor->UpdatePosition();
			}

			if ( pPaintFocus->GetNestedHints() && !g_bForceRelativeMouse )
			{
				const bool bImageEmpty =
					( pPaintFocus->cursor && pPaintFocus->cursor->imageEmpty() ) &&
					( !window_is_steam( pPaintFocus->inputFocusWindow ) );

				const bool bHasPointerConstraint = pPaintFocus->cursor && pPaintFocus->cursor->IsConstrained();

				uint32_t uAppId = pPaintFocus->inputFocusWindow
					? pPaintFocus->inputFocusWindow->appID
					: 0;

				const bool bExcludedAppId = uAppId && gamescope::Algorithm::Contains( s_uRelativeMouseFilteredAppids, uAppId );

				const bool bRelativeMouseMode = bImageEmpty && bHasPointerConstraint && !bExcludedAppId;

				pPaintFocus->GetNestedHints()->SetRelativeMouseMode( bRelativeMouseMode );
			}

			// HACK: Disable tearing if we have an overlay to avoid stutters right now
			// TODO: Fix properly.
			const bool bHasOverlay = ( pPaintFocus->overlayWindow && pPaintFocus->overlayWindow->opacity ) ||
									( pPaintFocus->externalOverlayWindow && pPaintFocus->externalOverlayWindow->opacity ) ||
									std::any_of( pPaintFocus->extraExternalOverlayWindows.begin(), pPaintFocus->extraExternalOverlayWindows.end(),
										[]( steamcompmgr_win_t *w ) { return w->opacity != 0; } ) ||
									( pPaintFocus->overrideWindow  && pPaintFocus->focusWindow && !pPaintFocus->focusWindow->isSteamStreamingClient && pPaintFocus->overrideWindow->opacity );

			// If we are running behind, allow tearing.

			// A false vblank value means bShouldPaint will resolve to false below, effectively ignoring this flag and losing any request
			// to force a repaint. Don't clear g_bForceRepaint unless vblank is true.
			const bool bForceRepaint = vblank && g_bForceRepaint.exchange(false);
			const bool bForceSyncFlip = bForceRepaint || is_fading_out( pPaintFocus );

			// If we are compositing, always force sync flips because we currently wait
			// for composition to finish before submitting.
			// If we want to do async + composite, we should set up syncfile stuff and have DRM wait on it.
			const bool bSurfaceWantsAsync = (pPaintFocus->HeldCommits[HELD_COMMIT_BASE] != nullptr && pPaintFocus->HeldCommits[HELD_COMMIT_BASE]->async);
			const bool bTearing = cv_tearing_enabled && GetBackend()->SupportsTearing() && bSurfaceWantsAsync;

			enum class FlipType
			{
				Normal,
				Async,
				VRR,
			};

			FlipType eFlipType = FlipType::Normal;

			if ( bForceSyncFlip )
				eFlipType = FlipType::Normal;
			else if ( bVRR )
				eFlipType = FlipType::VRR;
			else if ( bTearing )
			{
				eFlipType = FlipType::Async;

				if ( nIgnoredOverlayRepaints )
					eFlipType = FlipType::Normal;
				if ( bHasOverlay ) // Don't tear if the Steam or perf overlay is up atm.
					eFlipType = FlipType::Normal;
				if ( GetVBlankTimer().WasCompositing() )
					eFlipType = FlipType::Normal;
			}
			else
				eFlipType = FlipType::Normal;

			bool bShouldPaint = false;

			//if ( GetBackend()->IsVisible() )
			if ( true )
			{
				switch ( eFlipType )
				{
					case FlipType::Normal:
					{
						bShouldPaint = vblank && ( hasRepaint || hasRepaintNonBasePlane || bCursorRepaint || bForceSyncFlip );
						break;
					}

					case FlipType::Async:
					{
						bShouldPaint = hasRepaint || bCursorRepaint;

						if ( vblank && !bShouldPaint && hasRepaintNonBasePlane )
							nIgnoredOverlayRepaints++;

						break;
					}

					case FlipType::VRR:
					{
						bShouldPaint = hasRepaint && bVRRCanFlip;

						// Content at or above adaptive_sync_cursor_min_fps carries the cursor with its own frames.
						if ( !bShouldPaint && bCursorRepaint && bVRRCanFlip )
						{
							const int nCursorMinFPS = cv_adaptive_sync_cursor_min_fps;
							if ( nCursorMinFPS <= 0 ||
							     get_time_in_nanos() - s_ulLastContentPaintTime >= 1'000'000'000ul / uint64_t( nCursorMinFPS ) )
							{
								bShouldPaint = true;
							}
						}

						// Hold the Steam UI at the refresh rate so an idle panel can't stretch toward its minimum and flicker.
						if ( !bShouldPaint && bIsVBlankFromTimer && g_bSteamIsActiveWindow &&
						     cv_adaptive_sync_idle_hold )
						{
							bShouldPaint = true;
							bRepeatFrame = !bCursorRepaint && !hasRepaintNonBasePlane;
						}

						if ( bIsVBlankFromTimer )
						{
							if ( hasRepaintNonBasePlane )
							{
								if ( nIgnoredOverlayRepaints >= cv_adaptive_sync_overlay_cycles )
								{
									// If we hit vblank and we previously punted on drawing an overlay
									// we should go ahead and draw now.
									bShouldPaint = true;
								}
								else if ( !bShouldPaint )
								{
									// If we hit vblank (ie. fastest refresh cycle since last commit),
									// and we aren't painting and we have a pending overlay, then:
									// defer it until the next game update or next true vblank.
									if ( !cv_adaptive_sync_ignore_overlay )
										nIgnoredOverlayRepaints++;
								}
							}
						}

						// If we have a pending page flip and doing VRR, lets not do another...
						if ( GetBackend()->GetCurrentConnector() &&
							 GetBackend()->GetCurrentConnector()->PresentationFeedback().CurrentPresentsInFlight() != 0 )
							bShouldPaint = false;

						break;
					}
				}
			}
			else
			{
				bShouldPaint = false;
			}

			if ( bShouldPaint )
			{
				paint_all( pPaintFocus, eFlipType == FlipType::Async, bRepeatFrame );

				bPainted = true;
			}
		}

		if ( vblank && g_bUpdateForwardedVROverlays )
		{
			ForwardVROverlayTargets();

			g_bUpdateForwardedVROverlays = false;

			bPainted = true;
		}

		if ( bPainted )
		{
			GetBackend()->OnEndFrame();
			refresh_overlay_pointer_target();

			if ( hasRepaint )
				s_ulLastContentPaintTime = get_time_in_nanos();

			hasRepaint = false;
			hasRepaintNonBasePlane = false;
			nIgnoredOverlayRepaints = 0;

			{
				gamescope::CScriptScopedLock script;
				script.Manager().CallHook( "OnPostPaint" );
			}
		}
		else if ( bCursorRepaint )
		{
			hasCursorRepaint = true;
		}

		publish_mangoapp_snapshot();
		publish_mangoapp_connector_snapshots();
		relay_mangoapp_control();

		if ( bIsVBlankFromTimer )
		{
			// Pre-emptively re-arm the vblank timer if it
			// isn't already re-armed.
			//
			// Juuust in case pageflip handler doesn't happen
			// so we don't stop vblanking forever.
			GetVBlankTimer().ArmNextVBlank( true );
		}

#if HAVE_PIPEWIRE
		// Drive on vblank, not the timer: under VRR the timer starves (page flips re-arm it).
		if ( vblank && pipewire_is_streaming() )
			paint_pipewire();
#endif

		update_vrr_atoms(root_ctx, false, &flush_root);

		wlserver_flush_frame_limiter_state();

		update_limiter_atoms(root_ctx, false, &flush_root);

		if (GetCurrentFocus() && GetCurrentFocus()->cursor)
			GetCurrentFocus()->cursor->checkSuspension();

		if (flush_root)
		{
			XFlush(root_ctx->dpy);
		}

		vulkan_garbage_collect();

		vblank = false;
	}

	steamcompmgr_exit();
}

struct wlr_surface *steamcompmgr_get_server_input_surface( size_t idx )
{
	gamescope_xwayland_server_t *server = wlserver_get_xwayland_server( idx );
	if ( server && server->ctx && server->ctx->focus.inputFocusWindow && server->ctx->focus.inputFocusWindow->xwayland().surface.main_surface )
		return server->ctx->focus.inputFocusWindow->xwayland().surface.main_surface;
	return NULL;
}

Window x11_find_toplevel_for_xid( _XDisplay *dpy, Window xid )
{
	Window current = xid;

	for ( ;; )
	{
		Window root = 0, parent = 0;
		Window *children = nullptr;
		unsigned int nchildren = 0;

		if ( !XQueryTree( dpy, current, &root, &parent, &children, &nchildren ) )
		{
			if ( children )
				XFree( children );
			return None;
		}

		if ( children )
			XFree( children );

		if ( parent == root || parent == None )
			return current;

		current = parent;
	}
}


struct wlserver_x11_surface_info *lookup_x11_surface_info_from_xid( gamescope_xwayland_server_t *xwayland_server, uint32_t xid )
{
	if ( !xwayland_server )
		return nullptr;

	if ( !xwayland_server->ctx )
		return nullptr;

	std::unique_lock lock( xwayland_server->ctx->list_mutex );
	steamcompmgr_win_t *w = find_win( xwayland_server->ctx.get(), xid, false );
	if ( !w )
		return nullptr;

	return &w->xwayland().surface;
}

MouseCursor *steamcompmgr_get_current_cursor()
{
	global_focus_t *pFocus = GetCurrentFocus();
	if ( !pFocus )
		return nullptr;

	return pFocus->cursor;
}

MouseCursor *steamcompmgr_get_server_cursor(uint32_t idx)
{
	gamescope_xwayland_server_t *server = wlserver_get_xwayland_server( idx );
	if ( server && server->ctx )
		return  server->ctx->cursor.get();
	return nullptr;
}
