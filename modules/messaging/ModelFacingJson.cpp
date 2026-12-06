#include "messaging/ModelFacingJson.h"

#include "delivery/types/MessagingJson.h"
#include "conversation/types/ThreadJson.h"
#include "core/people/ContactJson.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

Object ContactForModel(const Contact& contact) {
  Object local;
  local.set("trust", TrustLevelToString(contact.local.trust));
  Object remote;
  remote.set("nickname", contact.remote.nickname);
  Object out;
  out.set("id", contact.id);
  out.set("local", local);
  out.set("remote", remote);
  return out;
}

Object ThreadForModel(const Thread& thread) {
  Object json = ThreadToJson(thread);
  json.erase("preview");             // message content
  json.erase("peer_identity_value"); // the peer's account / key identifier
  return json;
}

} // namespace pp::messaging
