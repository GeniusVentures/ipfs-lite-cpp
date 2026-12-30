#include <future>

#include <gtest/gtest.h>
#include <mock/libp2p/basic/scheduler_mock.hpp>
#include <mock/libp2p/host/host_mock.hpp>

#include "ipfs_lite/ipfs/graphsync/impl/graphsync_impl.hpp"
#include "ipfs_lite/ipfs/graphsync/impl/local_requests.hpp"
#include "ipfs_lite/ipfs/graphsync/impl/network/network.hpp"
#include "ipfs_lite/ipfs/impl/in_memory_datastore.hpp"
#include "ipfs_lite/ipfs/merkledag/impl/merkledag_service_impl.hpp"

namespace sgns::ipfs_lite::ipfs::graphsync::test
{
    using namespace std::chrono_literals;
    using testing::NiceMock;

    // The bundled HostMock predates these additions to Host.
    class TestHost : public libp2p::HostMock
    {
    public:
        using Addresses = std::vector<libp2p::multi::Multiaddress>;
        using Config    = libp2p::network::ConnectionManager::Config;

        MOCK_METHOD( Addresses, getRelayAddresses, (), ( const, override ) );
        MOCK_METHOD( Addresses, getObservedAddressesReal, ( bool ), ( const, override ) );
        MOCK_METHOD( void,
                     connect,
                     ( const libp2p::peer::PeerInfo &,
                       const ConnectionResultHandler &,
                       std::chrono::milliseconds,
                       bool,
                       bool ),
                     ( override ) );
        MOCK_METHOD( libp2p::protocol::RelayAddresses &, getRelayRepository, (), ( override ) );
        MOCK_METHOD( libp2p::protocol::ObservedAddresses &, getObservedRepository, (), ( override ) );
        MOCK_METHOD( Config &, getConnectionManagerConfig, (), ( override ) );
        MOCK_METHOD( const Config &, getConnectionManagerConfig, (), ( const, override ) );
    };

    class GraphsyncStopRace : public testing::Test
    {
    protected:
        void SetUp() override
        {
            auto host    = std::make_shared<NiceMock<TestHost>>();
            auto network = std::make_shared<Network>( host, scheduler );
            auto impl    = std::make_shared<GraphsyncImpl>( host,
                                                            scheduler,
                                                            network,
                                                            std::make_shared<RequestIdGenerator>(),
                                                            std::make_shared<boost::asio::io_context>() );
            graphsync    = impl;
            feedback     = impl;

            graphsync->start( service,
                              [this]( CID received, common::Buffer block )
                              {
                                  EXPECT_EQ( received, cid );
                                  EXPECT_EQ( block, data );
                                  ++calls;
                              } );
            subscription = graphsync->makeRequest( peer, boost::none, cid, {}, {}, []( auto, auto ) {} );
            ASSERT_EQ( graphsync->getRequestState( cid ).value(), Graphsync::RequestState::IN_PROGRESS );
        }

        const PeerId         peer = PeerId::fromBase58( "QmdfTbBqBPQ7VNxZEYEj14VmRuZBkqFbiwReogJgS1zR1n" ).value();
        const common::Buffer data{ 1, 2, 3 };
        const CID            cid   = common::getCidOf( data ).value();
        size_t               calls = 0;

        std::shared_ptr<libp2p::basic::SchedulerMock> scheduler =
            std::make_shared<NiceMock<libp2p::basic::SchedulerMock>>();
        std::shared_ptr<merkledag::MerkleDagService> service =
            std::make_shared<merkledag::MerkleDagServiceImpl>( std::make_shared<InMemoryDatastore>() );
        std::shared_ptr<Graphsync>               graphsync;
        std::shared_ptr<PeerToGraphsyncFeedback> feedback;
        Subscription                             subscription;
    };

    TEST_F( GraphsyncStopRace, DeliversBlockWhileStarted )
    {
        feedback->onBlock( peer, cid, cid, data );
        EXPECT_EQ( calls, 1 );
        EXPECT_EQ( graphsync->getRequestState( cid ).value(), Graphsync::RequestState::COMPLETED );
    }

    TEST_F( GraphsyncStopRace, IgnoresBlockAfterStop )
    {
        graphsync->stop();
        EXPECT_NO_THROW( feedback->onBlock( peer, cid, cid, data ) );
        EXPECT_EQ( calls, 0 );
    }

    TEST_F( GraphsyncStopRace, TerminalErrorAfterCancellationAllowsRetry )
    {
        auto impl = std::static_pointer_cast<GraphsyncImpl>( graphsync );
        auto id   = impl->getRequestInfo( cid )->request_id;
        subscription.cancel();
        EXPECT_EQ( graphsync->getRequestState( cid ).value(), Graphsync::RequestState::IN_PROGRESS );

        feedback->onResponse( peer, id, RS_NOT_FOUND, {} );
        EXPECT_EQ( graphsync->getRequestState( cid ).value(), Graphsync::RequestState::FAILED );

        auto retry = graphsync->makeRequest( peer, boost::none, cid, {}, {}, []( auto, auto ) {} );
        EXPECT_EQ( graphsync->getRequestState( cid ).value(), Graphsync::RequestState::IN_PROGRESS );
        EXPECT_NE( impl->getRequestInfo( cid )->request_id, id );
    }

    TEST_F( GraphsyncStopRace, DuplicateIsRejectedAsynchronously )
    {
        libp2p::basic::Scheduler::Callback notify;
        ON_CALL( *scheduler, scheduleImplMockCall( testing::_, 0ms, false ) )
            .WillByDefault( [&]( auto &cb, auto, bool )
                            {
                                notify = std::move( cb );
                                return libp2p::basic::Scheduler::Handle{};
                            } );

        auto duplicate = graphsync->makeRequest( peer, boost::none, cid, {}, {}, [this]( auto status, auto )
                                                 {
                                                     EXPECT_EQ( status, RS_REJECTED_LOCALLY );
                                                     ++calls;
                                                 } );
        EXPECT_EQ( calls, 0 );
        ASSERT_TRUE( notify );
        notify();
        EXPECT_EQ( calls, 1 );
        EXPECT_EQ( graphsync->getRequestState( cid ).value(), Graphsync::RequestState::IN_PROGRESS );
    }

    TEST_F( GraphsyncStopRace, DuplicateAfterFirstCheckIsRejectedOnce )
    {
        auto         other = common::getCidOf( common::Buffer{ 4, 5, 6 } ).value();
        Subscription winner;
        // Publish a competing request between the first duplicate check and registration.
        EXPECT_CALL( *scheduler, nowMockCall() )
            .WillOnce( [&]
                       {
                           winner = graphsync->makeRequest( peer, boost::none, other, {}, {}, []( auto, auto ) {} );
                           return 0ms;
                       } )
            .WillOnce( testing::Return( 0ms ) );

        libp2p::basic::Scheduler::Callback notify;
        ON_CALL( *scheduler, scheduleImplMockCall( testing::_, 0ms, false ) )
            .WillByDefault( [&]( auto &cb, auto, bool )
                            {
                                notify = std::move( cb );
                                return libp2p::basic::Scheduler::Handle{};
                            } );
        auto duplicate = graphsync->makeRequest( peer, boost::none, other, {}, {}, [this]( auto status, auto )
                                                 {
                                                     EXPECT_EQ( status, RS_REJECTED_LOCALLY );
                                                     ++calls;
                                                 } );
        EXPECT_EQ( calls, 0 );
        ASSERT_TRUE( notify );
        notify();
        EXPECT_EQ( calls, 1 );
        EXPECT_EQ( graphsync->getRequestState( other ).value(), Graphsync::RequestState::IN_PROGRESS );
        graphsync->stop();
        EXPECT_EQ( calls, 1 );
    }

    TEST_F( GraphsyncStopRace, StopDuringMakeRequest )
    {
        auto              other = common::getCidOf( common::Buffer{ 4, 5, 6 } ).value();
        std::future<void> stopped;
        EXPECT_CALL( *scheduler, nowMockCall() )
            .WillOnce( [&]
                       {
                           stopped = std::async( std::launch::async, [this] { graphsync->stop(); } );
                           EXPECT_EQ( stopped.wait_for( 2s ), std::future_status::ready );
                           return 0ms;
                       } );

        auto request = graphsync->makeRequest( peer, boost::none, other, {}, {}, [this]( auto status, auto )
                                               {
                                                   EXPECT_EQ( status, RS_REJECTED_LOCALLY );
                                                   ++calls;
                                               } );
        ASSERT_TRUE( stopped.valid() );
        stopped.get();
        EXPECT_FALSE( graphsync->getRequestState( other ) );
        EXPECT_EQ( calls, 1 );
    }

    TEST_F( GraphsyncStopRace, StopDuringBlockDelivery )
    {
        auto              closing_peer = std::make_shared<std::promise<void>>();
        std::future<void> stopped;

        // Peer close schedules a notification after the old doStop() cleared block_cb_.
        EXPECT_CALL( *scheduler, scheduleImplMockCall( testing::_, 0ms, true ) )
            .WillOnce( [closing_peer]( auto &, auto, bool )
                       {
                           closing_peer->set_value();
                           return libp2p::basic::Scheduler::Handle{};
                       } );
        EXPECT_CALL( *scheduler, nowMockCall() )
            .WillOnce( [&]
                       {
                           stopped = std::async( std::launch::async, [this] { graphsync->stop(); } );
                           // onBlock holds the mutex that stop now needs before closing the peer.
                           closing_peer->get_future().wait_for( 1s );
                           return 0ms;
                       } );

        EXPECT_NO_THROW( feedback->onBlock( peer, cid, cid, data ) );
        ASSERT_TRUE( stopped.valid() );
        stopped.get();
        EXPECT_EQ( calls, 1 );
    }
}
