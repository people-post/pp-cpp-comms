#include "live/transport/LiveRelayAttach.h"
#include "live/types/Names.h"

namespace pp::live {

mesh::MediaRelayAttachRequest ToMediaRelayAttachRequest(const LiveRelaySeatRequest& seat,
                                                        const std::string& relay_peer_id,
                                                        const std::string& relay_multiaddr) {
  mesh::MediaRelayAttachRequest request;
  request.hop_peer_id = relay_peer_id;
  request.hop_multiaddr = relay_multiaddr;
  request.session_id = seat.session_id;
  request.auth = seat.auth;
  request.quote.session_id = seat.session_id;
  request.quote.participants = seat.participants;
  request.quote.want_up_bps = seat.up_bps;
  request.quote.want_down_bps = seat.down_bps;
  request.quote.publishers = seat.publishers;
  return request;
}

} // namespace pp::live
