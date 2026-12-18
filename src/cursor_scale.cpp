#include "cursor_scale.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <stb_image_resize.h>

namespace gamescope
{
	CursorSize_t ComputeCursorTargetSize(
		int nSrcWidth,
		int nSrcHeight,
		int nOutputHeight,
		int nCursorScaleHeight,
		int nMaxWidth,
		int nMaxHeight,
		bool bThemedOrOversampled,
		int nBufferScale )
	{
		if ( nSrcWidth <= 0 || nSrcHeight <= 0 )
			return { 0, 0 };

		int nOutW = nSrcWidth;
		int nOutH = nSrcHeight;

		if ( nCursorScaleHeight > 0 )
		{
			const float flScale = std::max( 1.0f, nOutputHeight / (float)nCursorScaleHeight );
			if ( bThemedOrOversampled )
			{
				const int nLongest = std::max( nSrcWidth, nSrcHeight );
				const int nTarget = std::clamp<int>( lroundf( k_nBaseCursorScale * flScale ), k_nBaseCursorScale, k_nMaxCursorSize );
				nOutW = std::max<int>( 1, lroundf( nSrcWidth * nTarget / (float)nLongest ) );
				nOutH = std::max<int>( 1, lroundf( nSrcHeight * nTarget / (float)nLongest ) );
			}
			else
			{
				const float flEffScale = flScale / (float)std::max( 1, nBufferScale );
				nOutW = std::max<int>( 1, lroundf( nSrcWidth * flEffScale ) );
				nOutH = std::max<int>( 1, lroundf( nSrcHeight * flEffScale ) );
			}
		}

		const int nCapW = std::min( k_nMaxCursorSize, nMaxWidth > 0 ? nMaxWidth : k_nMaxCursorSize );
		const int nCapH = std::min( k_nMaxCursorSize, nMaxHeight > 0 ? nMaxHeight : k_nMaxCursorSize );
		if ( nOutW > nCapW || nOutH > nCapH )
		{
			const float flFit = std::min( nCapW / (float)nOutW, nCapH / (float)nOutH );
			nOutW = std::max<int>( 1, lroundf( nOutW * flFit ) );
			nOutH = std::max<int>( 1, lroundf( nOutH * flFit ) );
		}

		return { nOutW, nOutH };
	}

	int ScaleCursorHotspot( int nHotspot, int nSrcSize, int nDstSize )
	{
		if ( nSrcSize <= 0 || nDstSize <= 0 )
			return 0;

		return std::clamp<int>( lroundf( nHotspot * nDstSize / (float)nSrcSize ), 0, nDstSize - 1 );
	}

	void ClampPremultipliedARGB( std::vector<uint32_t> &pixels )
	{
		// Negative lobes in Mitchell resampling can push RGB above A, which blends additively.
		for ( uint32_t &px : pixels )
		{
			const uint32_t a = ( px >> 24 ) & 0xffu;
			const uint32_t r = std::min( ( px >> 16 ) & 0xffu, a );
			const uint32_t g = std::min( ( px >> 8 ) & 0xffu, a );
			const uint32_t b = std::min( px & 0xffu, a );
			px = ( a << 24 ) | ( r << 16 ) | ( g << 8 ) | b;
		}
	}

	static std::vector<uint32_t> UpscaleNearestARGB(
		const uint32_t *pSrc,
		int nSrcWidth,
		int nSrcHeight,
		int nFactorX,
		int nFactorY )
	{
		const size_t uDstWidth = size_t( nSrcWidth ) * size_t( nFactorX );
		const size_t uDstHeight = size_t( nSrcHeight ) * size_t( nFactorY );
		std::vector<uint32_t> dst( uDstWidth * uDstHeight );

		for ( int y = 0; y < nSrcHeight; y++ )
		{
			uint32_t *pFirstRow = dst.data() + size_t( y ) * size_t( nFactorY ) * uDstWidth;
			for ( int x = 0; x < nSrcWidth; x++ )
			{
				const uint32_t px = pSrc[ size_t( y ) * size_t( nSrcWidth ) + size_t( x ) ];
				for ( int dx = 0; dx < nFactorX; dx++ )
					pFirstRow[ size_t( x ) * size_t( nFactorX ) + size_t( dx ) ] = px;
			}
			for ( int dy = 1; dy < nFactorY; dy++ )
				memcpy( pFirstRow + size_t( dy ) * uDstWidth, pFirstRow, uDstWidth * sizeof( uint32_t ) );
		}

		return dst;
	}

	std::vector<uint32_t> ResizeCursorARGB(
		const uint32_t *pSrc,
		int nSrcWidth,
		int nSrcHeight,
		int nDstWidth,
		int nDstHeight )
	{
		if ( !pSrc || nSrcWidth <= 0 || nSrcHeight <= 0 || nDstWidth <= 0 || nDstHeight <= 0 )
			return {};

		if ( nSrcWidth == nDstWidth && nSrcHeight == nDstHeight )
			return std::vector<uint32_t>( pSrc, pSrc + size_t( nSrcWidth ) * nSrcHeight );

		if ( nDstWidth >= nSrcWidth && nDstHeight >= nSrcHeight &&
			 nDstWidth % nSrcWidth == 0 && nDstHeight % nSrcHeight == 0 )
		{
			return UpscaleNearestARGB( pSrc, nSrcWidth, nSrcHeight, nDstWidth / nSrcWidth, nDstHeight / nSrcHeight );
		}

		std::vector<uint32_t> dst( size_t( nDstWidth ) * nDstHeight );

		if ( nDstWidth <= nSrcWidth && nDstHeight <= nSrcHeight )
		{
			stbir_resize_uint8_generic(
				(const unsigned char *)pSrc, nSrcWidth, nSrcHeight, 0,
				(unsigned char *)dst.data(), nDstWidth, nDstHeight, 0,
				4, 3, STBIR_FLAG_ALPHA_PREMULTIPLIED,
				STBIR_EDGE_CLAMP, STBIR_FILTER_MITCHELL, STBIR_COLORSPACE_SRGB, nullptr );
			ClampPremultipliedARGB( dst );
			return dst;
		}

		// Supersample nearest then box downsample for sharp fractional edges without ringing.
		const int nUpX = int( std::max<int64_t>( 1, ( int64_t( nDstWidth ) + nSrcWidth - 1 ) / nSrcWidth ) );
		const int nUpY = int( std::max<int64_t>( 1, ( int64_t( nDstHeight ) + nSrcHeight - 1 ) / nSrcHeight ) );
		std::vector<uint32_t> up = UpscaleNearestARGB( pSrc, nSrcWidth, nSrcHeight, nUpX, nUpY );

		stbir_resize_uint8_generic(
			(const unsigned char *)up.data(), int( int64_t( nSrcWidth ) * nUpX ), int( int64_t( nSrcHeight ) * nUpY ), 0,
			(unsigned char *)dst.data(), nDstWidth, nDstHeight, 0,
			4, 3, STBIR_FLAG_ALPHA_PREMULTIPLIED,
			STBIR_EDGE_CLAMP, STBIR_FILTER_BOX, STBIR_COLORSPACE_SRGB, nullptr );
		ClampPremultipliedARGB( dst );
		return dst;
	}
}
