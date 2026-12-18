#pragma once

#include <cstdint>
#include <vector>

namespace gamescope
{
	inline constexpr int k_nBaseCursorScale = 36;
	inline constexpr int k_nMaxCursorSize = 256;
	// Adwaita/Breeze fallbacks under XCURSOR_SIZE=256 arrive at 72-96 px while 1x game bitmaps top out at 64 px.
	inline constexpr int k_nOversampledCursorThreshold = 72;

	struct CursorSize_t
	{
		int nWidth = 0;
		int nHeight = 0;
	};

	CursorSize_t ComputeCursorTargetSize(
		int nSrcWidth,
		int nSrcHeight,
		int nOutputHeight,
		int nCursorScaleHeight,
		int nMaxWidth,
		int nMaxHeight,
		bool bThemedOrOversampled,
		int nBufferScale = 1 );

	int ScaleCursorHotspot( int nHotspot, int nSrcSize, int nDstSize );

	void ClampPremultipliedARGB( std::vector<uint32_t> &pixels );

	std::vector<uint32_t> ResizeCursorARGB(
		const uint32_t *pSrc,
		int nSrcWidth,
		int nSrcHeight,
		int nDstWidth,
		int nDstHeight );
}
