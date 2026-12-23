#include <catch2/catch_test_macros.hpp>

#include <Lilypad/Core/Pch.h>
#include <Lilypad/Utils/Fd.h>

#include <sys/mman.h>

using namespace lilypad;

TEST_CASE( "CopyableFd moves its descriptor and copies a new one", "[fd]" )
{
    CopyableFd first{ memfd_create( "lilypad-test-fd", MFD_CLOEXEC ) };
    REQUIRE( first.valid() );
    const int nFd = *first;

    CopyableFd moved{ std::move( first ) };
    REQUIRE( *moved == nFd );
    REQUIRE( !first.valid() );

    CopyableFd assigned;
    assigned = std::move( moved );
    REQUIRE( *assigned == nFd );
    REQUIRE( !moved.valid() );

    CopyableFd copy{ assigned };
    REQUIRE( copy.valid() );
    REQUIRE( *copy != nFd );
}
