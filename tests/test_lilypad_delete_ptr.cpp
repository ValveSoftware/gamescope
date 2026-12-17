#include <catch2/catch_test_macros.hpp>

#include <Lilypad/Core/Pch.h>
#include <Lilypad/Utils/DeletePtr.h>

namespace
{
    int s_nDeleted = 0;

    void CountDelete( int *pValue )
    {
        s_nDeleted++;
        delete pValue;
    }

    using CountedPtr = lilypad::DeletePtr<int, CountDelete>;
}

TEST_CASE( "DeletePtr deletes what an assignment replaces", "[delete_ptr]" )
{
    s_nDeleted = 0;

    int *pRaw = new int{ 1 };
    CountedPtr a{ pRaw };
    REQUIRE( a == pRaw );
    REQUIRE( !( a != pRaw ) );

    a = nullptr;
    REQUIRE( s_nDeleted == 1 );
    REQUIRE( a == nullptr );

    {
        CountedPtr b{ new int{ 2 } };
        CountedPtr c{ new int{ 3 } };
        b = std::move( c );
        REQUIRE( s_nDeleted == 2 );
        REQUIRE( c == nullptr );
        REQUIRE( *b == 3 );
    }
    REQUIRE( s_nDeleted == 3 );
}
