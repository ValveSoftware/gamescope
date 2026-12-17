#include <catch2/catch_test_macros.hpp>

#include <Lilypad/Core/Pch.h>
#include <Lilypad/Utils/Region.h>

using lilypad::Region;

TEST_CASE( "Region set operations", "[region]" )
{
    Region region{ 0, 0, 100, 100 };
    REQUIRE( region.ContainsPoint( 0, 0 ) );
    REQUIRE( region.ContainsPoint( 99, 99 ) );
    REQUIRE( !region.ContainsPoint( 100, 100 ) );

    region.Subtract( Region{ 10, 10, 20, 20 } );
    REQUIRE( !region.ContainsPoint( 15, 15 ) );
    REQUIRE( region.ContainsPoint( 30, 30 ) );

    region.Union( Region{ 200, 0, 10, 10 } );
    REQUIRE( region.ContainsPoint( 205, 5 ) );

    region.Translate( -200, 0 );
    REQUIRE( region.ContainsPoint( 5, 5 ) );
    REQUIRE( region.ContainsPoint( -150, 50 ) );

    region.Intersect( Region{ 0, 0, 10, 10 } );
    REQUIRE( region.ContainsPoint( 5, 5 ) );
    REQUIRE( !region.ContainsPoint( -150, 50 ) );

    REQUIRE( !Region::Subtract( region, region ).ContainsPoint( 5, 5 ) );
}

TEST_CASE( "Region copies own their rectangles", "[region]" )
{
    Region a{ 0, 0, 10, 10 };
    a.Union( Region{ 20, 20, 10, 10 } );

    Region b = a;
    b.Subtract( Region{ 0, 0, 10, 10 } );
    REQUIRE( a.ContainsPoint( 5, 5 ) );
    REQUIRE( !b.ContainsPoint( 5, 5 ) );
}

TEST_CASE( "Region::Max covers every point", "[region]" )
{
    Region max = Region::Max;
    REQUIRE( max.ContainsPoint( 0, 0 ) );
    REQUIRE( max.ContainsPoint( -100000, 100000 ) );
    REQUIRE( Region::Intersect( max, Region{ 5, 5, 10, 10 } ).ContainsPoint( 7, 7 ) );
}
