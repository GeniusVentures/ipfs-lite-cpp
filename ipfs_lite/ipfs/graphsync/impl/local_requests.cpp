#include <cassert>
#include <limits>

#include "local_requests.hpp"

namespace sgns::ipfs_lite::ipfs::graphsync
{

    LocalRequests::LocalRequests( std::shared_ptr<libp2p::basic::Scheduler> scheduler,
                                  CancelRequestFn                           cancel_fn,
                                  std::shared_ptr<RequestIdGenerator>       generator ) :
        scheduler_( std::move( scheduler ) ),
        cancel_fn_( std::move( cancel_fn ) ),
        id_generator_( std::move( generator ) )
    {
        assert( scheduler_ );
        assert( cancel_fn_ );
    }

    LocalRequests::NewRequest LocalRequests::newRequest( const CID                         &root_cid,
                                                         gsl::span<const uint8_t>           selector,
                                                         const std::vector<Extension>      &extensions,
                                                         Graphsync::RequestProgressCallback callback )
    {
        NewRequest                   ctx;
        std::unique_lock<std::mutex> lock( mutex_ );
        ctx.request_id = nextRequestId();
        if ( ctx.request_id == 0 )
        {
            lock.unlock();
            logger()->error( "{}: request ids exhausted", __FUNCTION__ );
            return rejectRequest( std::move( callback ) );
        }

        request_builder_.addRequest( ctx.request_id, root_cid, selector, extensions );
        auto serialize_res = request_builder_.serialize();
        request_builder_.clear();
        if ( !serialize_res )
        {
            lock.unlock();
            logger()->error( "{}: serialize failed", __FUNCTION__ );
            return rejectRequest( std::move( callback ) );
        }

        ctx.subscription                = Subscription( ctx.request_id, weak_from_this() );
        ctx.body                        = std::move( serialize_res.value() );
        request_to_cid_[ctx.request_id] = root_cid;
        active_requests_[ctx.request_id].swap( callback );

        logger()->trace( "{}: id={}", __FUNCTION__, ctx.request_id );

        return ctx;
    }

    Subscription LocalRequests::newRejectedRequest( Graphsync::RequestProgressCallback callback )
    {
        return rejectRequest( std::move( callback ) ).subscription;
    }

    Subscription LocalRequests::rejectDuplicate( RequestId request_id )
    {
        return rejectRequest( {}, request_id ).subscription;
    }

    LocalRequests::NewRequest LocalRequests::rejectRequest( Graphsync::RequestProgressCallback callback,
                                                            RequestId                          active_id )
    {
        NewRequest ctx;
        bool       schedule;
        {
            std::lock_guard<std::mutex> lock( mutex_ );
            if ( active_id > 0 )
            {
                auto it = active_requests_.find( active_id );
                if ( it == active_requests_.end() )
                {
                    return ctx;
                }
                callback.swap( it->second );
                active_requests_.erase( it );
                request_to_cid_.erase( active_id );
            }

            // A subscription can outlive its notification. Don't reuse its ticket on the next batch.
            do
            {
                if ( current_rejected_request_id_ == std::numeric_limits<RequestId>::min() )
                {
                    current_rejected_request_id_ = 0;
                }
                ctx.request_id = --current_rejected_request_id_;
            } while ( rejected_requests_.count( ctx.request_id ) != 0 );
            rejected_requests_[ctx.request_id].swap( callback );
            schedule                   = !rejected_notify_scheduled_;
            rejected_notify_scheduled_ = true;
        }
        ctx.subscription = Subscription( ctx.request_id, weak_from_this() );
        if ( schedule )
        {
            scheduler_->schedule(
                [wptr = weak_from_this()]
                {
                    if ( auto self = wptr.lock() )
                    {
                        std::static_pointer_cast<LocalRequests>( self )->notifyRejectedRequests();
                    }
                } );
        }
        return ctx;
    }

    void LocalRequests::onResponse( RequestId request_id, ResponseStatusCode status, std::vector<Extension> extensions )
    {
        const bool                         terminal = isTerminal( status );
        Graphsync::RequestProgressCallback cb;
        {
            std::lock_guard<std::mutex> lock( mutex_ );
            if ( terminal )
            {
                request_to_cid_.erase( request_id );
            }
            auto it = active_requests_.find( request_id );
            if ( it == active_requests_.end() )
            {
                logger()->error( "{}: cannot find request, id={}", __FUNCTION__, request_id );
                return;
            }
            if ( terminal )
            {
                cb.swap( it->second );
                active_requests_.erase( it );
            }
            else
            {
                cb = it->second;
            }
        }
        cb( status, std::move( extensions ) );
    }

    void LocalRequests::notifyCancelled( const RequestMap &requests )
    {
        for ( const auto &[_, cb] : requests )
        {
            try
            {
                cb( RS_REJECTED_LOCALLY, {} );
            }
            catch ( ... )
            {
                // Continue draining even during ~GraphsyncImpl(), when logging may be unavailable.
            }
        }
    }

    void LocalRequests::notifyRejectedRequests()
    {
        RequestMap rejected;
        {
            std::lock_guard<std::mutex> lock( mutex_ );
            rejected.swap( rejected_requests_ );
            rejected_notify_scheduled_ = false;
        }
        notifyCancelled( rejected );
    }

    void LocalRequests::cancelAll()
    {
        RequestMap active;
        RequestMap rejected;
        {
            std::lock_guard<std::mutex> lock( mutex_ );
            active.swap( active_requests_ );
            rejected.swap( rejected_requests_ );
            request_to_cid_.clear();
            rejected_notify_scheduled_ = false;
        }
        notifyCancelled( active );
        notifyCancelled( rejected );
    }

    void LocalRequests::unsubscribe( uint64_t ticket )
    {
        auto                  request_id = static_cast<RequestId>( ticket );
        RequestMap::node_type removed;
        SharedData            body;
        {
            std::lock_guard<std::mutex> lock( mutex_ );
            if ( request_id < 0 )
            {
                removed = rejected_requests_.extract( request_id );
                return;
            }

            removed = active_requests_.extract( request_id );
            if ( removed.empty() )
            {
                return;
            }
            // Network cancellation can be a no-op. Keep the CID for a late terminal response.
            request_builder_.addCancelRequest( request_id );
            auto serialize_res = request_builder_.serialize();
            request_builder_.clear();
            if ( serialize_res )
            {
                body = std::move( serialize_res.value() );
            }
        }
        cancel_fn_( request_id, std::move( body ) );
    }

    RequestId LocalRequests::nextRequestId()
    {
        RequestId id = id_generator_->next();
        if ( id > 0 && request_to_cid_.count( id ) == 0 )
        {
            return id;
        }

        // In the highly unlikely case of collision, search for an unused ID
        id = 1;
        while ( request_to_cid_.count( id ) != 0 )
        {
            if ( id == std::numeric_limits<RequestId>::max() )
            {
                return 0; // exhausted
            }
            ++id;
        }
        return id;
    }

    boost::optional<CID> LocalRequests::getRequestRootCid( RequestId request_id ) const
    {
        std::lock_guard<std::mutex> lock( mutex_ );
        auto                        it = request_to_cid_.find( request_id );
        if ( it != request_to_cid_.end() )
        {
            return it->second;
        }
        return boost::none;
    }

}
