
addtest(graphsync_acceptance_test
    graphsync_acceptance_test.cpp
    graphsync_acceptance_common.cpp
    )
target_link_libraries(graphsync_acceptance_test
    graphsync
    ipfs_merkledag_service
    p2p::asio_scheduler
    Boost::date_time
    Boost::regex
    ${WIN_CRYPT_LIBRARY}
    )
set_target_properties(graphsync_acceptance_test PROPERTIES LINK_FLAGS "/FORCE:MULTIPLE")

addtest(graphsync_extension_test
    extensions_test.cpp
    )
target_link_libraries(graphsync_extension_test
    graphsync
    )
set_target_properties(graphsync_extension_test PROPERTIES LINK_FLAGS "/FORCE:MULTIPLE")

addtest(graphsync_stop_race_test
    graphsync_stop_race_test.cpp
    )
target_link_libraries(graphsync_stop_race_test
    graphsync
    ipfs_merkledag_service
    p2p::p2p_basic_scheduler
    p2p::p2p_multiaddress
    p2p::p2p_peer_id
    p2p::p2p_varint_reader
    GTest::gmock
    )

addtest(local_requests_test
    local_requests_test.cpp
    )
target_link_libraries(local_requests_test
    graphsync
    p2p::p2p_basic_scheduler
    GTest::gmock
    )
