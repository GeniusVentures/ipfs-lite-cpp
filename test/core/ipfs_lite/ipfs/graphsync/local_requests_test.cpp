#include <atomic>
#include <future>
#include <stdexcept>

#include <gtest/gtest.h>
#include <mock/libp2p/basic/scheduler_mock.hpp>

#include "ipfs_lite/ipfs/graphsync/impl/local_requests.hpp"

namespace sgns::ipfs_lite::ipfs::graphsync::test
{
    using namespace std::chrono_literals;
    using libp2p::basic::Scheduler;
    using libp2p::basic::SchedulerMock;

    class LocalRequestsTest : public testing::Test
    {
    protected:
        const CID cid = common::getCidOf( common::Buffer{ 1, 2, 3 } ).value();

        std::shared_ptr<SchedulerMock> scheduler = std::make_shared<testing::NiceMock<SchedulerMock>>();
        std::shared_ptr<LocalRequests> requests  = std::make_shared<LocalRequests>(
            scheduler,
            [this]( RequestId id, SharedData body )
            {
                EXPECT_TRUE( body );
                EXPECT_TRUE( requests->getRequestRootCid( id ) == cid );
                ++cancels;
            },
            std::make_shared<RequestIdGenerator>() );
        size_t cancels = 0;
    };

    TEST_F( LocalRequestsTest, TerminalResponseRacesWithShutdown )
    {
        std::atomic<int> calls{ 0 };
        auto request = requests->newRequest(
            cid,
            {},
            {},
            [&]( auto status, auto )
            {
                EXPECT_TRUE( status == RS_FULL_CONTENT || status == RS_REJECTED_LOCALLY );
                ++calls;
            } );
        std::promise<void> start;
        auto response = std::async( std::launch::async,
                                    [&]
                                    {
                                        start.get_future().wait();
                                        requests->onResponse( request.request_id, RS_FULL_CONTENT, {} );
                                    } );
        start.set_value();
        requests->cancelAll();
        response.get();

        EXPECT_EQ( calls.load(), 1 );
        EXPECT_FALSE( requests->getRequestRootCid( request.request_id ) );
    }

    TEST_F( LocalRequestsTest, CancelAllDrainsBothQueuesEvenIfCallbackThrows )
    {
        std::vector<int> calls;
        auto rejected = requests->newRejectedRequest( [&]( auto, auto ) { calls.push_back( 3 ); } );
        auto first    = requests->newRequest( cid, {}, {}, [&]( auto, auto )
                                              {
                                                  calls.push_back( 1 );
                                                  rejected.cancel();
                                                  throw std::runtime_error( "callback failed" );
                                              } );
        auto second   = requests->newRequest( cid, {}, {}, [&]( auto status, auto )
                                              {
                                                  EXPECT_EQ( status, RS_REJECTED_LOCALLY );
                                                  calls.push_back( 2 );
                                              } );

        EXPECT_NO_THROW( requests->cancelAll() );
        requests->cancelAll();
        EXPECT_THAT( calls, testing::UnorderedElementsAre( 1, 2, 3 ) );
        EXPECT_FALSE( requests->getRequestRootCid( first.request_id ) );
        EXPECT_FALSE( requests->getRequestRootCid( second.request_id ) );
    }

    TEST_F( LocalRequestsTest, UnsubscribeCanDestroyAnotherSubscription )
    {
        auto inner = requests->newRequest( cid, {}, {}, []( auto, auto ) {} );
        auto outer = requests->newRequest(
            cid, {}, {}, [sub = std::make_shared<Subscription>( std::move( inner.subscription ) )]( auto, auto ) {} );

        outer.subscription.cancel();
        EXPECT_EQ( cancels, 2 );
    }

    TEST_F( LocalRequestsTest, CancelledRequestKeepsCidUntilTerminalResponse )
    {
        auto request = requests->newRequest( cid, {}, {}, []( auto, auto ) { FAIL(); } );
        request.subscription.cancel();
        requests->onResponse( request.request_id, RS_PARTIAL_RESPONSE, {} );
        EXPECT_TRUE( requests->getRequestRootCid( request.request_id ) == cid );
        requests->onResponse( request.request_id, RS_NOT_FOUND, {} );
        EXPECT_FALSE( requests->getRequestRootCid( request.request_id ) );
    }

    TEST_F( LocalRequestsTest, RejectionsAreBatchedAndOldTicketsCannotCancelTheNextBatch )
    {
        Scheduler::Callback notify;
        EXPECT_CALL( *scheduler, scheduleImplMockCall( testing::_, 0ms, false ) )
            .Times( 2 )
            .WillRepeatedly( [&]( auto &cb, auto, bool )
                             {
                                 notify = std::move( cb );
                                 return Scheduler::Handle{};
                             } );

        int  calls = 0;
        auto count = [&]( auto status, auto )
        {
            EXPECT_EQ( status, RS_REJECTED_LOCALLY );
            ++calls;
        };
        auto first  = requests->newRejectedRequest( count );
        auto second = requests->newRejectedRequest( count );
        ASSERT_TRUE( notify );
        notify();
        EXPECT_EQ( calls, 2 );

        auto third = requests->newRejectedRequest( count );
        first.cancel();
        notify();
        EXPECT_EQ( calls, 3 );
    }
}
