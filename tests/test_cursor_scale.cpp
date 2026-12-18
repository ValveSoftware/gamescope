#include <catch2/catch_test_macros.hpp>

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb_image_resize.h>

#include "cursor_scale.hpp"

namespace
{
	bool HasValidPremultipliedAlpha( const std::vector<uint32_t> &pixels )
	{
		for ( uint32_t px : pixels )
		{
			const uint32_t a = ( px >> 24 ) & 0xffu;
			const uint32_t r = ( px >> 16 ) & 0xffu;
			const uint32_t g = ( px >> 8 ) & 0xffu;
			const uint32_t b = px & 0xffu;
			if ( r > a || g > a || b > a )
				return false;
		}
		return true;
	}

	std::vector<uint32_t> MakeArrowCursor( int nSize )
	{
		std::vector<uint32_t> pixels( size_t( nSize ) * nSize, 0x00000000u );
		const int nMargin = std::max( 1, nSize / 8 );
		const int nBorder = std::max( 1, nSize / 16 );
		for ( int y = nMargin; y < nSize - nMargin; y++ )
		{
			const int nWidth = std::min( y - nMargin + 1, nSize / 2 );
			for ( int x = nMargin; x < nMargin + nWidth && x < nSize - nMargin; x++ )
			{
				const bool bEdge =
					x < nMargin + nBorder ||
					x >= nMargin + nWidth - nBorder ||
					y >= nSize - nMargin - nBorder;
				pixels[ size_t( y ) * nSize + x ] = bEdge ? 0xff000000u : 0xffffffffu;
			}
		}
		return pixels;
	}
}

TEST_CASE("ComputeCursorTargetSize preserves source when scaling is disabled", "[cursor_scale]")
{
	const auto a = gamescope::ComputeCursorTargetSize( 32, 32, 2160, -1, 256, 256, true );
	CHECK( a.nWidth == 32 );
	CHECK( a.nHeight == 32 );

	const auto b = gamescope::ComputeCursorTargetSize( 64, 64, 2160, 0, 256, 256, false );
	CHECK( b.nWidth == 64 );
	CHECK( b.nHeight == 64 );

	const auto c = gamescope::ComputeCursorTargetSize( 16, 32, 2160, -1, 256, 256, false );
	CHECK( c.nWidth == 16 );
	CHECK( c.nHeight == 32 );
}

TEST_CASE("ComputeCursorTargetSize scales themed and oversampled cursors proportionally", "[cursor_scale]")
{
	for ( int nSrc : { 256, 96 } )
	{
		const auto s800 = gamescope::ComputeCursorTargetSize( nSrc, nSrc, 800, 1080, 256, 256, true );
		CHECK( s800.nWidth == 36 );
		CHECK( s800.nHeight == 36 );

		const auto s1080 = gamescope::ComputeCursorTargetSize( nSrc, nSrc, 1080, 1080, 256, 256, true );
		CHECK( s1080.nWidth == 36 );
		CHECK( s1080.nHeight == 36 );

		const auto s1440 = gamescope::ComputeCursorTargetSize( nSrc, nSrc, 1440, 1080, 256, 256, true );
		CHECK( s1440.nWidth == 48 );
		CHECK( s1440.nHeight == 48 );

		const auto s1600 = gamescope::ComputeCursorTargetSize( nSrc, nSrc, 1600, 1080, 256, 256, true );
		CHECK( s1600.nWidth == 53 );
		CHECK( s1600.nHeight == 53 );

		const auto s2160 = gamescope::ComputeCursorTargetSize( nSrc, nSrc, 2160, 1080, 256, 256, true );
		CHECK( s2160.nWidth == 72 );
		CHECK( s2160.nHeight == 72 );
	}
}

TEST_CASE("ComputeCursorTargetSize scales 1x client bitmaps relative to source size", "[cursor_scale]")
{
	CHECK( gamescope::ComputeCursorTargetSize( 32, 32, 800, 1080, 256, 256, false ).nWidth == 32 );
	CHECK( gamescope::ComputeCursorTargetSize( 32, 32, 1080, 1080, 256, 256, false ).nWidth == 32 );
	CHECK( gamescope::ComputeCursorTargetSize( 32, 32, 1440, 1080, 256, 256, false ).nWidth == 43 );
	CHECK( gamescope::ComputeCursorTargetSize( 32, 32, 2160, 1080, 256, 256, false ).nWidth == 64 );

	CHECK( gamescope::ComputeCursorTargetSize( 64, 64, 800, 1080, 256, 256, false ).nWidth == 64 );
	CHECK( gamescope::ComputeCursorTargetSize( 64, 64, 1080, 1080, 256, 256, false ).nWidth == 64 );
	CHECK( gamescope::ComputeCursorTargetSize( 64, 64, 1440, 1080, 256, 256, false ).nWidth == 85 );
	CHECK( gamescope::ComputeCursorTargetSize( 64, 64, 2160, 1080, 256, 256, false ).nWidth == 128 );

	CHECK( gamescope::ComputeCursorTargetSize( 16, 16, 800, 1080, 256, 256, false ).nWidth == 16 );
	CHECK( gamescope::ComputeCursorTargetSize( 16, 16, 2160, 1080, 256, 256, false ).nWidth == 32 );

	const auto ns1440 = gamescope::ComputeCursorTargetSize( 16, 32, 1440, 1080, 256, 256, false );
	CHECK( ns1440.nWidth == 21 );
	CHECK( ns1440.nHeight == 43 );

	const auto ns2160 = gamescope::ComputeCursorTargetSize( 16, 32, 2160, 1080, 256, 256, false );
	CHECK( ns2160.nWidth == 32 );
	CHECK( ns2160.nHeight == 64 );
}

TEST_CASE("ComputeCursorTargetSize accounts for Wayland buffer scale", "[cursor_scale]")
{
	CHECK( gamescope::ComputeCursorTargetSize( 64, 64, 1080, 1080, 256, 256, false, 2 ).nWidth == 32 );
	CHECK( gamescope::ComputeCursorTargetSize( 64, 64, 1440, 1080, 256, 256, false, 2 ).nWidth == 43 );
	CHECK( gamescope::ComputeCursorTargetSize( 64, 64, 2160, 1080, 256, 256, false, 2 ).nWidth == 64 );
}

TEST_CASE("ComputeCursorTargetSize respects backend plane cap with aspect ratio", "[cursor_scale]")
{
	const auto sq = gamescope::ComputeCursorTargetSize( 64, 64, 2160, 1080, 64, 64, false );
	CHECK( sq.nWidth == 64 );
	CHECK( sq.nHeight == 64 );

	const auto ns = gamescope::ComputeCursorTargetSize( 32, 64, 2160, 1080, 64, 64, false );
	CHECK( ns.nWidth == 32 );
	CHECK( ns.nHeight == 64 );
}

TEST_CASE("ScaleCursorHotspot rounds and clamps", "[cursor_scale]")
{
	CHECK( gamescope::ScaleCursorHotspot( 40, 256, 36 ) == 6 );
	CHECK( gamescope::ScaleCursorHotspot( 24, 256, 36 ) == 3 );
	CHECK( gamescope::ScaleCursorHotspot( 40, 256, 64 ) == 10 );
	CHECK( gamescope::ScaleCursorHotspot( 24, 256, 64 ) == 6 );
	CHECK( gamescope::ScaleCursorHotspot( 5, 32, 64 ) == 10 );
	CHECK( gamescope::ScaleCursorHotspot( 3, 32, 64 ) == 6 );
	CHECK( gamescope::ScaleCursorHotspot( 31, 32, 64 ) == 62 );
	CHECK( gamescope::ScaleCursorHotspot( 32, 32, 64 ) == 63 );
	CHECK( gamescope::ScaleCursorHotspot( -5, 32, 64 ) == 0 );
}

TEST_CASE("ResizeCursorARGB preserves identity, exact integer blocks, and premultiplied alpha", "[cursor_scale]")
{
	SECTION("1:1 copy is bit-identical")
	{
		const std::vector<uint32_t> src = { 0x00000000u, 0xff112233u, 0x80404040u, 0xffffffffu };
		const std::vector<uint32_t> dst = gamescope::ResizeCursorARGB( src.data(), 2, 2, 2, 2 );
		REQUIRE( dst == src );
	}

	SECTION("exact 2x integer upscale duplicates pixels cleanly")
	{
		const std::vector<uint32_t> src = {
			0x00000000u, 0xffffffffu, 0xff000000u, 0x80402010u,
			0xff112233u, 0x00000000u, 0xff445566u, 0xffffffffu,
		};
		const std::vector<uint32_t> dst = gamescope::ResizeCursorARGB( src.data(), 4, 2, 8, 4 );
		REQUIRE( dst.size() == 32 );
		for ( int y = 0; y < 2; y++ )
		{
			for ( int x = 0; x < 4; x++ )
			{
				const uint32_t expected = src[ size_t( y ) * 4 + x ];
				for ( int dy = 0; dy < 2; dy++ )
				{
					for ( int dx = 0; dx < 2; dx++ )
						REQUIRE( dst[ size_t( y * 2 + dy ) * 8 + ( x * 2 + dx ) ] == expected );
				}
			}
		}
	}

	SECTION("fractional upscale keeps premultiplied alpha valid and border transparent")
	{
		const std::vector<uint32_t> src = MakeArrowCursor( 32 );
		const std::vector<uint32_t> dst = gamescope::ResizeCursorARGB( src.data(), 32, 32, 43, 43 );
		REQUIRE( dst.size() == 43u * 43u );
		REQUIRE( HasValidPremultipliedAlpha( dst ) );
		for ( int x = 0; x < 43; x++ )
		{
			CHECK( dst[ x ] == 0u );
			CHECK( dst[ size_t( 42 ) * 43 + x ] == 0u );
		}
		for ( int y = 0; y < 43; y++ )
		{
			CHECK( dst[ size_t( y ) * 43 ] == 0u );
			CHECK( dst[ size_t( y ) * 43 + 42 ] == 0u );
		}
	}

	SECTION("downsample clamps Mitchell ringing to valid premultiplied alpha")
	{
		const std::vector<uint32_t> src = MakeArrowCursor( 256 );
		const std::vector<uint32_t> dst36 = gamescope::ResizeCursorARGB( src.data(), 256, 256, 36, 36 );
		REQUIRE( dst36.size() == 36u * 36u );
		REQUIRE( HasValidPremultipliedAlpha( dst36 ) );

		const std::vector<uint32_t> dst72 = gamescope::ResizeCursorARGB( src.data(), 256, 256, 72, 72 );
		REQUIRE( dst72.size() == 72u * 72u );
		REQUIRE( HasValidPremultipliedAlpha( dst72 ) );
	}

	SECTION("mixed-axis resize keeps valid premultiplied alpha")
	{
		const std::vector<uint32_t> src32x64 = MakeArrowCursor( 64 );
		const std::vector<uint32_t> dstMixed = gamescope::ResizeCursorARGB( src32x64.data(), 32, 64, 64, 32 );
		REQUIRE( dstMixed.size() == 64u * 32u );
		REQUIRE( HasValidPremultipliedAlpha( dstMixed ) );

		const std::vector<uint32_t> src32 = MakeArrowCursor( 32 );
		const std::vector<uint32_t> dstRect = gamescope::ResizeCursorARGB( src32.data(), 32, 32, 32, 43 );
		REQUIRE( dstRect.size() == 32u * 43u );
		REQUIRE( HasValidPremultipliedAlpha( dstRect ) );
	}

	SECTION("null, zero, and negative dimensions return empty")
	{
		const std::vector<uint32_t> src = { 0xffffffffu };
		CHECK( gamescope::ResizeCursorARGB( nullptr, 1, 1, 2, 2 ).empty() );
		CHECK( gamescope::ResizeCursorARGB( src.data(), 0, 1, 2, 2 ).empty() );
		CHECK( gamescope::ResizeCursorARGB( src.data(), 1, -1, 2, 2 ).empty() );
		CHECK( gamescope::ResizeCursorARGB( src.data(), 1, 1, 0, 2 ).empty() );
		CHECK( gamescope::ResizeCursorARGB( src.data(), 1, 1, 2, -2 ).empty() );
	}
}

TEST_CASE("ClampPremultipliedARGB clamps RGB channels to alpha", "[cursor_scale]")
{
	std::vector<uint32_t> pixels = { 0x00ffffffu, 0x80ff8040u, 0xff112233u, 0x40000000u };
	gamescope::ClampPremultipliedARGB( pixels );
	REQUIRE( pixels == std::vector<uint32_t>{ 0x00000000u, 0x80808040u, 0xff112233u, 0x40000000u } );
}

TEST_CASE("ComputeCursorTargetSize preserves aspect ratio for non-square themed cursors", "[cursor_scale]")
{
	const auto s1080 = gamescope::ComputeCursorTargetSize( 128, 256, 1080, 1080, 256, 256, true );
	CHECK( s1080.nWidth == 18 );
	CHECK( s1080.nHeight == 36 );

	const auto s2160 = gamescope::ComputeCursorTargetSize( 128, 256, 2160, 1080, 256, 256, true );
	CHECK( s2160.nWidth == 36 );
	CHECK( s2160.nHeight == 72 );
}

TEST_CASE("Oversampled threshold separates 64 px bitmaps from 72-96 px theme fallbacks", "[cursor_scale]")
{
	CHECK( 64 < gamescope::k_nOversampledCursorThreshold );
	CHECK( 72 >= gamescope::k_nOversampledCursorThreshold );
	CHECK( 96 >= gamescope::k_nOversampledCursorThreshold );
}
