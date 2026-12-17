#pragma once

#include <Lilypad/Core/Pch.h>
#include <Lilypad/Wayland/Utils/WaylandProtocol.h>
#include "WaylandDecls.h"

#include "gamescope-limiter-protocol.h"

#include <span>
#include <vector>

uint32_t wlserver_get_frame_limiter_state( void );

namespace gamescope::WaylandServer
{

	class CGamescopeLimiter : public WaylandResource
	{
	public:
		WL_PROTO_DEFINE( gamescope_limiter, 1 );

		CGamescopeLimiter( WaylandResourceDesc desc )
			: WaylandResource( desc )
		{
			s_Limiters.push_back( this );
			SendState( wlserver_get_frame_limiter_state() );
		}

		void OnResourceDestroyed() override
		{
			std::erase_if( s_Limiters, [this]( CGamescopeLimiter *pLimiter ){ return pLimiter == this; } );
		}

		void SendState( uint32_t uState )
		{
			gamescope_limiter_send_state( GetResource(), uState );
		}

		static std::span<CGamescopeLimiter *> GetLimiters()
		{
			return s_Limiters;
		}

	private:
		static std::vector<CGamescopeLimiter *> s_Limiters;
	};

	const struct gamescope_limiter_interface CGamescopeLimiter::Implementation =
	{
		WL_PROTO_DESTROY( destroy ),
	};

	std::vector<CGamescopeLimiter *> CGamescopeLimiter::s_Limiters;

}
