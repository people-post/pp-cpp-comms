#pragma once

#include "delivery/types/IPeerSessionStore.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"

#include "common/Error.h"
#include "messaging/types/Names.h"

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace pp::core {
class IPeerSigningKeyResolver;
} // namespace pp::core

namespace pp::messaging {

/** Chat-history responder — serve signed outbound envelopes from local thread.db. */
class ChatHistoryResponder {
public:
  using SignBytesFn = std::function<Roe<std::string>(const std::vector<uint8_t>& sign_bytes)>;

  /**
   * A page of our messages in the chat, in an order its requester can take one by one:
   * - in a private chat, what follows a number (a lower bound alone) goes out from that number on, whatever order is
   *   asked;
   * - the newest page (no upper bound, newest first: of a public chat also past a number) goes out oldest first;
   * - what is older than a number (an upper bound alone, newest first) goes out newest first: it joins on to the oldest
   *   message the requester has;
   * - a range (both bounds), or a page asked oldest first, goes out as asked.
   * A private chat's page leaves out the messages that did not go out from here (failed, or still waiting to). Two
   * messages next to each other on it are so in the chat: its requester knows that none is between them.
   * The cursor says where the next page starts: after the newest number served when the page went up from a number,
   * before the oldest when it went down.
   *
   * @param local_account_id Our Account ID: the stream the request must target, the E2E AAD and envelope sender.
   * @param local_device This device's PeerId: the served envelopes are its account copies.
   * @param sign_bytes Signs EnvelopeSigner::BuildSignBytes output with this device's key (raw; EnvelopeSigner::Sign
   *        types it).
   * @param own_card_at The `issued_at` of our newest account card, which the envelopes name (0: we hold none).
   * @param remote_peer_id The authenticated Amp peer the request came from: the request must be
   *        signed by its `requester_account_id` for this peer (PeerRequestAuth); that account's
   *        thread is served.
   * @param max_page_bytes The most the answer has as it is sent (ChatHistoryResponseToJson): what the channel it goes
   *        over takes. A page ends before the message that would pass it and says `has_more`, as one that ends at the
   *        request's limit does; it has one message at least (the largest a device seals fits a channel's).
   */
  static Roe<ChatHistoryResponse> Serve(IThreadStore& store, IPeerSessionStore& psk_store,
                                        const ChatHistoryRequest& request, const std::string& local_account_id,
                                        const std::string& local_device, const SignBytesFn& sign_bytes,
                                        int64_t own_card_at, const std::string& remote_peer_id,
                                        IPeerSigningKeyResolver& signing_keys, int64_t now_ms, size_t max_page_bytes);
};

} // namespace pp::messaging
