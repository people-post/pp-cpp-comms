// Joining a group by its link: the request anyone with the link can send, and its answers (group_link_join::Parse); and
// the link itself, found in a text (group_invite_link::Find). Each that is read is written and read again as the same.

#include "conversation/GroupLinkJoin.h"
#include "conversation/types/GroupInviteLink.h"
#include "delivery/testing/FuzzChecks.h"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace pp::conversation;
using pp::delivery::testing::CheckReadsBack;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  CheckReadsBack(pp::delivery::testing::SystemMessageOfInput(data, size), group_link_join::Parse,
                 group_link_join::Build);
  CheckReadsBack(std::string(reinterpret_cast<const char*>(data), size), group_invite_link::Find,
                 group_invite_link::Encode);
  return 0;
}
