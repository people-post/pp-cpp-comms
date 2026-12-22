#pragma once
// Deprecated: the old names of peer_rpc/PeerRpc.h's declarations in `pp::delivery`, for one release (records-off-network
// R4; pp-specs CS002: a module's namespace is `pp::<module>`). Write `pp::peer_rpc::…`. This header goes in a later
// release; nothing inside comms uses these names (scripts/check/check_module_edges.py). PeerRpc.h includes it at its
// end, so the names are there for whoever includes PeerRpc.h.
#include "peer_rpc/PeerRpc.h"

namespace pp::delivery {
using PeerRpcErr = ::pp::peer_rpc::PeerRpcErr;
using PeerRpcFailure = ::pp::peer_rpc::PeerRpcFailure;
using PeerRpcRoe = ::pp::peer_rpc::PeerRpcRoe;
using PeerRpcRequest = ::pp::peer_rpc::PeerRpcRequest;
using ::pp::peer_rpc::AskPeer;
using ::pp::peer_rpc::AskPeerAndWait;
using PeerRpcReply = ::pp::peer_rpc::PeerRpcReply;
using PeerRpcServer = ::pp::peer_rpc::PeerRpcServer;
} // namespace pp::delivery
