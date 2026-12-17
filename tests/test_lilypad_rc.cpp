#include <catch2/catch_test_macros.hpp>

#include <Lilypad/Core/Pch.h>

namespace
{
    struct Counted : public lilypad::RcObject
    {
        static inline int s_nDestroyed = 0;
        ~Counted() { s_nDestroyed++; }
    };

    struct Hooked : public lilypad::RcObjectOverridable
    {
        int nFirstRefs = 0;
        int nLastRefs = 0;

        uint32_t AddRef() override
        {
            uint32_t uRefCount = lilypad::RcObjectOverridable::AddRef();
            if ( !uRefCount )
                nFirstRefs++;
            return uRefCount;
        }

        uint32_t Release() override
        {
            uint32_t uRefCount = lilypad::RcObjectOverridable::Release();
            if ( !uRefCount )
                nLastRefs++;
            return uRefCount;
        }
    };
}

TEST_CASE( "The last public ref drops the private ref it took", "[rc]" )
{
    Counted::s_nDestroyed = 0;
    {
        lilypad::Rc<Counted> pObject = new Counted;
        REQUIRE( pObject->GetRefCount() == 1 );
        REQUIRE( pObject->GetRefCountPrivate() == 1 );
        lilypad::Rc<Counted> pCopy = pObject;
        REQUIRE( pObject->GetRefCount() == 2 );
        REQUIRE( pCopy == pObject.get() );
        REQUIRE( !( pCopy != pObject.get() ) );
    }
    REQUIRE( Counted::s_nDestroyed == 1 );
}

TEST_CASE( "A private ref keeps the object alive without public refs", "[rc]" )
{
    Counted::s_nDestroyed = 0;
    lilypad::PrivateRc<Counted> pPrivate = new Counted;
    {
        lilypad::Rc<Counted> pPublic = pPrivate;
        REQUIRE( pPublic->HasLivePublicReferences() );
    }
    REQUIRE( Counted::s_nDestroyed == 0 );
    REQUIRE( !pPrivate->HasLivePublicReferences() );
    REQUIRE( pPrivate->HasLivePrivateReferences() );
    pPrivate = nullptr;
    REQUIRE( Counted::s_nDestroyed == 1 );
}

TEST_CASE( "Overrides see the first and last public ref", "[rc]" )
{
    lilypad::PrivateRc<Hooked> pKeep = new Hooked;
    {
        lilypad::Rc<Hooked> pA = pKeep;
        lilypad::Rc<Hooked> pB = pKeep;
    }
    {
        lilypad::Rc<Hooked> pC = pKeep;
    }
    REQUIRE( pKeep->nFirstRefs == 2 );
    REQUIRE( pKeep->nLastRefs == 2 );
}
