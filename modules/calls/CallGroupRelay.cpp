#include "calls/CallGroupRelay.h"

#include "calls/types/Names.h"

namespace pp::calls {

GroupRelayStep DecideGroupRelayNotice(const CallGroupRelay& known, const CallGroupRelayDetail& notice,
                                      const std::string& sender, const std::string& owner,
                                      const std::string& relay_now) {
  if (owner.empty() || sender != owner || notice.owner != sender || notice.relay.empty() || notice.version == 0) {
    return GroupRelayStep::Ignore;
  }
  if (known.owner == notice.owner && notice.version <= known.version) {
    return GroupRelayStep::Ignore; // the same owner's older (or repeated) word
  }
  return notice.relay == relay_now ? GroupRelayStep::Record : GroupRelayStep::Move;
}

bool OwnerAttachIsAMove(const CallGroupRelay& known, const std::string& owner) {
  return owner.empty() || known.owner != owner;
}

CallGroupRelayDetail NextGroupRelay(const CallGroupRelay& known, const std::string& call_id, const std::string& relay,
                                    const std::string& relay_multiaddr, const std::string& owner) {
  CallGroupRelayDetail next;
  next.call_id = call_id;
  next.version = known.version + 1;
  next.relay = relay;
  next.relay_multiaddr = relay_multiaddr;
  next.owner = owner;
  return next;
}

CallGroupRelay GroupRelayOf(const CallGroupRelayDetail& notice) {
  return CallGroupRelay{notice.version, notice.relay, notice.relay_multiaddr, notice.owner};
}

} // namespace pp::calls
