// DRM output stuff

#include "Script/Script.h"

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <poll.h>

#include <atomic>
#include <cassert>
#include <cinttypes>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "backend.h"
#include "color_helpers.h"
#include "Utils/Defer.h"
#include "Utils/Parsers.h"
#include "Utils/String.h"
#include "drm_include.h"
#include "edid.h"
#include "gamescope_shared.h"
#include "gpuvis_trace_utils.h"
#include "log.hpp"
#include "main.hpp"
#include "mode_list_file.h"
#include "modegen.hpp"
#include "rendervulkan.hpp"
#include "steamcompmgr.hpp"
#include "vblankmanager.hpp"
#include "wlserver.hpp"
#include "refresh_rate.h"
#include "WaylandServer/DrmLease.h"
#include <sys/utsname.h>

#include "wlr_begin.hpp"
#include <libliftoff.h>
#include <wlr/types/wlr_buffer.h>
#include "libdisplay-info/info.h"
#include "libdisplay-info/edid.h"
#include "wlr_end.hpp"

#include "gamescope-control-protocol.h"

extern int g_nPreferredOutputWidth;
extern int g_nPreferredOutputHeight;

gamescope::ConVar<bool> cv_drm_single_plane_optimizations( "drm_single_plane_optimizations", true, "Whether or not to enable optimizations for single plane usage." );
gamescope::ConVar<bool> cv_drm_cursor_plane( "drm_cursor_plane", false, "Scan out the cursor with the DRM cursor plane instead of forcing composition while a cursor is visible. Known driver issues on AMDGPU." );

gamescope::ConVar<bool> cv_drm_debug_disable_shaper_and_3dlut( "drm_debug_disable_shaper_and_3dlut", false, "Shaper + 3DLUT chicken bit. (Force disable/DEFAULT, no logic change)" );
gamescope::ConVar<bool> cv_drm_debug_disable_degamma_tf( "drm_debug_disable_degamma_tf", false, "Degamma chicken bit. (Forces DEGAMMA_TF to DEFAULT, does not affect other logic)" );
gamescope::ConVar<bool> cv_drm_debug_disable_regamma_tf( "drm_debug_disable_regamma_tf", false, "Regamma chicken bit. (Forces REGAMMA_TF to DEFAULT, does not affect other logic)" );
gamescope::ConVar<bool> cv_drm_debug_disable_output_tf( "drm_debug_disable_output_tf", false, "Force default (identity) output TF, affects other logic. Not a property directly." );
gamescope::ConVar<bool> cv_drm_debug_disable_blend_tf( "drm_debug_disable_blend_tf", false, "Blending chicken bit. (Forces BLEND_TF to DEFAULT, does not affect other logic)" );
gamescope::ConVar<bool> cv_drm_debug_disable_ctm( "drm_debug_disable_ctm", false, "CTM chicken bit. (Forces CTM off, does not affect other logic)" );
gamescope::ConVar<bool> cv_drm_debug_disable_color_encoding( "drm_debug_disable_color_encoding", false, "YUV Color Encoding chicken bit. (Forces COLOR_ENCODING to DEFAULT, does not affect other logic)" );
gamescope::ConVar<bool> cv_drm_debug_disable_color_range( "drm_debug_disable_color_range", false, "YUV Color Range chicken bit. (Forces COLOR_RANGE to DEFAULT, does not affect other logic)" );
gamescope::ConVar<bool> cv_drm_debug_disable_explicit_sync( "drm_debug_disable_explicit_sync", false, "Force disable explicit sync on the DRM backend." );
gamescope::ConVar<bool> cv_drm_debug_disable_in_fence_fd( "drm_debug_disable_in_fence_fd", false, "Force disable IN_FENCE_FD being set to avoid over-synchronization on the DRM backend." );

gamescope::ConVar<bool> cv_drm_allow_dynamic_modes_for_external_display( "drm_allow_dynamic_modes_for_external_display", false, "Allow dynamic mode/refresh rate switching for external displays." );

int HackyDRMPresent( const FrameInfo_t *pFrameInfo, bool bAsync );

enum GamescopeBroadcastRGBMode_t : uint32_t
{
	GAMESCOPE_BROADCAST_RGB_MODE_AUTOMATIC = 0,
	GAMESCOPE_BROADCAST_RGB_MODE_FULL = 1,
	GAMESCOPE_BROADCAST_RGB_MODE_LIMITED = 2,
};

struct saved_mode {
	int width;
	int height;
	int refresh;
	GamescopeBroadcastRGBMode_t broadcast_mode;
};

gamescope::ConVar<bool> cv_drm_ignore_internal_connectors( "drm_ignore_internal_connectors", false, "Disable internal displays for good, for debugging." );

namespace gamescope
{
	class CDRMPlane;
	class CDRMCRTC;
	class CDRMConnector;
}

struct drm_t {
	bool bUseLiftoff;

	int fd = -1;

	int preferred_width, preferred_height, preferred_refresh;

	uint64_t cursor_width, cursor_height;
	bool allow_modifiers;
	struct wlr_drm_format_set formats;

	std::vector< std::unique_ptr< gamescope::CDRMPlane > > planes;
	std::vector< std::unique_ptr< gamescope::CDRMCRTC > > crtcs;
	std::unordered_map< uint32_t, gamescope::CDRMConnector > connectors;

	gamescope::CDRMPlane *pPrimaryPlane;
	gamescope::CDRMCRTC *pCRTC;
	gamescope::CDRMConnector *pConnector;

	struct wlr_drm_format_set primary_formats;

	drmModeAtomicReq *req;
	uint32_t flags;

	struct liftoff_device *lo_device;
	struct liftoff_output *lo_output;
	struct liftoff_layer *lo_layers[ k_nMaxLayers ];

	std::shared_ptr<gamescope::BackendBlob> sdr_static_metadata;
	std::shared_ptr<gamescope::BackendBlob> srgb_gamma_lut;
	std::map<uint32_t, std::shared_ptr<gamescope::BackendBlob>> srgb_eotf_luts;
	std::shared_ptr<gamescope::BackendBlob> regamma_lut;
	std::shared_ptr<gamescope::BackendBlob> regamma_fix_lut;

	struct drm_state_t {
		std::shared_ptr<gamescope::BackendBlob> mode_id;
		uint32_t color_mgmt_serial;
		std::shared_ptr<gamescope::BackendBlob> lut3d_id[ EOTF_Count ];
		std::shared_ptr<gamescope::BackendBlob> shaperlut_id[ EOTF_Count ];
		std::shared_ptr<gamescope::BackendBlob> lut3d_colorop_id[ EOTF_Count ];
		std::shared_ptr<gamescope::BackendBlob> shaperlut_colorop_id[ EOTF_Count ];
		std::shared_ptr<gamescope::BackendBlob> encoded_gain_ctm_id[ EOTF_Count ];
		amdgpu_transfer_function output_tf = AMDGPU_TRANSFER_FUNCTION_DEFAULT;
	} current, pending;

	// FBs in the atomic request, but not yet submitted to KMS
	// Accessed only on req thread
	std::vector<gamescope::Rc<gamescope::IBackendFb>> m_FbIdsInRequest;

	// FBs currently queued to go on screen.
	// May be accessed by page flip handler thread and req thread, thus mutex.
	std::mutex m_QueuedFbIdsMutex;
	std::vector<gamescope::Rc<gamescope::IBackendFb>> m_QueuedFbIds;
	// FBs currently on screen.
	// Accessed only on page flip handler thread.
	std::mutex m_mutVisibleFbIds;
	std::vector<gamescope::Rc<gamescope::IBackendFb>> m_VisibleFbIds;

	std::atomic < uint32_t > uPendingFlipCount = { 0 };

	std::atomic < bool > paused = { false };
	std::atomic < int > out_of_date = { false };
	std::atomic < bool > needs_modeset = { false };

	std::unordered_map< std::string, int > connector_priorities;

	char *device_name = nullptr;
};

void drm_drop_fbid( struct drm_t *drm, uint32_t fbid );
bool drm_set_mode( struct drm_t *drm, const drmModeModeInfo *mode );


using namespace std::literals;

struct drm_t g_DRM = {};

// Flip handler thread control. Keep the thread object global so we
// can join it during shutdown instead of detaching and risking the
// thread still using the DRM fd while we clean up.
static std::thread g_page_flip_handler_thread;
static std::atomic<bool> g_page_flip_handler_thread_should_exit{false};

static int g_page_flip_pipe_fds[2] = { -1, -1 };

namespace gamescope
{
	class CDRMBackend;

	std::tuple<int32_t, int32_t, int32_t> GetKernelVersion()
	{
		utsname name;
		if ( uname( &name ) != 0 )
			return std::make_tuple( 0, 0, 0 );

		std::vector<std::string_view> szVersionParts = Split( name.release, "." );

		uint32_t uVersion[3] = { 0 };
		for ( size_t i = 0; i < szVersionParts.size() && i < 3; i++ )
		{
			auto oPart = Parse<int32_t>( szVersionParts[i] );
			if ( !oPart )
				break;

			uVersion[i] = *oPart;
		}

		return std::make_tuple( uVersion[0], uVersion[1], uVersion[2] );
	}

	// Get a DRM mode in mHz
	// Taken from wlroots, but we can't access it as we don't
	// use the drm backend.
	static int32_t GetModeRefresh(const drmModeModeInfo *mode)
	{
		int32_t nRefresh = (mode->clock * 1'000'000ll / mode->htotal + mode->vtotal / 2) / mode->vtotal;

		if (mode->flags & DRM_MODE_FLAG_INTERLACE)
			nRefresh *= 2;

		if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
			nRefresh /= 2;

		if (mode->vscan > 1)
			nRefresh /= mode->vscan;

		return nRefresh;
	}

	template <typename T>
	using CAutoDeletePtr = std::unique_ptr<T, void(*)(T*)>;

	////////////////////////////////////////
	// DRM Object Wrappers + State Trackers
	////////////////////////////////////////
	struct DRMObjectRawProperty
	{
		uint32_t uPropertyId = 0ul;
		uint64_t ulValue = 0ul;
	};
	using DRMObjectRawProperties = std::unordered_map<std::string, DRMObjectRawProperty>;

	class CDRMAtomicObject
	{
	public:
		CDRMAtomicObject( uint32_t ulObjectId );
		uint32_t GetObjectId() const { return m_ulObjectId; }

		// No copy or move constructors.
		CDRMAtomicObject( const CDRMAtomicObject& ) = delete;
		CDRMAtomicObject& operator=( const CDRMAtomicObject& ) = delete;

		CDRMAtomicObject( CDRMAtomicObject&& ) = delete;
		CDRMAtomicObject& operator=( CDRMAtomicObject&& ) = delete;
	protected:
		uint32_t m_ulObjectId = 0ul;
	};

	template < uint32_t DRMObjectType >
	class CDRMAtomicTypedObject : public CDRMAtomicObject
	{
	public:
		CDRMAtomicTypedObject( uint32_t ulObjectId );
	protected:
		std::optional<DRMObjectRawProperties> GetRawProperties();
	};

	class CDRMAtomicProperty
	{
	public:
		CDRMAtomicProperty( CDRMAtomicObject *pObject, DRMObjectRawProperty rawProperty );

		static std::optional<CDRMAtomicProperty> Instantiate( const char *pszName, CDRMAtomicObject *pObject, const DRMObjectRawProperties& rawProperties );

		uint32_t GetPropertyId() const { return m_uPropertyId; }
		uint64_t GetPendingValue() const { return m_ulPendingValue; }
		uint64_t GetCurrentValue() const { return m_ulCurrentValue; }
		uint64_t GetInitialValue() const { return m_ulInitialValue; }
		int SetPendingValue( drmModeAtomicReq *pRequest, uint64_t ulValue, bool bForce );

		void OnCommit();
		void Rollback();
	private:
		CDRMAtomicObject *m_pObject = nullptr;
		uint32_t m_uPropertyId = 0u;

		uint64_t m_ulPendingValue = 0ul;
		uint64_t m_ulCurrentValue = 0ul;
		uint64_t m_ulInitialValue = 0ul;
	};

	enum class EDRMColorOpType
	{
		Unknown,
		Curve1D,
		Lut1D,
		CTM3x4,
		Multiplier,
		Lut3D,
		FixedMatrix,
	};

	// The kernel's numeric values for these are not UAPI, only their names are.
	enum class EDRMColorOpCurve : uint32_t
	{
		SRGB_EOTF,
		SRGB_Inverse_EOTF,
		PQ_125_EOTF,
		PQ_125_Inverse_EOTF,
		BT2020_Inverse_OETF,
		BT2020_OETF,
		Count,
	};

	enum class EDRMColorOpFixedMatrix : uint32_t
	{
		YCbCr601_Full_RGB,
		YCbCr601_Limited_RGB,
		YCbCr709_Full_RGB,
		YCbCr709_Limited_RGB,
		Count,
	};

	class CDRMColorOp final : public CDRMAtomicTypedObject<DRM_MODE_OBJECT_COLOROP>
	{
	public:
		CDRMColorOp( uint32_t uColorOpId );

		bool Init();
		void RefreshState();

		EDRMColorOpType GetType() const { return m_eType; }
		uint32_t GetNextId() const { return m_Props.NEXT ? uint32_t( m_Props.NEXT->GetInitialValue() ) : 0u; }
		uint32_t GetSize() const { return m_Props.SIZE ? uint32_t( m_Props.SIZE->GetInitialValue() ) : 0u; }
		std::optional<uint64_t> GetCurveValue( EDRMColorOpCurve eCurve ) const { return m_CurveValues[ uint32_t( eCurve ) ]; }
		std::optional<uint64_t> GetFixedMatrixValue( EDRMColorOpFixedMatrix eMatrix ) const { return m_FixedMatrixValues[ uint32_t( eMatrix ) ]; }

		struct ColorOpProperties
		{
			std::optional<CDRMAtomicProperty> *begin() { return &BYPASS; }
			std::optional<CDRMAtomicProperty> *end() { return &DUMMY_END; }

			std::optional<CDRMAtomicProperty> TYPE; // Immutable
			std::optional<CDRMAtomicProperty> NEXT; // Immutable
			std::optional<CDRMAtomicProperty> SIZE; // Immutable

			std::optional<CDRMAtomicProperty> BYPASS;
			std::optional<CDRMAtomicProperty> CURVE_1D_TYPE;
			std::optional<CDRMAtomicProperty> DATA;
			std::optional<CDRMAtomicProperty> MULTIPLIER;
			std::optional<CDRMAtomicProperty> FIXED_MATRIX_TYPE;
			std::optional<CDRMAtomicProperty> DUMMY_END;
		};
		      ColorOpProperties &GetProperties()       { return m_Props; }
		const ColorOpProperties &GetProperties() const { return m_Props; }
	private:
		ColorOpProperties m_Props;
		EDRMColorOpType m_eType = EDRMColorOpType::Unknown;
		std::array<std::optional<uint64_t>, static_cast<size_t>( EDRMColorOpCurve::Count )> m_CurveValues;
		std::array<std::optional<uint64_t>, static_cast<size_t>( EDRMColorOpFixedMatrix::Count )> m_FixedMatrixValues;
	};

	struct CDRMColorPipeline
	{
		uint32_t uId = 0;
		std::vector<std::unique_ptr<CDRMColorOp>> ops;
		CDRMColorOp *pFixedMatrix = nullptr, *pDegammaCurve = nullptr, *pCTM = nullptr,
		            *pShaperCurve = nullptr, *pShaperLut = nullptr, *pLut3D = nullptr,
		            *pBlendCurve = nullptr, *pRegammaCurve = nullptr,
		            *pBlendLut = nullptr, *pRegammaLut = nullptr, *pRegammaFixLut = nullptr;
		bool bFull = false;
	};

	class CDRMPlane final : public CDRMAtomicTypedObject<DRM_MODE_OBJECT_PLANE>
	{
	public:
		// Takes ownership of pPlane.
		CDRMPlane( drmModePlane *pPlane );

		void RefreshState();
		void InitColorPipelines();
		void ClearColorPipelines() { m_ColorPipelines.clear(); }

		drmModePlane *GetModePlane() const { return m_pPlane.get(); }

		CDRMColorPipeline *GetColorPipeline();

		template <typename Func>
		void ForEachProperty( Func fnFunc )
		{
			for ( std::optional<CDRMAtomicProperty> &oProperty : m_Props )
				fnFunc( oProperty );

			ForEachColorOp( [ &fnFunc ]( CDRMColorOp &colorOp )
			{
				for ( std::optional<CDRMAtomicProperty> &oProperty : colorOp.GetProperties() )
					fnFunc( oProperty );
			} );
		}

		struct PlaneProperties
		{
			std::optional<CDRMAtomicProperty> *begin() { return &FB_ID; }
			std::optional<CDRMAtomicProperty> *end() { return &DUMMY_END; }

			std::optional<CDRMAtomicProperty> type; // Immutable
			std::optional<CDRMAtomicProperty> IN_FORMATS; // Immutable

			std::optional<CDRMAtomicProperty> FB_ID;
			std::optional<CDRMAtomicProperty> IN_FENCE_FD;
			std::optional<CDRMAtomicProperty> CRTC_ID;
			std::optional<CDRMAtomicProperty> SRC_X;
			std::optional<CDRMAtomicProperty> SRC_Y;
			std::optional<CDRMAtomicProperty> SRC_W;
			std::optional<CDRMAtomicProperty> SRC_H;
			std::optional<CDRMAtomicProperty> CRTC_X;
			std::optional<CDRMAtomicProperty> CRTC_Y;
			std::optional<CDRMAtomicProperty> CRTC_W;
			std::optional<CDRMAtomicProperty> CRTC_H;
			std::optional<CDRMAtomicProperty> zpos;
			std::optional<CDRMAtomicProperty> alpha;
			std::optional<CDRMAtomicProperty> rotation;
			std::optional<CDRMAtomicProperty> COLOR_ENCODING;
			std::optional<CDRMAtomicProperty> COLOR_RANGE;
			std::optional<CDRMAtomicProperty> AMD_PLANE_DEGAMMA_TF;
			std::optional<CDRMAtomicProperty> AMD_PLANE_DEGAMMA_LUT;
			std::optional<CDRMAtomicProperty> AMD_PLANE_CTM;
			std::optional<CDRMAtomicProperty> AMD_PLANE_HDR_MULT;
			std::optional<CDRMAtomicProperty> AMD_PLANE_SHAPER_LUT;
			std::optional<CDRMAtomicProperty> AMD_PLANE_SHAPER_TF;
			std::optional<CDRMAtomicProperty> AMD_PLANE_LUT3D;
			std::optional<CDRMAtomicProperty> AMD_PLANE_BLEND_TF;
			std::optional<CDRMAtomicProperty> AMD_PLANE_BLEND_LUT;
			std::optional<CDRMAtomicProperty> COLOR_PIPELINE;
			std::optional<CDRMAtomicProperty> DUMMY_END;
		};
		      PlaneProperties &GetProperties()       { return m_Props; }
		const PlaneProperties &GetProperties() const { return m_Props; }

		// Our libliftoff handle for this plane. Null while the plane is leased
		// out, so liftoff never touches it.
		struct liftoff_plane *pLiftoffPlane = nullptr;
	private:
		template <typename Func>
		void ForEachColorOp( Func fnFunc )
		{
			for ( CDRMColorPipeline &pipeline : m_ColorPipelines )
			{
				for ( std::unique_ptr<CDRMColorOp> &pColorOp : pipeline.ops )
					fnFunc( *pColorOp );
			}
		}

		CAutoDeletePtr<drmModePlane> m_pPlane;
		PlaneProperties m_Props;
		std::vector<CDRMColorPipeline> m_ColorPipelines;
	};

	class CDRMCRTC final : public CDRMAtomicTypedObject<DRM_MODE_OBJECT_CRTC>
	{
	public:
		// Takes ownership of pCRTC.
		CDRMCRTC( drmModeCrtc *pCRTC, uint32_t uCRTCMask );

		void RefreshState();
		void InitColorPipelines();
		uint32_t GetCRTCMask() const { return m_uCRTCMask; }

		CDRMColorPipeline *GetColorPipeline() { return m_ColorPipelines.empty() ? nullptr : &m_ColorPipelines.front(); }

		template <typename Func>
		void ForEachProperty( Func fnFunc )
		{
			for ( std::optional<CDRMAtomicProperty> &oProperty : m_Props )
				fnFunc( oProperty );

			for ( CDRMColorPipeline &pipeline : m_ColorPipelines )
			{
				for ( std::unique_ptr<CDRMColorOp> &pColorOp : pipeline.ops )
				{
					for ( std::optional<CDRMAtomicProperty> &oProperty : pColorOp->GetProperties() )
						fnFunc( oProperty );
				}
			}
		}

		struct CRTCProperties
		{
			std::optional<CDRMAtomicProperty> *begin() { return &ACTIVE; }
			std::optional<CDRMAtomicProperty> *end() { return &DUMMY_END; }

			std::optional<CDRMAtomicProperty> GAMMA_LUT_SIZE; // Immutable

			std::optional<CDRMAtomicProperty> ACTIVE;
			std::optional<CDRMAtomicProperty> MODE_ID;
			std::optional<CDRMAtomicProperty> GAMMA_LUT;
			std::optional<CDRMAtomicProperty> DEGAMMA_LUT;
			std::optional<CDRMAtomicProperty> CTM;
			std::optional<CDRMAtomicProperty> VRR_ENABLED;
			std::optional<CDRMAtomicProperty> OUT_FENCE_PTR;
			std::optional<CDRMAtomicProperty> AMD_CRTC_REGAMMA_TF;
			std::optional<CDRMAtomicProperty> COLOR_PIPELINE;
			std::optional<CDRMAtomicProperty> DUMMY_END;
		};
		      CRTCProperties &GetProperties()       { return m_Props; }
		const CRTCProperties &GetProperties() const { return m_Props; }
	private:
		CAutoDeletePtr<drmModeCrtc> m_pCRTC;
		uint32_t m_uCRTCMask = 0u;
		CRTCProperties m_Props;
		std::vector<CDRMColorPipeline> m_ColorPipelines;
	};

	class CDRMConnector final : public CBaseBackendConnector, public CDRMAtomicTypedObject<DRM_MODE_OBJECT_CONNECTOR>
	{
	public:
		CDRMConnector( CDRMBackend *pBackend, drmModeConnector *pConnector );

		void RefreshState();

		struct ConnectorProperties
		{
			std::optional<CDRMAtomicProperty> *begin() { return &CRTC_ID; }
			std::optional<CDRMAtomicProperty> *end() { return &DUMMY_END; }

			std::optional<CDRMAtomicProperty> CRTC_ID;
			std::optional<CDRMAtomicProperty> Colorspace;
			std::optional<CDRMAtomicProperty> content_type; // "content type" with space!
			std::optional<CDRMAtomicProperty> panel_orientation; // "panel orientation" with space!
			std::optional<CDRMAtomicProperty> HDR_OUTPUT_METADATA;
			std::optional<CDRMAtomicProperty> vrr_capable;
			std::optional<CDRMAtomicProperty> EDID;
			std::optional<CDRMAtomicProperty> Broadcast_RGB;
			std::optional<CDRMAtomicProperty> non_desktop; // "non-desktop", set by the kernel for HMDs. Immutable.
			std::optional<CDRMAtomicProperty> DUMMY_END;
		};
		      ConnectorProperties &GetProperties()       { return m_Props; }
		const ConnectorProperties &GetProperties() const { return m_Props; }

		drmModeConnector *GetModeConnector() { return m_pConnector.get(); }
		const char *GetName() const override { return m_Mutable.szName; }
		const char *GetMake() const override { return m_Mutable.pszMake; }
		const char *GetModel() const override { return m_Mutable.szModel; }
		const char *GetDataString() const { return m_Mutable.szDataString; }
		uint32_t GetPossibleCRTCMask() const { return m_Mutable.uPossibleCRTCMask; }
		std::span<const uint32_t> GetValidDynamicRefreshRates() const override { return m_Mutable.ValidDynamicRefreshRates; }
		const displaycolorimetry_t& GetDisplayColorimetry() const { return m_Mutable.DisplayColorimetry; }

		std::span<const uint8_t> GetRawEDID() const override { return std::span<const uint8_t>{ m_Mutable.EdidData.begin(), m_Mutable.EdidData.end() }; }
		bool HandleEdidChange()
		{
			bool bChanged = m_Mutable.bEdidChanged;
			m_Mutable.bEdidChanged = false;
			return bChanged;
		}

		bool SupportsHDR10() const
		{
			return !!GetProperties().Colorspace && !!GetProperties().HDR_OUTPUT_METADATA && GetHDRInfo().IsHDR10();
		}

		bool SupportsHDRG22() const
		{
			return GetHDRInfo().IsHDRG22();
		}

		//////////////////////////////////////
		// IBackendConnector implementation
		//////////////////////////////////////

		GamescopeScreenType GetScreenType() const override
		{
			if ( m_pConnector->connector_type == DRM_MODE_CONNECTOR_eDP ||
				 m_pConnector->connector_type == DRM_MODE_CONNECTOR_LVDS ||
				 m_pConnector->connector_type == DRM_MODE_CONNECTOR_DSI )
				return GAMESCOPE_SCREEN_TYPE_INTERNAL;

			return GAMESCOPE_SCREEN_TYPE_EXTERNAL;
		}

		GamescopePanelOrientation GetCurrentOrientation() const override
		{
			return m_ChosenOrientation;
		}

		bool SupportsHDR() const override
		{
			return SupportsHDR10() || SupportsHDRG22();
		}

		bool IsHDRActive() const override
		{
			if ( SupportsHDR10() )
			{
				return GetProperties().Colorspace->GetCurrentValue() == DRM_MODE_COLORIMETRY_BT2020_RGB;
			}
			else if ( SupportsHDRG22() )
			{
				return true;
			}

			return false;
		}

		const BackendConnectorHDRInfo &GetHDRInfo() const override { return m_Mutable.HDR; }

		virtual bool IsVRRActive() const override
		{
			if ( !g_DRM.pCRTC || !g_DRM.pCRTC->GetProperties().VRR_ENABLED )
				return false;

			return !!g_DRM.pCRTC->GetProperties().VRR_ENABLED->GetCurrentValue();
		}

		virtual std::span<const BackendMode> GetModes() const override { return m_Mutable.BackendModes; }

		bool SupportsVRR() const override
		{
			return this->GetProperties().vrr_capable && !!this->GetProperties().vrr_capable->GetCurrentValue();
		}

        void GetNativeColorimetry(
			bool bHDR,
            displaycolorimetry_t *displayColorimetry, EOTF *displayEOTF,
            displaycolorimetry_t *outputEncodingColorimetry, EOTF *outputEncodingEOTF ) const override
		{
			*displayColorimetry = GetDisplayColorimetry();
			*displayEOTF = EOTF_Gamma22;

			if ( bHDR && GetHDRInfo().IsHDR10() )
			{
				// For HDR10 output, expected content colorspace != native colorspace.
				*outputEncodingColorimetry = displaycolorimetry_2020;
				*outputEncodingEOTF = GetHDRInfo().eOutputEncodingEOTF;
			}
			else
			{
				*outputEncodingColorimetry = GetDisplayColorimetry();
				*outputEncodingEOTF = EOTF_Gamma22;
			}
		}

		virtual int Present( const FrameInfo_t *pFrameInfo, bool bAsync ) override;

		using DRMModeGenerator = std::function<drmModeModeInfo(const drmModeModeInfo *, int)>;
		const DRMModeGenerator &GetModeGenerator() const
		{
			return m_Mutable.fnDynamicModeGenerator;
		}
		void UpdateEffectiveOrientation( const drmModeModeInfo *pMode );

	private:
		void ParseEDID();
		void AddConnectorModesAsDynamicRefreshRates();


		CDRMBackend *m_pBackend = nullptr;
		CAutoDeletePtr<drmModeConnector> m_pConnector;

		struct MutableConnectorState
		{
			int nDefaultRefresh = 0;

			uint32_t uPossibleCRTCMask = 0u;
			char szName[32]{};
			char szMakePNP[4]{};
			char szModel[16]{};
			char szDataString[16]{};
			const char *pszMake = ""; // Not owned, no free. This is a pointer to pnp db or szMakePNP.
			DRMModeGenerator fnDynamicModeGenerator;
			std::vector<uint32_t> ValidDynamicRefreshRates{};
			std::vector<uint8_t> EdidData; // Raw, unmodified.
			std::vector<BackendMode> BackendModes;
			
			displaycolorimetry_t DisplayColorimetry = displaycolorimetry_709;
			BackendConnectorHDRInfo HDR;

			bool bEdidChanged = false;
		} m_Mutable;

		GamescopePanelOrientation m_ChosenOrientation = GAMESCOPE_PANEL_ORIENTATION_AUTO;

		ConnectorProperties m_Props;
	};

	class CDRMFb final : public CBaseBackendFb
	{
	public:
		CDRMFb( uint32_t uFbId );
		~CDRMFb();

		uint32_t GetFbId() const { return m_uFbId; }

	private:
		uint32_t m_uFbId = 0;
	};
}

uint32_t g_nDRMFormat = DRM_FORMAT_INVALID;
uint32_t g_nDRMFormatOverlay = DRM_FORMAT_INVALID; // for partial composition, we may have more limited formats than base planes + alpha.
bool g_bRotated = false;
extern bool g_bDebugLayers;

struct DRMPresentCtx
{
	uint64_t ulPendingFlipCount = 0;
};

extern gamescope::ConVar<bool> cv_composite_force;
extern bool g_bColorSliderInUse;
extern bool fadingOut;
extern std::string g_reshade_effect;

#ifndef DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP
#define DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP 0x15
#endif

bool drm_update_color_mgmt(struct drm_t *drm);
bool drm_supports_color_mgmt(struct drm_t *drm);
bool drm_supports_color_pipeline(struct drm_t *drm);
bool drm_set_connector( struct drm_t *drm, gamescope::CDRMConnector *conn );

struct drm_color_ctm2 {
	/*
	 * Conversion matrix in S31.32 sign-magnitude
	 * (not two's complement!) format.
	 */
	__u64 matrix[12];
};

bool g_bSupportsAsyncFlips = false;
bool g_bSupportsSyncObjs = false;
bool g_bSupportsColorPipeline = false;
bool g_bSupportsCRTCColorPipeline = false;

extern gamescope::GamescopeModeGeneration g_eGamescopeModeGeneration;
extern GamescopePanelOrientation g_DesiredInternalOrientation;

extern bool g_bForceDisableColorMgmt;

static LogScope drm_log( "drm" );
static LogScope liftoff_log_scope( "liftoff" );

static std::unordered_map< std::string, std::string > pnps = {};

static void drm_unset_mode( struct drm_t *drm, bool force );
static void drm_unset_connector( struct drm_t *drm );
static void drm_update_screen_disabled( struct drm_t *drm );

/////////////////////////
// DRM leasing (wp_drm_lease_device_v1)
//
// Lets a VR runtime take a head-mounted display in direct mode while gamescope
// stays DRM master. A lease hands a connector, a free CRTC and a primary plane
// to the client. All of the state below is owned by the steamcompmgr thread
// (where every atomic commit happens); the Wayland side only talks to it
// through s_LeaseOps.
/////////////////////////

gamescope::ConVar<bool> cv_drm_lease_enable( "drm_lease_enable", true, "Offer non-desktop connectors (VR headsets) to clients through wp_drm_lease_device_v1." );

struct DRMLease_t
{
	uint64_t ulId = 0;
	uint32_t uLesseeId = 0;
	std::vector<uint32_t> connectorIds;
	std::vector<uint32_t> crtcIds;
	std::vector<uint32_t> planeIds;
};

struct DRMLeaseOp_t
{
	enum Type_t { Create, Revoke } eType;
	uint64_t ulId;
	std::vector<uint32_t> connectorIds;
};

static std::mutex s_LeaseOpsMutex;
static std::vector<DRMLeaseOp_t> s_LeaseOps;

static std::vector<DRMLease_t> s_DRMLeases;
static std::vector<gamescope::DrmLease::ConnectorInfo> s_PublishedLeaseConnectors;
static bool s_bLeaseConnectorsPublished = false;

static bool drm_is_object_leased( uint32_t uObjectId )
{
	for ( const DRMLease_t &lease : s_DRMLeases )
	{
		if ( std::find( lease.connectorIds.begin(), lease.connectorIds.end(), uObjectId ) != lease.connectorIds.end() ||
		     std::find( lease.crtcIds.begin(), lease.crtcIds.end(), uObjectId ) != lease.crtcIds.end() ||
		     std::find( lease.planeIds.begin(), lease.planeIds.end(), uObjectId ) != lease.planeIds.end() )
			return true;
	}
	return false;
}

// Connectors listed in GAMESCOPE_DRM_LEASE_CONNECTORS (comma separated, eg. "HDMI-A-1")
// are leasable even if the kernel did not flag them non-desktop.
static bool drm_connector_forced_leasable( const char *pszName )
{
	static const std::vector<std::string> s_ForcedNames = []()
	{
		std::vector<std::string> names;
		const char *pszEnv = getenv( "GAMESCOPE_DRM_LEASE_CONNECTORS" );
		if ( pszEnv && *pszEnv )
		{
			std::string sEnv = pszEnv;
			size_t uStart = 0;
			while ( uStart <= sEnv.size() )
			{
				size_t uEnd = sEnv.find( ',', uStart );
				if ( uEnd == std::string::npos )
					uEnd = sEnv.size();
				if ( uEnd > uStart )
					names.emplace_back( sEnv.substr( uStart, uEnd - uStart ) );
				uStart = uEnd + 1;
			}
		}
		return names;
	}();

	return std::find( s_ForcedNames.begin(), s_ForcedNames.end(), pszName ) != s_ForcedNames.end();
}

// Non-desktop connectors (HMDs) are never used as gamescope's own output.
static bool drm_connector_is_non_desktop( gamescope::CDRMConnector *pConnector )
{
	if ( pConnector->GetProperties().non_desktop && pConnector->GetProperties().non_desktop->GetCurrentValue() != 0 )
		return true;

	return drm_connector_forced_leasable( pConnector->GetName() );
}

static gamescope::CDRMConnector *drm_find_connector( struct drm_t *drm, uint32_t uConnectorId )
{
	auto iter = drm->connectors.find( uConnectorId );
	return iter != drm->connectors.end() ? &iter->second : nullptr;
}

static std::vector<gamescope::DrmLease::ConnectorInfo> drm_lease_compute_available( struct drm_t *drm )
{
	std::vector<gamescope::DrmLease::ConnectorInfo> available;
	if ( !cv_drm_lease_enable )
		return available;

	for ( auto &iter : drm->connectors )
	{
		gamescope::CDRMConnector *pConnector = &iter.second;

		if ( pConnector->GetModeConnector()->connection != DRM_MODE_CONNECTED )
			continue;
		if ( pConnector == drm->pConnector )
			continue;
		if ( !drm_connector_is_non_desktop( pConnector ) )
			continue;
		if ( drm_is_object_leased( pConnector->GetObjectId() ) )
			continue;

		std::string sDescription;
		if ( pConnector->GetMake() && pConnector->GetModel() )
			sDescription = std::string( pConnector->GetMake() ) + " " + pConnector->GetModel();
		else if ( pConnector->GetModel() )
			sDescription = pConnector->GetModel();
		else
			sDescription = pConnector->GetName();

		available.push_back( gamescope::DrmLease::ConnectorInfo
		{
			.uConnectorId = pConnector->GetObjectId(),
			.sName = pConnector->GetName(),
			.sDescription = std::move( sDescription ),
		} );
	}

	std::sort( available.begin(), available.end(),
		[]( const auto &a, const auto &b ) { return a.uConnectorId < b.uConnectorId; } );

	return available;
}

static void drm_lease_restore_liftoff_planes( struct drm_t *drm, const std::vector<uint32_t> &planeIds )
{
	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		if ( pPlane->pLiftoffPlane )
			continue;
		if ( std::find( planeIds.begin(), planeIds.end(), pPlane->GetObjectId() ) == planeIds.end() )
			continue;

		pPlane->pLiftoffPlane = liftoff_plane_create( drm->lo_device, pPlane->GetObjectId() );
		if ( !pPlane->pLiftoffPlane )
			drm_log.errorf( "lease: failed to give plane %u back to liftoff", pPlane->GetObjectId() );
	}
}

// Returns the lease fd, or -1.
static int drm_lease_create( struct drm_t *drm, uint64_t ulId, const std::vector<uint32_t> &connectorIds )
{
	if ( !cv_drm_lease_enable )
		return -1;

	DRMLease_t lease{ .ulId = ulId };

	for ( uint32_t uConnectorId : connectorIds )
	{
		gamescope::CDRMConnector *pConnector = drm_find_connector( drm, uConnectorId );
		if ( !pConnector ||
		     pConnector == drm->pConnector ||
		     pConnector->GetModeConnector()->connection != DRM_MODE_CONNECTED ||
		     !drm_connector_is_non_desktop( pConnector ) ||
		     drm_is_object_leased( uConnectorId ) )
		{
			drm_log.errorf( "lease %lu: connector %u is not available for lease", (unsigned long)ulId, uConnectorId );
			return -1;
		}

		gamescope::CDRMCRTC *pLeaseCRTC = nullptr;
		for ( std::unique_ptr< gamescope::CDRMCRTC > &pCRTC : drm->crtcs )
		{
			if ( !( pConnector->GetPossibleCRTCMask() & pCRTC->GetCRTCMask() ) )
				continue;
			if ( pCRTC.get() == drm->pCRTC || drm_is_object_leased( pCRTC->GetObjectId() ) )
				continue;
			if ( std::find( lease.crtcIds.begin(), lease.crtcIds.end(), pCRTC->GetObjectId() ) != lease.crtcIds.end() )
				continue;

			pLeaseCRTC = pCRTC.get();
			break;
		}

		if ( !pLeaseCRTC )
		{
			drm_log.errorf( "lease %lu: no free CRTC for connector %s", (unsigned long)ulId, pConnector->GetName() );
			return -1;
		}

		gamescope::CDRMPlane *pLeasePlane = nullptr;
		for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
		{
			if ( pPlane->GetProperties().type->GetCurrentValue() != DRM_PLANE_TYPE_PRIMARY )
				continue;
			if ( !( pPlane->GetModePlane()->possible_crtcs & pLeaseCRTC->GetCRTCMask() ) )
				continue;
			if ( pPlane.get() == drm->pPrimaryPlane || drm_is_object_leased( pPlane->GetObjectId() ) )
				continue;
			if ( std::find( lease.planeIds.begin(), lease.planeIds.end(), pPlane->GetObjectId() ) != lease.planeIds.end() )
				continue;

			// Don't steal a plane liftoff is currently scanning out on our own CRTC.
			drmModePlane *pKernelPlane = drmModeGetPlane( drm->fd, pPlane->GetObjectId() );
			const uint32_t uKernelCRTC = pKernelPlane ? pKernelPlane->crtc_id : 0;
			if ( pKernelPlane )
				drmModeFreePlane( pKernelPlane );
			if ( uKernelCRTC != 0 && uKernelCRTC != pLeaseCRTC->GetObjectId() )
				continue;

			pLeasePlane = pPlane.get();
			break;
		}

		if ( !pLeasePlane )
		{
			drm_log.errorf( "lease %lu: no free primary plane for connector %s", (unsigned long)ulId, pConnector->GetName() );
			return -1;
		}

		lease.connectorIds.push_back( pConnector->GetObjectId() );
		lease.crtcIds.push_back( pLeaseCRTC->GetObjectId() );
		lease.planeIds.push_back( pLeasePlane->GetObjectId() );

		drm_log.infof( "lease %lu: %s -> CRTC %u, plane %u", (unsigned long)ulId, pConnector->GetName(), pLeaseCRTC->GetObjectId(), pLeasePlane->GetObjectId() );
	}

	// Take the planes away from liftoff first: it disables every plane it
	// manages but isn't using, which would blank the headset on our next commit.
	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		if ( pPlane->pLiftoffPlane && std::find( lease.planeIds.begin(), lease.planeIds.end(), pPlane->GetObjectId() ) != lease.planeIds.end() )
		{
			liftoff_plane_destroy( pPlane->pLiftoffPlane );
			pPlane->pLiftoffPlane = nullptr;
		}
	}

	std::vector<uint32_t> objects;
	objects.insert( objects.end(), lease.connectorIds.begin(), lease.connectorIds.end() );
	objects.insert( objects.end(), lease.crtcIds.begin(), lease.crtcIds.end() );
	objects.insert( objects.end(), lease.planeIds.begin(), lease.planeIds.end() );

	int nLeaseFd = drmModeCreateLease( drm->fd, objects.data(), (int)objects.size(), O_CLOEXEC, &lease.uLesseeId );
	if ( nLeaseFd < 0 )
	{
		drm_log.errorf( "lease %lu: drmModeCreateLease failed: %s", (unsigned long)ulId, strerror( -nLeaseFd ) );
		drm_lease_restore_liftoff_planes( drm, lease.planeIds );
		return -1;
	}

	drm_log.infof( "lease %lu: created, lessee %u", (unsigned long)ulId, lease.uLesseeId );
	s_DRMLeases.push_back( std::move( lease ) );
	return nLeaseFd;
}

// Turns off what the lessee left on screen and hands the planes back to liftoff.
static void drm_lease_cleanup( struct drm_t *drm, const DRMLease_t &lease )
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	std::vector<gamescope::CDRMAtomicProperty *> touched;

	auto set = [&]( std::optional<gamescope::CDRMAtomicProperty> &oProp, uint64_t ulValue )
	{
		if ( oProp && oProp->SetPendingValue( req, ulValue, true ) >= 0 )
			touched.push_back( &*oProp );
	};

	for ( uint32_t uConnectorId : lease.connectorIds )
	{
		if ( gamescope::CDRMConnector *pConnector = drm_find_connector( drm, uConnectorId ) )
			set( pConnector->GetProperties().CRTC_ID, 0 );
	}

	for ( std::unique_ptr< gamescope::CDRMCRTC > &pCRTC : drm->crtcs )
	{
		if ( std::find( lease.crtcIds.begin(), lease.crtcIds.end(), pCRTC->GetObjectId() ) == lease.crtcIds.end() )
			continue;
		set( pCRTC->GetProperties().ACTIVE, 0 );
		set( pCRTC->GetProperties().MODE_ID, 0 );
	}

	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		if ( std::find( lease.planeIds.begin(), lease.planeIds.end(), pPlane->GetObjectId() ) == lease.planeIds.end() )
			continue;
		set( pPlane->GetProperties().FB_ID, 0 );
		set( pPlane->GetProperties().CRTC_ID, 0 );
	}

	int ret = drmModeAtomicCommit( drm->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr );
	for ( gamescope::CDRMAtomicProperty *pProp : touched )
	{
		if ( ret == 0 )
			pProp->OnCommit();
		else
			pProp->Rollback();
	}
	if ( ret != 0 )
		drm_log.errorf( "lease %lu: failed to turn off leased objects: %s", (unsigned long)lease.ulId, strerror( -ret ) );
	drmModeAtomicFree( req );

	drm_lease_restore_liftoff_planes( drm, lease.planeIds );
}

static void drm_lease_revoke_all( struct drm_t *drm )
{
	for ( const DRMLease_t &lease : s_DRMLeases )
		drmModeRevokeLease( drm->fd, lease.uLesseeId );
	s_DRMLeases.clear();
}

// Runs on the steamcompmgr thread, from PollState.
static void drm_lease_process( struct drm_t *drm, bool bConnectorsChanged )
{
	std::vector<DRMLeaseOp_t> ops;
	{
		std::scoped_lock lock( s_LeaseOpsMutex );
		ops.swap( s_LeaseOps );
	}

	std::vector<std::pair<uint64_t, int>> created;
	std::vector<uint64_t> finished;

	for ( DRMLeaseOp_t &op : ops )
	{
		if ( op.eType == DRMLeaseOp_t::Create )
		{
			created.emplace_back( op.ulId, drm_lease_create( drm, op.ulId, op.connectorIds ) );
		}
		else
		{
			auto iter = std::find_if( s_DRMLeases.begin(), s_DRMLeases.end(), [&]( const DRMLease_t &l ) { return l.ulId == op.ulId; } );
			if ( iter == s_DRMLeases.end() )
				continue;

			drm_log.infof( "lease %lu: revoking", (unsigned long)op.ulId );
			drmModeRevokeLease( drm->fd, iter->uLesseeId );
			DRMLease_t lease = std::move( *iter );
			s_DRMLeases.erase( iter );
			drm_lease_cleanup( drm, lease );
		}
	}

	// A lease also ends when the lessee closes its fd (eg. SteamVR exits).
	if ( !s_DRMLeases.empty() )
	{
		drmModeLesseeListPtr pLessees = drmModeListLessees( drm->fd );
		if ( pLessees )
		{
			for ( auto iter = s_DRMLeases.begin(); iter != s_DRMLeases.end(); )
			{
				const bool bAlive = std::find( pLessees->lessees, pLessees->lessees + pLessees->count, iter->uLesseeId ) != pLessees->lessees + pLessees->count;
				if ( bAlive )
				{
					iter++;
					continue;
				}

				drm_log.infof( "lease %lu: lessee %u went away", (unsigned long)iter->ulId, iter->uLesseeId );
				finished.push_back( iter->ulId );
				DRMLease_t lease = std::move( *iter );
				iter = s_DRMLeases.erase( iter );
				drm_lease_cleanup( drm, lease );
			}
			drmFree( pLessees );
		}
	}

	const bool bRecompute = bConnectorsChanged || !ops.empty() || !finished.empty() || !s_bLeaseConnectorsPublished;
	if ( !bRecompute )
		return;

	std::vector<gamescope::DrmLease::ConnectorInfo> available = drm_lease_compute_available( drm );
	const bool bPublish = !s_bLeaseConnectorsPublished || available != s_PublishedLeaseConnectors;

	if ( created.empty() && finished.empty() && !bPublish )
		return;

	wlserver_lock();
	for ( auto &[ ulId, nFd ] : created )
		gamescope::DrmLease::OnLeaseCreated( ulId, nFd );
	for ( uint64_t ulId : finished )
		gamescope::DrmLease::OnLeaseFinished( ulId );
	if ( bPublish )
		gamescope::DrmLease::SetAvailableConnectors( available );
	wlserver_unlock();

	if ( bPublish )
	{
		s_PublishedLeaseConnectors = std::move( available );
		s_bLeaseConnectorsPublished = true;
	}
}

int drm_lease_open_client_fd()
{
	// Same as wlroots: open the node again, so the client gets its own
	// non-master file description it can only use to accept leases.
	if ( g_DRM.fd < 0 )
		return -1;

	char *pszPath = drmGetDeviceNameFromFd2( g_DRM.fd );
	if ( !pszPath )
		return -1;

	int nFd = open( pszPath, O_RDWR | O_CLOEXEC );
	if ( nFd < 0 )
		drm_log.errorf_errno( "lease: failed to open %s", pszPath );
	free( pszPath );

	if ( nFd >= 0 && drmIsMaster( nFd ) && drmDropMaster( nFd ) != 0 )
	{
		drm_log.errorf( "lease: failed to drop master on client fd" );
		close( nFd );
		return -1;
	}

	return nFd;
}

void drm_lease_queue_create( uint64_t ulLeaseId, std::vector<uint32_t> connectorIds )
{
	{
		std::scoped_lock lock( s_LeaseOpsMutex );
		s_LeaseOps.push_back( DRMLeaseOp_t{ DRMLeaseOp_t::Create, ulLeaseId, std::move( connectorIds ) } );
	}
	nudge_steamcompmgr();
}

void drm_lease_queue_revoke( uint64_t ulLeaseId )
{
	{
		std::scoped_lock lock( s_LeaseOpsMutex );
		s_LeaseOps.push_back( DRMLeaseOp_t{ DRMLeaseOp_t::Revoke, ulLeaseId, {} } );
	}
	nudge_steamcompmgr();
}

static constexpr uint32_t s_kSteamDeckLCDRates[] =
{
	40, 41, 42, 43, 44, 45, 46, 47, 48, 49,
	50, 51, 52, 53, 54, 55, 56, 57, 58, 59,
	60,
};

static constexpr uint32_t s_kSteamDeckOLEDRates[] =
{
	45, 47, 48, 49, 
	50, 51, 53, 55, 56, 59, 
	60, 62, 64, 65, 66, 68, 
	72, 73, 76, 77, 78, 
	80, 81, 82, 84, 85, 86, 87, 88, 
	90, 
};

void update_connector_display_info_wl(struct drm_t *drm)
{
	wlserver_lock();
	for ( const auto &control : wlserver.gamescope_controls )
	{
		wlserver_send_gamescope_control( control );
	}
	wlserver_unlock();
}

inline uint64_t drm_calc_s31_32(float val)
{
	// S31.32 sign-magnitude
	float integral = 0.0f;
	float fractional = modf( fabsf( val ), &integral );

	union
	{
		struct
		{
			uint64_t fractional : 32;
			uint64_t integral   : 31;
			uint64_t sign_part  : 1;
		} s31_32_bits;
		uint64_t s31_32;
	} color;

	color.s31_32_bits.sign_part  = val < 0 ? 1 : 0;
	color.s31_32_bits.integral   = uint64_t( integral );
	color.s31_32_bits.fractional = uint64_t( fractional * float( 1ull << 32 ) );

	return color.s31_32;
}

static gamescope::CDRMCRTC *find_crtc_for_connector( struct drm_t *drm, gamescope::CDRMConnector *pConnector )
{
	for ( std::unique_ptr< gamescope::CDRMCRTC > &pCRTC : drm->crtcs )
	{
		if ( drm_is_object_leased( pCRTC->GetObjectId() ) )
			continue;

		if ( pConnector->GetPossibleCRTCMask() & pCRTC->GetCRTCMask() )
			return pCRTC.get();
	}

	return nullptr;
}

static bool get_plane_formats( struct drm_t *drm, gamescope::CDRMPlane *pPlane, struct wlr_drm_format_set *pFormatSet )
{
	for ( uint32_t i = 0; i < pPlane->GetModePlane()->count_formats; i++ )
	{
		const uint32_t uFormat = pPlane->GetModePlane()->formats[ i ];
		wlr_drm_format_set_add( pFormatSet, uFormat, DRM_FORMAT_MOD_INVALID );
	}

	if ( pPlane->GetProperties().IN_FORMATS )
	{
		const uint64_t ulBlobId = pPlane->GetProperties().IN_FORMATS->GetCurrentValue();

		drmModePropertyBlobRes *pBlob = drmModeGetPropertyBlob( drm->fd, ulBlobId );
		if ( !pBlob )
		{
			drm_log.errorf_errno("drmModeGetPropertyBlob(IN_FORMATS) failed");
			return false;
		}
		defer( drmModeFreePropertyBlob( pBlob ) );

		drm_format_modifier_blob *pModifierBlob = reinterpret_cast<drm_format_modifier_blob *>( pBlob->data );

		uint32_t *pFormats = reinterpret_cast<uint32_t *>( reinterpret_cast<uint8_t *>( pBlob->data ) + pModifierBlob->formats_offset );
		drm_format_modifier *pMods = reinterpret_cast<drm_format_modifier *>( reinterpret_cast<uint8_t *>( pBlob->data ) + pModifierBlob->modifiers_offset );

		for ( uint32_t i = 0; i < pModifierBlob->count_modifiers; i++ )
		{
			for ( uint32_t j = 0; j < 64; j++ )
			{
				if ( pMods[i].formats & ( uint64_t(1) << j ) )
					wlr_drm_format_set_add( pFormatSet, pFormats[j + pMods[i].offset], pMods[i].modifier );
			}
		}
	}

	return true;
}

static uint32_t pick_plane_format( const struct wlr_drm_format_set *formats, uint32_t Xformat, uint32_t Aformat )
{
	const VkFormatFeatureFlags neededFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
	uint32_t result = DRM_FORMAT_INVALID;
	for ( size_t i = 0; i < formats->len; i++ ) {
		uint32_t fmt = formats->formats[i].format;

		// Skip formats that we cannot use with the Vulkan device
		if ( !vulkan_format_supports_features( DRMFormatToVulkan(fmt, false), neededFeatures ) )
			continue;

		if ( fmt == Xformat ) {
			// Prefer formats without alpha channel for main plane
			result = fmt;
		} else if ( result == DRM_FORMAT_INVALID && fmt == Aformat ) {
			result = fmt;
		}
	}
	return result;
}

/* Pick a primary plane that can be connected to the chosen CRTC. */
static gamescope::CDRMPlane *find_primary_plane(struct drm_t *drm)
{
	if ( !drm->pCRTC )
		return nullptr;

	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		if ( drm_is_object_leased( pPlane->GetObjectId() ) )
			continue;

		if ( pPlane->GetModePlane()->possible_crtcs & drm->pCRTC->GetCRTCMask() )
		{
			if ( pPlane->GetProperties().type->GetCurrentValue() == DRM_PLANE_TYPE_PRIMARY )
				return pPlane.get();
		}
	}

	return nullptr;
}

/* Pick any primary plane, ignoring CRTC routing, to bootstrap a headless start. */
static gamescope::CDRMPlane *find_any_primary_plane(struct drm_t *drm)
{
	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		if ( drm_is_object_leased( pPlane->GetObjectId() ) )
			continue;

		if ( pPlane->GetProperties().type->GetCurrentValue() == DRM_PLANE_TYPE_PRIMARY )
			return pPlane.get();
	}

	return nullptr;
}

static bool have_overlay_planes(struct drm_t *drm)
{
	if ( !drm->pCRTC )
		return false;

	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		if ( pPlane->GetModePlane()->possible_crtcs & drm->pCRTC->GetCRTCMask() )
		{
			if ( pPlane->GetProperties().type->GetCurrentValue() == DRM_PLANE_TYPE_OVERLAY )
				return true;
		}
	}

	return false;
}

extern void mangoapp_output_update( uint64_t vblanktime );
extern std::atomic<uint32_t> g_uScanoutRefreshmHz;
static void page_flip_handler(int fd, unsigned int frame, unsigned int sec, unsigned int usec, unsigned int crtc_id, void *data)
{
	DRMPresentCtx *pCtx = reinterpret_cast<DRMPresentCtx *>( data );

	// Make this const when we move into CDRMBackend.
	if ( g_DRM.pConnector )
		g_DRM.pConnector->PresentationFeedback().m_uCompletedPresents = pCtx->ulPendingFlipCount;

	if ( !g_DRM.pCRTC )
		return;

	if ( g_DRM.pCRTC->GetObjectId() != crtc_id )
		return;

	static uint64_t ulLastVBlankTime = 0;

	// This is the last vblank time
	uint64_t vblanktime = sec * 1'000'000'000lu + usec * 1'000lu;
	GetVBlankTimer().MarkVBlank( vblanktime, true );

	// TODO: get the fbids_queued instance from data if we ever have more than one in flight

	drm_log.debugf("page_flip_handler %" PRIu64 " delta: %" PRIu64, pCtx->ulPendingFlipCount, vblanktime - ulLastVBlankTime );
	gpuvis_trace_printf("page_flip_handler %" PRIu64, pCtx->ulPendingFlipCount);

	ulLastVBlankTime = vblanktime;

	// frame is the vblank count, so its delta includes refreshes VRR scanned out without a flip.
	static unsigned int s_uRateFrame = 0;
	static uint64_t s_ulRateTime = 0;
	static unsigned int s_uRateCRTC = 0;
	if ( crtc_id != s_uRateCRTC || vblanktime < s_ulRateTime )
		s_ulRateTime = 0;
	if ( !s_ulRateTime || vblanktime - s_ulRateTime >= 500'000'000ul )
	{
		g_uScanoutRefreshmHz = s_ulRateTime
			? uint32_t( uint64_t( frame - s_uRateFrame ) * 1'000'000'000'000ul / ( vblanktime - s_ulRateTime ) )
			: 0;
		s_uRateFrame = frame;
		s_ulRateTime = vblanktime;
		s_uRateCRTC = crtc_id;
	}

	{
		std::scoped_lock lock{ g_DRM.m_QueuedFbIdsMutex, g_DRM.m_mutVisibleFbIds };
		// Swap and clear from queue -> visible to avoid allocations.
		g_DRM.m_VisibleFbIds.swap( g_DRM.m_QueuedFbIds );
		g_DRM.m_QueuedFbIds.clear();
	}

	g_DRM.uPendingFlipCount--;
	g_DRM.uPendingFlipCount.notify_all();

	mangoapp_output_update( vblanktime );

	// Nudge so that steamcompmgr releases commits.
	nudge_steamcompmgr();
}

void flip_handler_thread_run(void)
{
	pthread_setname_np( pthread_self(), "gamescope-kms" );

	// Prepare pollfds: one for DRM fd and one for the pipe read end to
	// detect when the write end is closed (POLLHUP) to exit.
	struct pollfd fds[2];
	int nfds = 0;

	fds[nfds].fd = g_DRM.fd;
	fds[nfds].events = POLLIN;
	nfds++;

	fds[nfds].fd = g_page_flip_pipe_fds[0];
	fds[nfds].events = POLLIN;
	nfds++;

	while ( !g_page_flip_handler_thread_should_exit.load( std::memory_order_acquire ) )
	{
		int ret = poll( fds, nfds, -1 );
		if ( ret < 0 ) {
			if ( errno == EINTR )
				continue;
			drm_log.errorf_errno( "polling for DRM events failed" );
			break;
		}

		// Check if the pipe read end got POLLHUP (write end closed) to exit.
		if ( fds[1].revents & (POLLIN | POLLHUP) ) {
			break;
		}

		if ( (fds[0].revents & POLLIN) ) {
			drmEventContext evctx = {
				.version = 3,
				.page_flip_handler2 = page_flip_handler,
			};
			drmHandleEvent( g_DRM.fd, &evctx );
		}
	}

	drm_log.debugf("page_flip_handler_thread exiting");
}

static bool refresh_state( drm_t *drm )
{
	drmModeRes *pResources = drmModeGetResources( drm->fd );
	if ( pResources == nullptr )
	{
		drm_log.errorf_errno( "drmModeGetResources failed" );
		return false;
	}
	defer( drmModeFreeResources( pResources ) );

	// Add connectors which appeared
	for ( int i = 0; i < pResources->count_connectors; i++ )
	{
		uint32_t uConnectorId = pResources->connectors[i];

		drmModeConnector *pConnector = drmModeGetConnector( drm->fd, uConnectorId );
		if ( !pConnector )
			continue;

		if ( cv_drm_ignore_internal_connectors )
		{
			if ( pConnector->connector_type == DRM_MODE_CONNECTOR_eDP ||
				pConnector->connector_type == DRM_MODE_CONNECTOR_LVDS ||
				pConnector->connector_type == DRM_MODE_CONNECTOR_DSI )
			{
				drmModeFreeConnector( pConnector );
				continue;
			}
		}

		if ( !drm->connectors.contains( uConnectorId ) )
		{
			drm->connectors.emplace(
				std::piecewise_construct,
				std::forward_as_tuple( uConnectorId ),
				std::forward_as_tuple( reinterpret_cast<gamescope::CDRMBackend *>( GetBackend() ), pConnector ) );
		}
	}

	// Remove connectors which disappeared
	for ( auto iter = drm->connectors.begin(); iter != drm->connectors.end(); )
	{
		gamescope::CDRMConnector *pConnector = &iter->second;

		const bool bFound = std::any_of(
			pResources->connectors,
			pResources->connectors + pResources->count_connectors,
			std::bind_front( std::equal_to{}, pConnector->GetObjectId() ) );

		if ( !bFound )
		{
			drm_log.debugf( "Connector '%s' disappeared.", pConnector->GetName() );

			if ( drm->pConnector == pConnector )
			{
				drm_log.infof( "Current connector '%s' disappeared.", pConnector->GetName() );
				drm->pConnector = nullptr;
			}

			iter = drm->connectors.erase( iter );
		}
		else
			iter++;
	}

	// Re-probe connectors props and status)
	for ( auto &iter : drm->connectors )
	{
		gamescope::CDRMConnector *pConnector = &iter.second;
		pConnector->RefreshState();
	}

	for ( std::unique_ptr< gamescope::CDRMCRTC > &pCRTC : drm->crtcs )
		pCRTC->RefreshState();

	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
		pPlane->RefreshState();

	drm_update_screen_disabled( drm );

	return true;
}

static bool get_resources(struct drm_t *drm)
{
	{
		drmModeRes *pResources = drmModeGetResources( drm->fd );
		if ( !pResources )
		{
			drm_log.errorf_errno( "drmModeGetResources failed" );
			return false;
		}
		defer( drmModeFreeResources( pResources ) );

		for ( int i = 0; i < pResources->count_crtcs; i++ )
		{
			drmModeCrtc *pCRTC = drmModeGetCrtc( drm->fd, pResources->crtcs[ i ] );
			if ( pCRTC )
				drm->crtcs.emplace_back( std::make_unique<gamescope::CDRMCRTC>( pCRTC, 1u << i ) );
		}
	}

	{
		drmModePlaneRes *pPlaneResources = drmModeGetPlaneResources( drm->fd );
		if ( !pPlaneResources )
		{
			drm_log.errorf_errno( "drmModeGetPlaneResources failed" );
			return false;
		}
		defer( drmModeFreePlaneResources( pPlaneResources ) );

		for ( uint32_t i = 0; i < pPlaneResources->count_planes; i++ )
		{
			drmModePlane *pPlane = drmModeGetPlane( drm->fd, pPlaneResources->planes[ i ] );
			if ( pPlane )
				drm->planes.emplace_back( std::make_unique<gamescope::CDRMPlane>( pPlane ) );
		}
	}

	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
		pPlane->InitColorPipelines();

	if ( g_bSupportsColorPipeline &&
	     std::none_of( drm->planes.begin(), drm->planes.end(), []( std::unique_ptr< gamescope::CDRMPlane > &pPlane ){ return pPlane->GetColorPipeline() && pPlane->GetColorPipeline()->pFixedMatrix; } ) )
	{
		// The cap hides COLOR_ENCODING and COLOR_RANGE, so YUV only scans out through a Fixed Matrix colorop.
		drm_log.infof( "No plane color pipeline has a Fixed Matrix, keeping the legacy color properties" );
		if ( g_bSupportsCRTCColorPipeline && drmSetClientCap( drm->fd, DRM_CLIENT_CAP_CRTC_COLOR_PIPELINE, 0 ) != 0 )
			drm_log.errorf_errno( "drmSetClientCap(CRTC_COLOR_PIPELINE, 0) failed" );
		if ( drmSetClientCap( drm->fd, DRM_CLIENT_CAP_PLANE_COLOR_PIPELINE, 0 ) != 0 )
			drm_log.errorf_errno( "drmSetClientCap(PLANE_COLOR_PIPELINE, 0) failed" );
		g_bSupportsColorPipeline = false;
		g_bSupportsCRTCColorPipeline = false;

		for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
			pPlane->ClearColorPipelines();
	}

	if ( g_bSupportsCRTCColorPipeline )
	{
		for ( std::unique_ptr< gamescope::CDRMCRTC > &pCRTC : drm->crtcs )
			pCRTC->InitColorPipelines();
	}

	if ( g_bSupportsCRTCColorPipeline &&
	     std::none_of( drm->crtcs.begin(), drm->crtcs.end(), []( std::unique_ptr< gamescope::CDRMCRTC > &pCRTC ){ return pCRTC->GetColorPipeline() != nullptr; } ) )
	{
		// The cap hides GAMMA_LUT, which the colorop path then needs to re-encode the blend.
		drm_log.infof( "No CRTC color pipeline has a 3D LUT or a regamma curve, keeping the legacy CRTC color properties" );
		if ( drmSetClientCap( drm->fd, DRM_CLIENT_CAP_CRTC_COLOR_PIPELINE, 0 ) != 0 )
			drm_log.errorf_errno( "drmSetClientCap(CRTC_COLOR_PIPELINE, 0) failed" );
		g_bSupportsCRTCColorPipeline = false;
	}

	const bool bAMDPrivateColor = std::any_of( drm->planes.begin(), drm->planes.end(),
		[]( std::unique_ptr< gamescope::CDRMPlane > &pPlane ){ return pPlane->GetProperties().AMD_PLANE_CTM.has_value() && pPlane->GetProperties().AMD_PLANE_BLEND_TF.has_value(); } );
	drm_log.infof( "Scanout color management: %s",
		g_bSupportsCRTCColorPipeline ? "plane and CRTC color pipelines" :
		g_bSupportsColorPipeline ? "plane color pipelines" :
		bAMDPrivateColor ? "AMD private plane properties" : "none" );

	// Re-reads the properties the caps hid.
	return refresh_state( drm );
}

struct mode_blocklist_entry
{
	uint32_t width, height, refresh;
};

// Filter out reporting some modes that are required for
// certain certifications, but are completely useless,
// and probably don't fit the display pixel size.
static mode_blocklist_entry g_badModes[] =
{
	{ 4096, 2160, 0 },
};

static bool is_bad_mode( const drmModeModeInfo *mode )
{
	for (const auto& badMode : g_badModes) {
		if ((badMode.width   == 0 || mode->hdisplay == badMode.width)
		 && (badMode.height  == 0 || mode->vdisplay == badMode.height)
		 && (badMode.refresh == 0 || mode->vrefresh == badMode.refresh))
			return true;
	}

	return false;
}

static const drmModeModeInfo *find_mode( const drmModeConnector *connector, int hdisplay, int vdisplay, uint32_t vrefresh )
{
	for (int i = 0; i < connector->count_modes; i++) {
		const drmModeModeInfo *mode = &connector->modes[i];

		if (is_bad_mode(mode))
			continue;

		if (hdisplay != 0 && hdisplay != mode->hdisplay)
			continue;
		if (vdisplay != 0 && vdisplay != mode->vdisplay)
			continue;
		if (vrefresh != 0 && vrefresh != mode->vrefresh)
			continue;

		return mode;
	}

	return NULL;
}

static std::unordered_map<std::string, int> parse_connector_priorities(const char *str)
{
	std::unordered_map<std::string, int> priorities{};
	if (!str) {
		return priorities;
	}
	int i = 0;
	char *buf = strdup(str);
	char *name = strtok(buf, ",");
	while (name) {
		priorities[name] = i;
		i++;
		name = strtok(nullptr, ",");
	}
	free(buf);
	return priorities;
}

static int get_connector_priority(struct drm_t *drm, const char *name)
{
	if (drm->connector_priorities.count(name) > 0) {
		return drm->connector_priorities[name];
	}
	if (drm->connector_priorities.count("*") > 0) {
		return drm->connector_priorities["*"];
	}
	return drm->connector_priorities.size();
}

static bool get_saved_mode(const char *description, saved_mode &mode_info)
{
	const char *mode_file = getenv("GAMESCOPE_MODE_SAVE_FILE");
	if (!mode_file || !*mode_file)
		return false;

	FILE *file = fopen(mode_file, "r");
	if (!file)
		return false;

	char line[256];
    while (fgets(line, sizeof(line), file))
	{
		char saved_description[256];
		uint32_t broadcast_mode = 0;
        int ret = sscanf(line, "%255[^:]:%dx%d@%d %u", saved_description, &mode_info.width, &mode_info.height, &mode_info.refresh, &broadcast_mode);

		mode_info.broadcast_mode = (GamescopeBroadcastRGBMode_t) broadcast_mode;
		
		bool valid = ret == 4 || ret == 5;

		if (valid && !strcmp(saved_description, description))
		{
			fclose(file);
			return true;
		}
    }
	fclose(file);
	return false;
}

/* Same identity extraction as CDRMConnector::ParseEDID. */
static void parse_edid_identity(const di_edid *pEdid, char (&szMakePNP)[4], char (&szModel)[16])
{
	memset(szMakePNP, 0, sizeof(szMakePNP));
	memset(szModel, 0, sizeof(szModel));

	const di_edid_vendor_product *pProduct = di_edid_get_vendor_product(pEdid);
	memcpy(szMakePNP, pProduct->manufacturer, 3);

	const di_edid_display_descriptor *const *pDescriptors = di_edid_get_display_descriptors(pEdid);
	for (size_t i = 0; pDescriptors[i] != nullptr; i++)
	{
		if (di_edid_display_descriptor_get_tag(pDescriptors[i]) == DI_EDID_DISPLAY_DESCRIPTOR_PRODUCT_NAME)
			strncpy(szModel, di_edid_display_descriptor_get_string(pDescriptors[i]), sizeof(szModel) - 1);
	}
}

static constexpr const char *k_pszVirtualScreenName = "Virtual screen";

/* Resolve a mode from the display we last drove, identified by the persisted EDID. */
static bool get_last_display_mode(saved_mode &mode_info)
{
	// A mode picked while headless is saved under the virtual screen's own name.
	if (get_saved_mode(k_pszVirtualScreenName, mode_info) && mode_info.width > 0 && mode_info.height > 0 && mode_info.refresh > 0)
	{
		// A pick made against an earlier display's mode list does not carry over.
		std::vector<gamescope::BackendMode> modes = gamescope::LoadModeListFile();
		if (modes.empty() || std::any_of(modes.begin(), modes.end(), [&](const gamescope::BackendMode &mode)
			{
				return mode.uWidth == (uint32_t)mode_info.width && mode.uHeight == (uint32_t)mode_info.height && mode.uRefresh == (uint32_t)mode_info.refresh;
			}))
		{
			drm_log.infof("using saved mode %dx%d@%d of the virtual screen",
				mode_info.width, mode_info.height, mode_info.refresh);
			return true;
		}
	}

	const char *pszPath = gamescope::GetPatchedEdidPath();
	if (!pszPath)
		return false;

	FILE *pFile = fopen(pszPath, "rb");
	if (!pFile)
		return false;

	uint8_t edid[4096];
	size_t ulSize = fread(edid, 1, sizeof(edid), pFile);
	fclose(pFile);
	if (!ulSize)
		return false;

	di_info *pInfo = di_info_parse_edid(edid, ulSize);
	if (!pInfo)
		return false;
	defer( di_info_destroy( pInfo ) );

	const di_edid *pEdid = di_info_get_edid(pInfo);

	char szMakePNP[4];
	char szModel[16];
	parse_edid_identity(pEdid, szMakePNP, szModel);

	const char *pszMake = szMakePNP;
	auto pnpIter = pnps.find(szMakePNP);
	if (pnpIter != pnps.end())
		pszMake = pnpIter->second.c_str();

	// Matches the description format setup_best_connector saves modes under.
	char description[256];
	snprintf(description, sizeof(description), "%s %s", pszMake, szModel);

	if (get_saved_mode(description, mode_info) && mode_info.width > 0 && mode_info.height > 0 && mode_info.refresh > 0)
	{
		drm_log.infof("using saved mode %dx%d@%d of last connected display '%s'",
			mode_info.width, mode_info.height, mode_info.refresh, description);
		return true;
	}

	const di_edid_detailed_timing_def *const *pTimings = di_edid_get_detailed_timing_defs(pEdid);
	if (pTimings[0] && !pTimings[0]->interlaced)
	{
		const di_edid_detailed_timing_def *pDef = pTimings[0];
		int64_t lTotalPixels = (int64_t)(pDef->horiz_video + pDef->horiz_blank) * (pDef->vert_video + pDef->vert_blank);
		if (pDef->horiz_video > 0 && pDef->vert_video > 0 && lTotalPixels > 0 && pDef->pixel_clock_hz > 0)
		{
			mode_info.width = pDef->horiz_video;
			mode_info.height = pDef->vert_video;
			mode_info.refresh = (int)((pDef->pixel_clock_hz + lTotalPixels / 2) / lTotalPixels);
			if (mode_info.refresh > 0)
			{
				drm_log.infof("using preferred mode %dx%d@%d of last connected display '%s'",
					mode_info.width, mode_info.height, mode_info.refresh, description);
				return true;
			}
		}
	}

	return false;
}

namespace gamescope
{
	// Stands in for a null current connector while headless.
	class CDRMHeadlessConnector final : public CBaseBackendConnector
	{
	public:
		virtual bool IsHeadless() const override
		{
			return true;
		}
		// The null-connector path this replaces reports id 0, so keep that instead of an auto-assigned id.
		virtual uint64_t GetConnectorID() const override
		{
			return 0;
		}

		virtual GamescopeScreenType GetScreenType() const override
		{
			return GAMESCOPE_SCREEN_TYPE_EXTERNAL;
		}
		virtual GamescopePanelOrientation GetCurrentOrientation() const override
		{
			return GAMESCOPE_PANEL_ORIENTATION_0;
		}
		virtual bool SupportsHDR() const override
		{
			return false;
		}
		virtual bool IsHDRActive() const override
		{
			return false;
		}
		virtual const BackendConnectorHDRInfo &GetHDRInfo() const override
		{
			return m_HDRInfo;
		}
		virtual bool IsVRRActive() const override
		{
			return false;
		}
		virtual std::span<const BackendMode> GetModes() const override
		{
			return m_Modes;
		}

		virtual bool SupportsVRR() const override
		{
			return false;
		}

		virtual std::span<const uint8_t> GetRawEDID() const override
		{
			return std::span<const uint8_t>{};
		}
		virtual std::span<const uint32_t> GetValidDynamicRefreshRates() const override
		{
			return std::span<const uint32_t>{};
		}

		virtual void GetNativeColorimetry(
			bool bHDR10,
			displaycolorimetry_t *displayColorimetry, EOTF *displayEOTF,
			displaycolorimetry_t *outputEncodingColorimetry, EOTF *outputEncodingEOTF ) const override
		{
			*displayColorimetry = displaycolorimetry_709;
			*displayEOTF = EOTF_Gamma22;
			*outputEncodingColorimetry = displaycolorimetry_709;
			*outputEncodingEOTF = EOTF_Gamma22;
		}

		virtual const char *GetName() const override
		{
			return "Headless";
		}
		virtual const char *GetMake() const override
		{
			return "Gamescope";
		}
		virtual const char *GetModel() const override
		{
			return k_pszVirtualScreenName;
		}

		virtual int Present( const FrameInfo_t *pFrameInfo, bool bAsync ) override
		{
			return 0;
		}

		void RebuildModes()
		{
			m_Modes = LoadModeListFile();
			if ( m_Modes.empty() )
				m_Modes.push_back( BackendMode{ (uint32_t)g_nOutputWidth, (uint32_t)g_nOutputHeight, (uint32_t)ConvertmHzToHz( g_nOutputRefresh ) } );
		}

	private:
		BackendConnectorHDRInfo m_HDRInfo{};
		std::vector<BackendMode> m_Modes;
	};
}

static gamescope::CDRMHeadlessConnector s_HeadlessConnector;

static GamescopeBroadcastRGBMode_t s_ExternalBroadcastRGBMode = GAMESCOPE_BROADCAST_RGB_MODE_AUTOMATIC;

static bool setup_best_connector(struct drm_t *drm, bool force, bool initial)
{
	if (drm->pConnector && drm->pConnector->GetModeConnector()->connection != DRM_MODE_CONNECTED) {
		drm_log.infof("current connector '%s' disconnected", drm->pConnector->GetName());
		drm->pConnector = nullptr;
	}

	gamescope::CDRMConnector *best = nullptr;
	int nBestPriority = INT_MAX;
	for ( auto &iter : drm->connectors )
	{
		gamescope::CDRMConnector *pConnector = &iter.second;

		if ( pConnector->GetModeConnector()->connection != DRM_MODE_CONNECTED )
			continue;

		if ( g_bForceInternal && pConnector->GetScreenType() == gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL )
			continue;

		// Head-mounted displays are for leasing, never our own output.
		if ( drm_connector_is_non_desktop( pConnector ) || drm_is_object_leased( pConnector->GetObjectId() ) )
			continue;

		int nPriority = get_connector_priority( drm, pConnector->GetName() );
		if ( nPriority < nBestPriority )
		{
			best = pConnector;
			nBestPriority = nPriority;
		}
	}

	if ( best && best == drm->pConnector )
	{
		// If the device's EDID changed from user us, force a mode-change
		// as we might
		if ( best->HandleEdidChange() )
		{
			force = true;
		}
	}

	if (!force) {
		if ((!best && drm->pConnector) || (best && best == drm->pConnector)) {
			// Let's keep our current connector
			return true;
		}
	}

	if (best == nullptr) {
		drm_log.infof("cannot find any connected connector!");
		drm_unset_connector(drm);
		drm_unset_mode(drm, force);
		s_HeadlessConnector.RebuildModes();

		// Steam keys saved modes by the description, so get_last_display_mode reads this name back.
		const struct wlserver_output_info wlserver_output_info = {
			.description = k_pszVirtualScreenName,
		};
		wlserver_lock();
		wlserver_set_output_info(&wlserver_output_info);
		wlserver_unlock();
		update_connector_display_info_wl( drm );
		return true;
	}

	if (!drm_set_connector(drm, best)) {
		return false;
	}

	char description[256];
	if (best->GetScreenType() == gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL) {
		snprintf(description, sizeof(description), "Internal screen");
	} else if (best->GetMake() && best->GetModel()) {
		snprintf(description, sizeof(description), "%s %s", best->GetMake(), best->GetModel());
	} else if (best->GetModel()) {
		snprintf(description, sizeof(description), "%s", best->GetModel());
	} else {
		snprintf(description, sizeof(description), "External screen");
	}

	s_ExternalBroadcastRGBMode = GAMESCOPE_BROADCAST_RGB_MODE_AUTOMATIC;

	const drmModeModeInfo *mode = nullptr;
	if ( drm->preferred_width != 0 || drm->preferred_height != 0 || drm->preferred_refresh != 0 )
	{
		mode = find_mode(best->GetModeConnector(), drm->preferred_width, drm->preferred_height, gamescope::ConvertmHzToHz( drm->preferred_refresh ));
	}

	if (!mode && best->GetScreenType() == gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL) {
		saved_mode mode_info{};
		if (get_saved_mode(description, mode_info))
		{
			s_ExternalBroadcastRGBMode = mode_info.broadcast_mode;
			mode = find_mode(best->GetModeConnector(), mode_info.width, mode_info.height, mode_info.refresh);
		}
	}

	if (!mode) {
		mode = find_mode(best->GetModeConnector(), 0, 0, 0);
	}

	if (!mode) {
		drm_log.errorf("could not find mode!");
		return false;
	}

	if (!drm_set_mode(drm, mode)) {
		return false;
	}

	// Don't allow rollback of mode_id after connector change
	drm->current.mode_id = drm->pending.mode_id;

	const struct wlserver_output_info wlserver_output_info = {
		.description = description,
		.phys_width = (int) best->GetModeConnector()->mmWidth,
		.phys_height = (int) best->GetModeConnector()->mmHeight,
	};
	wlserver_lock();
	wlserver_set_output_info(&wlserver_output_info);
	wlserver_unlock();

	if (!initial)
	{
		WritePatchedEdid( best->GetRawEDID(), best->GetHDRInfo(), g_bRotated );
		WriteModeListFile( best->GetModes() );
	}

	update_connector_display_info_wl( drm );

	return true;
}

void load_pnps(void)
{
#ifdef HWDATA_PNP_IDS
	const char *filename = HWDATA_PNP_IDS;
	FILE *f = fopen(filename, "r");
	if (!f) {
		drm_log.infof("failed to open PNP IDs file at '%s'", filename);
		return;
	}

	char *line = NULL;
	size_t line_size = 0;
	while (getline(&line, &line_size, f) >= 0) {
		char *nl = strchr(line, '\n');
		if (nl) {
			*nl = '\0';
		}

		char *sep = strchr(line, '\t');
		if (!sep) {
			continue;
		}
		*sep = '\0';

		std::string id(line);
		std::string name(sep + 1);
		pnps[id] = name;
	}

	free(line);
	fclose(f);
#endif
}

extern bool env_to_bool(const char *env);

uint32_t g_uAlwaysSignalledSyncobj = 0;
int g_nAlwaysSignalledSyncFile = -1;

static void
gamescope_liftoff_log_handler(enum liftoff_log_priority liftoff_priority, const char *fmt, va_list args)
{
	enum LogPriority priority = LOG_DEBUG;
	
	switch ( liftoff_priority )
	{
		case LIFTOFF_ERROR:
			priority = LOG_ERROR;
			break;
		case LIFTOFF_DEBUG:
			priority = LOG_DEBUG;
			break;
		case LIFTOFF_SILENT:
			priority = LOG_SILENT;
			break;
	}

	liftoff_log_scope.vlogf(priority, fmt, args);
}

bool init_drm(struct drm_t *drm, int width, int height, int refresh)
{
	load_pnps();

	drm->bUseLiftoff = true;

	drm->preferred_width = width;
	drm->preferred_height = height;
	drm->preferred_refresh = refresh;

	drm->device_name = nullptr;
	dev_t dev_id = 0;
	if (vulkan_primary_dev_id(&dev_id)) {
		drmDevice *drm_dev = nullptr;
		if (drmGetDeviceFromDevId(dev_id, 0, &drm_dev) != 0) {
			drm_log.errorf("Failed to find DRM device with device ID %" PRIu64, (uint64_t)dev_id);
			return false;
		}
		assert(drm_dev->available_nodes & (1 << DRM_NODE_PRIMARY));
		drm->device_name = strdup(drm_dev->nodes[DRM_NODE_PRIMARY]);
		drm_log.infof("opening DRM node '%s'", drm->device_name);
	}
	else
	{
		drm_log.infof("warning: picking an arbitrary DRM device");
	}

	drm->fd = wlsession_open_kms( drm->device_name );
	if ( drm->fd < 0 )
	{
		drm_log.errorf("Could not open KMS device");
		return false;
	}

	if ( !drmIsKMS( drm->fd ) )
	{
		drm_log.errorf( "'%s' is not a KMS device", drm->device_name );
		wlsession_close_kms();
		return -1;
	}

	if (drmSetClientCap(drm->fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
		drm_log.errorf("drmSetClientCap(ATOMIC) failed");
		return false;
	}

	if (drmGetCap(drm->fd, DRM_CAP_CURSOR_WIDTH, &drm->cursor_width) != 0) {
		drm->cursor_width = 64;
	}
	if (drmGetCap(drm->fd, DRM_CAP_CURSOR_HEIGHT, &drm->cursor_height) != 0) {
		drm->cursor_height = 64;
	}

	uint64_t cap;
	g_bSupportsSyncObjs = drmGetCap(drm->fd, DRM_CAP_SYNCOBJ, &cap) == 0 && cap != 0;
	if ( g_bSupportsSyncObjs ) {
		int err = drmSyncobjCreate(drm->fd, DRM_SYNCOBJ_CREATE_SIGNALED, &g_uAlwaysSignalledSyncobj);
		if (err < 0) {
			drm_log.errorf("Failed to create dummy signalled syncobj");
			return false;
		}
		err = drmSyncobjExportSyncFile(drm->fd, g_uAlwaysSignalledSyncobj, &g_nAlwaysSignalledSyncFile);
		if (err < 0) {
			drm_log.errorf("Failed to create dummy signalled sync file");
			return false;
		}
	} else {
		drm_log.errorf("Syncobjs are not supported by the KMS driver");
	}

	if (drmGetCap(drm->fd, DRM_CAP_ADDFB2_MODIFIERS, &cap) == 0 && cap != 0) {
		drm->allow_modifiers = true;
	}

	g_bSupportsAsyncFlips = drmGetCap(drm->fd, DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP, &cap) == 0 && cap != 0;
	if (!g_bSupportsAsyncFlips)
		drm_log.errorf("Immediate flips are not supported by the KMS driver");

	static bool async_disabled = env_to_bool(getenv("GAMESCOPE_DISABLE_ASYNC_FLIPS"));

	if ( async_disabled )
	{
		g_bSupportsAsyncFlips = false;
		drm_log.errorf("Immediate flips disabled from environment");
	}

	g_bSupportsColorPipeline = drmSetClientCap(drm->fd, DRM_CLIENT_CAP_PLANE_COLOR_PIPELINE, 1) == 0;
	g_bSupportsCRTCColorPipeline = g_bSupportsColorPipeline && drmSetClientCap(drm->fd, DRM_CLIENT_CAP_CRTC_COLOR_PIPELINE, 1) == 0;

	if (!get_resources(drm)) {
		return false;
	}

	drm->lo_device = liftoff_device_create( drm->fd );
	if ( drm->lo_device == nullptr )
		return false;
	// Register planes one by one (instead of liftoff_device_register_all_planes)
	// so a plane can be taken away from liftoff while it is leased.
	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		pPlane->pLiftoffPlane = liftoff_plane_create( drm->lo_device, pPlane->GetObjectId() );
		if ( !pPlane->pLiftoffPlane )
			return false;
	}
	
	drm_log.infof("Connectors:");
	for ( auto &iter : drm->connectors )
	{
		gamescope::CDRMConnector *pConnector = &iter.second;

		const char *status_str = "disconnected";
		if ( pConnector->GetModeConnector()->connection == DRM_MODE_CONNECTED )
			status_str = "connected";

		drm_log.infof("  %s (%s)", pConnector->GetName(), status_str);
	}

	drm->connector_priorities = parse_connector_priorities( g_sOutputName );

	if (!setup_best_connector(drm, true, true)) {
		return false;
	}

	// Fetch formats which can be scanned out
	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		if ( !get_plane_formats( drm, pPlane.get(), &drm->formats ) )
			return false;
	}

	// TODO: intersect primary planes formats instead
	if ( !drm->pPrimaryPlane )
		drm->pPrimaryPlane = find_primary_plane( drm );

	// Headless start, there is no CRTC to route through yet.
	if ( !drm->pPrimaryPlane )
		drm->pPrimaryPlane = find_any_primary_plane( drm );

	if ( !drm->pPrimaryPlane )
	{
		drm_log.errorf("Failed to find a primary plane");
		return false;
	}

	if ( !get_plane_formats( drm, drm->pPrimaryPlane, &drm->primary_formats ) )
	{
		return false;
	}

	// Pick a 10-bit format at first for our composition buffer, for a couple of reasons:
	//
	// 1. Many game engines automatically render to 10-bit formats such as UE4 which means
	// that when we have to composite, we can keep the same HW dithering that we would get if
	// we just scanned them out directly.
	//
	// 2. When compositing HDR content as a fallback when we undock, it avoids introducing
	// a bunch of horrible banding when going to G2.2 curve.
	// It ensures that we can dither that.
	g_nDRMFormat = pick_plane_format(&drm->primary_formats, DRM_FORMAT_XRGB2101010, DRM_FORMAT_ARGB2101010);
	if ( g_nDRMFormat == DRM_FORMAT_INVALID ) {
		g_nDRMFormat = pick_plane_format(&drm->primary_formats, DRM_FORMAT_XBGR2101010, DRM_FORMAT_ABGR2101010);
		if ( g_nDRMFormat == DRM_FORMAT_INVALID ) {
			g_nDRMFormat = pick_plane_format(&drm->primary_formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888);
			if ( g_nDRMFormat == DRM_FORMAT_INVALID ) {
				drm_log.errorf("Primary plane doesn't support any formats >= 8888");
				return false;
			}
		}
	}

	if (have_overlay_planes(drm)) {
		// ARGB8888 is the Xformat and AFormat here in this function as we want transparent overlay
		g_nDRMFormatOverlay = pick_plane_format(&drm->formats, DRM_FORMAT_ARGB2101010, DRM_FORMAT_ARGB2101010);
		if ( g_nDRMFormatOverlay == DRM_FORMAT_INVALID ) {
			g_nDRMFormatOverlay = pick_plane_format(&drm->formats, DRM_FORMAT_ABGR2101010, DRM_FORMAT_ABGR2101010);
			if ( g_nDRMFormatOverlay == DRM_FORMAT_INVALID ) {
				g_nDRMFormatOverlay = pick_plane_format(&drm->formats, DRM_FORMAT_ARGB8888, DRM_FORMAT_ARGB8888);
				if ( g_nDRMFormatOverlay == DRM_FORMAT_INVALID ) {
					drm_log.errorf("Overlay plane doesn't support any formats >= 8888");
					return false;
				}
			}
		}
	} else {
		switch (g_nDRMFormat) {
		case DRM_FORMAT_XRGB2101010:
		case DRM_FORMAT_ARGB2101010:
			g_nDRMFormatOverlay = DRM_FORMAT_ARGB2101010;
			break;
		case DRM_FORMAT_XBGR2101010:
		case DRM_FORMAT_ABGR2101010:
			g_nDRMFormatOverlay = DRM_FORMAT_ABGR2101010;
			break;
		case DRM_FORMAT_XRGB8888:
		case DRM_FORMAT_ARGB8888:
			g_nDRMFormatOverlay = DRM_FORMAT_ARGB8888;
			break;
		default:
			return false;
		}
	}

	// Create a pipe to wake the flip handler poll for immediate exit.
	// Closing the write end will cause the read end to get POLLHUP.
	if ( pipe2( g_page_flip_pipe_fds, O_CLOEXEC ) != 0 ) {
		drm_log.errorf_errno( "page-flip pipe creation failed" );
		return false;
	}

	g_page_flip_handler_thread = std::thread( flip_handler_thread_run );

	// Set log priority to the max, liftoff_log_scope will filter for us.
	liftoff_log_set_priority(LIFTOFF_DEBUG);
	liftoff_log_set_handler(gamescope_liftoff_log_handler);

	hdr_output_metadata sdr_metadata;
	memset(&sdr_metadata, 0, sizeof(sdr_metadata));
	drm->sdr_static_metadata = GetBackend()->CreateBackendBlob( sdr_metadata );

	drm->needs_modeset = true;

	return true;
}

void OnSleepScreenChanged( gamescope::ConVar<bool> & )
{
	force_repaint();
}

gamescope::ConVar<bool> cv_drm_sleep_screens[] =
{
	{ "drm_sleep_internal_screen", false, "Force the internal screen to be asleep", OnSleepScreenChanged },
	{ "drm_sleep_external_screen", false, "Force the external screen to be asleep", OnSleepScreenChanged },
};

static std::mutex s_ScreenSleepMutex;
static std::condition_variable s_ScreenSleepCV;
static bool s_bScreenDisabled[ gamescope::GAMESCOPE_SCREEN_TYPE_COUNT ] = {};

static void drm_update_screen_disabled( struct drm_t *drm )
{
	{
		std::lock_guard lock( s_ScreenSleepMutex );
		for ( bool &bDisabled : s_bScreenDisabled )
			bDisabled = true;

		for ( auto &iter : drm->connectors )
		{
			gamescope::CDRMConnector *pConnector = &iter.second;
			if ( pConnector->GetModeConnector()->connection == DRM_MODE_CONNECTED &&
			     pConnector->GetProperties().CRTC_ID->GetCurrentValue() != 0 )
				s_bScreenDisabled[ pConnector->GetScreenType() ] = false;
		}
	}
	s_ScreenSleepCV.notify_all();
}



void finish_drm(struct drm_t *drm)
{
	// Disable all connectors, CRTCs and planes. This is necessary to leave a
	// clean KMS state behind. Some other KMS clients might not support all of
	// the properties we use, e.g. "rotation" and Xorg don't play well
	// together.

	// Take back anything we leased out first, so the loops below own every object.
	drm_lease_revoke_all( drm );

	drmModeAtomicReq *req = drmModeAtomicAlloc();

	for ( auto &iter : drm->connectors )
	{
		gamescope::CDRMConnector *pConnector = &iter.second;

		pConnector->GetProperties().CRTC_ID->SetPendingValue( req, 0, true );

		if ( pConnector->GetProperties().Colorspace )
			pConnector->GetProperties().Colorspace->SetPendingValue( req, 0, true );

		if ( pConnector->GetProperties().HDR_OUTPUT_METADATA )
		{
			if ( drm->sdr_static_metadata && pConnector->GetHDRInfo().IsHDR10() )
				pConnector->GetProperties().HDR_OUTPUT_METADATA->SetPendingValue( req, drm->sdr_static_metadata->GetBlobValue(), true );
			else
				pConnector->GetProperties().HDR_OUTPUT_METADATA->SetPendingValue( req, 0, true );
		}

		if ( pConnector->GetProperties().content_type )
			pConnector->GetProperties().content_type->SetPendingValue( req, 0, true );
	}

	for ( std::unique_ptr< gamescope::CDRMCRTC > &pCRTC : drm->crtcs )
	{
		pCRTC->GetProperties().ACTIVE->SetPendingValue( req, 0, true );
		pCRTC->GetProperties().MODE_ID->SetPendingValue( req, 0, true );

		if ( pCRTC->GetProperties().GAMMA_LUT )
			pCRTC->GetProperties().GAMMA_LUT->SetPendingValue( req, 0, true );

		if ( pCRTC->GetProperties().DEGAMMA_LUT )
			pCRTC->GetProperties().DEGAMMA_LUT->SetPendingValue( req, 0, true );

		if ( pCRTC->GetProperties().CTM )
			pCRTC->GetProperties().CTM->SetPendingValue( req, 0, true );

		if ( pCRTC->GetProperties().VRR_ENABLED )
			pCRTC->GetProperties().VRR_ENABLED->SetPendingValue( req, 0, true );

		if ( pCRTC->GetProperties().OUT_FENCE_PTR )
			pCRTC->GetProperties().OUT_FENCE_PTR->SetPendingValue( req, 0, true );

		if ( pCRTC->GetProperties().AMD_CRTC_REGAMMA_TF )
			pCRTC->GetProperties().AMD_CRTC_REGAMMA_TF->SetPendingValue( req, 0, true );

		if ( pCRTC->GetProperties().COLOR_PIPELINE )
			pCRTC->GetProperties().COLOR_PIPELINE->SetPendingValue( req, 0, true );
	}

	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		pPlane->GetProperties().FB_ID->SetPendingValue( req, 0, true );
		pPlane->GetProperties().IN_FENCE_FD->SetPendingValue( req, -1, true );
		pPlane->GetProperties().CRTC_ID->SetPendingValue( req, 0, true );
		pPlane->GetProperties().SRC_X->SetPendingValue( req, 0, true );
		pPlane->GetProperties().SRC_Y->SetPendingValue( req, 0, true );
		pPlane->GetProperties().SRC_W->SetPendingValue( req, 0, true );
		pPlane->GetProperties().SRC_H->SetPendingValue( req, 0, true );
		pPlane->GetProperties().CRTC_X->SetPendingValue( req, 0, true );
		pPlane->GetProperties().CRTC_Y->SetPendingValue( req, 0, true );
		pPlane->GetProperties().CRTC_W->SetPendingValue( req, 0, true );
		pPlane->GetProperties().CRTC_H->SetPendingValue( req, 0, true );

		if ( pPlane->GetProperties().rotation )
			pPlane->GetProperties().rotation->SetPendingValue( req, DRM_MODE_ROTATE_0, true );

		if ( pPlane->GetProperties().alpha )
			pPlane->GetProperties().alpha->SetPendingValue( req, 0xFFFF, true );

		//if ( pPlane->GetProperties().zpos )
		//	pPlane->GetProperties().zpos->SetPendingValue( req, , true );

		if ( pPlane->GetProperties().AMD_PLANE_DEGAMMA_TF )
			pPlane->GetProperties().AMD_PLANE_DEGAMMA_TF->SetPendingValue( req, AMDGPU_TRANSFER_FUNCTION_DEFAULT, true );

		if ( pPlane->GetProperties().AMD_PLANE_DEGAMMA_LUT )
			pPlane->GetProperties().AMD_PLANE_DEGAMMA_LUT->SetPendingValue( req, 0, true );

		if ( pPlane->GetProperties().AMD_PLANE_CTM )
			pPlane->GetProperties().AMD_PLANE_CTM->SetPendingValue( req, 0, true );

		if ( pPlane->GetProperties().AMD_PLANE_HDR_MULT )
			pPlane->GetProperties().AMD_PLANE_HDR_MULT->SetPendingValue( req, 0x100000000ULL, true );

		if ( pPlane->GetProperties().AMD_PLANE_SHAPER_TF )
			pPlane->GetProperties().AMD_PLANE_SHAPER_TF->SetPendingValue( req, AMDGPU_TRANSFER_FUNCTION_DEFAULT, true );

		if ( pPlane->GetProperties().AMD_PLANE_SHAPER_LUT )
			pPlane->GetProperties().AMD_PLANE_SHAPER_LUT->SetPendingValue( req, 0, true );

		if ( pPlane->GetProperties().AMD_PLANE_LUT3D )
			pPlane->GetProperties().AMD_PLANE_LUT3D->SetPendingValue( req, 0, true );

		if ( pPlane->GetProperties().AMD_PLANE_BLEND_TF )
			pPlane->GetProperties().AMD_PLANE_BLEND_TF->SetPendingValue( req, AMDGPU_TRANSFER_FUNCTION_DEFAULT, true );

		if ( pPlane->GetProperties().AMD_PLANE_BLEND_LUT )
			pPlane->GetProperties().AMD_PLANE_BLEND_LUT->SetPendingValue( req, 0, true );

		if ( pPlane->GetProperties().COLOR_PIPELINE )
			pPlane->GetProperties().COLOR_PIPELINE->SetPendingValue( req, 0, true );

	}

	// We can't do a non-blocking commit here or else risk EBUSY in case the
	// previous page-flip is still in flight.
	uint32_t flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
	int ret = drmModeAtomicCommit( drm->fd, req, flags, nullptr );
	if ( ret != 0 ) {
		drm_log.errorf_errno( "finish_drm: drmModeAtomicCommit failed" );
	}
	drmModeAtomicFree(req);

	free(drm->device_name);

	wlr_drm_format_set_finish( &drm->formats );
	wlr_drm_format_set_finish( &drm->primary_formats );
	drm->m_FbIdsInRequest.clear();
	{
		std::unique_lock lock( drm->m_QueuedFbIdsMutex );
		drm->m_QueuedFbIds.clear();
	}
	{
		std::unique_lock lock( drm->m_mutVisibleFbIds );
		drm->m_VisibleFbIds.clear();
	}
	drm->sdr_static_metadata = nullptr;
	drm->srgb_gamma_lut = nullptr;
	drm->srgb_eotf_luts.clear();
	drm->regamma_lut = nullptr;
	drm->regamma_fix_lut = nullptr;
	drm->current = drm_t::drm_state_t{};
	drm->pending = drm_t::drm_state_t{};
	drm->planes.clear();
	drm->crtcs.clear();
	drm->connectors.clear();


	// Signal the page-flip handler thread to exit and join it so it won't be
	// using the DRM fd while we clean it up. Closing the pipe write end
	// causes the read end to get POLLHUP, waking the thread.
	if ( g_page_flip_handler_thread.joinable() ) {
		g_page_flip_handler_thread_should_exit.store( true, std::memory_order_release );

		close( g_page_flip_pipe_fds[1] );
		g_page_flip_pipe_fds[1] = -1;

		g_page_flip_handler_thread.join();

		close( g_page_flip_pipe_fds[0] );
		g_page_flip_pipe_fds[0] = -1;
	}

	wlsession_close_kms();
	g_DRM.fd = -1;
}

gamescope::OwningRc<gamescope::IBackendFb> drm_fbid_from_dmabuf( struct drm_t *drm, struct wlr_dmabuf_attributes *dma_buf )
{
	gamescope::OwningRc<gamescope::IBackendFb> pBackendFb;
	uint32_t fb_id = 0;

	if ( !wlr_drm_format_set_has( &drm->formats, dma_buf->format, dma_buf->modifier ) )
	{
		drm_log.errorf( "Cannot import FB to DRM: format 0x%" PRIX32 " and modifier 0x%" PRIX64 " not supported for scan-out", dma_buf->format, dma_buf->modifier );
		return nullptr;
	}

	uint32_t handles[4] = {0};
	uint64_t modifiers[4] = {0};
	for ( int i = 0; i < dma_buf->n_planes; i++ ) {
		if ( drmPrimeFDToHandle( drm->fd, dma_buf->fd[i], &handles[i] ) != 0 )
		{
			drm_log.errorf_errno("drmPrimeFDToHandle failed");
			goto out;
		}

		/* KMS requires all planes to have the same modifier */
		modifiers[i] = dma_buf->modifier;
	}

	if ( dma_buf->modifier != DRM_FORMAT_MOD_INVALID )
	{
		if ( !drm->allow_modifiers )
		{
			drm_log.errorf("Cannot import DMA-BUF: has a modifier (0x%" PRIX64 "), but KMS doesn't support them", dma_buf->modifier);
			goto out;
		}

		if ( drmModeAddFB2WithModifiers( drm->fd, dma_buf->width, dma_buf->height, dma_buf->format, handles, dma_buf->stride, dma_buf->offset, modifiers, &fb_id, DRM_MODE_FB_MODIFIERS ) != 0 )
		{
			drm_log.errorf_errno("drmModeAddFB2WithModifiers failed");
			goto out;
		}
	}
	else
	{
		if ( drmModeAddFB2( drm->fd, dma_buf->width, dma_buf->height, dma_buf->format, handles, dma_buf->stride, dma_buf->offset, &fb_id, 0 ) != 0 )
		{
			drm_log.errorf_errno("drmModeAddFB2 failed");
			goto out;
		}
	}

	drm_log.debugf("make fbid %u", fb_id);

	pBackendFb = new gamescope::CDRMFb( fb_id );

out:
	for ( int i = 0; i < dma_buf->n_planes; i++ ) {
		if ( handles[i] == 0 )
			continue;

		// GEM handles aren't ref'counted by the kernel. Two DMA-BUFs may
		// return the same GEM handle, we need to be careful not to
		// double-close them.
		bool already_closed = false;
		for ( int j = 0; j < i; j++ ) {
			if ( handles[i] == handles[j] )
				already_closed = true;
		}
		if ( already_closed )
			continue;

		struct drm_gem_close args = { .handle = handles[i] };
		if ( drmIoctl( drm->fd, DRM_IOCTL_GEM_CLOSE, &args ) != 0 ) {
			drm_log.errorf_errno( "drmIoctl(GEM_CLOSE) failed" );
		}
	}

	return pBackendFb;
}

static void update_drm_effective_orientations( struct drm_t *drm, const drmModeModeInfo *pMode )
{
	gamescope::IBackendConnector *pInternalConnector = GetBackend()->GetConnector( gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL );
	if ( pInternalConnector )
	{
		gamescope::CDRMConnector *pDRMInternalConnector = static_cast<gamescope::CDRMConnector *>( pInternalConnector );
		const drmModeModeInfo *pInternalMode = pMode;
		if ( pDRMInternalConnector != drm->pConnector )
			pInternalMode = find_mode( pDRMInternalConnector->GetModeConnector(), 0, 0, 0 );

		pDRMInternalConnector->UpdateEffectiveOrientation( pInternalMode );
	}

	gamescope::IBackendConnector *pExternalConnector = GetBackend()->GetConnector( gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL );
	if ( pExternalConnector )
	{
		gamescope::CDRMConnector *pDRMExternalConnector = static_cast<gamescope::CDRMConnector *>( pExternalConnector );
		const drmModeModeInfo *pExternalMode = pMode;
		if ( pDRMExternalConnector != drm->pConnector )
			pExternalMode = find_mode( pDRMExternalConnector->GetModeConnector(), 0, 0, 0 );

		pDRMExternalConnector->UpdateEffectiveOrientation( pExternalMode );
	}
}

// Only used for NV12 buffers
static drm_color_encoding drm_get_color_encoding(EStreamColorspace colorspace)
{
	switch (colorspace)
	{
		default:
		case k_EStreamColorspace_Unknown:
			return DRM_COLOR_YCBCR_BT709;

		case k_EStreamColorspace_BT601:
			return DRM_COLOR_YCBCR_BT601;
		case k_EStreamColorspace_BT601_Full:
			return DRM_COLOR_YCBCR_BT601;

		case k_EStreamColorspace_BT709:
			return DRM_COLOR_YCBCR_BT709;
		case k_EStreamColorspace_BT709_Full:
			return DRM_COLOR_YCBCR_BT709;
	}
}

static drm_color_range drm_get_color_range(EStreamColorspace colorspace)
{
	switch (colorspace)
	{
		default:
		case k_EStreamColorspace_Unknown:
			return DRM_COLOR_YCBCR_FULL_RANGE;

		case k_EStreamColorspace_BT601:
			return DRM_COLOR_YCBCR_LIMITED_RANGE;
		case k_EStreamColorspace_BT601_Full:
			return DRM_COLOR_YCBCR_FULL_RANGE;

		case k_EStreamColorspace_BT709:
			return DRM_COLOR_YCBCR_LIMITED_RANGE;
		case k_EStreamColorspace_BT709_Full:
			return DRM_COLOR_YCBCR_FULL_RANGE;
	}
}

// Only used for NV12 buffers
static gamescope::EDRMColorOpFixedMatrix drm_get_colorop_fixed_matrix(EStreamColorspace colorspace)
{
	switch (colorspace)
	{
		default:
		case k_EStreamColorspace_Unknown:
			return gamescope::EDRMColorOpFixedMatrix::YCbCr709_Full_RGB;

		case k_EStreamColorspace_BT601:
			return gamescope::EDRMColorOpFixedMatrix::YCbCr601_Limited_RGB;
		case k_EStreamColorspace_BT601_Full:
			return gamescope::EDRMColorOpFixedMatrix::YCbCr601_Full_RGB;

		case k_EStreamColorspace_BT709:
			return gamescope::EDRMColorOpFixedMatrix::YCbCr709_Limited_RGB;
		case k_EStreamColorspace_BT709_Full:
			return gamescope::EDRMColorOpFixedMatrix::YCbCr709_Full_RGB;
	}
}

template <typename T>
void hash_combine(size_t& s, const T& v)
{
	std::hash<T> h;
	s^= h(v) + 0x9e3779b9 + (s<< 6) + (s>> 2);
}

static constexpr uint32_t k_ColorNeedFixedMatrix = 1u << 0;
static constexpr uint32_t k_ColorNeedCTM         = 1u << 1;
static constexpr uint32_t k_ColorNeedLuts        = 1u << 2;
static constexpr uint32_t k_ColorNeedEncodedGain = 1u << 3;
static constexpr uint32_t k_ColorNeedBlendDecode = 1u << 4;
static constexpr uint32_t k_ColorNeedBlendDecodePQ = 1u << 5;

struct LiftoffStateCacheEntry
{
	LiftoffStateCacheEntry()
	{
		memset(this, 0, sizeof(LiftoffStateCacheEntry));
	}

    int nLayerCount;
	bool bCRTCLut3D;

	struct LiftoffLayerState_t
	{
		bool ycbcr;
		uint32_t zpos;
		uint32_t srcW, srcH;
		uint32_t crtcX, crtcY, crtcW, crtcH;
		uint16_t opacity;
		drm_color_encoding colorEncoding;
		drm_color_range    colorRange;
		gamescope::EDRMColorOpFixedMatrix coloropFM;
		uint32_t colorNeed;
		GamescopeAppTextureColorspace colorspace;
		AlphaBlendingMode_t eAlphaBlendingMode;
	} layerState[ k_nMaxLayers ];

	bool operator == (const LiftoffStateCacheEntry& entry) const
	{
		return !memcmp(this, &entry, sizeof(LiftoffStateCacheEntry));
	}
};

struct LiftoffStateCacheEntryKasher
{
	size_t operator()(const LiftoffStateCacheEntry& k) const
	{
		size_t hash = 0;
		hash_combine(hash, k.nLayerCount);
		hash_combine(hash, k.bCRTCLut3D);
		for ( int i = 0; i < k.nLayerCount; i++ )
		{
			hash_combine(hash, k.layerState[i].ycbcr);
			hash_combine(hash, k.layerState[i].zpos);
			hash_combine(hash, k.layerState[i].srcW);
			hash_combine(hash, k.layerState[i].srcH);
			hash_combine(hash, k.layerState[i].crtcX);
			hash_combine(hash, k.layerState[i].crtcY);
			hash_combine(hash, k.layerState[i].crtcW);
			hash_combine(hash, k.layerState[i].crtcH);
			hash_combine(hash, k.layerState[i].opacity);
			hash_combine(hash, k.layerState[i].colorEncoding);
			hash_combine(hash, k.layerState[i].colorRange);
			hash_combine(hash, k.layerState[i].coloropFM);
			hash_combine(hash, k.layerState[i].colorNeed);
			hash_combine(hash, k.layerState[i].colorspace);
			hash_combine(hash, k.layerState[i].eAlphaBlendingMode);
		}

		return hash;
  	}
};


std::unordered_set<LiftoffStateCacheEntry, LiftoffStateCacheEntryKasher> g_LiftoffStateCache;

static inline amdgpu_transfer_function colorspace_to_plane_degamma_tf(GamescopeAppTextureColorspace colorspace)
{
	switch ( colorspace )
	{
		default: // Linear in this sense is SRGB. Linear = sRGB image view doing automatic sRGB -> Linear which doesn't happen on DRM side.
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB:
			return AMDGPU_TRANSFER_FUNCTION_SRGB_EOTF;
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_PASSTHRU:
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB:
			// Use LINEAR TF for scRGB float format as 80 nit = 1.0 in scRGB, which matches
			// what PQ TF decodes to/encodes from.
			// AMD internal format is FP16, and generally expected for 1.0 -> 80 nit.
			// which just so happens to match scRGB.
			return AMDGPU_TRANSFER_FUNCTION_IDENTITY;
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ:
			return AMDGPU_TRANSFER_FUNCTION_PQ_EOTF;
	}
}

static inline std::optional<gamescope::EDRMColorOpCurve> colorspace_to_drm_plane_degamma_curve(GamescopeAppTextureColorspace colorspace)
{
	switch ( colorspace )
	{
		default: // Linear in this sense is SRGB. Linear = sRGB image view doing automatic sRGB -> Linear which doesn't happen on DRM side.
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB:
			return gamescope::EDRMColorOpCurve::SRGB_EOTF;
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_PASSTHRU:
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB:
			return std::nullopt; // DEFAULT doesn't exist anymore
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ:
			return gamescope::EDRMColorOpCurve::PQ_125_EOTF;
	}
}

static inline amdgpu_transfer_function colorspace_to_plane_shaper_tf(GamescopeAppTextureColorspace colorspace)
{
	switch ( colorspace )
	{
		default:
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB:
			return AMDGPU_TRANSFER_FUNCTION_SRGB_INV_EOTF;
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB: // scRGB Linear -> PQ for shaper + 3D LUT
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ:
			return AMDGPU_TRANSFER_FUNCTION_PQ_INV_EOTF;
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_PASSTHRU:
			return AMDGPU_TRANSFER_FUNCTION_DEFAULT;
	}
}

static inline std::optional<gamescope::EDRMColorOpCurve> colorspace_to_drm_plane_shaper_curve(GamescopeAppTextureColorspace colorspace)
{
	switch ( colorspace )
	{
		default: // Linear in this sense is SRGB. Linear = sRGB image view doing automatic sRGB -> Linear which doesn't happen on DRM side.
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB:
			return gamescope::EDRMColorOpCurve::SRGB_Inverse_EOTF;
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ:
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB:
			return gamescope::EDRMColorOpCurve::PQ_125_Inverse_EOTF;
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_PASSTHRU:
			return std::nullopt; // DEFAULT doesn't exist anymore
	}
}

static inline amdgpu_transfer_function inverse_tf(amdgpu_transfer_function tf)
{
	switch ( tf )
	{
		default:
		case AMDGPU_TRANSFER_FUNCTION_DEFAULT:
			return AMDGPU_TRANSFER_FUNCTION_DEFAULT;
		case AMDGPU_TRANSFER_FUNCTION_IDENTITY:
			return AMDGPU_TRANSFER_FUNCTION_IDENTITY;
		case AMDGPU_TRANSFER_FUNCTION_SRGB_EOTF:
			return AMDGPU_TRANSFER_FUNCTION_SRGB_INV_EOTF;
		case AMDGPU_TRANSFER_FUNCTION_BT709_OETF:
			return AMDGPU_TRANSFER_FUNCTION_BT709_INV_OETF;
		case AMDGPU_TRANSFER_FUNCTION_PQ_EOTF:
			return AMDGPU_TRANSFER_FUNCTION_PQ_INV_EOTF;
		case AMDGPU_TRANSFER_FUNCTION_GAMMA22_EOTF:
			return AMDGPU_TRANSFER_FUNCTION_GAMMA22_INV_EOTF;
		case AMDGPU_TRANSFER_FUNCTION_GAMMA24_EOTF:
			return AMDGPU_TRANSFER_FUNCTION_GAMMA24_INV_EOTF;
		case AMDGPU_TRANSFER_FUNCTION_GAMMA26_EOTF:
			return AMDGPU_TRANSFER_FUNCTION_GAMMA26_INV_EOTF;
		case AMDGPU_TRANSFER_FUNCTION_SRGB_INV_EOTF:
			return AMDGPU_TRANSFER_FUNCTION_SRGB_EOTF;
		case AMDGPU_TRANSFER_FUNCTION_BT709_INV_OETF:
			return AMDGPU_TRANSFER_FUNCTION_BT709_OETF;
		case AMDGPU_TRANSFER_FUNCTION_PQ_INV_EOTF:
			return AMDGPU_TRANSFER_FUNCTION_PQ_EOTF;
		case AMDGPU_TRANSFER_FUNCTION_GAMMA22_INV_EOTF:
			return AMDGPU_TRANSFER_FUNCTION_GAMMA22_EOTF;
		case AMDGPU_TRANSFER_FUNCTION_GAMMA24_INV_EOTF:
			return AMDGPU_TRANSFER_FUNCTION_GAMMA24_EOTF;
		case AMDGPU_TRANSFER_FUNCTION_GAMMA26_INV_EOTF:
			return AMDGPU_TRANSFER_FUNCTION_GAMMA26_EOTF;
	}
}

static void drm_set_colorop_curve( drmModeAtomicReq *req, gamescope::CDRMColorOp *pColorOp, std::optional<gamescope::EDRMColorOpCurve> oCurve )
{
	std::optional<uint64_t> oValue = oCurve ? pColorOp->GetCurveValue( *oCurve ) : std::nullopt;

	pColorOp->GetProperties().BYPASS->SetPendingValue( req, oValue ? 0 : 1, true );
	if ( oValue )
		pColorOp->GetProperties().CURVE_1D_TYPE->SetPendingValue( req, *oValue, true );
}

static bool drm_property_changed( const std::optional<gamescope::CDRMAtomicProperty> &oProperty )
{
	return oProperty && oProperty->GetPendingValue() != oProperty->GetCurrentValue();
}

static uint32_t drm_get_gamma_lut_size( struct drm_t *drm )
{
	if ( !drm->pCRTC || !drm->pCRTC->GetProperties().GAMMA_LUT || !drm->pCRTC->GetProperties().GAMMA_LUT_SIZE )
		return 0;

	return uint32_t( drm->pCRTC->GetProperties().GAMMA_LUT_SIZE->GetInitialValue() );
}

static gamescope::BackendBlob *drm_get_srgb_gamma_lut( struct drm_t *drm, uint32_t uSize )
{
	if ( drm->srgb_gamma_lut && drm->srgb_gamma_lut->GetData().size() == uSize * sizeof( drm_color_lut ) )
		return drm->srgb_gamma_lut.get();

	std::vector<drm_color_lut> lut( uSize );
	for ( uint32_t i = 0; i < uSize; i++ )
	{
		const uint16_t uValue = uint16_t( quantize( linear_to_srgb( float( i ) / float( uSize - 1 ) ), 65535.0f ) );
		lut[ i ] = drm_color_lut{ uValue, uValue, uValue, 0 };
	}

	drm->srgb_gamma_lut = GetBackend()->CreateBackendBlob( typeid( drm_color_lut ),
		std::span<const uint8_t>( reinterpret_cast<const uint8_t *>( lut.data() ), lut.size() * sizeof( drm_color_lut ) ) );
	return drm->srgb_gamma_lut.get();
}

static gamescope::CDRMColorOp *drm_get_crtc_regamma_curve( struct drm_t *drm )
{
	gamescope::CDRMColorPipeline *p = drm->pCRTC ? drm->pCRTC->GetColorPipeline() : nullptr;
	return p ? p->pRegammaCurve : nullptr;
}

static std::optional<gamescope::EDRMColorOpCurve> drm_output_tf_to_regamma_curve( amdgpu_transfer_function tf )
{
	switch ( tf )
	{
		case AMDGPU_TRANSFER_FUNCTION_SRGB_EOTF:
			return gamescope::EDRMColorOpCurve::SRGB_Inverse_EOTF;
		case AMDGPU_TRANSFER_FUNCTION_PQ_EOTF:
			return gamescope::EDRMColorOpCurve::PQ_125_Inverse_EOTF;
		default:
			return std::nullopt;
	}
}

// A 1D LUT colorop holds its curve at i / (size - 1), as R, G, B and a reserved word.
static std::shared_ptr<gamescope::BackendBlob> drm_create_colorop_lut( uint32_t uSize, const std::function<double( double )> &fnCurve )
{
	std::vector<uint32_t> lut( uSize * 4 );
	for ( uint32_t i = 0; i < uSize; i++ )
	{
		const double flValue = std::clamp( fnCurve( double( i ) / double( uSize - 1 ) ), 0.0, 1.0 );
		lut[ i * 4 + 0 ] = lut[ i * 4 + 1 ] = lut[ i * 4 + 2 ] = uint32_t( std::llround( flValue * 4294967295.0 ) );
		lut[ i * 4 + 3 ] = 0;
	}

	return GetBackend()->CreateBackendBlob( typeid( uint32_t ),
		std::span<const uint8_t>( reinterpret_cast<const uint8_t *>( lut.data() ), lut.size() * sizeof( uint32_t ) ) );
}

static double drm_srgb_eotf( double flValue )
{
	return flValue <= 0.04045 ? flValue / 12.92 : std::pow( ( flValue + 0.055 ) / 1.055, 2.4 );
}

static double drm_srgb_inverse_eotf( double flValue )
{
	return flValue <= 0.0031308 ? flValue * 12.92 : 1.055 * std::pow( flValue, 1.0 / 2.4 ) - 0.055;
}

static gamescope::BackendBlob *drm_get_srgb_eotf_lut( struct drm_t *drm, uint32_t uSize )
{
	std::shared_ptr<gamescope::BackendBlob> &pLut = drm->srgb_eotf_luts[ uSize ];
	if ( !pLut )
		pLut = drm_create_colorop_lut( uSize, drm_srgb_eotf );
	return pLut.get();
}

static gamescope::CDRMColorOp *drm_get_crtc_regamma_lut( struct drm_t *drm )
{
	gamescope::CDRMColorPipeline *p = drm->pCRTC ? drm->pCRTC->GetColorPipeline() : nullptr;
	return p ? p->pRegammaLut : nullptr;
}

// Where flValue sits along a nondecreasing table sampled at i / (size - 1).
static double drm_invert_table( const std::vector<double> &flTable, double flValue )
{
	const auto it = std::lower_bound( flTable.begin() + 1, flTable.end() - 1, flValue );
	const size_t i = size_t( it - flTable.begin() ) - 1;
	const double flSpan = flTable[ i + 1 ] - flTable[ i ];
	const double flT = flSpan > 0.0 ? std::clamp( ( flValue - flTable[ i ] ) / flSpan, 0.0, 1.0 ) : 0.0;
	return ( double( i ) + flT ) / double( flTable.size() - 1 );
}

static bool drm_build_regamma_luts( struct drm_t *drm, gamescope::CDRMColorPipeline *p )
{
	const uint32_t uSize = p->pRegammaLut->GetSize();
	if ( !drm->regamma_lut || drm->regamma_lut->GetData().size() != uSize * 4 * sizeof( uint32_t ) )
	{
		drm->regamma_lut = drm_create_colorop_lut( uSize, drm_srgb_inverse_eotf );
		drm->regamma_fix_lut = nullptr;
		if ( !drm->regamma_lut )
			return false;
	}

	if ( !p->pRegammaFixLut )
	{
		drm->regamma_fix_lut = nullptr;
		return true;
	}
	const size_t uFixBytes = p->pRegammaFixLut->GetSize() * 4 * sizeof( uint32_t );
	if ( drm->regamma_fix_lut && drm->regamma_fix_lut->GetData().size() == uFixBytes )
		return true;

	// The first LUT interpolates the encode between its entries, so the second one encodes what it really passes on.
	std::vector<double> flRegamma( uSize );
	const uint32_t *pRegamma = reinterpret_cast<const uint32_t *>( drm->regamma_lut->GetData().data() );
	for ( uint32_t i = 0; i < uSize; i++ )
		flRegamma[ i ] = pRegamma[ i * 4 + 1 ] / 4294967295.0;

	// Planes decode through only a few LUT entries, so undo that decode rather than the exact curve.
	std::vector<double> flDecode;
	for ( std::unique_ptr<gamescope::CDRMPlane> &pPlane : drm->planes )
	{
		gamescope::CDRMColorPipeline *pPlanePipeline = pPlane->GetColorPipeline();
		if ( !pPlanePipeline || !pPlanePipeline->pBlendLut || pPlanePipeline->pBlendLut->GetSize() < 2 )
			continue;
		for ( uint32_t i = 0; i < pPlanePipeline->pBlendLut->GetSize(); i++ )
			flDecode.push_back( drm_srgb_eotf( double( i ) / double( pPlanePipeline->pBlendLut->GetSize() - 1 ) ) );
		break;
	}

	drm->regamma_fix_lut = drm_create_colorop_lut( p->pRegammaFixLut->GetSize(), [ & ]( double flValue )
	{
		const double flLinear = drm_invert_table( flRegamma, flValue );
		return flDecode.empty() ? drm_srgb_inverse_eotf( flLinear ) : drm_invert_table( flDecode, flLinear );
	} );
	return drm->regamma_fix_lut != nullptr;
}

// Whether something after the blender can re-encode planes decoded with this TF.
static bool drm_can_regamma( struct drm_t *drm, amdgpu_transfer_function tf )
{
	// A 1D LUT pipeline only gets the sRGB curves, like GAMMA_LUT.
	if ( drm_get_crtc_regamma_lut( drm ) )
		return tf == AMDGPU_TRANSFER_FUNCTION_SRGB_EOTF && drm_build_regamma_luts( drm, drm->pCRTC->GetColorPipeline() );

	if ( gamescope::CDRMColorOp *pRegammaCurve = drm_get_crtc_regamma_curve( drm ) )
	{
		std::optional<gamescope::EDRMColorOpCurve> oCurve = drm_output_tf_to_regamma_curve( tf );
		if ( !oCurve || !pRegammaCurve->GetCurveValue( *oCurve ) )
			return false;

		// A full plane pipeline only promises the sRGB decode.
		gamescope::CDRMColorPipeline *pPlanePipeline = drm->pPrimaryPlane ? drm->pPrimaryPlane->GetColorPipeline() : nullptr;
		return tf != AMDGPU_TRANSFER_FUNCTION_PQ_EOTF ||
			( pPlanePipeline && pPlanePipeline->pBlendCurve && pPlanePipeline->pBlendCurve->GetCurveValue( gamescope::EDRMColorOpCurve::PQ_125_EOTF ) );
	}

	// GAMMA_LUT cannot hold a PQ inverse over the blended range.
	return tf == AMDGPU_TRANSFER_FUNCTION_SRGB_EOTF && drm_get_gamma_lut_size( drm ) != 0;
}

static inline uint32_t ColorSpaceToEOTFIndex( GamescopeAppTextureColorspace colorspace )
{
	switch ( colorspace )
	{
		default:
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_LINEAR: // Not actually linear, just Linear vs sRGB image views in Vulkan. Still viewed as sRGB on the DRM side.
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB:
			// SDR sRGB content treated as native Gamma 22 curve. No need to do sRGB -> 2.2 or whatever.
			return EOTF_Gamma22;
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_SCRGB:
			// Okay, so this is WEIRD right? OKAY Let me explain it to you.
			// The plan for scRGB content is to go from scRGB -> PQ in a SHAPER_TF
			// before indexing into the shaper. (input from colorspace_to_plane_regamma_tf!)
			return EOTF_PQ;
		case GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ:
			return EOTF_PQ;
	}
}


LiftoffStateCacheEntry FrameInfoToLiftoffStateCacheEntry( struct drm_t *drm, const FrameInfo_t *frameInfo )
{
	LiftoffStateCacheEntry entry{};

	const bool bFullColorPipeline = drm_supports_color_pipeline( drm );

	entry.nLayerCount = frameInfo->layers.count();
	// The pipeline can be on for its regamma alone, so ask whether the 3D LUT op is.
	entry.bCRTCLut3D = drm->pCRTC->GetColorPipeline() && drm->pCRTC->GetColorPipeline()->pLut3D &&
		drm->pCRTC->GetProperties().COLOR_PIPELINE && drm->pCRTC->GetProperties().COLOR_PIPELINE->GetPendingValue() != 0 &&
		drm->pCRTC->GetColorPipeline()->pLut3D->GetProperties().BYPASS->GetPendingValue() == 0;
	for ( int i = 0; i < entry.nLayerCount; i++ )
	{
		const uint16_t srcWidth  = frameInfo->layers.get( i ).tex->width();
		const uint16_t srcHeight = frameInfo->layers.get( i ).tex->height();

		int32_t crtcX = -frameInfo->layers.get( i ).offset.x;
		int32_t crtcY = -frameInfo->layers.get( i ).offset.y;
		// Reciprocal-scale error can leave the plane one pixel short.
		uint64_t crtcW = std::lround( srcWidth / double( frameInfo->layers.get( i ).scale.x ) );
		uint64_t crtcH = std::lround( srcHeight / double( frameInfo->layers.get( i ).scale.y ) );

		if (g_bRotated && g_uOutputRotation == 0)
		{
			int64_t imageH = std::lround( frameInfo->layers.get( i ).tex->contentHeight() / double( frameInfo->layers.get( i ).scale.y ) );

			const int32_t x = crtcX;
			const uint64_t w = crtcW;
			crtcX = g_nOutputHeight - imageH - crtcY;
			crtcY = x;
			crtcW = crtcH;
			crtcH = w;
		}

		entry.layerState[i].zpos  = frameInfo->layers.get( i ).zpos;
		entry.layerState[i].srcW  = srcWidth  << 16;
		entry.layerState[i].srcH  = srcHeight << 16;
		entry.layerState[i].crtcX = crtcX;
		entry.layerState[i].crtcY = crtcY;
		entry.layerState[i].crtcW = crtcW;
		entry.layerState[i].crtcH = crtcH;
		entry.layerState[i].opacity = frameInfo->layers.get( i ).opacity * 0xffff;
		entry.layerState[i].ycbcr = frameInfo->layers.get( i ).isYcbcr();
		if ( entry.layerState[i].ycbcr )
		{
			entry.layerState[i].colorEncoding = drm_get_color_encoding( g_ForcedNV12ColorSpace );
			entry.layerState[i].colorRange    = drm_get_color_range( g_ForcedNV12ColorSpace );
			entry.layerState[i].coloropFM     = drm_get_colorop_fixed_matrix( g_ForcedNV12ColorSpace );
			entry.layerState[i].colorspace = GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB;
		}
		else
		{
			entry.layerState[i].colorspace = frameInfo->layers.get( i ).colorspace;
		}
		entry.layerState[i].eAlphaBlendingMode = frameInfo->layers.get( i ).eAlphaBlendingMode;

		if ( g_bSupportsColorPipeline )
		{
			if ( entry.layerState[i].ycbcr )
				entry.layerState[i].colorNeed |= k_ColorNeedFixedMatrix;
			if ( frameInfo->layers.get( i ).ctm != nullptr && !cv_drm_debug_disable_ctm )
				entry.layerState[i].colorNeed |= k_ColorNeedCTM;
			if ( frameInfo->layers.get( i ).applyColorMgmt && !entry.bCRTCLut3D && bFullColorPipeline )
				entry.layerState[i].colorNeed |= k_ColorNeedLuts;
			else if ( frameInfo->layers.get( i ).applyColorMgmt && !entry.bCRTCLut3D && !g_bForceDisableColorMgmt &&
			          g_ColorMgmtLuts[ ColorSpaceToEOTFIndex( entry.layerState[i].colorspace ) ].vScanoutGain != glm::vec3( 1.0f ) )
				entry.layerState[i].colorNeed |= k_ColorNeedEncodedGain;
			if ( drm->pending.output_tf == AMDGPU_TRANSFER_FUNCTION_PQ_EOTF )
				entry.layerState[i].colorNeed |= k_ColorNeedBlendDecodePQ;
			else if ( drm->pending.output_tf != AMDGPU_TRANSFER_FUNCTION_DEFAULT )
				entry.layerState[i].colorNeed |= k_ColorNeedBlendDecode;
		}
	}

	return entry;
}

static bool is_liftoff_caching_enabled()
{
	static bool disabled = env_to_bool(getenv("GAMESCOPE_LIFTOFF_CACHE_DISABLE"));
	return !disabled;
}

namespace gamescope
{
	////////////////////
	// CDRMAtomicObject
	////////////////////
	CDRMAtomicObject::CDRMAtomicObject( uint32_t ulObjectId )
		: m_ulObjectId{ ulObjectId }
	{
	}


	/////////////////////////
	// CDRMAtomicTypedObject
	/////////////////////////
	template < uint32_t DRMObjectType >
	CDRMAtomicTypedObject<DRMObjectType>::CDRMAtomicTypedObject( uint32_t ulObjectId )
		: CDRMAtomicObject{ ulObjectId }
	{
	}

	template < uint32_t DRMObjectType >
	std::optional<DRMObjectRawProperties> CDRMAtomicTypedObject<DRMObjectType>::GetRawProperties()
	{
		drmModeObjectProperties *pProperties = drmModeObjectGetProperties( g_DRM.fd, m_ulObjectId, DRMObjectType );
		if ( !pProperties )
		{
			drm_log.errorf_errno( "drmModeObjectGetProperties failed" );
			return std::nullopt;
		}
		defer( drmModeFreeObjectProperties( pProperties ) );

		DRMObjectRawProperties rawProperties;
		for ( uint32_t i = 0; i < pProperties->count_props; i++ )
		{
			drmModePropertyRes *pProperty = drmModeGetProperty( g_DRM.fd, pProperties->props[ i ] );
			if ( !pProperty )
				continue;
			defer( drmModeFreeProperty( pProperty ) );

			rawProperties[ pProperty->name ] = DRMObjectRawProperty{ pProperty->prop_id, pProperties->prop_values[ i ] };
		}

		return rawProperties;
	}


	/////////////////////////
	// CDRMAtomicProperty
	/////////////////////////
	CDRMAtomicProperty::CDRMAtomicProperty( CDRMAtomicObject *pObject, DRMObjectRawProperty rawProperty )
		: m_pObject{ pObject }
		, m_uPropertyId{ rawProperty.uPropertyId }
		, m_ulPendingValue{ rawProperty.ulValue }
		, m_ulCurrentValue{ rawProperty.ulValue }
		, m_ulInitialValue{ rawProperty.ulValue }
	{
	}

	/*static*/ std::optional<CDRMAtomicProperty> CDRMAtomicProperty::Instantiate( const char *pszName, CDRMAtomicObject *pObject, const DRMObjectRawProperties& rawProperties )
	{
		auto iter = rawProperties.find( pszName );
		if ( iter == rawProperties.end() )
			return std::nullopt;

		return CDRMAtomicProperty{ pObject, iter->second };
	}

	int CDRMAtomicProperty::SetPendingValue( drmModeAtomicReq *pRequest, uint64_t ulValue, bool bForce /*= false*/ )
	{
		// In instances where we rolled back due to -EINVAL, or we want to ensure a value from an unclean state
		// eg. from an unclean or other initial state, you can force an update in the request with bForce.

		if ( ulValue == m_ulPendingValue && !bForce )
			return 0;

		int ret = drmModeAtomicAddProperty( pRequest, m_pObject->GetObjectId(), m_uPropertyId, ulValue );
		if ( ret < 0 )
			return ret;

		m_ulPendingValue = ulValue;
		return ret;
	}

	void CDRMAtomicProperty::OnCommit()
	{
		m_ulCurrentValue = m_ulPendingValue;
	}

	void CDRMAtomicProperty::Rollback()
	{
		m_ulPendingValue = m_ulCurrentValue;
	}

	/////////////////////////
	// CDRMColorOp
	/////////////////////////
	static constexpr std::pair<std::string_view, EDRMColorOpType> s_ColorOpTypeNames[] =
	{
		{ "1D Curve",     EDRMColorOpType::Curve1D },
		{ "1D LUT",       EDRMColorOpType::Lut1D },
		{ "3x4 Matrix",   EDRMColorOpType::CTM3x4 },
		{ "Multiplier",   EDRMColorOpType::Multiplier },
		{ "3D LUT",       EDRMColorOpType::Lut3D },
		{ "Fixed Matrix", EDRMColorOpType::FixedMatrix },
	};

	static constexpr std::string_view s_ColorOpCurveNames[] =
	{
		"sRGB EOTF",
		"sRGB Inverse EOTF",
		"PQ 125 EOTF",
		"PQ 125 Inverse EOTF",
		"BT.2020 Inverse OETF",
		"BT.2020 OETF",
	};
	static_assert( std::size( s_ColorOpCurveNames ) == size_t( EDRMColorOpCurve::Count ) );

	static constexpr std::string_view s_ColorOpFixedMatrixNames[] =
	{
		"YCbCr 601 Full to RGB",
		"YCbCr 601 Limited to RGB",
		"YCbCr 709 Full to RGB",
		"YCbCr 709 Limited to RGB",
	};
	static_assert( std::size( s_ColorOpFixedMatrixNames ) == size_t( EDRMColorOpFixedMatrix::Count ) );

	static bool GetPropertyEnums( uint32_t uPropertyId, std::vector<std::pair<std::string, uint64_t>> *pEnums )
	{
		drmModePropertyRes *pProperty = drmModeGetProperty( g_DRM.fd, uPropertyId );
		if ( !pProperty )
		{
			drm_log.errorf_errno( "drmModeGetProperty failed" );
			return false;
		}
		defer( drmModeFreeProperty( pProperty ) );

		for ( int i = 0; i < pProperty->count_enums; i++ )
			pEnums->emplace_back( pProperty->enums[ i ].name, pProperty->enums[ i ].value );

		return true;
	}

	static std::optional<uint64_t> FindPropertyEnum( const std::vector<std::pair<std::string, uint64_t>> &enums, std::string_view svName )
	{
		for ( const auto &[ sName, ulValue ] : enums )
		{
			if ( sName == svName )
				return ulValue;
		}

		return std::nullopt;
	}

	CDRMColorOp::CDRMColorOp( uint32_t uColorOpId )
		: CDRMAtomicTypedObject<DRM_MODE_OBJECT_COLOROP>( uColorOpId )
	{
	}

	bool CDRMColorOp::Init()
	{
		RefreshState();
		if ( !m_Props.TYPE || !m_Props.NEXT )
			return false;

		std::vector<std::pair<std::string, uint64_t>> typeEnums;
		if ( !GetPropertyEnums( m_Props.TYPE->GetPropertyId(), &typeEnums ) )
			return false;

		for ( const auto &[ sName, ulValue ] : typeEnums )
		{
			if ( ulValue != m_Props.TYPE->GetInitialValue() )
				continue;

			for ( const auto &[ svTypeName, eType ] : s_ColorOpTypeNames )
			{
				if ( sName == svTypeName )
					m_eType = eType;
			}
		}

		bool bHasValue = true;
		switch ( m_eType )
		{
			case EDRMColorOpType::Curve1D:
				bHasValue = m_Props.CURVE_1D_TYPE.has_value();
				break;
			case EDRMColorOpType::Lut1D:
			case EDRMColorOpType::CTM3x4:
			case EDRMColorOpType::Lut3D:
				bHasValue = m_Props.DATA.has_value();
				break;
			case EDRMColorOpType::Multiplier:
				bHasValue = m_Props.MULTIPLIER.has_value();
				break;
			case EDRMColorOpType::FixedMatrix:
				bHasValue = m_Props.FIXED_MATRIX_TYPE.has_value();
				break;
			case EDRMColorOpType::Unknown:
				break;
		}

		if ( !bHasValue )
			return false;

		if ( m_Props.CURVE_1D_TYPE )
		{
			std::vector<std::pair<std::string, uint64_t>> curveEnums;
			if ( !GetPropertyEnums( m_Props.CURVE_1D_TYPE->GetPropertyId(), &curveEnums ) )
				return false;

			for ( uint32_t i = 0; i < uint32_t( EDRMColorOpCurve::Count ); i++ )
				m_CurveValues[ i ] = FindPropertyEnum( curveEnums, s_ColorOpCurveNames[ i ] );
		}

		if ( m_Props.FIXED_MATRIX_TYPE )
		{
			std::vector<std::pair<std::string, uint64_t>> matrixEnums;
			if ( !GetPropertyEnums( m_Props.FIXED_MATRIX_TYPE->GetPropertyId(), &matrixEnums ) )
				return false;

			for ( uint32_t i = 0; i < uint32_t( EDRMColorOpFixedMatrix::Count ); i++ )
				m_FixedMatrixValues[ i ] = FindPropertyEnum( matrixEnums, s_ColorOpFixedMatrixNames[ i ] );
		}

		return true;
	}

	void CDRMColorOp::RefreshState()
	{
		auto rawProperties = GetRawProperties();
		if ( rawProperties )
		{
			m_Props.TYPE              = CDRMAtomicProperty::Instantiate( "TYPE",              this, *rawProperties );
			m_Props.NEXT              = CDRMAtomicProperty::Instantiate( "NEXT",              this, *rawProperties );
			m_Props.SIZE              = CDRMAtomicProperty::Instantiate( "SIZE",              this, *rawProperties );
			m_Props.BYPASS            = CDRMAtomicProperty::Instantiate( "BYPASS",            this, *rawProperties );
			m_Props.CURVE_1D_TYPE     = CDRMAtomicProperty::Instantiate( "CURVE_1D_TYPE",     this, *rawProperties );
			m_Props.DATA              = CDRMAtomicProperty::Instantiate( "DATA",              this, *rawProperties );
			m_Props.MULTIPLIER        = CDRMAtomicProperty::Instantiate( "MULTIPLIER",        this, *rawProperties );
			m_Props.FIXED_MATRIX_TYPE = CDRMAtomicProperty::Instantiate( "FIXED_MATRIX_TYPE", this, *rawProperties );
		}
	}

	/////////////////////////
	// CDRMPlane
	/////////////////////////
	CDRMPlane::CDRMPlane( drmModePlane *pPlane )
		: CDRMAtomicTypedObject<DRM_MODE_OBJECT_PLANE>( pPlane->plane_id )
		, m_pPlane{ pPlane, []( drmModePlane *pPlane ){ drmModeFreePlane( pPlane ); } }
	{
		RefreshState();
	}

	void CDRMPlane::RefreshState()
	{
		auto rawProperties = GetRawProperties();
		if ( rawProperties )
		{
			m_Props.type                  = CDRMAtomicProperty::Instantiate( "type",                  this, *rawProperties );
			m_Props.IN_FORMATS            = CDRMAtomicProperty::Instantiate( "IN_FORMATS",            this, *rawProperties );

			m_Props.FB_ID                    = CDRMAtomicProperty::Instantiate( "FB_ID",                    this, *rawProperties );
			m_Props.IN_FENCE_FD              = CDRMAtomicProperty::Instantiate( "IN_FENCE_FD",              this, *rawProperties );
			m_Props.CRTC_ID                  = CDRMAtomicProperty::Instantiate( "CRTC_ID",                  this, *rawProperties );
			m_Props.SRC_X                    = CDRMAtomicProperty::Instantiate( "SRC_X",                    this, *rawProperties );
			m_Props.SRC_Y                    = CDRMAtomicProperty::Instantiate( "SRC_Y",                    this, *rawProperties );
			m_Props.SRC_W                    = CDRMAtomicProperty::Instantiate( "SRC_W",                    this, *rawProperties );
			m_Props.SRC_H                    = CDRMAtomicProperty::Instantiate( "SRC_H",                    this, *rawProperties );
			m_Props.CRTC_X                   = CDRMAtomicProperty::Instantiate( "CRTC_X",                   this, *rawProperties );
			m_Props.CRTC_Y                   = CDRMAtomicProperty::Instantiate( "CRTC_Y",                   this, *rawProperties );
			m_Props.CRTC_W                   = CDRMAtomicProperty::Instantiate( "CRTC_W",                   this, *rawProperties );
			m_Props.CRTC_H                   = CDRMAtomicProperty::Instantiate( "CRTC_H",                   this, *rawProperties );
			m_Props.zpos                     = CDRMAtomicProperty::Instantiate( "zpos",                     this, *rawProperties );
			m_Props.alpha                    = CDRMAtomicProperty::Instantiate( "alpha",                    this, *rawProperties );
			m_Props.rotation                 = CDRMAtomicProperty::Instantiate( "rotation",                 this, *rawProperties );
			m_Props.COLOR_ENCODING           = CDRMAtomicProperty::Instantiate( "COLOR_ENCODING",           this, *rawProperties );
			m_Props.COLOR_RANGE              = CDRMAtomicProperty::Instantiate( "COLOR_RANGE",              this, *rawProperties );
			m_Props.AMD_PLANE_DEGAMMA_TF     = CDRMAtomicProperty::Instantiate( "AMD_PLANE_DEGAMMA_TF",     this, *rawProperties );
			m_Props.AMD_PLANE_DEGAMMA_LUT    = CDRMAtomicProperty::Instantiate( "AMD_PLANE_DEGAMMA_LUT",    this, *rawProperties );
			m_Props.AMD_PLANE_CTM            = CDRMAtomicProperty::Instantiate( "AMD_PLANE_CTM",            this, *rawProperties );
			m_Props.AMD_PLANE_HDR_MULT       = CDRMAtomicProperty::Instantiate( "AMD_PLANE_HDR_MULT",       this, *rawProperties );
			m_Props.AMD_PLANE_SHAPER_LUT     = CDRMAtomicProperty::Instantiate( "AMD_PLANE_SHAPER_LUT",     this, *rawProperties );
			m_Props.AMD_PLANE_SHAPER_TF      = CDRMAtomicProperty::Instantiate( "AMD_PLANE_SHAPER_TF",      this, *rawProperties );
			m_Props.AMD_PLANE_LUT3D          = CDRMAtomicProperty::Instantiate( "AMD_PLANE_LUT3D",          this, *rawProperties );
			m_Props.AMD_PLANE_BLEND_TF       = CDRMAtomicProperty::Instantiate( "AMD_PLANE_BLEND_TF",       this, *rawProperties );
			m_Props.AMD_PLANE_BLEND_LUT      = CDRMAtomicProperty::Instantiate( "AMD_PLANE_BLEND_LUT",      this, *rawProperties );
			// Hidden once the cap is dropped, but still writable, which is what resets an inherited pipeline.
			if ( auto oColorPipeline = CDRMAtomicProperty::Instantiate( "COLOR_PIPELINE", this, *rawProperties ) )
				m_Props.COLOR_PIPELINE = oColorPipeline;
		}

		ForEachColorOp( []( CDRMColorOp &colorOp ){ colorOp.RefreshState(); } );
	}

	static bool ParseColorPipeline( uint32_t uHeadId, CDRMColorPipeline *pPipeline )
	{
		static constexpr size_t k_nMaxColorOps = 16;

		pPipeline->uId = uHeadId;

		for ( uint32_t uColorOpId = uHeadId; uColorOpId != 0; )
		{
			const bool bLoop = std::any_of( pPipeline->ops.begin(), pPipeline->ops.end(),
				[ uColorOpId ]( const std::unique_ptr<CDRMColorOp> &pColorOp ){ return pColorOp->GetObjectId() == uColorOpId; } );
			if ( bLoop || pPipeline->ops.size() >= k_nMaxColorOps )
				return false;

			auto pColorOp = std::make_unique<CDRMColorOp>( uColorOpId );
			if ( !pColorOp->Init() || !pColorOp->GetProperties().BYPASS )
				return false;

			uColorOpId = pColorOp->GetNextId();
			pPipeline->ops.emplace_back( std::move( pColorOp ) );
		}

		const size_t uCount = pPipeline->ops.size();
		auto FindOp = [ & ]( EDRMColorOpType eType, size_t uBegin, size_t uEnd ) -> size_t
		{
			for ( size_t i = uBegin; i < uEnd; i++ )
			{
				if ( pPipeline->ops[ i ]->GetType() == eType )
					return i;
			}
			return uCount;
		};
		auto GetOp = [ & ]( size_t uIndex ) -> CDRMColorOp *
		{
			return uIndex < uCount ? pPipeline->ops[ uIndex ].get() : nullptr;
		};

		if ( uCount > 0 && pPipeline->ops[ 0 ]->GetType() == EDRMColorOpType::FixedMatrix )
			pPipeline->pFixedMatrix = pPipeline->ops[ 0 ].get();

		const size_t uCTM = FindOp( EDRMColorOpType::CTM3x4, 0, uCount );
		const size_t uLut3D = uCTM < uCount ? FindOp( EDRMColorOpType::Lut3D, uCTM + 1, uCount ) : uCount;

		pPipeline->pDegammaCurve = GetOp( FindOp( EDRMColorOpType::Curve1D, 0, uCTM ) );
		pPipeline->pCTM = GetOp( uCTM );
		pPipeline->pLut3D = GetOp( uLut3D );
		if ( uLut3D < uCount )
		{
			pPipeline->pShaperCurve = GetOp( FindOp( EDRMColorOpType::Curve1D, uCTM + 1, uLut3D ) );
			pPipeline->pShaperLut = GetOp( FindOp( EDRMColorOpType::Lut1D, uCTM + 1, uLut3D ) );
			pPipeline->pBlendCurve = GetOp( FindOp( EDRMColorOpType::Curve1D, uLut3D + 1, uCount ) );
		}

		auto OffersCurves = []( const CDRMColorOp *pColorOp, std::initializer_list<EDRMColorOpCurve> curves ) -> bool
		{
			return pColorOp && std::all_of( curves.begin(), curves.end(),
				[ pColorOp ]( EDRMColorOpCurve eCurve ){ return pColorOp->GetCurveValue( eCurve ).has_value(); } );
		};

		// A pipeline without curves can decode for blending with the 1D LUT that ends it.
		if ( FindOp( EDRMColorOpType::Curve1D, 0, uCount ) == uCount && uCount > 0 &&
		     pPipeline->ops[ uCount - 1 ]->GetType() == EDRMColorOpType::Lut1D )
			pPipeline->pBlendLut = pPipeline->ops[ uCount - 1 ].get();

		pPipeline->bFull =
			OffersCurves( pPipeline->pDegammaCurve, { EDRMColorOpCurve::SRGB_EOTF, EDRMColorOpCurve::PQ_125_EOTF, EDRMColorOpCurve::BT2020_Inverse_OETF } ) &&
			pPipeline->pCTM &&
			OffersCurves( pPipeline->pShaperCurve, { EDRMColorOpCurve::SRGB_Inverse_EOTF, EDRMColorOpCurve::PQ_125_Inverse_EOTF, EDRMColorOpCurve::BT2020_OETF } ) &&
			pPipeline->pShaperLut && pPipeline->pShaperLut->GetSize() == s_nLutSize1d &&
			pPipeline->pLut3D && pPipeline->pLut3D->GetSize() == s_nLutEdgeSize3d &&
			OffersCurves( pPipeline->pBlendCurve, { EDRMColorOpCurve::SRGB_EOTF } );

		return true;
	}

	static void ParseColorPipelines( const char *pszObject, uint32_t uObjectId, const std::optional<CDRMAtomicProperty> &oColorPipeline, std::vector<CDRMColorPipeline> *pPipelines )
	{
		if ( !oColorPipeline )
			return;

		std::vector<std::pair<std::string, uint64_t>> pipelineEnums;
		if ( !GetPropertyEnums( oColorPipeline->GetPropertyId(), &pipelineEnums ) )
			return;

		for ( const auto &[ sName, ulHeadId ] : pipelineEnums )
		{
			if ( ulHeadId == 0 )
				continue;

			CDRMColorPipeline pipeline;
			if ( !ParseColorPipeline( uint32_t( ulHeadId ), &pipeline ) )
			{
				drm_log.infof( "%s %u: ignoring color pipeline '%s'", pszObject, uObjectId, sName.c_str() );
				continue;
			}

			drm_log.infof( "%s %u: color pipeline '%s', %zu ops%s", pszObject, uObjectId, sName.c_str(), pipeline.ops.size(), pipeline.bFull ? ", full" : "" );
			pPipelines->emplace_back( std::move( pipeline ) );
		}
	}

	void CDRMPlane::InitColorPipelines()
	{
		ParseColorPipelines( "Plane", GetObjectId(), m_Props.COLOR_PIPELINE, &m_ColorPipelines );
	}

	CDRMColorPipeline *CDRMPlane::GetColorPipeline()
	{
		for ( CDRMColorPipeline &pipeline : m_ColorPipelines )
		{
			if ( pipeline.bFull )
				return &pipeline;
		}

		return m_ColorPipelines.empty() ? nullptr : &m_ColorPipelines.front();
	}

	/////////////////////////
	// CDRMCRTC
	/////////////////////////
	CDRMCRTC::CDRMCRTC( drmModeCrtc *pCRTC, uint32_t uCRTCMask )
		: CDRMAtomicTypedObject<DRM_MODE_OBJECT_CRTC>( pCRTC->crtc_id )
		, m_pCRTC{ pCRTC, []( drmModeCrtc *pCRTC ){ drmModeFreeCrtc( pCRTC ); } }
		, m_uCRTCMask{ uCRTCMask }
	{
		RefreshState();
	}

	void CDRMCRTC::RefreshState()
	{
		auto rawProperties = GetRawProperties();
		if ( rawProperties )
		{
			m_Props.GAMMA_LUT_SIZE      = CDRMAtomicProperty::Instantiate( "GAMMA_LUT_SIZE",      this, *rawProperties );

			m_Props.ACTIVE              = CDRMAtomicProperty::Instantiate( "ACTIVE",              this, *rawProperties );
			m_Props.MODE_ID             = CDRMAtomicProperty::Instantiate( "MODE_ID",             this, *rawProperties );
			m_Props.GAMMA_LUT           = CDRMAtomicProperty::Instantiate( "GAMMA_LUT",           this, *rawProperties );
			m_Props.DEGAMMA_LUT         = CDRMAtomicProperty::Instantiate( "DEGAMMA_LUT",         this, *rawProperties );
			m_Props.CTM                 = CDRMAtomicProperty::Instantiate( "CTM",                 this, *rawProperties );
			m_Props.VRR_ENABLED         = CDRMAtomicProperty::Instantiate( "VRR_ENABLED",         this, *rawProperties );
			m_Props.OUT_FENCE_PTR       = CDRMAtomicProperty::Instantiate( "OUT_FENCE_PTR",       this, *rawProperties );
			m_Props.AMD_CRTC_REGAMMA_TF = CDRMAtomicProperty::Instantiate( "AMD_CRTC_REGAMMA_TF", this, *rawProperties );
			m_Props.COLOR_PIPELINE      = CDRMAtomicProperty::Instantiate( "COLOR_PIPELINE",      this, *rawProperties );
		}

		for ( CDRMColorPipeline &pipeline : m_ColorPipelines )
		{
			for ( std::unique_ptr<CDRMColorOp> &pColorOp : pipeline.ops )
				pColorOp->RefreshState();
		}
	}

	void CDRMCRTC::InitColorPipelines()
	{
		ParseColorPipelines( "CRTC", GetObjectId(), m_Props.COLOR_PIPELINE, &m_ColorPipelines );

		for ( CDRMColorPipeline &pipeline : m_ColorPipelines )
		{
			pipeline.pLut3D = nullptr;
			pipeline.pRegammaCurve = nullptr;
			pipeline.pRegammaLut = nullptr;
			pipeline.pRegammaFixLut = nullptr;
			for ( std::unique_ptr<CDRMColorOp> &pColorOp : pipeline.ops )
			{
				// 1D LUTs ahead of the 3D LUT re-encode before it, so they work together.
				if ( pColorOp->GetType() == EDRMColorOpType::Lut1D && !pipeline.pLut3D && pColorOp->GetSize() >= 2 )
				{
					if ( !pipeline.pRegammaLut )
						pipeline.pRegammaLut = pColorOp.get();
					else if ( !pipeline.pRegammaFixLut )
						pipeline.pRegammaFixLut = pColorOp.get();
				}
				else if ( pColorOp->GetType() == EDRMColorOpType::Lut3D && pColorOp->GetSize() == s_nLutEdgeSize3d )
					pipeline.pLut3D = pColorOp.get();
				else if ( pColorOp->GetType() == EDRMColorOpType::Curve1D && !pipeline.pRegammaCurve &&
				          pColorOp->GetCurveValue( EDRMColorOpCurve::SRGB_Inverse_EOTF ) )
					pipeline.pRegammaCurve = pColorOp.get();
			}

			// Only a pipeline without curves re-encodes with LUTs.
			if ( std::any_of( pipeline.ops.begin(), pipeline.ops.end(), []( const std::unique_ptr<CDRMColorOp> &pColorOp ){ return pColorOp->GetType() == EDRMColorOpType::Curve1D; } ) )
				pipeline.pRegammaLut = pipeline.pRegammaFixLut = nullptr;

			// The 3D LUT takes encoded values, so a pipeline that has one never re-encodes.
			if ( pipeline.pLut3D )
				pipeline.pRegammaCurve = nullptr;
		}

		std::erase_if( m_ColorPipelines, []( const CDRMColorPipeline &pipeline ){ return !pipeline.pLut3D && !pipeline.pRegammaCurve && !pipeline.pRegammaLut; } );
	}

	/////////////////////////
	// CDRMConnector
	/////////////////////////
	CDRMConnector::CDRMConnector( CDRMBackend *pBackend, drmModeConnector *pConnector )
		: CDRMAtomicTypedObject<DRM_MODE_OBJECT_CONNECTOR>( pConnector->connector_id )
		, m_pBackend{ pBackend }
		, m_pConnector{ pConnector, []( drmModeConnector *pConnector ){ drmModeFreeConnector( pConnector ); } }
	{
		RefreshState();
	}

	void CDRMConnector::RefreshState()
	{
		// For the connector re-poll the drmModeConnector to get new modes, etc.
		// This isn't needed for CRTC/Planes in which the state is immutable for their lifetimes.
		// Connectors can be re-plugged.

		// TODO: Clean this up.
		m_pConnector = CAutoDeletePtr< drmModeConnector >
		{
			drmModeGetConnector( g_DRM.fd, m_pConnector->connector_id ),
			[]( drmModeConnector *pConnector ){ drmModeFreeConnector( pConnector ); }
		};

		// Sort the modes to our preference.
		std::stable_sort( m_pConnector->modes, m_pConnector->modes + m_pConnector->count_modes, []( const drmModeModeInfo &a, const drmModeModeInfo &b )
		{
			bool bGoodRefreshA = a.vrefresh >= 60;
			bool bGoodRefreshB = b.vrefresh >= 60;
			if (bGoodRefreshA != bGoodRefreshB)
				return bGoodRefreshA;

			bool bPreferredA = a.type & DRM_MODE_TYPE_PREFERRED;
			bool bPreferredB = b.type & DRM_MODE_TYPE_PREFERRED;
			if (bPreferredA != bPreferredB)
				return bPreferredA;

			int nAreaA = a.hdisplay * a.vdisplay;
			int nAreaB = b.hdisplay * b.vdisplay;
			if (nAreaA != nAreaB)
				return nAreaA > nAreaB;

			return a.vrefresh > b.vrefresh;
		} );

		std::vector<uint8_t> oldEdid = std::move( m_Mutable.EdidData );
		m_Mutable.EdidData.clear();

		// Clear this information out.
		m_Mutable = MutableConnectorState{};

		m_Mutable.uPossibleCRTCMask = drmModeConnectorGetPossibleCrtcs( g_DRM.fd, GetModeConnector() );

		// These are string constants from libdrm, no free.
		const char *pszTypeStr = drmModeGetConnectorTypeName( GetModeConnector()->connector_type );
		if ( !pszTypeStr )
			pszTypeStr = "Unknown";

		snprintf( m_Mutable.szName, sizeof( m_Mutable.szName ), "%s-%d", pszTypeStr, GetModeConnector()->connector_type_id );
		m_Mutable.szName[ sizeof( m_Mutable.szName ) - 1 ] = '\0';

		for ( int i = 0; i < m_pConnector->count_modes; i++ )
		{
			drmModeModeInfo *pMode = &m_pConnector->modes[i];
			if ( is_bad_mode( pMode ) )
				continue;

			m_Mutable.BackendModes.emplace_back( BackendMode
			{
				.uWidth   = pMode->hdisplay,
				.uHeight  = pMode->vdisplay,
				.uRefresh = pMode->vrefresh,
			});
		}

		auto rawProperties = GetRawProperties();
		if ( rawProperties )
		{
			m_Props.CRTC_ID                  = CDRMAtomicProperty::Instantiate( "CRTC_ID",                this, *rawProperties );
			m_Props.Colorspace               = CDRMAtomicProperty::Instantiate( "Colorspace",             this, *rawProperties );
			m_Props.content_type             = CDRMAtomicProperty::Instantiate( "content type",           this, *rawProperties );
			m_Props.panel_orientation        = CDRMAtomicProperty::Instantiate( "panel orientation",      this, *rawProperties );
			m_Props.HDR_OUTPUT_METADATA      = CDRMAtomicProperty::Instantiate( "HDR_OUTPUT_METADATA",    this, *rawProperties );
			m_Props.vrr_capable              = CDRMAtomicProperty::Instantiate( "vrr_capable",            this, *rawProperties );
			m_Props.EDID                     = CDRMAtomicProperty::Instantiate( "EDID",                   this, *rawProperties );
			m_Props.Broadcast_RGB            = CDRMAtomicProperty::Instantiate( "Broadcast RGB",          this, *rawProperties );
			m_Props.non_desktop              = CDRMAtomicProperty::Instantiate( "non-desktop",            this, *rawProperties );
		}

		ParseEDID();

		if ( m_Mutable.EdidData != oldEdid )
		{
			m_Mutable.bEdidChanged = true;
		}
	}

	int CDRMConnector::Present( const FrameInfo_t *pFrameInfo, bool bAsync )
	{
		return HackyDRMPresent( pFrameInfo, bAsync );
	}

	void CDRMConnector::UpdateEffectiveOrientation( const drmModeModeInfo *pMode )
	{
		if ( this->GetScreenType() == GAMESCOPE_SCREEN_TYPE_INTERNAL && g_DesiredInternalOrientation != GAMESCOPE_PANEL_ORIENTATION_AUTO )
		{
			m_ChosenOrientation = g_DesiredInternalOrientation;
		}
		else
		{
			if ( this->GetProperties().panel_orientation )
			{
				switch ( this->GetProperties().panel_orientation->GetCurrentValue() )
				{
					case DRM_MODE_PANEL_ORIENTATION_NORMAL:
						m_ChosenOrientation = GAMESCOPE_PANEL_ORIENTATION_0;
						return;
					case DRM_MODE_PANEL_ORIENTATION_BOTTOM_UP:
						m_ChosenOrientation = GAMESCOPE_PANEL_ORIENTATION_180;
						return;
					case DRM_MODE_PANEL_ORIENTATION_LEFT_UP:
						m_ChosenOrientation = GAMESCOPE_PANEL_ORIENTATION_90;
						return;
					case DRM_MODE_PANEL_ORIENTATION_RIGHT_UP:
						m_ChosenOrientation = GAMESCOPE_PANEL_ORIENTATION_270;
						return;
					default:
						break;
				}
			}

			if ( this->GetScreenType() == gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL && pMode )
			{
				// Auto-detect portait mode for internal displays
				m_ChosenOrientation = pMode->hdisplay < pMode->vdisplay
					? GAMESCOPE_PANEL_ORIENTATION_270
					: GAMESCOPE_PANEL_ORIENTATION_0;
			}
			else
			{
				m_ChosenOrientation = GAMESCOPE_PANEL_ORIENTATION_0;
			}
		}
	}

	void CDRMConnector::AddConnectorModesAsDynamicRefreshRates()
	{
		if ( GetScreenType() != GAMESCOPE_SCREEN_TYPE_INTERNAL && !cv_drm_allow_dynamic_modes_for_external_display )
			return;

		const drmModeModeInfo *pPreferredMode = find_mode( m_pConnector.get(), 0, 0, 0 );
		if ( !pPreferredMode )
			return;

		for (int i = 0; i < m_pConnector->count_modes; i++)
		{
			const drmModeModeInfo *pMode = &m_pConnector->modes[i];

			if ( pMode->hdisplay != pPreferredMode->hdisplay || pMode->vdisplay != pPreferredMode->vdisplay )
				continue;

			if ( !Algorithm::Contains( m_Mutable.ValidDynamicRefreshRates, pMode->vrefresh ) )
			{
				m_Mutable.ValidDynamicRefreshRates.push_back( pMode->vrefresh );
			}
		}

		std::sort( m_Mutable.ValidDynamicRefreshRates.begin(), m_Mutable.ValidDynamicRefreshRates.end() );
	}

	void CDRMConnector::ParseEDID()
	{
		m_Mutable.ValidDynamicRefreshRates.clear();
		m_Mutable.fnDynamicModeGenerator = nullptr;

		uint64_t ulBlobId = GetProperties().EDID ? GetProperties().EDID->GetCurrentValue() : 0;
		if ( !ulBlobId )
		{
			AddConnectorModesAsDynamicRefreshRates();
			return;
		}

		drmModePropertyBlobRes *pBlob = drmModeGetPropertyBlob( g_DRM.fd, ulBlobId );
		if ( !pBlob )
			return;
		defer( drmModeFreePropertyBlob( pBlob ) );

		const uint8_t *pDataPointer = reinterpret_cast<const uint8_t *>( pBlob->data );
		m_Mutable.EdidData = std::vector<uint8_t>{ pDataPointer, pDataPointer + pBlob->length };

		di_info *pInfo = di_info_parse_edid( m_Mutable.EdidData.data(), m_Mutable.EdidData.size() );
		if ( !pInfo )
		{
			drm_log.errorf( "Failed to parse edid for connector: %s", m_Mutable.szName );
			return;
		}
		defer( di_info_destroy( pInfo ) );

		const di_edid *pEdid = di_info_get_edid( pInfo );

		const di_edid_vendor_product *pProduct = di_edid_get_vendor_product( pEdid );
		m_Mutable.szMakePNP[0] = pProduct->manufacturer[0];
		m_Mutable.szMakePNP[1] = pProduct->manufacturer[1];
		m_Mutable.szMakePNP[2] = pProduct->manufacturer[2];
		m_Mutable.szMakePNP[3] = '\0';

		m_Mutable.pszMake = m_Mutable.szMakePNP;
		auto pnpIter = pnps.find( m_Mutable.szMakePNP );
		if ( pnpIter != pnps.end() )
			m_Mutable.pszMake = pnpIter->second.c_str();

		const di_edid_display_descriptor *const *pDescriptors = di_edid_get_display_descriptors( pEdid );
		for ( size_t i = 0; pDescriptors[i] != nullptr; i++ )
		{
			const di_edid_display_descriptor *pDesc = pDescriptors[i];
			const di_edid_display_descriptor_tag eTag = di_edid_display_descriptor_get_tag( pDesc );
			if ( eTag == DI_EDID_DISPLAY_DESCRIPTOR_PRODUCT_NAME )
			{
				// Max length of di_edid_display_descriptor_get_string is 14
				// m_szModel is 16 bytes.
				const char *pszModel = di_edid_display_descriptor_get_string( pDesc );
				strncpy( m_Mutable.szModel, pszModel, sizeof( m_Mutable.szModel ) );
			}
			else if ( eTag == DI_EDID_DISPLAY_DESCRIPTOR_DATA_STRING )
			{
				const char *pszDataString = di_edid_display_descriptor_get_string( pDesc );
				strncpy( m_Mutable.szDataString, pszDataString, sizeof( m_Mutable.szDataString ) );
			}
		}

		drm_log.infof("Connector %s -> %s - %s", m_Mutable.szName, m_Mutable.szMakePNP, m_Mutable.szModel );

		bool bHasKnownColorimetry = false;
		bool bHasKnownHDRInfo = false;
		sol::optional<float> ofScriptMaxCLL, ofScriptMaxFALL, ofScriptMinCLL;

		{
			CScriptScopedLock script;

			auto oKnownDisplay = script.Manager().Gamescope().Config.LookupDisplay( script, m_Mutable.szMakePNP, pProduct->product, m_Mutable.szModel, m_Mutable.szDataString );
			if ( oKnownDisplay )
			{
				sol::table tTable = oKnownDisplay->second;

				std::string_view psvPrettyName = tTable.get_or( "pretty_name", std::string_view{ "Untitled Display" } );
				drm_log.infof( "Got known display: %.*s (%.*s)",
					(int)oKnownDisplay->first.size(), oKnownDisplay->first.data(),
					(int)psvPrettyName.size(), psvPrettyName.data() );


				sol::optional<sol::table> otDynamicRefreshRates = tTable["dynamic_refresh_rates"];
				sol::optional<sol::function> ofnDynamicModegen = tTable["dynamic_modegen"];

				if ( otDynamicRefreshRates && ofnDynamicModegen )
				{
					m_Mutable.ValidDynamicRefreshRates = TableToVector<uint32_t>( *otDynamicRefreshRates );

					m_Mutable.fnDynamicModeGenerator = [ fnDynamicModegen = *ofnDynamicModegen ]( const drmModeModeInfo *pBaseMode, int nRefreshHz ) -> drmModeModeInfo
					{
						CScriptScopedLock script;

						sol::table tInMode = script->create_table();
						tInMode["clock"] = pBaseMode->clock;

						tInMode["hdisplay"] = pBaseMode->hdisplay;
						tInMode["hsync_start"] = pBaseMode->hsync_start;
						tInMode["hsync_end"] = pBaseMode->hsync_end;
						tInMode["htotal"] = pBaseMode->htotal;

						tInMode["vdisplay"] = pBaseMode->vdisplay;
						tInMode["vsync_start"] = pBaseMode->vsync_start;
						tInMode["vsync_end"] = pBaseMode->vsync_end;
						tInMode["vtotal"] = pBaseMode->vtotal;

						tInMode["vrefresh"] = pBaseMode->vrefresh;

						sol::function_result ret = fnDynamicModegen(tInMode, nRefreshHz);
						if ( !ret.valid() || !ret.get<sol::table>() )
							return *pBaseMode;
						
						sol::table tOutMode = ret;

						drmModeModeInfo outMode = *pBaseMode;
						outMode.clock = tOutMode["clock"];

						outMode.hdisplay = tOutMode["hdisplay"];
						outMode.hsync_start = tOutMode["hsync_start"];
						outMode.hsync_end = tOutMode["hsync_end"];
						outMode.htotal = tOutMode["htotal"];

						outMode.vdisplay = tOutMode["vdisplay"];
						outMode.vsync_start = tOutMode["vsync_start"];
						outMode.vsync_end = tOutMode["vsync_end"];
						outMode.vtotal = tOutMode["vtotal"];

						outMode.vrefresh = tOutMode["vrefresh"];

						snprintf( outMode.name, sizeof( outMode.name ), "%dx%d@%d.00", outMode.hdisplay, outMode.vdisplay, nRefreshHz );

						return outMode;
					};
				}

				if ( sol::optional<sol::table> otColorimetry = tTable["colorimetry"] )
				{
					sol::table tColorimetry = *otColorimetry;

					// TODO: Add a vec2 + colorimetry type?
					sol::optional<sol::table> otR = tColorimetry["r"];
					sol::optional<sol::table> otG = tColorimetry["g"];
					sol::optional<sol::table> otB = tColorimetry["b"];
					sol::optional<sol::table> otW = tColorimetry["w"];

					if ( otR && otG && otB && otW )
					{
						m_Mutable.DisplayColorimetry.primaries.r = TableToVec<glm::vec2>( *otR );
						m_Mutable.DisplayColorimetry.primaries.g = TableToVec<glm::vec2>( *otG );
						m_Mutable.DisplayColorimetry.primaries.b = TableToVec<glm::vec2>( *otB );
						m_Mutable.DisplayColorimetry.white = TableToVec<glm::vec2>( *otW );

						bHasKnownColorimetry = true;
					}
				}

				if ( sol::optional<sol::table> otHDRInfo = tTable["hdr"] )
				{
					m_Mutable.HDR.bExposeHDRSupport = otHDRInfo->get_or( "supported", false );
					m_Mutable.HDR.eOutputEncodingEOTF = otHDRInfo->get_or( "eotf", EOTF_Gamma22 );
					m_Mutable.HDR.bContentDrivenHDR = otHDRInfo->get_or( "content_driven", false );
					m_Mutable.HDR.bSoftwareBacklight = otHDRInfo->get_or( "software_backlight", false );

					ofScriptMaxCLL = (*otHDRInfo)["max_content_light_level"].get<sol::optional<float>>();
					ofScriptMaxFALL = (*otHDRInfo)["max_frame_average_luminance"].get<sol::optional<float>>();
					ofScriptMinCLL = (*otHDRInfo)["min_content_light_level"].get<sol::optional<float>>();

					bHasKnownHDRInfo = true;
				}
			}
			else
			{
				// Unknown display, see if there are any other refresh rates in the EDID we can get.
				AddConnectorModesAsDynamicRefreshRates();
			}
		}

		if ( !bHasKnownColorimetry )
		{
			// Steam Deck OLED has calibrated chromaticity coordinates in the EDID
			// for each unit.
			// Other external displays probably have this too.

			const di_edid_chromaticity_coords *pChroma = di_edid_get_chromaticity_coords( pEdid );
			if ( pChroma && pChroma->red_x != 0.0f )
			{
				const displaycolorimetry_t edidColorimetry
				{
					.primaries = { { pChroma->red_x, pChroma->red_y }, { pChroma->green_x, pChroma->green_y }, { pChroma->blue_x, pChroma->blue_y } },
					.white = { pChroma->white_x, pChroma->white_y },
				};

				if ( BIsPlausibleColorimetry( edidColorimetry ) )
				{
					drm_log.infof( "[colorimetry]: EDID with colorimetry detected. Using it" );
					m_Mutable.DisplayColorimetry = edidColorimetry;
				}
				else
				{
					drm_log.warnf( "[colorimetry]: EDID colorimetry is implausible, assuming 709 instead of r %f %f g %f %f b %f %f w %f %f",
						pChroma->red_x, pChroma->red_y, pChroma->green_x, pChroma->green_y,
						pChroma->blue_x, pChroma->blue_y, pChroma->white_x, pChroma->white_y );
					m_Mutable.DisplayColorimetry = displaycolorimetry_709;
				}
			}
			else
			{
				// Assume 709 if we have no data at all.
				m_Mutable.DisplayColorimetry = displaycolorimetry_709;
			}
		}

		drm_log.infof( "[colorimetry]: r %f %f", m_Mutable.DisplayColorimetry.primaries.r.x, m_Mutable.DisplayColorimetry.primaries.r.y );
		drm_log.infof( "[colorimetry]: g %f %f", m_Mutable.DisplayColorimetry.primaries.g.x, m_Mutable.DisplayColorimetry.primaries.g.y );
		drm_log.infof( "[colorimetry]: b %f %f", m_Mutable.DisplayColorimetry.primaries.b.x, m_Mutable.DisplayColorimetry.primaries.b.y );
		drm_log.infof( "[colorimetry]: w %f %f", m_Mutable.DisplayColorimetry.white.x, m_Mutable.DisplayColorimetry.white.y );

		/////////////////////
		// Parse HDR stuff.
		/////////////////////
		if ( !bHasKnownHDRInfo || !ofScriptMaxCLL || !ofScriptMaxFALL || !ofScriptMinCLL )
		{
			// libdisplay-info 0.4.0 and newer also find these in DisplayID 2 CTA-861 data blocks.
			const di_hdr_static_metadata *pHDRStaticMetadata = di_info_get_hdr_static_metadata( pInfo );
			const di_supported_signal_colorimetry *pColorimetry = di_info_get_supported_signal_colorimetry( pInfo );

			if ( pColorimetry->bt2020_rgb && pHDRStaticMetadata->pq )
			{
				if ( !bHasKnownHDRInfo )
				{
					m_Mutable.HDR.bExposeHDRSupport = true;
					m_Mutable.HDR.eOutputEncodingEOTF = EOTF_PQ;
				}
				m_Mutable.HDR.uMaxContentLightLevel =
					pHDRStaticMetadata->desired_content_max_luminance
					? nits_to_u16( pHDRStaticMetadata->desired_content_max_luminance )
					: nits_to_u16( 1499.0f );
				m_Mutable.HDR.uMaxFrameAverageLuminance =
					pHDRStaticMetadata->desired_content_max_frame_avg_luminance
					? nits_to_u16( pHDRStaticMetadata->desired_content_max_frame_avg_luminance )
					: nits_to_u16( std::min( 799.f, nits_from_u16( m_Mutable.HDR.uMaxContentLightLevel ) ) );
				m_Mutable.HDR.uMinContentLightLevel =
					pHDRStaticMetadata->desired_content_min_luminance
					? nits_to_u16_dark( pHDRStaticMetadata->desired_content_min_luminance )
					: nits_to_u16_dark( 0.0f );
			}
			else if ( !bHasKnownHDRInfo )
			{
				m_Mutable.HDR.bExposeHDRSupport = false;
			}
		}

		// Script values win over the EDID field by field.
		if ( ofScriptMaxCLL )
			m_Mutable.HDR.uMaxContentLightLevel = nits_to_u16( *ofScriptMaxCLL );
		if ( ofScriptMaxFALL )
			m_Mutable.HDR.uMaxFrameAverageLuminance = nits_to_u16( *ofScriptMaxFALL );
		if ( ofScriptMinCLL )
			m_Mutable.HDR.uMinContentLightLevel = nits_to_u16_dark( *ofScriptMinCLL );

		// Games read display luminance from the published EDID.
		if ( m_Mutable.HDR.bExposeHDRSupport && ( ofScriptMaxCLL || ofScriptMaxFALL ) )
			m_Mutable.HDR.bAlwaysPatchEdid = true;

		// Generate a default HDR10 infoframe.
		if ( m_Mutable.HDR.IsHDR10() )
		{
			hdr_output_metadata defaultHDRMetadata{};
			hdr_metadata_infoframe *pInfoframe = &defaultHDRMetadata.hdmi_metadata_type1;

			// To be filled in by the app based on the scene, default to desired_content_max_luminance
			//
			// Using display's max_fall for the default metadata max_cll to avoid displays
			// overcompensating with tonemapping for SDR content.
			uint16_t uDefaultInfoframeLuminances = m_Mutable.HDR.uMaxFrameAverageLuminance;

			pInfoframe->display_primaries[0].x = color_xy_to_u16( m_Mutable.DisplayColorimetry.primaries.r.x );
			pInfoframe->display_primaries[0].y = color_xy_to_u16( m_Mutable.DisplayColorimetry.primaries.r.y );
			pInfoframe->display_primaries[1].x = color_xy_to_u16( m_Mutable.DisplayColorimetry.primaries.g.x );
			pInfoframe->display_primaries[1].y = color_xy_to_u16( m_Mutable.DisplayColorimetry.primaries.g.y );
			pInfoframe->display_primaries[2].x = color_xy_to_u16( m_Mutable.DisplayColorimetry.primaries.b.x );
			pInfoframe->display_primaries[2].y = color_xy_to_u16( m_Mutable.DisplayColorimetry.primaries.b.y );
			pInfoframe->white_point.x = color_xy_to_u16( m_Mutable.DisplayColorimetry.white.x );
			pInfoframe->white_point.y = color_xy_to_u16( m_Mutable.DisplayColorimetry.white.y );
			pInfoframe->max_display_mastering_luminance = uDefaultInfoframeLuminances;
			pInfoframe->min_display_mastering_luminance = m_Mutable.HDR.uMinContentLightLevel;
			pInfoframe->max_cll = uDefaultInfoframeLuminances;
			pInfoframe->max_fall = uDefaultInfoframeLuminances;
			pInfoframe->eotf = HDMI_EOTF_ST2084;

			m_Mutable.HDR.pDefaultMetadataBlob = GetBackend()->CreateBackendBlob( defaultHDRMetadata );
		}
	}

	/////////////////////////
	// CDRMFb
	/////////////////////////
	CDRMFb::CDRMFb( uint32_t uFbId )
		: m_uFbId{ uFbId }
	{

	}
	CDRMFb::~CDRMFb()
	{
		// I own the fbid.
		if ( drmModeRmFB( g_DRM.fd, m_uFbId ) != 0 )
			drm_log.errorf_errno( "drmModeRmFB failed" );
		m_uFbId = 0;
	}
}

static bool drm_plane_fits_color_need( gamescope::CDRMPlane *pPlane, uint32_t uColorNeed, gamescope::EDRMColorOpFixedMatrix eFixedMatrix )
{
	gamescope::CDRMColorPipeline *p = pPlane->GetColorPipeline();
	if ( !p )
		return false;

	if ( ( uColorNeed & k_ColorNeedFixedMatrix ) && ( !p->pFixedMatrix || !p->pFixedMatrix->GetFixedMatrixValue( eFixedMatrix ) ) )
		return false;

	if ( ( uColorNeed & ( k_ColorNeedCTM | k_ColorNeedEncodedGain ) ) && !p->pCTM )
		return false;

	if ( ( uColorNeed & k_ColorNeedLuts ) && !p->bFull )
		return false;

	if ( ( uColorNeed & k_ColorNeedBlendDecode ) &&
	     ( p->pBlendLut ? !drm_get_srgb_eotf_lut( &g_DRM, p->pBlendLut->GetSize() )
	                    : !p->pBlendCurve || !p->pBlendCurve->GetCurveValue( gamescope::EDRMColorOpCurve::SRGB_EOTF ) ) )
		return false;

	if ( ( uColorNeed & k_ColorNeedBlendDecodePQ ) && ( !p->pBlendCurve || !p->pBlendCurve->GetCurveValue( gamescope::EDRMColorOpCurve::PQ_125_EOTF ) ) )
		return false;

	return true;
}

static int
drm_prepare_liftoff( struct drm_t *drm, const struct FrameInfo_t *frameInfo, bool needs_modeset )
{
	auto entry = FrameInfoToLiftoffStateCacheEntry( drm, frameInfo );

	// If we are modesetting, reset the state cache, we might
	// move to another CRTC or whatever which might have differing caps.
	// (same with different modes)
	if (needs_modeset)
		g_LiftoffStateCache.clear();

	if ( g_bSupportsColorPipeline )
	{
		const bool bFullColorPipeline = drm_supports_color_pipeline( drm );
		for ( int i = 0; i < entry.nLayerCount; i++ )
		{
			const uint32_t uColorNeed = entry.layerState[i].colorNeed;
			const uint32_t uEOTF = ColorSpaceToEOTFIndex( entry.layerState[i].colorspace );

			if ( ( ( uColorNeed & k_ColorNeedFixedMatrix ) && ( cv_drm_debug_disable_color_encoding || cv_drm_debug_disable_color_range ) ) ||
			     ( ( uColorNeed & k_ColorNeedCTM ) && !bFullColorPipeline ) ||
			     ( ( uColorNeed & k_ColorNeedEncodedGain ) && !drm->pending.encoded_gain_ctm_id[ uEOTF ] ) ||
			     ( ( uColorNeed & k_ColorNeedBlendDecode ) && !cv_drm_debug_disable_regamma_tf &&
			       !drm_get_crtc_regamma_curve( drm ) && !drm->srgb_gamma_lut &&
			       !( drm_get_crtc_regamma_lut( drm ) && drm_build_regamma_luts( drm, drm->pCRTC->GetColorPipeline() ) ) ) ||
			     ( ( uColorNeed & k_ColorNeedLuts ) && !cv_drm_debug_disable_shaper_and_3dlut &&
			       ( !drm->pending.shaperlut_colorop_id[ uEOTF ] || !drm->pending.lut3d_colorop_id[ uEOTF ] ) ) )
			{
				drm_log.debugf( "drm_prepare_liftoff: layer %d cannot be color managed at scanout", i );
				return -EINVAL;
			}
		}
	}

	if (is_liftoff_caching_enabled())
	{
		if (g_LiftoffStateCache.count(entry) != 0)
			return -EINVAL;
	}

	bool bSinglePlane = frameInfo->layers.count() < 2 && cv_drm_single_plane_optimizations;

	for ( int i = 0; i < k_nMaxLayers; i++ )
	{
		if ( i < frameInfo->layers.count() )
		{
			const FrameInfo_t::Layer_t *pLayer = &frameInfo->layers.get( i );
			gamescope::CDRMFb *pDrmFb = static_cast<gamescope::CDRMFb *>( (pLayer->tex && pLayer->tex->GetBackendFb()) ? pLayer->tex->GetBackendFb()->EnsureImported() : nullptr );

			if ( pDrmFb == nullptr )
			{
				drm_log.debugf("drm_prepare_liftoff: layer %d has no FB", i );
				return -EINVAL;
			}

			const int nFence = cv_drm_debug_disable_in_fence_fd ? -1 : g_nAlwaysSignalledSyncFile;


			liftoff_layer_set_property( drm->lo_layers[ i ], "FB_ID", pDrmFb->GetFbId());
			liftoff_layer_set_property( drm->lo_layers[ i ], "IN_FENCE_FD", nFence );
			drm->m_FbIdsInRequest.emplace_back( pDrmFb );

			if ( g_bSupportsColorPipeline )
			{
				uint32_t uAllowedPlanes[ 64 ];
				size_t nAllowedPlanes = 0;
				if ( entry.layerState[i].colorNeed != 0 )
				{
					for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
					{
						if ( nAllowedPlanes < std::size( uAllowedPlanes ) &&
						     ( pPlane->GetModePlane()->possible_crtcs & drm->pCRTC->GetCRTCMask() ) &&
						     drm_plane_fits_color_need( pPlane.get(), entry.layerState[i].colorNeed, entry.layerState[i].coloropFM ) )
							uAllowedPlanes[ nAllowedPlanes++ ] = pPlane->GetObjectId();
					}

					if ( nAllowedPlanes == 0 )
					{
						drm_log.debugf( "drm_prepare_liftoff: no plane fits the color mgmt needs of layer %d", i );
						return -EINVAL;
					}
				}

				if ( liftoff_layer_set_allowed_planes( drm->lo_layers[ i ], uAllowedPlanes, nAllowedPlanes ) != 0 )
					return -EINVAL;
			}

			liftoff_layer_set_property( drm->lo_layers[ i ], "zpos", entry.layerState[i].zpos );
			liftoff_layer_set_property( drm->lo_layers[ i ], "alpha", frameInfo->layers.get( i ).opacity * 0xffff);

			if ( entry.layerState[i].zpos != g_zposBase )
			{
				liftoff_layer_set_property( drm->lo_layers[ i ], "pixel blend mode", (uint64_t) frameInfo->layers.get( i ).eAlphaBlendingMode );
			}
			else
			{
				liftoff_layer_unset_property( drm->lo_layers[ i ], "pixel blend mode" );
			}

			liftoff_layer_set_property( drm->lo_layers[ i ], "SRC_X", 0);
			liftoff_layer_set_property( drm->lo_layers[ i ], "SRC_Y", 0);
			liftoff_layer_set_property( drm->lo_layers[ i ], "SRC_W", entry.layerState[i].srcW );
			liftoff_layer_set_property( drm->lo_layers[ i ], "SRC_H", entry.layerState[i].srcH );

			uint64_t ulOrientation = DRM_MODE_ROTATE_0;
			switch ( g_uOutputRotation != 0 ? GAMESCOPE_PANEL_ORIENTATION_0 : drm->pConnector->GetCurrentOrientation() )
			{
			default:
			case GAMESCOPE_PANEL_ORIENTATION_0:
				ulOrientation = DRM_MODE_ROTATE_0;
				break;
			case GAMESCOPE_PANEL_ORIENTATION_270:
				ulOrientation = DRM_MODE_ROTATE_270;
				break;
			case GAMESCOPE_PANEL_ORIENTATION_90:
				ulOrientation = DRM_MODE_ROTATE_90;
				break;
			case GAMESCOPE_PANEL_ORIENTATION_180:
				ulOrientation = DRM_MODE_ROTATE_180;
				break;
			}
			liftoff_layer_set_property( drm->lo_layers[ i ], "rotation", ulOrientation );

			liftoff_layer_set_property( drm->lo_layers[ i ], "CRTC_X", entry.layerState[i].crtcX);
			liftoff_layer_set_property( drm->lo_layers[ i ], "CRTC_Y", entry.layerState[i].crtcY);

			liftoff_layer_set_property( drm->lo_layers[ i ], "CRTC_W", entry.layerState[i].crtcW);
			liftoff_layer_set_property( drm->lo_layers[ i ], "CRTC_H", entry.layerState[i].crtcH);

			if ( frameInfo->layers.get( i ).applyColorMgmt )
			{
				bool bYCbCr = entry.layerState[i].ycbcr;
				/* If the new KMS colorop API is in use,
				 * COLOR_ENCODING and COLOR_RANGE are deprecated
				 */
				if (!g_bSupportsColorPipeline)
				{
					if ( !cv_drm_debug_disable_color_encoding && bYCbCr )
					{
						liftoff_layer_set_property( drm->lo_layers[ i ], "COLOR_ENCODING", entry.layerState[i].colorEncoding );
					}
					else
					{
						liftoff_layer_unset_property( drm->lo_layers[ i ], "COLOR_ENCODING" );
					}

					if ( !cv_drm_debug_disable_color_range && bYCbCr )
					{
						liftoff_layer_set_property( drm->lo_layers[ i ], "COLOR_RANGE",    entry.layerState[i].colorRange );
					}
					else
					{
						liftoff_layer_unset_property( drm->lo_layers[ i ], "COLOR_RANGE" );
					}
				}

				if ( drm_supports_color_mgmt( drm ) )
				{
					amdgpu_transfer_function degamma_tf = colorspace_to_plane_degamma_tf( entry.layerState[i].colorspace );
					amdgpu_transfer_function shaper_tf = colorspace_to_plane_shaper_tf( entry.layerState[i].colorspace );

					if ( bYCbCr )
					{
						// JoshA: Based on the Steam In-Home Streaming Shader,
						// it looks like Y is actually sRGB, not HDTV G2.4
						//
						// Matching BT709 for degamma -> regamma on shaper TF here
						// is identity and works on YUV NV12 planes to preserve this.
						//
						// Doing LINEAR/DEFAULT here introduces banding so... this is the best way.
						// (sRGB DEGAMMA does NOT work on YUV planes!)
						degamma_tf = AMDGPU_TRANSFER_FUNCTION_BT709_INV_OETF;
						shaper_tf = AMDGPU_TRANSFER_FUNCTION_BT709_OETF;
					}

					bool bUseDegamma = !cv_drm_debug_disable_degamma_tf;
					if ( bUseDegamma )
						liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_DEGAMMA_TF", degamma_tf );
					else
						liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_DEGAMMA_TF", 0 );

					bool bUseShaperAnd3DLUT = !cv_drm_debug_disable_shaper_and_3dlut;
					if ( bUseShaperAnd3DLUT )
					{
						liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_SHAPER_LUT", drm->pending.shaperlut_id[ ColorSpaceToEOTFIndex( entry.layerState[i].colorspace ) ]->GetBlobValue() );
						liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_SHAPER_TF", shaper_tf );
						liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_LUT3D", drm->pending.lut3d_id[ ColorSpaceToEOTFIndex( entry.layerState[i].colorspace ) ]->GetBlobValue() );
						// Josh: See shaders/colorimetry.h colorspace_blend_tf if you have questions as to why we start doing sRGB for BLEND_TF despite potentially working in Gamma 2.2 space prior.
					}
					else
					{
						liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_SHAPER_LUT", 0 );
						liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_SHAPER_TF", 0 );
						liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_LUT3D", 0 );
					}
				}
			}
			else
			{
				if ( drm_supports_color_mgmt( drm ) )
				{
					liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_DEGAMMA_TF", AMDGPU_TRANSFER_FUNCTION_DEFAULT );
					liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_SHAPER_LUT", 0 );
					liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_SHAPER_TF", 0 );
					liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_LUT3D", 0 );
					liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_CTM", 0 );
				}
			}

			if ( drm_supports_color_mgmt( drm ) )
			{
				if (!cv_drm_debug_disable_blend_tf && !bSinglePlane)
					liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_BLEND_TF", drm->pending.output_tf );
				else
					liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_BLEND_TF", AMDGPU_TRANSFER_FUNCTION_DEFAULT );

				if (!cv_drm_debug_disable_ctm && frameInfo->layers.get( i ).ctm != nullptr)
					liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_CTM", frameInfo->layers.get( i ).ctm->GetBlobValue() );
				else
					liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_CTM", 0 );
			}
		}
		else
		{
			liftoff_layer_set_property( drm->lo_layers[ i ], "FB_ID", 0 );
			liftoff_layer_set_property( drm->lo_layers[ i ], "IN_FENCE_FD", -1 );

			if (!g_bSupportsColorPipeline)
			{
				liftoff_layer_unset_property( drm->lo_layers[ i ], "COLOR_ENCODING" );
				liftoff_layer_unset_property( drm->lo_layers[ i ], "COLOR_RANGE" );
			}

			liftoff_layer_unset_property( drm->lo_layers[ i ], "pixel blend mode" );

			if ( drm_supports_color_mgmt( drm ) )
			{
				liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_DEGAMMA_TF", AMDGPU_TRANSFER_FUNCTION_DEFAULT );
				liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_SHAPER_LUT", 0 );
				liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_SHAPER_TF", 0 );
				liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_LUT3D", 0 );
				liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_BLEND_TF", AMDGPU_TRANSFER_FUNCTION_DEFAULT );
				liftoff_layer_set_property( drm->lo_layers[ i ], "AMD_PLANE_CTM", 0 );
			}
		}
	}

	struct liftoff_output_apply_options lo_options = {
		.timeout_ns = std::numeric_limits<int64_t>::max()
	};

	int ret = liftoff_output_apply( drm->lo_output, drm->req, drm->flags, &lo_options);

	// The NVIDIA 555 series drivers started advertising DRM_CAP_SYNCOBJ, but do
	// not support IN_FENCE_FD. However, there is no way to hide the IN_FENCE_FD
	// property in a DRM-KMS driver, so the driver returns EPERM when an
	// application sets IN_FENCE_FD. To work around this, the first time a
	// commit fails with -EPERM, try it again with the IN_FENCE_FD property
	// reset to its default value. If this succeeds, disable use of the
	// IN_FENCE_FD property.
	static bool attempted_in_fence_fallback = false;
	if ( ret == -EPERM && !attempted_in_fence_fallback && !cv_drm_debug_disable_in_fence_fd )
	{
		attempted_in_fence_fallback = true;
		for ( int i = 0; i < frameInfo->layers.count(); i++ )
		{
			liftoff_layer_set_property( drm->lo_layers[ i ], "IN_FENCE_FD", -1 );
		}

		ret = liftoff_output_apply( drm->lo_output, drm->req, drm->flags, &lo_options );

		if ( ret == 0 )
		{
			// IN_FENCE_FD isn't actually supported. Avoid it in the future.
			cv_drm_debug_disable_in_fence_fd  = true;
		}
	}

	bool bColorOpsChanged = false;
	if ( ret == 0 && g_bSupportsColorPipeline )
	{
		for ( int i = 0; i < frameInfo->layers.count() && ret == 0; i++ )
		{
			struct liftoff_plane *plane = liftoff_layer_get_plane( drm->lo_layers[ i ] );
			uint32_t plane_id = plane ? liftoff_plane_get_id( plane ) : 0;

			if ( plane_id == 0 )
				continue;

			for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
			{
				if ( pPlane->GetObjectId() != plane_id )
					continue;

				const uint32_t uColorNeed = entry.layerState[i].colorNeed;
				if ( uColorNeed == 0 )
				{
					if ( pPlane->GetProperties().COLOR_PIPELINE )
						pPlane->GetProperties().COLOR_PIPELINE->SetPendingValue( drm->req, 0, true );
					bColorOpsChanged |= drm_property_changed( pPlane->GetProperties().COLOR_PIPELINE );
					break;
				}

				if ( !drm_plane_fits_color_need( pPlane.get(), uColorNeed, entry.layerState[i].coloropFM ) )
				{
					drm_log.debugf( "drm_prepare_liftoff: No color pipeline fits color mgmt needs of plane_id %u", plane_id );
					ret = -EINVAL;
					break;
				}

				gamescope::CDRMColorPipeline *p = pPlane->GetColorPipeline();
				pPlane->GetProperties().COLOR_PIPELINE->SetPendingValue( drm->req, p->uId, true );

				const bool bLuts = ( uColorNeed & k_ColorNeedLuts ) != 0;
				for ( std::unique_ptr<gamescope::CDRMColorOp> &pColorOp : p->ops )
				{
					gamescope::CDRMColorOp *pOp = pColorOp.get();
					if ( ( pOp == p->pFixedMatrix && ( uColorNeed & k_ColorNeedFixedMatrix ) ) ||
					     ( pOp == p->pCTM && ( uColorNeed & ( k_ColorNeedCTM | k_ColorNeedEncodedGain ) ) ) ||
					     ( pOp == p->pBlendCurve && ( uColorNeed & ( k_ColorNeedBlendDecode | k_ColorNeedBlendDecodePQ ) ) ) ||
					     ( pOp == p->pBlendLut && ( uColorNeed & k_ColorNeedBlendDecode ) ) ||
					     ( bLuts && ( pOp == p->pDegammaCurve || pOp == p->pShaperCurve || pOp == p->pShaperLut || pOp == p->pLut3D ) ) )
						continue;

					pOp->GetProperties().BYPASS->SetPendingValue( drm->req, 1, true );
				}

				if ( uColorNeed & k_ColorNeedFixedMatrix )
				{
					p->pFixedMatrix->GetProperties().BYPASS->SetPendingValue( drm->req, 0, true );
					p->pFixedMatrix->GetProperties().FIXED_MATRIX_TYPE->SetPendingValue( drm->req, *p->pFixedMatrix->GetFixedMatrixValue( entry.layerState[i].coloropFM ), true );
				}

				if ( uColorNeed & k_ColorNeedCTM )
				{
					p->pCTM->GetProperties().BYPASS->SetPendingValue( drm->req, 0, true );
					p->pCTM->GetProperties().DATA->SetPendingValue( drm->req, frameInfo->layers.get( i ).ctm->GetBlobValue(), true );
				}
				else if ( uColorNeed & k_ColorNeedEncodedGain )
				{
					p->pCTM->GetProperties().BYPASS->SetPendingValue( drm->req, 0, true );
					p->pCTM->GetProperties().DATA->SetPendingValue( drm->req, drm->pending.encoded_gain_ctm_id[ ColorSpaceToEOTFIndex( entry.layerState[i].colorspace ) ]->GetBlobValue(), true );
				}

				if ( bLuts )
				{
					GamescopeAppTextureColorspace colorspace = entry.layerState[i].colorspace;
					std::optional<gamescope::EDRMColorOpCurve> degamma_tf = colorspace_to_drm_plane_degamma_curve( colorspace );
					std::optional<gamescope::EDRMColorOpCurve> shaper_tf = colorspace_to_drm_plane_shaper_curve( colorspace );

					if ( entry.layerState[i].ycbcr )
					{
						degamma_tf = gamescope::EDRMColorOpCurve::BT2020_Inverse_OETF;
						shaper_tf = gamescope::EDRMColorOpCurve::BT2020_OETF;
					}

					bool bUseDegamma = !cv_drm_debug_disable_degamma_tf;
					drm_set_colorop_curve( drm->req, p->pDegammaCurve, bUseDegamma ? degamma_tf : std::nullopt );

					const gamescope::BackendBlob *pShaperLutBlob = drm->pending.shaperlut_colorop_id[ ColorSpaceToEOTFIndex( colorspace ) ].get();
					const gamescope::BackendBlob *pLut3DBlob = drm->pending.lut3d_colorop_id[ ColorSpaceToEOTFIndex( colorspace ) ].get();

					bool bUseShaperAnd3DLUT = !cv_drm_debug_disable_shaper_and_3dlut && pShaperLutBlob && pLut3DBlob;
					drm_set_colorop_curve( drm->req, p->pShaperCurve, bUseShaperAnd3DLUT ? shaper_tf : std::nullopt );

					if ( bUseShaperAnd3DLUT )
					{
						p->pShaperLut->GetProperties().BYPASS->SetPendingValue( drm->req, 0, true );
						p->pShaperLut->GetProperties().DATA->SetPendingValue( drm->req, pShaperLutBlob->GetBlobValue(), true );

						p->pLut3D->GetProperties().BYPASS->SetPendingValue( drm->req, 0, true );
						p->pLut3D->GetProperties().DATA->SetPendingValue( drm->req, pLut3DBlob->GetBlobValue(), true );
					}
					else
					{
						p->pShaperLut->GetProperties().BYPASS->SetPendingValue( drm->req, 1, true );
						p->pLut3D->GetProperties().BYPASS->SetPendingValue( drm->req, 1, true );
					}
				}

				if ( uColorNeed & ( k_ColorNeedBlendDecode | k_ColorNeedBlendDecodePQ ) )
				{
					std::optional<gamescope::EDRMColorOpCurve> blend_tf = ( uColorNeed & k_ColorNeedBlendDecodePQ )
						? gamescope::EDRMColorOpCurve::PQ_125_EOTF
						: gamescope::EDRMColorOpCurve::SRGB_EOTF;
					if ( p->pBlendCurve )
					{
						drm_set_colorop_curve( drm->req, p->pBlendCurve, !cv_drm_debug_disable_blend_tf ? blend_tf : std::nullopt );
					}
					else
					{
						gamescope::BackendBlob *pDecode = !cv_drm_debug_disable_blend_tf ? drm_get_srgb_eotf_lut( drm, p->pBlendLut->GetSize() ) : nullptr;
						p->pBlendLut->GetProperties().BYPASS->SetPendingValue( drm->req, pDecode ? 0 : 1, true );
						if ( pDecode )
							p->pBlendLut->GetProperties().DATA->SetPendingValue( drm->req, pDecode->GetBlobValue(), true );
					}
				}

				// A modeset resets every pipeline ahead of liftoff's tests, so this one is untested even if unchanged.
				bColorOpsChanged |= needs_modeset || drm_property_changed( pPlane->GetProperties().COLOR_PIPELINE );
				for ( std::unique_ptr<gamescope::CDRMColorOp> &pColorOp : p->ops )
				{
					for ( std::optional<gamescope::CDRMAtomicProperty> &oProperty : pColorOp->GetProperties() )
						bColorOpsChanged |= drm_property_changed( oProperty );
				}

				break;
			}
		}
	}

	if ( ret == 0 )
	{
		// We don't support partial composition yet
		if ( liftoff_output_needs_composition( drm->lo_output ) )
			ret = -EINVAL;
	}

	// liftoff never tested the colorops, and an async flip cannot change them.
	if ( ret == 0 && bColorOpsChanged )
	{
		drm->flags &= ~DRM_MODE_PAGE_FLIP_ASYNC;

		ret = drmModeAtomicCommit( drm->fd, drm->req, ( drm->flags & ~DRM_MODE_PAGE_FLIP_EVENT ) | DRM_MODE_ATOMIC_TEST_ONLY, nullptr );
		if ( ret != 0 )
		{
			drm_log.debugf( "drm_prepare_liftoff: colorop state failed TEST_ONLY: %s", strerror( -ret ) );
			if ( ret == -ERANGE || ret == -ENOSPC )
				ret = -EINVAL;
		}
	}

	// If we aren't modesetting and we got -EINVAL, that means that we
	// probably can't do this layout, so add it to our state cache so we don't
	// try it again.
	if (!needs_modeset)
	{
		if (ret == -EINVAL)
			g_LiftoffStateCache.insert(entry);
	}

	if ( ret == 0 )
		drm_log.debugf( "can drm present %i layers", frameInfo->layers.count() );
	else
		drm_log.debugf( "can NOT drm present %i layers", frameInfo->layers.count() );

	return ret;
}

bool g_bForceAsyncFlips = false;

void drm_rollback( struct drm_t *drm )
{
	drm->pending = drm->current;

	for ( std::unique_ptr< gamescope::CDRMCRTC > &pCRTC : drm->crtcs )
	{
		pCRTC->ForEachProperty( []( std::optional<gamescope::CDRMAtomicProperty> &oProperty )
		{
			if ( oProperty )
				oProperty->Rollback();
		} );
	}

	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		pPlane->ForEachProperty( []( std::optional<gamescope::CDRMAtomicProperty> &oProperty )
		{
			if ( oProperty )
				oProperty->Rollback();
		} );
	}

	for ( auto &iter : drm->connectors )
	{
		gamescope::CDRMConnector *pConnector = &iter.second;
		for ( std::optional<gamescope::CDRMAtomicProperty> &oProperty : pConnector->GetProperties() )
		{
			if ( oProperty )
				oProperty->Rollback();
		}
	}
}

/* Unlinks planes a previous DRM master left on CRTCs that no longer have a mode.
 * liftoff zeroes the CRTC_ID of every plane it isn't using, which drags the dead
 * CRTC into our next flip and gets us "requesting event but off". */
static void drm_unlink_foreign_planes( struct drm_t *drm )
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	bool bAnyForeign = false;

	const uint32_t uOurCRTCId = drm->pCRTC ? drm->pCRTC->GetObjectId() : 0;
	for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
	{
		// Leased planes belong to the lessee.
		if ( drm_is_object_leased( pPlane->GetObjectId() ) )
			continue;

		// Ask the kernel, liftoff moves planes behind our property cache.
		drmModePlane *pKernelPlane = drmModeGetPlane( drm->fd, pPlane->GetObjectId() );
		if ( !pKernelPlane )
			continue;

		const uint32_t uCRTCId = pKernelPlane->crtc_id;
		drmModeFreePlane( pKernelPlane );

		if ( uCRTCId == 0 || uCRTCId == uOurCRTCId || drm_is_object_leased( uCRTCId ) )
			continue;

		// A CRTC that still has a mode is either disabled by the modeset below, or
		// would have amdgpu reject us for taking its primary plane away.
		drmModeCrtc *pKernelCRTC = drmModeGetCrtc( drm->fd, uCRTCId );
		const bool bHasMode = !pKernelCRTC || pKernelCRTC->mode_valid;
		drmModeFreeCrtc( pKernelCRTC );

		if ( bHasMode )
			continue;

		drm_log.debugf( "Unlinking plane %u left on foreign CRTC %u", pPlane->GetObjectId(), uCRTCId );

		bAnyForeign = true;
		pPlane->GetProperties().FB_ID->SetPendingValue( req, 0, true );
		pPlane->GetProperties().CRTC_ID->SetPendingValue( req, 0, true );
	}

	if ( bAnyForeign )
	{
		int ret = drmModeAtomicCommit( drm->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr );
		// -EACCES just means we're VT-switched away, our caller handles that.
		if ( ret != 0 && ret != -EACCES )
			drm_log.errorf_errno( "drm_unlink_foreign_planes: commit failed" );
	}

	drmModeAtomicFree( req );
}

// With no shaper stage, the post-blend 3D LUT carries the transform only for one EOTF with an identity shaper.
static gamescope::BackendBlob *drm_get_crtc_lut3d( struct drm_t *drm, const struct FrameInfo_t *frameInfo )
{
	if ( !drm->pCRTC->GetColorPipeline() || !drm->pCRTC->GetColorPipeline()->pLut3D ||
	     !frameInfo->applyOutputColorMgmt || g_bForceDisableColorMgmt || cv_drm_debug_disable_shaper_and_3dlut )
		return nullptr;

	std::optional<uint32_t> oEOTF;
	for ( int i = 0; i < frameInfo->layers.count(); i++ )
	{
		const FrameInfo_t::Layer_t &layer = frameInfo->layers.get( i );
		// The cursor goes through the LUT with the frame, it would otherwise turn the transform off whenever it shows.
		if ( layer.zpos == g_zposCursor )
			continue;
		const uint32_t uEOTF = ColorSpaceToEOTFIndex( layer.isYcbcr() ? GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB : layer.colorspace );
		if ( !layer.applyColorMgmt || layer.ctm != nullptr || ( oEOTF && *oEOTF != uEOTF ) )
			return nullptr;
		oEOTF = uEOTF;
	}

	if ( !oEOTF || !g_ColorMgmtLuts[ *oEOTF ].bShaperIdentity )
		return nullptr;

	return drm->pending.lut3d_colorop_id[ *oEOTF ].get();
}

// Whether a composite can stop at blending and leave the rest to the CRTC LUTs, as scanout does.
static bool drm_composite_uses_crtc_luts( struct drm_t *drm, const struct FrameInfo_t *frameInfo )
{
	// Slider drags force composition so that each step doesn't reload the 3D LUT through KMS.
	if ( !drm_get_crtc_regamma_lut( drm ) || !frameInfo->applyOutputColorMgmt || frameInfo->outputEncodingEOTF == EOTF_PQ || g_bColorSliderInUse )
		return false;

	// The composite is 8-bit, which would drop precision from wider layers.
	for ( int i = 0; i < frameInfo->layers.count(); i++ )
	{
		const FrameInfo_t::Layer_t &layer = frameInfo->layers.get( i );
		if ( !layer.tex )
			return false;
		switch ( layer.tex->drmFormat() )
		{
			case DRM_FORMAT_XRGB8888:
			case DRM_FORMAT_ARGB8888:
			case DRM_FORMAT_XBGR8888:
			case DRM_FORMAT_ABGR8888:
			case DRM_FORMAT_RGB565:
				break;
			default:
				return false;
		}
	}

	return drm_get_crtc_lut3d( drm, frameInfo ) ||
		std::none_of( std::begin( frameInfo->lut3D ), std::end( frameInfo->lut3D ), []( const auto &pLut ) { return pLut != nullptr; } );
}

/* Prepares an atomic commit for the provided scene-graph. Returns 0 on success,
 * negative errno on failure or if the scene-graph can't be presented directly. */
int drm_prepare( struct drm_t *drm, bool async, const struct FrameInfo_t *frameInfo )
{
	if ( !drm->pConnector )
		return -EACCES;

	drm_update_color_mgmt(drm);

	const bool bIsVRRCapable = drm->pConnector && drm->pConnector->GetProperties().vrr_capable && !!drm->pConnector->GetProperties().vrr_capable->GetCurrentValue();
	const bool bHasVRREnable = drm->pCRTC && drm->pCRTC->GetProperties().VRR_ENABLED;

	const bool bVRREnabled = bIsVRRCapable && bHasVRREnable && frameInfo->allowVRR;
	if ( bIsVRRCapable )
	{
		if ( bVRREnabled != !!drm->pCRTC->GetProperties().VRR_ENABLED->GetCurrentValue() )
			drm->needs_modeset = true;
	}

	drm_colorspace uColorimetry = DRM_MODE_COLORIMETRY_DEFAULT;

	const bool bWantsHDR10 = g_bOutputHDREnabled && frameInfo->outputEncodingEOTF == EOTF_PQ;
	gamescope::BackendBlob *pHDRMetadata = nullptr;
	if ( drm->pConnector && drm->pConnector->SupportsHDR10() )
	{
		if ( bWantsHDR10 )
		{
			pHDRMetadata = drm->pConnector->GetHDRInfo().pDefaultMetadataBlob.get();

			wlserver_vk_swapchain_feedback* pFeedback = steamcompmgr_get_base_layer_swapchain_feedback();
			if ( pFeedback && pFeedback->hdr_metadata_blob != nullptr )
				pHDRMetadata = pFeedback->hdr_metadata_blob.get();
			uColorimetry = DRM_MODE_COLORIMETRY_BT2020_RGB;
		}
		else
		{
			pHDRMetadata = drm->sdr_static_metadata.get();
			uColorimetry = DRM_MODE_COLORIMETRY_DEFAULT;
		}

		if ( uColorimetry != drm->pConnector->GetProperties().Colorspace->GetCurrentValue() )
			drm->needs_modeset = true;
	}

	drm->m_FbIdsInRequest.clear();

	bool needs_modeset = drm->needs_modeset.exchange(false);

	assert( drm->req == nullptr );
	drm->req = drmModeAtomicAlloc();

	// LUT pipelines re-encode a little differently from the bare 3D LUT, so one plane takes the same path as several.
	bool bSinglePlane = frameInfo->layers.count() < 2 && cv_drm_single_plane_optimizations && !drm_get_crtc_regamma_lut( drm );

	if ( drm_supports_color_mgmt( &g_DRM ) && frameInfo->applyOutputColorMgmt )
	{
		if ( !cv_drm_debug_disable_output_tf && !bSinglePlane )
		{
			drm->pending.output_tf = g_bOutputHDREnabled
				? AMDGPU_TRANSFER_FUNCTION_PQ_EOTF
				: AMDGPU_TRANSFER_FUNCTION_SRGB_EOTF;
		}
		else
		{
			drm->pending.output_tf = AMDGPU_TRANSFER_FUNCTION_DEFAULT;
		}
	}
	else if ( ( drm_supports_color_pipeline( drm ) || drm_get_crtc_regamma_lut( drm ) ) && frameInfo->applyOutputColorMgmt &&
	          !cv_drm_debug_disable_output_tf && !bSinglePlane )
	{
		const amdgpu_transfer_function tf = frameInfo->outputEncodingEOTF == EOTF_PQ
			? AMDGPU_TRANSFER_FUNCTION_PQ_EOTF
			: AMDGPU_TRANSFER_FUNCTION_SRGB_EOTF;

		drm->pending.output_tf = drm_can_regamma( drm, tf ) ? tf : AMDGPU_TRANSFER_FUNCTION_DEFAULT;
	}
	else
	{
		drm->pending.output_tf = AMDGPU_TRANSFER_FUNCTION_DEFAULT;
	}

	uint32_t flags = DRM_MODE_ATOMIC_NONBLOCK;

	// We do internal refcounting with these events

	bool bSleep = false;
	if ( drm->pConnector )
	{
		bSleep = cv_drm_sleep_screens[ drm->pConnector->GetScreenType() ];

		bool bCurrentlyAsleep = drm->pConnector->GetProperties().CRTC_ID->GetCurrentValue() == 0;

		if ( bCurrentlyAsleep != bSleep )
			needs_modeset = true;

		// Make screen sleep commits synchronous so we can easily wait for them
		if ( bSleep && bCurrentlyAsleep != bSleep )
			flags &= ~DRM_MODE_ATOMIC_NONBLOCK;
	}

	if ( !bSleep )
	{
		if ( drm->pCRTC != nullptr )
			flags |= DRM_MODE_PAGE_FLIP_EVENT;

		if ( async || g_bForceAsyncFlips )
			flags |= DRM_MODE_PAGE_FLIP_ASYNC;
	}

	bool bForceInRequest = needs_modeset;

	if ( needs_modeset )
	{
		flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;

		drm_unlink_foreign_planes( drm );

		// Disable all connectors and CRTCs

		for ( auto &iter : drm->connectors )
		{
			gamescope::CDRMConnector *pConnector = &iter.second;
			if ( pConnector->GetProperties().CRTC_ID->GetCurrentValue() == 0 )
				continue;

			// Leased connectors belong to the lessee.
			if ( drm_is_object_leased( pConnector->GetObjectId() ) )
				continue;

			pConnector->GetProperties().CRTC_ID->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pConnector->GetProperties().Colorspace )
				pConnector->GetProperties().Colorspace->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pConnector->GetProperties().HDR_OUTPUT_METADATA )
				pConnector->GetProperties().HDR_OUTPUT_METADATA->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pConnector->GetProperties().content_type )
				pConnector->GetProperties().content_type->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pConnector->GetProperties().Broadcast_RGB )
				pConnector->GetProperties().Broadcast_RGB->SetPendingValue( drm->req, 0, bForceInRequest );
		}

		for ( std::unique_ptr< gamescope::CDRMCRTC > &pCRTC : drm->crtcs )
		{
			// We can't disable a CRTC if it's already disabled, or else the
			// kernel will error out with "requesting event but off".
			if ( pCRTC->GetProperties().ACTIVE->GetCurrentValue() == 0 )
				continue;

			if ( drm_is_object_leased( pCRTC->GetObjectId() ) )
				continue;

			pCRTC->GetProperties().ACTIVE->SetPendingValue( drm->req, 0, bForceInRequest );
			pCRTC->GetProperties().MODE_ID->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pCRTC->GetProperties().GAMMA_LUT )
				pCRTC->GetProperties().GAMMA_LUT->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pCRTC->GetProperties().DEGAMMA_LUT )
				pCRTC->GetProperties().DEGAMMA_LUT->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pCRTC->GetProperties().CTM )
				pCRTC->GetProperties().CTM->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pCRTC->GetProperties().VRR_ENABLED )
				pCRTC->GetProperties().VRR_ENABLED->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pCRTC->GetProperties().OUT_FENCE_PTR )
				pCRTC->GetProperties().OUT_FENCE_PTR->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pCRTC->GetProperties().AMD_CRTC_REGAMMA_TF )
				pCRTC->GetProperties().AMD_CRTC_REGAMMA_TF->SetPendingValue( drm->req, 0, bForceInRequest );

			if ( pCRTC->GetProperties().COLOR_PIPELINE )
				pCRTC->GetProperties().COLOR_PIPELINE->SetPendingValue( drm->req, 0, bForceInRequest );
		}

		if ( drm->pConnector && !bSleep )
		{
			// Always set our CRTC_ID for the modeset, especially
			// as we zero-ed it above.
			drm->pConnector->GetProperties().CRTC_ID->SetPendingValue( drm->req, drm->pCRTC->GetObjectId(), bForceInRequest );

			if ( drm->pConnector->GetProperties().Colorspace )
				drm->pConnector->GetProperties().Colorspace->SetPendingValue( drm->req, uColorimetry, bForceInRequest );
		}

		if ( drm->pCRTC && !bSleep )
		{
			drm->pCRTC->GetProperties().ACTIVE->SetPendingValue( drm->req, 1u, true );
			drm->pCRTC->GetProperties().MODE_ID->SetPendingValue( drm->req, drm->pending.mode_id ? drm->pending.mode_id->GetBlobValue() : 0lu, true );

			// Clear color properties inherited from a previous DRM master (i.e. KDE's
			// night light).
			if ( drm->pCRTC->GetProperties().GAMMA_LUT )
				drm->pCRTC->GetProperties().GAMMA_LUT->SetPendingValue( drm->req, 0, true );

			if ( drm->pCRTC->GetProperties().DEGAMMA_LUT )
				drm->pCRTC->GetProperties().DEGAMMA_LUT->SetPendingValue( drm->req, 0, true );

			if ( drm->pCRTC->GetProperties().CTM )
				drm->pCRTC->GetProperties().CTM->SetPendingValue( drm->req, 0, true );

			for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
			{
				if ( pPlane->GetProperties().COLOR_PIPELINE )
					pPlane->GetProperties().COLOR_PIPELINE->SetPendingValue( drm->req, 0, true );
			}

			if ( drm->pCRTC->GetProperties().VRR_ENABLED )
				drm->pCRTC->GetProperties().VRR_ENABLED->SetPendingValue( drm->req, bVRREnabled, true );
		}
	}

	if ( drm->pConnector && !bSleep )
	{
		if ( drm->pConnector->GetProperties().HDR_OUTPUT_METADATA )
			drm->pConnector->GetProperties().HDR_OUTPUT_METADATA->SetPendingValue( drm->req, pHDRMetadata ? pHDRMetadata->GetBlobValue() : 0lu, bForceInRequest );

		if ( drm->pConnector->GetProperties().content_type )
			drm->pConnector->GetProperties().content_type->SetPendingValue( drm->req, DRM_MODE_CONTENT_TYPE_GAME, bForceInRequest );

		GamescopeBroadcastRGBMode_t eBroadcastRGB = drm->pConnector->GetScreenType() == gamescope::GAMESCOPE_SCREEN_TYPE_EXTERNAL
			? s_ExternalBroadcastRGBMode
			: GAMESCOPE_BROADCAST_RGB_MODE_AUTOMATIC;

		if ( drm->pConnector->GetProperties().Broadcast_RGB )
			drm->pConnector->GetProperties().Broadcast_RGB->SetPendingValue( drm->req, eBroadcastRGB, bForceInRequest );
	}

	if ( drm->pCRTC && !bSleep )
	{
		if ( drm->pCRTC->GetProperties().AMD_CRTC_REGAMMA_TF )
		{
			if ( !cv_drm_debug_disable_regamma_tf )
				drm->pCRTC->GetProperties().AMD_CRTC_REGAMMA_TF->SetPendingValue( drm->req, inverse_tf( drm->pending.output_tf ), bForceInRequest );
			else
				drm->pCRTC->GetProperties().AMD_CRTC_REGAMMA_TF->SetPendingValue( drm->req, AMDGPU_TRANSFER_FUNCTION_DEFAULT, bForceInRequest );
		}

		if ( g_bSupportsColorPipeline && drm->pCRTC->GetProperties().GAMMA_LUT )
		{
			gamescope::BackendBlob *pGammaLut = nullptr;
			if ( drm->pending.output_tf == AMDGPU_TRANSFER_FUNCTION_SRGB_EOTF && !cv_drm_debug_disable_regamma_tf )
				pGammaLut = drm_get_srgb_gamma_lut( drm, drm_get_gamma_lut_size( drm ) );

			drm->pCRTC->GetProperties().GAMMA_LUT->SetPendingValue( drm->req, pGammaLut ? pGammaLut->GetBlobValue() : 0lu, bForceInRequest );
		}

		if ( drm->pCRTC->GetProperties().COLOR_PIPELINE )
		{
			gamescope::CDRMColorPipeline *p = drm->pCRTC->GetColorPipeline();
			gamescope::BackendBlob *pLut3D = drm_get_crtc_lut3d( drm, frameInfo );

			std::optional<gamescope::EDRMColorOpCurve> oRegamma;
			if ( p && p->pRegammaCurve && !cv_drm_debug_disable_regamma_tf )
				oRegamma = drm_output_tf_to_regamma_curve( drm->pending.output_tf );

			gamescope::CDRMColorOp *pActive = pLut3D ? p->pLut3D : ( oRegamma ? p->pRegammaCurve : nullptr );
			const bool bRegammaLut = p && p->pRegammaLut && !cv_drm_debug_disable_regamma_tf &&
				drm->pending.output_tf == AMDGPU_TRANSFER_FUNCTION_SRGB_EOTF && drm_build_regamma_luts( drm, p );

			drm->pCRTC->GetProperties().COLOR_PIPELINE->SetPendingValue( drm->req, pActive || bRegammaLut ? p->uId : 0lu, true );
			if ( pActive || bRegammaLut )
			{
				for ( std::unique_ptr<gamescope::CDRMColorOp> &pColorOp : p->ops )
				{
					const bool bOn = pColorOp.get() == pActive ||
						( bRegammaLut && ( pColorOp.get() == p->pRegammaLut || ( pColorOp.get() == p->pRegammaFixLut && drm->regamma_fix_lut ) ) );
					pColorOp->GetProperties().BYPASS->SetPendingValue( drm->req, bOn ? 0 : 1, true );
				}

				if ( pLut3D )
					p->pLut3D->GetProperties().DATA->SetPendingValue( drm->req, pLut3D->GetBlobValue(), true );
				else if ( oRegamma )
					drm_set_colorop_curve( drm->req, p->pRegammaCurve, oRegamma );

				if ( bRegammaLut )
				{
					p->pRegammaLut->GetProperties().DATA->SetPendingValue( drm->req, drm->regamma_lut->GetBlobValue(), true );
					if ( drm->regamma_fix_lut )
						p->pRegammaFixLut->GetProperties().DATA->SetPendingValue( drm->req, drm->regamma_fix_lut->GetBlobValue(), true );
				}
			}
		}
	}

	// libliftoff tests with these flags, and an async flip cannot change a CRTC property.
	bool bCRTCChanged = false;
	if ( g_bSupportsColorPipeline && drm->pCRTC )
		drm->pCRTC->ForEachProperty( [ &bCRTCChanged ]( std::optional<gamescope::CDRMAtomicProperty> &oProperty ){ bCRTCChanged |= drm_property_changed( oProperty ); } );
	if ( bCRTCChanged )
		flags &= ~DRM_MODE_PAGE_FLIP_ASYNC;

	drm->flags = flags;

	int ret;
	if ( drm->pCRTC == nullptr || bSleep ) {
		ret = 0;
	} else if ( drm->bUseLiftoff ) {
		ret = drm_prepare_liftoff( drm, frameInfo, needs_modeset );
	} else {
		ret = 0;
	}

	if ( ret != 0 ) {
		drm_rollback( drm );

		drmModeAtomicFree( drm->req );
		drm->req = nullptr;

		drm->m_FbIdsInRequest.clear();

		if ( needs_modeset )
			drm->needs_modeset = true;
	}

	return ret;
}

bool drm_poll_state( struct drm_t *drm )
{
	int out_of_date = drm->out_of_date.exchange(false);
	if ( !out_of_date )
		return false;

	refresh_state( drm );

	setup_best_connector(drm, out_of_date >= 2, false);

	return true;
}

static bool drm_set_crtc( struct drm_t *drm, gamescope::CDRMCRTC *pCRTC )
{
	drm->pCRTC = pCRTC;
	drm->needs_modeset = true;

	drm->pPrimaryPlane = find_primary_plane( drm );
	if ( drm->pPrimaryPlane == nullptr ) {
		drm_log.errorf("could not find a suitable primary plane");
		return false;
	}

	struct liftoff_output *lo_output = liftoff_output_create( drm->lo_device, pCRTC->GetObjectId() );
	if ( lo_output == nullptr )
		return false;

	for ( int i = 0; i < k_nMaxLayers; i++ )
	{
		liftoff_layer_destroy( drm->lo_layers[ i ] );
		drm->lo_layers[ i ] = liftoff_layer_create( lo_output );
		if ( drm->lo_layers[ i ] == nullptr )
			return false;
	}

	liftoff_output_destroy( drm->lo_output );
	drm->lo_output = lo_output;

	return true;
}

bool drm_set_connector( struct drm_t *drm, gamescope::CDRMConnector *conn )
{
	drm_log.infof("selecting connector %s", conn->GetName());

	gamescope::CDRMCRTC *pCRTC = find_crtc_for_connector(drm, conn);
	if (pCRTC == nullptr)
	{
		drm_log.errorf("no CRTC found!");
		return false;
	}

	if (!drm_set_crtc(drm, pCRTC)) {
		return false;
	}

	// If we are changing connector, zero out the current and pending mode IDs.
	// So we don't try to use one mode from the old connector on the new one if we roll back.
	drm->pending.mode_id = nullptr;
	drm->current.mode_id = nullptr;

	drm->pConnector = conn;
	drm->needs_modeset = true;

	return true;
}

static void drm_unset_connector( struct drm_t *drm )
{
	drm->pCRTC = nullptr;
	drm->pPrimaryPlane = nullptr;

	for ( int i = 0; i < k_nMaxLayers; i++ )
	{
		liftoff_layer_destroy( drm->lo_layers[ i ] );
		drm->lo_layers[ i ] = nullptr;
	}

	liftoff_output_destroy(drm->lo_output);
	drm->lo_output = nullptr;

	drm->pConnector = nullptr;
	drm->needs_modeset = true;
}

bool drm_get_vrr_in_use(struct drm_t *drm)
{
	if ( !drm->pCRTC || !drm->pCRTC->GetProperties().VRR_ENABLED )
		return false;

	return !!drm->pCRTC->GetProperties().VRR_ENABLED->GetCurrentValue();
}

gamescope::GamescopeScreenType drm_get_screen_type(struct drm_t *drm)
{
	if ( !drm->pConnector )
		return gamescope::GAMESCOPE_SCREEN_TYPE_INTERNAL;

	return drm->pConnector->GetScreenType();
}

template <size_t N>
static std::array<uint32_t, N> lut_convert_16bit_to_32bit( const uint16_t (&lut)[N] )
{
	std::array<uint32_t, N> out;
	for ( size_t i = 0; i < N; i++ )
		out[i] = (uint32_t)lut[i] * 0x10001u;
	return out;
}

bool drm_update_color_mgmt(struct drm_t *drm)
{
	if ( !drm_supports_color_mgmt( drm ) && !g_bSupportsColorPipeline )
		return true;

	if ( g_ColorMgmt.serial == drm->current.color_mgmt_serial )
		return true;

	drm->pending.color_mgmt_serial = g_ColorMgmt.serial;

	for ( uint32_t i = 0; i < EOTF_Count; i++ )
	{
		drm->pending.shaperlut_id[ i ] = 0;
		drm->pending.lut3d_id[ i ] = 0;
		drm->pending.shaperlut_colorop_id[ i ] = 0;
		drm->pending.lut3d_colorop_id[ i ] = 0;
		drm->pending.encoded_gain_ctm_id[ i ] = 0;
	}

	for ( uint32_t i = 0; i < EOTF_Count; i++ )
	{
		if ( !g_ColorMgmtLuts[i].HasLuts() )
			continue;

		if ( drm_supports_color_mgmt( drm ) )
		{
			drm->pending.shaperlut_id[ i ] = GetBackend()->CreateBackendBlob( g_ColorMgmtLuts[i].lut1d );
			drm->pending.lut3d_id[ i ] = GetBackend()->CreateBackendBlob( g_ColorMgmtLuts[i].lut3d );
		}

		if ( drm_supports_color_pipeline( drm ) )
			drm->pending.shaperlut_colorop_id[ i ] = GetBackend()->CreateBackendBlob( lut_convert_16bit_to_32bit( g_ColorMgmtLuts[i].lut1d ) );

		if ( drm_supports_color_pipeline( drm ) || g_bSupportsCRTCColorPipeline )
			drm->pending.lut3d_colorop_id[ i ] = GetBackend()->CreateBackendBlob( lut_convert_16bit_to_32bit( g_ColorMgmtLuts[i].lut3d ) );

		if ( !drm_supports_color_pipeline( drm ) && g_bSupportsColorPipeline && g_ColorMgmtLuts[i].vScanoutGain != glm::vec3( 1.0f ) )
		{
			glm::vec3 vGain = g_ColorMgmtLuts[i].vScanoutGain;
			for ( int c = 0; c < 3; c++ )
			{
				// i915's 9-bit coefficient mantissa tops out at 511/512, so send unity instead.
				if ( vGain[c] >= 1.0f - 1.0f / 1024.0f )
					vGain[c] = 1.0f;
			}
			glm::mat3x4 ctm
			{
				vGain.x, 0,       0,       0,
				0,       vGain.y, 0,       0,
				0,       0,       vGain.z, 0,
			};
			drm->pending.encoded_gain_ctm_id[ i ] = GetBackend()->CreateBackendBlob( ctm );
		}
	}

	return true;
}

int g_nDynamicRefreshHz = 0;

static void drm_unset_mode( struct drm_t *drm, bool force )
{
	drm->pending.mode_id = 0;
	drm->needs_modeset = true;

	const bool bPreferredSize = drm->preferred_width != 0 || drm->preferred_height != 0;
	const bool bPreferredRefresh = drm->preferred_refresh != 0;

	// Forced on a cold start, a mode pick while headless and a session resume.
	saved_mode mode_info{};
	const bool bLastMode = ( !bPreferredSize || !bPreferredRefresh ) && force && get_last_display_mode( mode_info );

	// An explicit -W/-H or -r wins for its part, else a display that went away mid-session keeps its mode.
	if ( bPreferredSize )
	{
		g_nOutputWidth = drm->preferred_width;
		g_nOutputHeight = drm->preferred_height;
	}
	else if ( bLastMode )
	{
		g_nOutputWidth = mode_info.width;
		g_nOutputHeight = mode_info.height;
	}

	if ( bPreferredRefresh )
		g_nOutputRefresh = drm->preferred_refresh;
	else if ( bLastMode )
		g_nOutputRefresh = gamescope::ConvertHztomHz( mode_info.refresh );

	if (g_nOutputHeight == 0)
		g_nOutputHeight = 720;
	if (g_nOutputWidth == 0)
		g_nOutputWidth = g_nOutputHeight * 16 / 9;
	if (g_nOutputRefresh == 0)
		g_nOutputRefresh = gamescope::ConvertHztomHz( 60 );
	g_nDynamicRefreshHz = 0;

	g_bRotated = false;
	g_uOutputRotation = 0;
}

// Bitmask of DRM_MODE_ROTATE_* the plane can do at scanout (just ROTATE_0 if it can't rotate).
static uint64_t drm_plane_supported_rotations( struct drm_t *drm, gamescope::CDRMPlane *pPlane )
{
	if ( !pPlane->GetProperties().rotation )
		return DRM_MODE_ROTATE_0;

	drmModePropertyRes *pProp = drmModeGetProperty( drm->fd, pPlane->GetProperties().rotation->GetPropertyId() );
	if ( !pProp )
		return DRM_MODE_ROTATE_0;
	defer( drmModeFreeProperty( pProp ) );

	if ( !( pProp->flags & DRM_MODE_PROP_BITMASK ) )
		return DRM_MODE_ROTATE_0;

	uint64_t ulSupported = 0;
	for ( int i = 0; i < pProp->count_enums; i++ )
		if ( pProp->enums[i].value < 64 )
			ulSupported |= 1ull << pProp->enums[i].value;

	return ulSupported;
}

bool drm_set_mode( struct drm_t *drm, const drmModeModeInfo *mode )
{
	if (!drm->pConnector || !drm->pConnector->GetModeConnector())
		return false;

	drm_log.infof("selecting mode %dx%d@%uHz", mode->hdisplay, mode->vdisplay, mode->vrefresh);

	drm->pending.mode_id = GetBackend()->CreateBackendBlob( *mode );
	drm->needs_modeset = true;

	g_nOutputRefresh = gamescope::GetModeRefresh( mode );
	g_nDynamicRefreshHz = 0;

	update_drm_effective_orientations(drm, mode);

	// 90/270 transpose the output (g_bRotated); 180 flips in place.
	uint32_t uStep = 0;
	uint64_t ulNeeded = 0;
	switch ( drm->pConnector->GetCurrentOrientation() )
	{
	default:
	case GAMESCOPE_PANEL_ORIENTATION_0:
		g_bRotated = false;
		g_nOutputWidth = mode->hdisplay;
		g_nOutputHeight = mode->vdisplay;
		break;
	case GAMESCOPE_PANEL_ORIENTATION_180:
		g_bRotated = false;
		g_nOutputWidth = mode->hdisplay;
		g_nOutputHeight = mode->vdisplay;
		uStep = 2u;
		ulNeeded = DRM_MODE_ROTATE_180;
		break;
	case GAMESCOPE_PANEL_ORIENTATION_90:
		g_bRotated = true;
		g_nOutputWidth = mode->vdisplay;
		g_nOutputHeight = mode->hdisplay;
		uStep = 1u;
		ulNeeded = DRM_MODE_ROTATE_90;
		break;
	case GAMESCOPE_PANEL_ORIENTATION_270:
		g_bRotated = true;
		g_nOutputWidth = mode->vdisplay;
		g_nOutputHeight = mode->hdisplay;
		uStep = 3u;
		ulNeeded = DRM_MODE_ROTATE_270;
		break;
	}

	// Rotate in the compositor when the scanout plane can't do the panel's orientation.
	g_uOutputRotation = 0;
	if ( uStep )
	{
		const bool bScanoutCanRotate = drm->pPrimaryPlane && ( drm_plane_supported_rotations( drm, drm->pPrimaryPlane ) & ulNeeded );
		if ( g_bForceCompositionRotation || !bScanoutCanRotate )
			g_uOutputRotation = uStep;
	}

	return true;
}

bool drm_set_refresh( struct drm_t *drm, int refresh )
{
	int width = g_nOutputWidth;
	int height = g_nOutputHeight;

	if ( g_bRotated ) {
		int tmp = width;
		width = height;
		height = tmp;
	}
	if (!drm->pConnector || !drm->pConnector->GetModeConnector())
		return false;

	drmModeConnector *connector = drm->pConnector->GetModeConnector();
	const drmModeModeInfo *existing_mode = find_mode(connector, width, height, refresh);
	drmModeModeInfo mode = {0};
	if ( existing_mode )
	{
		mode = *existing_mode;
	}
	else
	{
		if ( g_DRM.pConnector && g_DRM.pConnector->GetModeGenerator() )
		{
			const drmModeModeInfo *preferred_mode = find_mode(connector, 0, 0, 0);
			mode = g_DRM.pConnector->GetModeGenerator()( preferred_mode, refresh );
		}
		else
		{
			/* TODO: check refresh is within the EDID limits */
			switch ( g_eGamescopeModeGeneration )
			{
			case gamescope::GAMESCOPE_MODE_GENERATE_CVT:
				generate_cvt_mode( &mode, width, height, refresh, true, false );
				break;
			case gamescope::GAMESCOPE_MODE_GENERATE_FIXED:
				{
					const drmModeModeInfo *preferred_mode = find_mode(connector, 0, 0, 0);
					generate_fixed_mode( &mode, preferred_mode, refresh );
					break;
				}
			}
		}
	}

	mode.type = DRM_MODE_TYPE_USERDEF;

	bool bSuccess = drm_set_mode(drm, &mode);
	if ( !bSuccess )
		return false;

	g_nDynamicRefreshHz = refresh;

	return true;
}

bool drm_set_resolution( struct drm_t *drm, int width, int height )
{
	if (!drm->pConnector || !drm->pConnector->GetModeConnector())
		return false;

	drmModeConnector *connector = drm->pConnector->GetModeConnector();
	const drmModeModeInfo *mode = find_mode(connector, width, height, 0);
	if ( !mode )
	{
		return false;
	}

	return drm_set_mode(drm, mode);
}

bool drm_get_vrr_capable(struct drm_t *drm)
{
	if ( drm->pConnector )
		return drm->pConnector->SupportsVRR();

	return false;
}

bool drm_supports_hdr( struct drm_t *drm, uint16_t *maxCLL, uint16_t *maxFALL )
{
	if ( drm->pConnector && drm->pConnector->SupportsHDR() )
	{
		if ( maxCLL )
			*maxCLL = drm->pConnector->GetHDRInfo().uMaxContentLightLevel;
		if ( maxFALL )
			*maxFALL = drm->pConnector->GetHDRInfo().uMaxFrameAverageLuminance;
		return true;
	}

	return false;
}

const char *drm_get_connector_name(struct drm_t *drm)
{
	if ( !drm->pConnector )
		return nullptr;

	return drm->pConnector->GetName();
}

const char *drm_get_device_name(struct drm_t *drm)
{
	return drm->device_name;
}

std::pair<uint32_t, uint32_t> drm_get_connector_identifier(struct drm_t *drm)
{
	if ( !drm->pConnector )
		return { 0u, 0u };

	return std::make_pair(drm->pConnector->GetModeConnector()->connector_type, drm->pConnector->GetModeConnector()->connector_type_id);
}

bool drm_supports_color_mgmt(struct drm_t *drm)
{
	if ( g_bForceDisableColorMgmt )
		return false;

	if ( g_bSupportsColorPipeline )
		return false;

	if ( !drm->pPrimaryPlane )
		return false;

	return drm->pPrimaryPlane->GetProperties().AMD_PLANE_CTM.has_value() && drm->pPrimaryPlane->GetProperties().AMD_PLANE_BLEND_TF.has_value();
}

bool drm_supports_color_pipeline(struct drm_t *drm)
{
	if ( g_bForceDisableColorMgmt )
		return false;

	if ( !g_bSupportsColorPipeline )
		return false;

	if ( !drm->pPrimaryPlane )
		return false;

	gamescope::CDRMColorPipeline *pPipeline = drm->pPrimaryPlane->GetColorPipeline();
	return pPipeline && pPipeline->bFull;
}

std::span<const uint32_t> drm_get_valid_refresh_rates( struct drm_t *drm )
{
	if ( drm && drm->pConnector )
		return drm->pConnector->GetValidDynamicRefreshRates();

	return std::span<const uint32_t>{};
}

namespace gamescope
{
	class CDRMBackend;

	class CDRMBackend final : public CBaseBackend
	{
	public:
		CDRMBackend()
		{
		}

		virtual ~CDRMBackend()
		{
			if ( g_DRM.fd != -1 )
				finish_drm( &g_DRM );
		}

		virtual bool Init() override
		{
			if ( !vulkan_init( vulkan_get_instance(), VK_NULL_HANDLE ) )
			{
				fprintf( stderr, "Failed to initialize Vulkan\n" );
				return false;
			}

			if ( !wlsession_init() )
			{
				fprintf( stderr, "Failed to initialize Wayland session\n" );
				return false;
			}

			return init_drm( &g_DRM, g_nPreferredOutputWidth, g_nPreferredOutputHeight, g_nNestedRefresh );
		}

		virtual bool PostInit() override
		{
			if ( g_DRM.pConnector )
			{
				WritePatchedEdid( g_DRM.pConnector->GetRawEDID(), g_DRM.pConnector->GetHDRInfo(), g_bRotated );
				WriteModeListFile( g_DRM.pConnector->GetModes() );
			}

			// The available connectors are published on the next PollState.
			wlserver_lock();
			gamescope::DrmLease::ServerInit( wlserver.display );
			wlserver_unlock();

			return true;
		}

        virtual std::span<const char *const> GetInstanceExtensions() const override
		{
			return std::span<const char *const>{};
		}
        virtual std::span<const char *const> GetDeviceExtensions( VkPhysicalDevice pVkPhysicalDevice ) const override
		{
			return std::span<const char *const>{};
		}
        virtual VkImageLayout GetPresentLayout() const override
		{
			// Does not matter, as this has a queue family transition
			// to VK_QUEUE_FAMILY_FOREIGN_EXT queue,
			// thus: newLayout is ignored.
			return VK_IMAGE_LAYOUT_GENERAL;
		}
        virtual void GetPreferredOutputFormat( uint32_t *pPrimaryPlaneFormat, uint32_t *pOverlayPlaneFormat ) const override
        {
			*pPrimaryPlaneFormat = g_nDRMFormat;
			*pOverlayPlaneFormat = g_nDRMFormatOverlay;
        }
		virtual bool ValidPhysicalDevice( VkPhysicalDevice pVkPhysicalDevice ) const override
		{
			return vulkan_has_drm_props();
		}

		virtual int Present( const FrameInfo_t *pFrameInfo, bool bAsync )
		{
			static uint64_t s_ulLastTime = get_time_in_nanos();
			uint64_t ulNow = get_time_in_nanos();
			drm_log.debugf( "CDRMBackend::Present Begin: %lu -> delta: %lu", ulNow, ulNow - s_ulLastTime );
			s_ulLastTime = ulNow;

			bool bWantsPartialComposite = pFrameInfo->layers.count() >= 3 && !kDisablePartialComposition;

			static bool s_bWasFirstFrame = true;
			bool bWasFirstFrame = s_bWasFirstFrame;
			s_bWasFirstFrame = false;

			bool bDrewCursor = false;
			for ( int i = 0; i < pFrameInfo->layers.count(); i++ )
			{
				if ( pFrameInfo->layers.get( i ).zpos == g_zposCursor )
				{
					bDrewCursor = true;
					break;
				}
			}

			bool bLayer0ScreenSize = close_enough(pFrameInfo->layers.get( 0 ).scale.x, 1.0f) && close_enough(pFrameInfo->layers.get( 0 ).scale.y, 1.0f);

			GamescopeUpscaleFilter eLayer0Filter = pFrameInfo->layers.get( 0 ).filter;
			bool bNeedsCompositeFromFilter = ( eLayer0Filter == GamescopeUpscaleFilter::NEAREST ||
			                                   eLayer0Filter == GamescopeUpscaleFilter::PIXEL ) && !bLayer0ScreenSize;

			bool bNeedsFullComposite = false;
			bNeedsFullComposite |= cv_composite_force;
			bNeedsFullComposite |= bWasFirstFrame;
			bNeedsFullComposite |= pFrameInfo->useFSRLayer0;
			bNeedsFullComposite |= pFrameInfo->useNISLayer0;
			bNeedsFullComposite |= pFrameInfo->useSGSRLayer0;
			bNeedsFullComposite |= pFrameInfo->blurLayer0;
			bNeedsFullComposite |= bNeedsCompositeFromFilter;
			bNeedsFullComposite |= !cv_drm_cursor_plane && bDrewCursor;
			bNeedsFullComposite |= g_bColorSliderInUse;
			bNeedsFullComposite |= pFrameInfo->bFadingOut;
			bNeedsFullComposite |= !g_reshade_effect.empty();

			if ( g_bOutputHDREnabled )
			{
				bNeedsFullComposite |= g_bHDRItmEnable;
				// Only a CRTC regamma curve can encode PQ after the blender on the colorop path.
				bNeedsFullComposite |= pFrameInfo->layers.count() > 1 && pFrameInfo->applyOutputColorMgmt &&
					pFrameInfo->outputEncodingEOTF == EOTF_PQ && drm_supports_color_pipeline( &g_DRM ) &&
					!drm_can_regamma( &g_DRM, AMDGPU_TRANSFER_FUNCTION_PQ_EOTF );
				if ( !SupportsColorManagement() )
				{
					bNeedsFullComposite |= ( pFrameInfo->layers.count() > 1 || pFrameInfo->layers.get( 0 ).colorspace != GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ );
					// Scanout can't apply the LUT-baked backlight dim here.
					bNeedsFullComposite |= g_ColorMgmt.current.flBacklightLutGain != 1.0f;
				}
			}
			else
			{
				if ( !SupportsColorManagement() )
					bNeedsFullComposite |= ColorspaceIsHDR( pFrameInfo->layers.get( 0 ).colorspace );
			}

			bNeedsFullComposite |= !!(g_uCompositeDebug & CompositeDebugFlag::Heatmap);
			bNeedsFullComposite |= g_uOutputRotation != 0; // can't rotate planes at scanout

			bool bDoComposite = true;
			if ( !bNeedsFullComposite && !bWantsPartialComposite )
			{
				// Save the pending mode so it can be restored after drm_rollback() and carried
				// over to the composite path
				std::shared_ptr<gamescope::BackendBlob> pPendingModeId = g_DRM.pending.mode_id;
				int ret = drm_prepare( &g_DRM, bAsync, pFrameInfo );
				if ( ret == 0 )
					bDoComposite = false;
				else if ( ret == -EACCES )
					return 0;
				else if ( g_DRM.needs_modeset )
					g_DRM.pending.mode_id = pPendingModeId;
			}

			// Update to let the vblank manager know we are currently compositing.
			GetVBlankTimer().UpdateWasCompositing( bDoComposite );

			if ( !bDoComposite )
			{
				// Scanout + Planes Path
				m_bWasPartialCompositing = false;
				m_bWasCompositing = false;
				if ( pFrameInfo->layers.count() == 2 )
					m_nLastSingleOverlayZPos = pFrameInfo->layers.get( 1 ).zpos;

				return Commit( pFrameInfo );
			}

			// Composition Path
			if ( kDisablePartialComposition )
				bNeedsFullComposite = true;

			FrameInfo_t compositeFrameInfo = *pFrameInfo;

			if ( compositeFrameInfo.layers.count() == 1 )
			{
				// If we failed to flip a single plane then
				// we definitely need to composite for some reason...
				bNeedsFullComposite = true;
			}

			if ( !bNeedsFullComposite )
			{
				// If we want to partial composite, fallback to full
				// composite if we have mismatching colorspaces in our overlays.
				// This is 2, and we do i-1 so 1...layers.count(). So AFTER we have removed baseplane.
				// Overlays only.
				//
				// Josh:
				// We could handle mismatching colorspaces for partial composition
				// but I want to keep overlay -> partial composition promotion as simple
				// as possible, using the same 3D + SHAPER LUTs + BLEND in DRM
				// as changing them is incredibly expensive!! It takes forever.
				// We can't just point it to random BDA or whatever, it has to be uploaded slowly
				// thru registers which is SUPER SLOW.
				// This avoids stutter.
				for ( int i = 2; i < compositeFrameInfo.layers.count(); i++ )
				{
					if ( pFrameInfo->layers.get( i - 1 ).colorspace != pFrameInfo->layers.get( i ).colorspace )
					{
						bNeedsFullComposite = true;
						break;
					}
				}
			}

			// If we ever promoted from partial -> full, for the first frame
			// do NOT defer this partial composition.
			// We were already stalling for the full composition before, so it's not an issue
			// for latency, we just need to make sure we get 1 partial frame that isn't deferred
			// in time so we don't lose layers.
			bool bDefer = !bNeedsFullComposite && ( !m_bWasCompositing || m_bWasPartialCompositing );

			// Only present composites advance the output ring, so the last one is still on screen.
			const bool bReuseLastComposite = pFrameInfo->bRepeatFrame && bNeedsFullComposite &&
				m_bWasCompositing && !m_bWasPartialCompositing &&
				!( m_bLastCompositeUsedCRTCLuts && m_bCRTCLutCompositeFailed ) &&
				vulkan_get_last_output_image( false, false, m_bLastCompositeUsedCRTCLuts ) != nullptr;

			bool bCompositeForCRTCLuts = m_bLastCompositeUsedCRTCLuts;
			if ( !bReuseLastComposite )
			{
				bCompositeForCRTCLuts = bNeedsFullComposite && !m_bCRTCLutCompositeFailed &&
					drm_composite_uses_crtc_luts( &g_DRM, pFrameInfo );
				if ( bCompositeForCRTCLuts && !vulkan_ensure_8bpc_output_images() )
				{
					m_bCRTCLutCompositeFailed = true;
					bCompositeForCRTCLuts = false;
				}
			}
			compositeFrameInfo.output8bpc = bCompositeForCRTCLuts;

			// If doing a partial composition then remove the baseplane
			// from our frameinfo to composite.
			if ( !bNeedsFullComposite )
			{
				for ( int i = 1; i < compositeFrameInfo.layers.count(); i++ )
					compositeFrameInfo.layers.get( i - 1 ) = compositeFrameInfo.layers.get( i );
				compositeFrameInfo.layers.pop();
			}

			// Partial composites and those going through the CRTC LUTs leave the shaper + 3D LUT to scanout.
			if ( !bNeedsFullComposite || bCompositeForCRTCLuts )
			{
				for ( uint32_t nEOTF = 0; nEOTF < EOTF_Count; nEOTF++ ) {
					compositeFrameInfo.shaperLut[ nEOTF ] = nullptr;
					compositeFrameInfo.lut3D[ nEOTF ] = nullptr;
				}
			}

			// If using composite debug markers, make sure we mark them as partial
			// so we know!
			if ( bDefer && !!( g_uCompositeDebug & CompositeDebugFlag::Markers ) )
				g_uCompositeDebug |= CompositeDebugFlag::Markers_Partial;

			if ( !bReuseLastComposite )
			{
				std::optional oCompositeResult = vulkan_composite( &compositeFrameInfo, nullptr, !bNeedsFullComposite );

				m_bWasCompositing = true;
				m_bLastCompositeUsedCRTCLuts = bCompositeForCRTCLuts;

				g_uCompositeDebug &= ~CompositeDebugFlag::Markers_Partial;

				if ( !oCompositeResult )
				{
					xwm_log.errorf("vulkan_composite failed");
					return -EINVAL;
				}

				vulkan_wait( *oCompositeResult, true );
			}

			FrameInfo_t presentCompFrameInfo = {};
			presentCompFrameInfo.allowVRR = pFrameInfo->allowVRR;
			presentCompFrameInfo.outputEncodingEOTF = pFrameInfo->outputEncodingEOTF;

			if ( bNeedsFullComposite )
			{
				presentCompFrameInfo.applyOutputColorMgmt = bCompositeForCRTCLuts;
				FrameInfo_t::Layer_t *baseLayer = presentCompFrameInfo.layers.push();
				assert( baseLayer );
				baseLayer->scale.x = 1.0;
				baseLayer->scale.y = 1.0;
				baseLayer->opacity = 1.0;
				baseLayer->zpos = g_zposBase;

				baseLayer->tex = vulkan_get_last_output_image( false, false, bCompositeForCRTCLuts );
				baseLayer->applyColorMgmt = bCompositeForCRTCLuts;

				baseLayer->filter = GamescopeUpscaleFilter::NEAREST;
				baseLayer->ctm = nullptr;
				baseLayer->colorspace = pFrameInfo->outputEncodingEOTF == EOTF_PQ ? GAMESCOPE_APP_TEXTURE_COLORSPACE_HDR10_PQ : GAMESCOPE_APP_TEXTURE_COLORSPACE_SRGB;

				m_bWasPartialCompositing = false;
			}
			else
			{
				if ( m_bWasPartialCompositing || !bDefer )
				{
					presentCompFrameInfo.applyOutputColorMgmt = g_ColorMgmt.pending.enabled;
					FrameInfo_t::Layer_t *baseLayer = presentCompFrameInfo.layers.push();
					assert( baseLayer );
					*baseLayer = pFrameInfo->layers.get( 0 );
					baseLayer->zpos = g_zposBase;

					FrameInfo_t::Layer_t *overlayLayer = presentCompFrameInfo.layers.push();
					assert( overlayLayer );
					overlayLayer->scale.x = 1.0;
					overlayLayer->scale.y = 1.0;
					overlayLayer->opacity = 1.0;
					overlayLayer->zpos = g_zposOverlay;

					overlayLayer->tex = vulkan_get_last_output_image( true, bDefer );
					overlayLayer->applyColorMgmt = g_ColorMgmt.pending.enabled;

					overlayLayer->filter = GamescopeUpscaleFilter::NEAREST;
					// Partial composition stuff has the same colorspace.
					// So read that from the composite frame info
					overlayLayer->ctm = nullptr;
					overlayLayer->colorspace = compositeFrameInfo.layers.get( 0 ).colorspace;
				}
				else
				{
					// Use whatever overlay we had last while waiting for the
					// partial composition to have anything queued.
					presentCompFrameInfo.applyOutputColorMgmt = g_ColorMgmt.pending.enabled;
					FrameInfo_t::Layer_t *baseLayer = presentCompFrameInfo.layers.push();
					assert( baseLayer );
					*baseLayer = pFrameInfo->layers.get( 0 );
					baseLayer->zpos = g_zposBase;

					const FrameInfo_t::Layer_t *lastPresentedOverlayLayer = nullptr;
					for (int i = 0; i < pFrameInfo->layers.count(); i++)
					{
						if ( pFrameInfo->layers.get( i ).zpos == m_nLastSingleOverlayZPos )
						{
							lastPresentedOverlayLayer = &pFrameInfo->layers.get( i );
							break;
						}
					}

					if ( lastPresentedOverlayLayer )
					{
						FrameInfo_t::Layer_t *overlayLayer = presentCompFrameInfo.layers.push();
						assert( overlayLayer );
						*overlayLayer = *lastPresentedOverlayLayer;
						overlayLayer->zpos = g_zposOverlay;
					}
				}

				m_bWasPartialCompositing = true;
			}

			std::shared_ptr<gamescope::BackendBlob> pPendingModeId = g_DRM.pending.mode_id;
			int ret = drm_prepare( &g_DRM, bAsync, &presentCompFrameInfo );

			// Happens when we're VT-switched away
			if ( ret == -EACCES )
				return 0;

			if ( ret != 0 )
			{
				// Fall back to the 10-bit composite for good, which any plane can take.
				if ( bCompositeForCRTCLuts )
				{
					// The retry is for the same mode, which drm_rollback() dropped.
					if ( g_DRM.needs_modeset )
						g_DRM.pending.mode_id = pPendingModeId;
					m_bCRTCLutCompositeFailed = true;
					xwm_log.errorf( "Failed to flip a composite through the CRTC LUTs (%s), compositing them instead", strerror( -ret ) );
					return Present( pFrameInfo, bAsync );
				}

				if ( g_DRM.current.mode_id == 0 )
				{
					xwm_log.errorf("We failed our modeset and have no mode to fall back to! (Initial modeset failed?): %s", strerror(-ret));
					return 0;
				}

				xwm_log.errorf("Failed to prepare 1-layer flip (%s), trying again with previous mode if modeset needed", strerror( -ret ));

				// Try once again to in case we need to fall back to another mode.
				ret = drm_prepare( &g_DRM, bAsync, &compositeFrameInfo );

				// Happens when we're VT-switched away
				if ( ret == -EACCES )
					return 0;

				if ( ret != 0 )
				{
					xwm_log.errorf("Failed to prepare 1-layer flip entirely: %s", strerror( -ret ));
					// We should always handle a 1-layer flip, this used to abort,
					// but lets be more friendly and just avoid a commit and try again later.
					// Let's re-poll our state, and force grab the best connector again.
					//
					// Some intense connector hotplugging could be occuring and the
					// connector could become destroyed before we had a chance to use it
					// as we hadn't reffed it in a commit yet.
					this->DirtyState( true, false );
					this->PollState();
					return ret;
				}
			}

			return Commit( &compositeFrameInfo );
		}

		virtual void DirtyState( bool bForce, bool bForceModeset ) override
		{
			if ( bForceModeset )
				g_DRM.needs_modeset = true;
			g_DRM.out_of_date = std::max<int>( g_DRM.out_of_date, bForce ? 2 : 1 );
			g_DRM.paused = !wlsession_active();
		}

		virtual bool PollState() override
		{
			bool bChanged = drm_poll_state( &g_DRM );
			drm_lease_process( &g_DRM, bChanged );
			return bChanged;
		}

		virtual std::shared_ptr<BackendBlob> CreateBackendBlob( const std::type_info &type, std::span<const uint8_t> data ) override
		{
			uint32_t uBlob = 0;
			if ( type == typeid( glm::mat3x4 ) )
			{
				assert( data.size() == sizeof( glm::mat3x4 ) );

				drm_color_ctm2 ctm2;
				const float *pData = reinterpret_cast<const float *>( data.data() );
				for ( uint32_t i = 0; i < 12; i++ )
					ctm2.matrix[i] = drm_calc_s31_32( pData[i] );

				if ( drmModeCreatePropertyBlob( g_DRM.fd, reinterpret_cast<const void *>( &ctm2 ), sizeof( ctm2 ), &uBlob ) != 0 )
					return nullptr;
			}
			else
			{
				if ( drmModeCreatePropertyBlob( g_DRM.fd, data.data(), data.size(), &uBlob ) != 0 )
					return nullptr;
			}

			return std::make_shared<BackendBlob>( data, uBlob, true );
		}

		virtual OwningRc<IBackendFb> ImportDmabufToBackend( wlr_dmabuf_attributes *pDmaBuf ) override
		{
			return drm_fbid_from_dmabuf( &g_DRM, pDmaBuf );
		}

		virtual bool UsesModifiers() const override
		{
			return g_DRM.allow_modifiers;
		}
		virtual std::span<const uint64_t> GetSupportedModifiers( uint32_t uDrmFormat ) const override
		{
			const wlr_drm_format *pFormat = wlr_drm_format_set_get( &g_DRM.formats, uDrmFormat );
			if ( !pFormat )
				return std::span<const uint64_t>{};

			return std::span<const uint64_t>{ pFormat->modifiers, pFormat->modifiers + pFormat->len };
		}

		virtual IBackendConnector *GetCurrentConnector() override
		{
			if ( g_DRM.pConnector )
				return g_DRM.pConnector;

			return &s_HeadlessConnector;
		}

		virtual IBackendConnector *GetConnector( GamescopeScreenType eScreenType ) override
		{
			if ( g_DRM.pConnector && g_DRM.pConnector->GetScreenType() == eScreenType )
				return g_DRM.pConnector;

			if ( eScreenType == GAMESCOPE_SCREEN_TYPE_INTERNAL )
			{
				for ( auto &iter : g_DRM.connectors )
				{
					gamescope::CDRMConnector *pConnector = &iter.second;
					if ( pConnector->GetScreenType() == GAMESCOPE_SCREEN_TYPE_INTERNAL )
						return pConnector;
				}
			}

			return nullptr;
		}

		virtual bool SupportsPlaneHardwareCursor() const override
		{
			return true;
		}

		virtual bool SupportsTearing() const override
		{
			return g_bSupportsAsyncFlips;
		}

		virtual bool UsesVulkanSwapchain() const override
		{
			return false;
		}

        virtual bool IsSessionBased() const override
		{
			return true;
		}

		virtual bool SupportsExplicitSync() const override
		{
#if __linux__
			auto [nMajor, nMinor, nPatch] = GetKernelVersion();
			
			// Only expose support on 6.8+ for eventfd fixes.
			if ( nMajor < 6 )
				return false;

			if ( nMajor == 6 && nMinor < 8 )
				return false;
#else
			// I don't know about this for FreeBSD, etc.
			return false;
#endif

			return g_bSupportsSyncObjs && !cv_drm_debug_disable_explicit_sync;
		}

		virtual bool SupportsScreenSleep() const override
		{
			return true;
		}

		void SleepScreen( gamescope::GamescopeScreenType eType, bool bSleep ) override
		{
			if ( cv_drm_sleep_screens[ eType ] == bSleep )
				return;

			cv_drm_sleep_screens[ eType ] = bSleep;
		}

		bool ScreenAsleep( gamescope::GamescopeScreenType eType ) override
		{
			return cv_drm_sleep_screens[ eType ];
		}

		bool WaitForScreenAsleep( gamescope::GamescopeScreenType eType, uint32_t uTimeoutMs ) override
		{
			std::unique_lock lock( s_ScreenSleepMutex );
			return s_ScreenSleepCV.wait_for( lock, std::chrono::milliseconds( uTimeoutMs ), [ eType ]{ return s_bScreenDisabled[ eType ]; } );
		}

		virtual bool IsPaused() const override
		{
			return g_DRM.paused;
		}

		virtual bool IsVisible() const override
		{
			return !this->IsPaused();
		}

		virtual glm::uvec2 CursorSurfaceSize( glm::uvec2 uvecSize ) const override
		{
			if ( !cv_drm_cursor_plane )
				return uvecSize;

			return glm::uvec2{ g_DRM.cursor_width, g_DRM.cursor_height };
		}

		virtual bool HackTemporarySetDynamicRefresh( int nRefresh ) override
		{
			return drm_set_refresh( &g_DRM, nRefresh );
		}

		virtual void HackUpdatePatchedEdid() override
		{
			if ( !g_DRM.pConnector )
				return;

			WritePatchedEdid( g_DRM.pConnector->GetRawEDID(), g_DRM.pConnector->GetHDRInfo(), g_bRotated );
			WriteModeListFile( g_DRM.pConnector->GetModes() );
		}

	protected:

		virtual void OnBackendBlobDestroyed( BackendBlob *pBlob ) override
		{
			if ( pBlob->GetBlobValue() )
				drmModeDestroyPropertyBlob( g_DRM.fd, pBlob->GetBlobValue() );
		}

	private:
		bool m_bWasCompositing = false;
		bool m_bWasPartialCompositing = false;
		bool m_bLastCompositeUsedCRTCLuts = false;
		bool m_bCRTCLutCompositeFailed = false;
		int m_nLastSingleOverlayZPos = 0;

		uint32_t m_uNextPresentCtx = 0;
		DRMPresentCtx m_PresentCtxs[3];

		bool SupportsColorManagement() const
		{
			return drm_supports_color_mgmt( &g_DRM ) || drm_supports_color_pipeline( &g_DRM );
		}

		int Commit( const FrameInfo_t *pFrameInfo )
		{
			drm_t *drm = &g_DRM;
			int ret = 0;

			assert( drm->req != nullptr );

			defer( if ( drm->req != nullptr ) { drmModeAtomicFree( drm->req ); drm->req = nullptr; } );

			bool isPageFlip = drm->flags & DRM_MODE_PAGE_FLIP_EVENT;
			uint32_t uNewPendingFlipCount = 0;

			if ( isPageFlip )
			{
				uNewPendingFlipCount = ++drm->uPendingFlipCount;

				// Do it before the commit, as otherwise the pageflip handler could
				// potentially beat us to the refcount checks.

				// Swap over request FDs -> Queue
				std::unique_lock lock( drm->m_QueuedFbIdsMutex );
				drm->m_QueuedFbIds.swap( drm->m_FbIdsInRequest );
			}

			g_DRM.pConnector->PresentationFeedback().m_uQueuedPresents++;

			uint32_t uCurrentPresentCtx = m_uNextPresentCtx;
			m_uNextPresentCtx = ( m_uNextPresentCtx + 1 ) % 3;
			m_PresentCtxs[uCurrentPresentCtx].ulPendingFlipCount = g_DRM.pConnector->PresentationFeedback().m_uQueuedPresents;

			drm_log.debugf("flip commit %" PRIu64, (uint64_t)g_DRM.pConnector->PresentationFeedback().m_uQueuedPresents);
			gpuvis_trace_printf( "flip commit %" PRIu64, (uint64_t)g_DRM.pConnector->PresentationFeedback().m_uQueuedPresents );

			ret = drmModeAtomicCommit(drm->fd, drm->req, drm->flags, &m_PresentCtxs[uCurrentPresentCtx] );
			if ( ret != 0 )
			{
				drm_log.errorf_errno( "flip error" );

				if ( ret != -EBUSY && ret != -EACCES )
				{
					drm_log.errorf( "fatal flip error, aborting" );
					if ( isPageFlip )
						drm->uPendingFlipCount--;
					abort();
				}

				drm_rollback( drm );

				// Swap back over to what was previously queued (probably nothing)
				// if this commit failed.
				{
					std::unique_lock lock( drm->m_QueuedFbIdsMutex );
					drm->m_QueuedFbIds.swap( drm->m_FbIdsInRequest );
				}
				// Clear our refs.
				drm->m_FbIdsInRequest.clear();

				g_DRM.pConnector->PresentationFeedback().m_uQueuedPresents--;

				if ( isPageFlip )
					drm->uPendingFlipCount--;

				return ret;
			} else {
				// Our request went through!
				// Clear what we swapped with (what was previously queued)
				drm->m_FbIdsInRequest.clear();

				drm->current = drm->pending;

				for ( std::unique_ptr< gamescope::CDRMCRTC > &pCRTC : drm->crtcs )
				{
					pCRTC->ForEachProperty( []( std::optional<gamescope::CDRMAtomicProperty> &oProperty )
					{
						if ( oProperty )
							oProperty->OnCommit();
					} );
				}

				for ( std::unique_ptr< gamescope::CDRMPlane > &pPlane : drm->planes )
				{
					pPlane->ForEachProperty( []( std::optional<gamescope::CDRMAtomicProperty> &oProperty )
					{
						if ( oProperty )
							oProperty->OnCommit();
					} );
				}

				for ( auto &iter : drm->connectors )
				{
					gamescope::CDRMConnector *pConnector = &iter.second;
					for ( std::optional<gamescope::CDRMAtomicProperty> &oProperty : pConnector->GetProperties() )
					{
						if ( oProperty )
							oProperty->OnCommit();
					}
				}

				if (drm->flags & DRM_MODE_ATOMIC_ALLOW_MODESET)
					drm_update_screen_disabled( drm );
			}

			// Update the draw time
			// Ideally this would be updated by something right before the page flip
			// is queued and would end up being the new page flip, rather than here.
			// However, the page flip handler is called when the page flip occurs,
			// not when it is successfully queued.
			GetVBlankTimer().UpdateLastDrawTime( get_time_in_nanos() - g_SteamCompMgrVBlankTime.ulWakeupTime );

			if ( isPageFlip )
			{
				// Wait for bPendingFlip to change from true -> false.
				drm->uPendingFlipCount.wait( uNewPendingFlipCount );
				assert( drm->uPendingFlipCount == 0 );
			}

			return ret;
		}

	};

	/////////////////////////
	// Backend Instantiator
	/////////////////////////

	template <>
	bool IBackend::Set<CDRMBackend>()
	{
		return Set( new CDRMBackend{} );
	}
}

int HackyDRMPresent( const FrameInfo_t *pFrameInfo, bool bAsync )
{
	return static_cast<gamescope::CDRMBackend *>( GetBackend() )->Present( pFrameInfo, bAsync );
}
