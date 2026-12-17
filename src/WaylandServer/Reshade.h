#pragma once

#include <Lilypad/Core/Pch.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>
#include "WaylandDecls.h"

#include "gamescope-reshade-protocol.h"
#include "reshade_effect_manager.hpp"

#include <cstring>

namespace gamescope::WaylandServer
{
	class CReshadeManager : public WaylandResource
	{
	public:
		WL_PROTO_DEFINE( gamescope_reshade, 1 );
		WL_PROTO_DEFAULT_CONSTRUCTOR();

		void EffectReadyCallback( const char* path )
		{
			gamescope_reshade_send_effect_ready(GetResource(), path);
		}

		void SetEffect( const char *path )
		{
			reshade_effect_manager_set_effect( path,
				[this]( const char* callbackPath ) { EffectReadyCallback( callbackPath ); } 
			);
		}

		void EnableEffect()
		{
			reshade_effect_manager_enable_effect();
		}

		void SetUniformVariable( const char *key, struct wl_array *value )
		{
			uint8_t* data_copy = new uint8_t[value->size];
			std::memcpy(data_copy, value->data, value->size);
			reshade_effect_manager_set_uniform_variable( key, data_copy );
		}

		void DisableEffect()
		{
			reshade_effect_manager_disable_effect();
		}

	};

	const struct gamescope_reshade_interface CReshadeManager::Implementation =
	{
		WL_PROTO_DESTROY( destroy ),
		WL_PROTO( CReshadeManager, set_effect, SetEffect ),
		WL_PROTO( CReshadeManager, enable_effect, EnableEffect ),
		WL_PROTO( CReshadeManager, set_uniform_variable, SetUniformVariable ),
		WL_PROTO( CReshadeManager, disable_effect, DisableEffect )
	};

}
