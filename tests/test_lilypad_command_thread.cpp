#include <catch2/catch_test_macros.hpp>

#include <Lilypad/Core/Pch.h>
#include <Lilypad/Utils/CommandThread.h>

#include <atomic>
#include <vector>

TEST_CASE( "CommandThread runs commands in order on its own thread", "[command_thread]" )
{
    std::vector<int> order;
    pthread_t ran = pthread_self();

    {
        lilypad::CommandThread thread;
        for ( int i = 0; i < 100; i++ )
            thread.Emit( [&order, i] { order.push_back( i ); } );
        thread.EmitAndWait( [&ran] { ran = pthread_self(); } );

        REQUIRE( order.size() == 100 );
        REQUIRE( pthread_equal( ran, thread.GetThreadHandle() ) );
        REQUIRE( !pthread_equal( ran, pthread_self() ) );
    }

    for ( int i = 0; i < 100; i++ )
        REQUIRE( order[i] == i );
}

TEST_CASE( "CommandThread services once per batch", "[command_thread]" )
{
    std::atomic<int> nServiced = 0;
    std::atomic<int> nRan = 0;

    {
        lilypad::CommandThread thread{ [&nServiced] { nServiced++; } };
        thread.EmitAndWait( [&thread, &nRan]
        {
            // Queued during dispatch, which puts them in the next batch together.
            for ( int i = 0; i < 10; i++ )
                thread.Emit( [&nRan] { nRan++; } );
        } );
        thread.Sync();
    }

    REQUIRE( nRan == 10 );
    REQUIRE( nServiced >= 3 );
    REQUIRE( nServiced <= 4 );
}

TEST_CASE( "CommandThread runs what was queued before it shut down", "[command_thread]" )
{
    int nRan = 0;

    {
        lilypad::CommandThread thread;
        thread.Emit( [&nRan] { nRan++; } );
        thread.Shutdown();
    }

    REQUIRE( nRan == 1 );
}
