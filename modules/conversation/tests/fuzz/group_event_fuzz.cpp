// A group's events as its members send them (GroupMembershipCodec): an invite and its answers, who joined, left and was
// removed, a new owner, role, preset, title and picture. Each that is read is written and read again as the same.

#include "conversation/GroupMembershipCodec.h"
#include "delivery/testing/FuzzChecks.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

using namespace pp::conversation;
using Codec = GroupMembershipCodec;

namespace {

/** CheckReadsBack on an event whose detail `write` says, under the control type it came with. */
template <typename Read, typename Write, typename Same = std::equal_to<>>
void CheckEvent(const ThreadMessage& message, const Read& read, const Write& write, const Same& same = {}) {
  const auto write_event = [&](const auto& event) -> pp::Roe<ThreadMessage> {
    const pp::Roe<std::string> detail = write(event);
    if (!detail) {
      return detail.error();
    }
    const std::string type = GroupMembershipControlTypeToWire(*Codec::ControlTypeFromMessage(message));
    return pp::delivery::SystemMessageOf({.control_type = type, .detail = *detail, .words = {}, .from = {}}, {}, "m");
  };
  pp::delivery::testing::CheckReadsBack(message, read, write_event, same);
}

/** An owner that is the inviter is not said. */
bool SameInvite(GroupInvitePayload read, GroupInvitePayload again) {
  read.owner_identity = read.Owner();
  again.owner_identity = again.Owner();
  return read == again;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const ThreadMessage message = pp::delivery::testing::SystemMessageOfInput(data, size);
  CheckEvent(message, Codec::DecodeInviteFromMessage, Codec::EncodeInvite, SameInvite);
  CheckEvent(message, Codec::DecodeInviteResponseFromMessage, [](const Codec::InviteResponsePayload& p) {
    return Codec::EncodeInviteRefused(p.invite_nonce, p.group_id, p.reason);
  });
  CheckEvent(message, Codec::DecodeMemberJoinedFromMessage,
             [](const Codec::MemberJoinedPayload& p) { return Codec::EncodeMemberJoined(p); });
  CheckEvent(message, Codec::DecodeMemberLeftFromMessage, [](const Codec::MemberLeftPayload& p) {
    return Codec::EncodeMemberLeft(p.group_id, p.member_identity, p.roster_epoch);
  });
  CheckEvent(message, Codec::DecodeMemberRemovedFromMessage, [](const Codec::MemberRemovedPayload& p) {
    return Codec::EncodeMemberRemoved(p.group_id, p.member_identity, p.roster_epoch, p.removed_by);
  });
  CheckEvent(message, Codec::DecodeOwnerTransferredFromMessage, [](const Codec::OwnerTransferredPayload& p) {
    return Codec::EncodeOwnerTransferred(p.group_id, p.new_owner_identity, p.roster_epoch, p.leave_previous);
  });
  CheckEvent(message, Codec::DecodeMemberRoleChangedFromMessage, Codec::EncodeMemberRoleChanged);
  CheckEvent(message, Codec::DecodeGroupPresetChangedFromMessage, Codec::EncodeGroupPresetChanged);
  CheckEvent(message, Codec::DecodeGroupRenamedFromMessage, [](const Codec::GroupRenamedPayload& p) {
    return Codec::EncodeGroupRenamed(p.group_id, p.title, p.roster_epoch, p.title_version);
  });
  CheckEvent(message, Codec::DecodeGroupPictureChangedFromMessage, Codec::EncodeGroupPictureChanged);
  CheckEvent(message, Codec::DecodeGroupChangesLostFromMessage, Codec::EncodeGroupChangesLost);
  return 0;
}
