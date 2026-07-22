#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "color_helpers_impl.h"

namespace
{
void RequireColor( const glm::vec3 &actual, const glm::vec3 &expected, float tolerance )
{
	for ( int channel = 0; channel < 3; ++channel )
	{
		INFO( "channel " << channel << ": " << actual[channel] << " expected " << expected[channel] );
		REQUIRE( std::isfinite( actual[channel] ) );
		REQUIRE( std::abs( actual[channel] - expected[channel] ) < tolerance );
	}
}
}

TEST_CASE( "SDR saturation targets the panel primaries in an HDR container", "[color_helpers]" )
{
	const float wideness = GENERATE( 0.f, 0.5f );
	CAPTURE( wideness );
	displaycolorimetry_t source;
	colormapping_t mapping;
	buildSDRColorimetry( &source, &mapping, wideness, displaycolorimetry_709 );
	tonemapping_t tonemapping;
	tonemapping.g22_luminance = 100.f;
	lut3d_t lut;
	calcColorTransform<rendervulkan::s_nLutEdgeSize3d>( nullptr, 0, &lut,
		source, EOTF_Gamma22, displaycolorimetry_2020, EOTF_PQ, displaycolorimetry_709,
		glm::vec2( 0.f ), k_EChromaticAdapatationMethod_XYZ,
		mapping, nightmode_t{}, tonemapping, nullptr, 1.f );
	const int edge = rendervulkan::s_nLutEdgeSize3d;
	const int last = edge - 1;
	struct Sample
	{
		int r, g, b;
		glm::vec3 nits;
	};
	// Rec.709 primaries expressed in linear BT.2020 at a 100-nit reference white.
	const Sample samples[] = {
		{ last, 0, 0, { 62.74039f, 6.90973f, 1.63914f } },
		{ 0, last, 0, { 32.92830f, 91.95404f, 8.80132f } },
		{ 0, 0, last, { 4.33131f, 1.13624f, 89.55954f } },
		{ last, last, last, { 100.f, 100.f, 100.f } },
		{ 0, 0, 0, { 0.f, 0.f, 0.f } },
	};
	for ( const auto &sample : samples )
	{
		CAPTURE( sample.r, sample.g, sample.b );
		const auto &encoded = lut.data[sample.r + edge * ( sample.g + edge * sample.b )];
		RequireColor( pq_to_nits( encoded ), sample.nits, 0.02f );
	}
}

TEST_CASE( "Real display gamuts are plausible", "[color_helpers]" )
{
	REQUIRE( BIsPlausibleColorimetry( displaycolorimetry_709 ) );
	REQUIRE( BIsPlausibleColorimetry( displaycolorimetry_2020 ) );
	REQUIRE( BIsPlausibleColorimetry( displaycolorimetry_widegamutgeneric ) );
	REQUIRE( BIsPlausibleColorimetry( displaycolorimetry_steamdeck_spec ) );
}

TEST_CASE( "Corrupt EDID colorimetry is implausible", "[color_helpers]" )
{
	const glm::vec2 r = displaycolorimetry_709.primaries.r;
	const glm::vec2 g = displaycolorimetry_709.primaries.g;
	const glm::vec2 b = displaycolorimetry_709.primaries.b;
	const glm::vec2 w = displaycolorimetry_709.white;

	const displaycolorimetry_t corrupt[] = {
		{ { r, b, g }, w },
		{ { g, r, b }, w },
		{ { b, g, r }, w },
		{ { g, b, r }, w },
		{ { b, r, g }, w },
		{ { r, g, g }, w },
		{ { glm::vec2( r.x ), g, b }, w },
		{ { r, g, b }, glm::vec2( 0.f ) },
		// This is the colorimetry of the CHO0030 HDR TV.
		{ { { 0.6376f, 0.3486f }, { 0.2851f, 0.5898f }, { 0.1406f, 0.7314f } }, { 0.3115f, 0.3271f } },
	};
	for ( const auto &colorimetry : corrupt )
	{
		CAPTURE( &colorimetry - corrupt );
		REQUIRE_FALSE( BIsPlausibleColorimetry( colorimetry ) );
	}
}
