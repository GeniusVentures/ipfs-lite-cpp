#include "graphsync_impl.hpp"

#include <cassert>
#include <utility>
#include <fmt/chrono.h>

#include "ipfs_lite/ipld/ipld_node.hpp"
#include "network/network.hpp"
#include "local_requests.hpp"

// #include "network/network.hpp"
OUTCOME_CPP_DEFINE_CATEGORY_3( sgns::ipfs_lite::ipfs::graphsync, GraphsyncImpl::Error, e )
{
    switch ( e )
    {
        case sgns::ipfs_lite::ipfs::graphsync::GraphsyncImpl::Error::REQUEST_NOT_FOUND:
            return "The Request was not found, it has either been cleaned up or did not exist to begin with.";
    }
    return "Unknown error";
}

namespace sgns::ipfs_lite::ipfs::graphsync
{
    /// Selector that matches current node
    common::Buffer kSelectorMatcher{ 0xa1, 0x61, 0x2e, 0xa0 };

    GraphsyncImpl::GraphsyncImpl( std::shared_ptr<libp2p::Host>             host,
                                  std::shared_ptr<libp2p::basic::Scheduler> scheduler,
                                  std::shared_ptr<Network>                  network,
                                  std::shared_ptr<RequestIdGenerator>       generator,
                                  std::shared_ptr<boost::asio::io_context>  io_context ) :
        scheduler_( scheduler ),
        network_( std::move( network ) ),
        local_requests_( std::make_shared<LocalRequests>(
            std::move( scheduler ),
            [network = network_]( RequestId request_id, SharedData body )
            { network->cancelRequest( request_id, std::move( body ) ); },
            generator ) ),
        io_context_( std::move( io_context ) ),
        reqgenerator_( std::move( generator ) )
    {
        scheduler_->schedule(
            [weak_this = weak_from_this()]()
            {
                auto self = weak_this.lock();
                if ( self )
                {
                    self->cleanupOldRequests();
                }
            },
            kCleanupIntervalMs );
    }

    GraphsyncImpl::~GraphsyncImpl()
    {
        doStop();
    }

    void GraphsyncImpl::start( std::shared_ptr<merkledag::MerkleDagService> service, Graphsync::BlockCallback callback )
    {
        assert( service );
        assert( callback );

        network_->start( shared_from_this() );

        std::lock_guard<std::mutex> lock( requested_cids_mutex_ );
        service_ = service;
        block_cb_.swap( callback );
        started_ = true;
    }

    void GraphsyncImpl::stop()
    {
        // Logged here, not in doStop(): doStop() also runs from
        // ~GraphsyncImpl, and destructors must not log — during process-exit
        // teardown the logging infrastructure may already be gone.
        logger()->trace( "{}: Stopping all", __FUNCTION__ );
        doStop();
    }

    void GraphsyncImpl::doStop() noexcept
    {
        Graphsync::BlockCallback callback;
        {
            std::lock_guard<std::mutex> lock( requested_cids_mutex_ );
            if ( !started_ )
            {
                return;
            }
            started_ = false;
            callback = std::move( block_cb_ );
            service_.reset();
        }

        try
        {
            // weak, not shared_from_this(): doStop() also runs from ~GraphsyncImpl,
            // where the control block has expired and shared_from_this() throws
            // bad_weak_ptr. Network::stop() prunes expired feedbacks regardless.
            network_->stop( weak_from_this().lock() );
        }
        catch ( ... )
        {
            // Continue cancelling requests even if network teardown failed.
        }

        {
            std::lock_guard<std::mutex> lock( requested_cids_mutex_ );
            tracked_requests_.clear();
        }

        try
        {
            local_requests_->cancelAll();
        }
        catch ( ... )
        {
            // A request callback must not throw out of the destructor.
        }
    }

    Subscription GraphsyncImpl::makeRequest( const libp2p::peer::PeerId                               &peer,
                                             boost::optional<std::vector<libp2p::multi::Multiaddress>> address,
                                             const CID                                                &root_cid,
                                             gsl::span<const uint8_t>                                  selector,
                                             const std::vector<Extension>                             &extensions,
                                             RequestProgressCallback                                   callback )
    {
        if ( !started_ || !network_->canSendRequest( peer ) )
        {
            logger()->trace( "makeRequest: rejecting request to peer {}", peer.toBase58().substr( 46 ) );
            return local_requests_->newRejectedRequest( std::move( callback ) );
        }

        // Avoid allocating an ID and serializing a known duplicate. Concurrent callers
        // can still race, so check again when publishing the request below.
        if ( auto state = getRequestState( root_cid ); state && state.value() == RequestState::IN_PROGRESS )
        {
            return local_requests_->newRejectedRequest( std::move( callback ) );
        }

        // Register locally first so either stop() drains the request or we reject it here.
        auto now        = scheduler_->now();
        auto newRequest = local_requests_->newRequest( root_cid, selector, extensions, std::move( callback ) );
        if ( newRequest.request_id <= 0 )
        {
            return std::move( newRequest.subscription );
        }

        {
            std::unique_lock<std::mutex> lock( requested_cids_mutex_ );
            if ( !started_ )
            {
                lock.unlock();
                local_requests_->onResponse( newRequest.request_id, RS_REJECTED_LOCALLY, {} );
                return {};
            }

            auto it = tracked_requests_.find( root_cid );
            if ( it != tracked_requests_.end() && it->second.state == RequestState::IN_PROGRESS )
            {
                lock.unlock();
                logger()->trace( "makeRequest: already in progress for {}", root_cid.toString().value() );
                return local_requests_->rejectDuplicate( newRequest.request_id );
            }
            tracked_requests_[root_cid] = { RequestState::IN_PROGRESS, newRequest.request_id, now, now };
        }

        assert( newRequest.body );
        assert( !newRequest.body->empty() );
        logger()->trace( "makeRequest: sending request to peer {}", peer.toBase58().substr( 46 ) );
        network_->makeRequest( peer, std::move( address ), newRequest.request_id, std::move( newRequest.body ) );

        return std::move( newRequest.subscription );
    }

    void GraphsyncImpl::onResponse( const PeerId          &peer,
                                    int                    request_id,
                                    ResponseStatusCode     status,
                                    std::vector<Extension> extensions )
    {
        // TODO peer ratings according to status

        if ( !started_ )
        {
            return;
        }

        auto root_cid = local_requests_->getRequestRootCid( request_id );
        if ( root_cid )
        {
            std::lock_guard<std::mutex> lock( requested_cids_mutex_ );
            auto                        it = tracked_requests_.find( root_cid.value() );
            if ( it != tracked_requests_.end() )
            {
                // Update activity time for any response
                it->second.last_activity_time = scheduler_->now();

                if ( isTerminal( status ) )
                {
                    if ( status == RS_FULL_CONTENT )
                    {
                        // Only mark as completed if we actually received blocks
                        // (the state might already be COMPLETED from onBlock)
                        if ( it->second.state == RequestState::IN_PROGRESS )
                        {
                            // We got success response but no blocks yet - this shouldn't normally happen
                            logger()->warn( "Request {} for CID {} got RS_FULL_CONTENT but no blocks received yet",
                                            request_id,
                                            root_cid.value().toString().value() );
                        }
                        else if ( it->second.state == RequestState::COMPLETED )
                        {
                            logger()->trace( "Request {} for CID {} confirmed completed with RS_FULL_CONTENT",
                                             request_id,
                                             root_cid.value().toString().value() );
                        }
                    }
                    else
                    {
                        // Error cases
                        it->second.state = RequestState::FAILED;
                        logger()->debug( "Request {} for CID {} failed with status {}",
                                         request_id,
                                         root_cid.value().toString().value(),
                                         statusCodeToString( status ) );
                    }
                }
                else
                {
                    logger()->trace( "Request {} for CID {} received status {}",
                                     request_id,
                                     root_cid.value().toString().value(),
                                     statusCodeToString( status ) );
                }
            }
            else
            {
                logger()->warn( "onResponse for request_id {} (CID {}) but not found in tracked_requests_",
                                request_id,
                                root_cid.value().toString().value() );
            }
        }
        else
        {
            logger()->warn( "onResponse for request_id {} but could not find root CID", request_id );
        }
        local_requests_->onResponse( request_id, status, std::move( extensions ) );
    }

    void GraphsyncImpl::onBlock( const PeerId &from, const CID &root_cid, const CID &cid, common::Buffer data )
    {
        // TODO peer ratings according to status
        logger()->trace( "Got a block for CID {}", cid.toString().value() );

        // Check if this is a tracked request before processing. The network layer
        // attributes every block in a message to the first block's CID, so when one
        // message carries responses for several requests the block's own CID is the
        // real root for all but the first; fall back to it.
        Graphsync::BlockCallback callback;
        bool                     should_mark_completed = false;
        CID                      tracked_root          = root_cid;
        {
            std::lock_guard<std::mutex> lock( requested_cids_mutex_ );
            if ( !started_ || !block_cb_ )
            {
                logger()->error( "Got a block, but Graphsync Not Started" );
                return;
            }

            auto it = tracked_requests_.find( root_cid );
            if ( it == tracked_requests_.end() && cid != root_cid )
            {
                it = tracked_requests_.find( cid );
                if ( it != tracked_requests_.end() )
                {
                    tracked_root = cid;
                }
            }
            if ( it == tracked_requests_.end() )
            {
                logger()->debug( "Got a block, but we're not waiting for this root cid {} to cid{}",
                                 root_cid.toString().value(),
                                 cid.toString().value() );
                //this is not an error, it's because the request grabs other blocks as well
                return;
            }

            // Update activity time since we received a block (actual data progress)
            it->second.last_activity_time = scheduler_->now();

            // Check if we should mark as completed after the callback
            should_mark_completed = ( it->second.state == RequestState::IN_PROGRESS );
            callback              = block_cb_;
        }

        // Call the block callback first - this processes the actual data
        logger()->trace( "Block callback for CID {}", cid.toString().value() );
        callback( cid, std::move( data ) );

        // Only mark as completed AFTER the block has been successfully processed
        if ( should_mark_completed )
        {
            std::lock_guard<std::mutex> lock( requested_cids_mutex_ );
            auto                        it = tracked_requests_.find( tracked_root );
            if ( it != tracked_requests_.end() && it->second.state == RequestState::IN_PROGRESS )
            {
                it->second.state = RequestState::COMPLETED;
                logger()->trace( "Request {} for root CID {} marked as COMPLETED (block processed for CID {})",
                                 it->second.request_id,
                                 tracked_root.toString().value(),
                                 cid.toString().value() );
            }
        }
    }

    void GraphsyncImpl::onRemoteRequest( const PeerId &from, Message::Request request )
    {
        logger()->trace( "onRemoteRequest" );
        // Don't process if we're shutting down
        if ( !started_ )
        {
            logger()->trace( "onRemoteRequest Not Started" );
            return;
        }

        // Register a status holder for this instance
        std::shared_ptr<StatusHolder> status_holder = reqgenerator_->registerStatus( request.id );

        // Capture the peer and request by value since they're not shared_ptr
        PeerId           peer_copy    = from;
        Message::Request request_copy = request;

        // Safety: capture weak_ptr to self
        std::weak_ptr<GraphsyncImpl> weak_self = shared_from_this();

        // Post the task to the io_context thread pool - pass shared_ptr by value for safety
        boost::asio::post(
            *io_context_,
            [weak_self, peer_copy, request_copy, status_holder]
            {
                // Convert weak_ptr to shared_ptr to check if GraphsyncImpl is still alive
                logger()->trace( "onRemoteRequest Post" );
                auto self = weak_self.lock();
                if ( !self || !self->started_ )
                {
                    logger()->trace( "onRemoteRequest weak pointer fail" );

                    // Clean up our status holder if we still have the generator
                    if ( self )
                    {
                        self->reqgenerator_->removeStatus( request_copy.id, status_holder );
                    }
                    return;
                }

                std::shared_ptr<merkledag::MerkleDagService> service;
                {
                    std::lock_guard<std::mutex> lock( self->requested_cids_mutex_ );
                    service = self->service_.lock();
                }
                if ( !service )
                {
                    logger()->trace( "onRemoteRequest service already released" );
                    self->reqgenerator_->removeStatus( request_copy.id, status_holder );
                    return;
                }

                // Keep peer alive at the start of processing
                self->network_->keepPeerAlive( peer_copy );

                bool               send_response = true;
                ResponseStatusCode status        = RS_REQUEST_FAILED;

                auto data_handler = [&]( const CID &cid, const common::Buffer &data ) -> bool
                {
                    bool data_present = !data.empty();

                    if ( !data_present )
                    {
                        return true;
                    }

                    // Keep peer alive during block processing
                    self->network_->keepPeerAlive( peer_copy );

                    // Use the original shared_ptr directly
                    if ( !self->network_->addBlockToResponse( peer_copy, request_copy.id, cid, data ) )
                    {
                        send_response = false;
                        return false;
                    }

                    return true;
                };

                // Execute the potentially heavy selection process using original shared_ptr
                auto select_res = [&]() -> IPFS::outcome::result<size_t>
                {
                    auto internal_handler = [&data_handler]( std::shared_ptr<const ipld::IPLDNode> node ) -> bool
                    { return data_handler( node->getCID(), node->getRawBytes() ); };

                    if ( request_copy.selector.empty() )
                    {
                        // A block we don't have is "nothing selected", not a failed request:
                        // the RS_REQUEST_FAILED path below answers the peer nothing at all,
                        // leaving it to wait out its own timeout instead of failing over to
                        // another route. RS_NOT_FOUND tells it that immediately.
                        auto node = service->getNode( request_copy.root_cid );
                        if ( !node )
                        {
                            return 0;
                        }
                        internal_handler( node.value() );
                        return 1;
                    }

                    // TODO(???): change MerkleDAG service to accept CID instead of bytes
                    BOOST_OUTCOME_TRY( auto cid_encoded, request_copy.root_cid.toBytes() );
                    return service->select( cid_encoded, request_copy.selector, internal_handler );
                }();

                if ( !send_response )
                {
                    // Update status and remove our status holder
                    status_holder->status = RS_REQUEST_FAILED;
                    self->reqgenerator_->removeStatus( request_copy.id, status_holder );
                    return;
                }

                if ( !select_res )
                {
                    // Selection failed
                    status_holder->status = RS_REQUEST_FAILED;
                    self->reqgenerator_->removeStatus( request_copy.id, status_holder );
                    return;
                }

                if ( select_res.value() > 0 )
                {
                    // Content found!
                    status                = RS_FULL_CONTENT;
                    status_holder->status = RS_FULL_CONTENT;

                    // Keep peer alive before sending response
                    self->network_->keepPeerAlive( peer_copy );

                    // Verify we're still started and can send responses before attempting
                    if ( self->started_ )
                    {
                        // Send the positive response immediately
                        self->network_->sendResponse( peer_copy, request_copy.id, status, request_copy.extensions );
                    }
                    else
                    {
                        logger()->debug( "Skipping response send - GraphSync no longer started for request {}",
                                         request_copy.id );
                    }

                    // Remove all tracking for this request
                    self->reqgenerator_->removeRequest( request_copy.id );
                    return;
                }

                // No content found
                status                = RS_NOT_FOUND;
                status_holder->status = RS_NOT_FOUND;

                // Check if all other instances also reported NOT_FOUND
                if ( self->reqgenerator_->allStatusesNotFound( request_copy.id ) )
                {
                    // Keep peer alive before sending response
                    self->network_->keepPeerAlive( peer_copy );

                    // Verify we're still started before attempting to send
                    if ( self->started_ )
                    {
                        // All instances reported NOT_FOUND, safe to send the response
                        self->network_->sendResponse( peer_copy, request_copy.id, status, request_copy.extensions );
                    }
                    else
                    {
                        logger()->debug(
                            "Skipping NOT_FOUND response send - GraphSync no longer started for request {}",
                            request_copy.id );
                    }

                    // Remove all tracking for this request
                    self->reqgenerator_->removeRequest( request_copy.id );
                }
            } );
    }

    void GraphsyncImpl::cleanupOldRequests()
    {
        // Same rule as makeRequest: dispatch timeouts after the lock is released.
        std::vector<RequestId> timed_out;
        {
            std::lock_guard<std::mutex> lock( requested_cids_mutex_ );
            auto                        now = scheduler_->now();

            for ( auto it = tracked_requests_.begin(); it != tracked_requests_.end(); )
            {
                bool should_remove = it->second.state != RequestState::IN_PROGRESS;

                if ( !should_remove )
                {
                    auto time_since_activity = now - it->second.last_activity_time;
                    auto time_since_start    = now - it->second.start_time;
                    const bool stalled       = time_since_activity > kRequestActivityTimeoutMs;
                    const bool too_long      = time_since_start > ( kRequestActivityTimeoutMs * 2 );

                    if ( stalled || too_long )
                    {
                        logger()->error( "Request for CID {} {} ({}ms since activity, {}ms total) - marking as FAILED",
                                         it->first.toString().value(),
                                         stalled ? "stalled" : "exceeded maximum duration",
                                         time_since_activity,
                                         time_since_start );
                        it->second.state = RequestState::FAILED;
                        timed_out.push_back( it->second.request_id );
                        should_remove = true;
                    }
                }

                if ( should_remove )
                {
                    it = tracked_requests_.erase( it );
                }
                else
                {
                    ++it;
                }
            }
        }
        for ( auto request_id : timed_out )
        {
            local_requests_->onResponse( request_id, RS_TIMEOUT, {} );
        }
        // Reschedule the next cleanup
        scheduler_->schedule(
            [weak_this = weak_from_this()]()
            {
                auto self = weak_this.lock();
                if ( self )
                {
                    self->cleanupOldRequests();
                }
            },
            kCleanupIntervalMs );
    }

    IPFS::outcome::result<Graphsync::RequestState> GraphsyncImpl::getRequestState( const CID &root_cid ) const
    {
        std::lock_guard<std::mutex> lock( requested_cids_mutex_ );

        auto it = tracked_requests_.find( root_cid );
        if ( it == tracked_requests_.end() )
        {
            // Request not found
            return IPFS::outcome::failure( Error::REQUEST_NOT_FOUND );
        }

        return it->second.state;
    }

    boost::optional<GraphsyncImpl::RequestInfo> GraphsyncImpl::getRequestInfo( const CID &root_cid ) const
    {
        std::lock_guard<std::mutex> lock( requested_cids_mutex_ );

        auto it = tracked_requests_.find( root_cid );
        if ( it == tracked_requests_.end() )
        {
            return boost::none;
        }

        auto now = scheduler_->now();
        return RequestInfo{ it->second.state,
                            it->second.request_id,
                            now - it->second.start_time,
                            now - it->second.last_activity_time };
    }
}
