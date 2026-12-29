#pragma once

#include "conversation/types/GroupTypes.h"
#include "conversation/types/ThreadTypes.h"
#include "delivery/types/SendRelayOptions.h"

#include "common/Error.h"
#include "common/Value.h"

#include <optional>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** Encode/decode group membership system payloads (detail JSON in ChatPayload). */
class GroupMembershipCodec {
public:
  static Roe<std::string> EncodeInvite(const GroupInvitePayload& payload);
  static Roe<GroupInvitePayload> DecodeInvite(const std::string& detail_json);

  static Roe<std::string> EncodeInviteResponse(const std::string& invite_nonce, const std::string& group_id);
  static Roe<std::pair<std::string, std::string>> DecodeInviteResponse(const std::string& detail_json);
  /** `group_invite_refused`: `{ group_id, invite_nonce, reason }`. */
  static Roe<std::string> EncodeInviteRefused(const std::string& invite_nonce, const std::string& group_id,
                                              const std::string& reason);
  struct InviteResponsePayload {
    std::string invite_nonce;
    std::string group_id;
    GroupMembershipControlType control_type = GroupMembershipControlType::GroupInviteAccept;
    /** A refusal's reason (`group_full`); empty for an accept or decline. */
    std::string reason;

    bool operator==(const InviteResponsePayload&) const = default;
  };
  static Roe<InviteResponsePayload> DecodeInviteResponseFromMessage(const ThreadMessage& message);

  struct MemberJoinedEntry {
    std::string member_identity;
    MemberRole role = MemberRole::Member;
    /**
     * The member's card as the owner keeps it (CarriedCardJson), so members key each other with no
     * lookup. Unchecked here: the receiver keeps it only for `member_identity`, once it proves itself.
     */
    std::optional<Object> card;

    bool operator==(const MemberJoinedEntry&) const = default;
  };
  struct MemberJoinedPayload {
    std::string group_id;
    std::string member_identity;
    MemberRole role = MemberRole::Member;
    uint64_t roster_epoch = 0;
    /** Optional full roster snapshot (late-joiner backfill). Empty = primary member only. */
    std::vector<MemberJoinedEntry> members;
    /** Who brought them in (the inviter); the line reads "Alice added Carol". Empty: not said. */
    std::string added_by;
    /** `added_by` let them in by their invite link (the line reads "Carol joined by Alice's link"). */
    bool by_link = false;
    /**
     * The invite this join answers, on the copy the inviter sends the newcomer (the join bundle): the newcomer takes it
     * only for an invite of its own from that sender.
     */
    std::string invite_nonce;
    /**
     * `call` on a group's first line (local, never sent) when the group was made during a call: the line reads "Group
     * made during a call". Empty otherwise.
     */
    std::string context;

    bool operator==(const MemberJoinedPayload&) const = default;
  };

  static Roe<std::string> EncodeMemberJoined(const std::string& group_id, const std::string& member_identity,
                                             MemberRole role, uint64_t roster_epoch);
  /** Encode member_joined; optional `members` is a full active-roster snapshot for late joiners. */
  static Roe<std::string> EncodeMemberJoined(const MemberJoinedPayload& payload);
  /** The same member_joined with no cards: what is stored once they are kept. */
  static Roe<std::string> WithoutCards(MemberJoinedPayload payload);
  static Roe<std::string> EncodeMemberLeft(const std::string& group_id, const std::string& member_identity,
                                           uint64_t roster_epoch);
  /** `removed_by`: who removed them (the owner or an admin), shown in the line; empty: not said. */
  static Roe<std::string> EncodeMemberRemoved(const std::string& group_id, const std::string& member_identity,
                                              uint64_t roster_epoch, const std::string& removed_by = {});
  static Roe<std::string> EncodeOwnerTransferred(const std::string& group_id, const std::string& new_owner_identity,
                                                 uint64_t roster_epoch, bool leave_previous = false);

  struct MemberLeftPayload {
    std::string group_id;
    std::string member_identity;
    uint64_t roster_epoch = 0;

    bool operator==(const MemberLeftPayload&) const = default;
  };
  struct MemberRemovedPayload {
    std::string group_id;
    std::string member_identity;
    uint64_t roster_epoch = 0;
    /** Who removed them (`by`); empty when the event does not say. */
    std::string removed_by;

    bool operator==(const MemberRemovedPayload&) const = default;
  };
  struct OwnerTransferredPayload {
    std::string group_id;
    std::string new_owner_identity;
    uint64_t roster_epoch = 0;
    bool leave_previous = false;

    bool operator==(const OwnerTransferredPayload&) const = default;
  };

  static Roe<MemberJoinedPayload> DecodeMemberJoined(const std::string& detail_json);
  static Roe<MemberJoinedPayload> DecodeMemberJoinedFromMessage(const ThreadMessage& message);
  static Roe<MemberLeftPayload> DecodeMemberLeft(const std::string& detail_json);
  static Roe<MemberLeftPayload> DecodeMemberLeftFromMessage(const ThreadMessage& message);
  static Roe<MemberRemovedPayload> DecodeMemberRemoved(const std::string& detail_json);
  static Roe<MemberRemovedPayload> DecodeMemberRemovedFromMessage(const ThreadMessage& message);
  static Roe<OwnerTransferredPayload> DecodeOwnerTransferred(const std::string& detail_json);
  static Roe<OwnerTransferredPayload> DecodeOwnerTransferredFromMessage(const ThreadMessage& message);

  /** The owner made `member_identity` an admin or a member again (the owner-signed roster rides it too). */
  struct MemberRoleChangedPayload {
    std::string group_id;
    std::string member_identity;
    MemberRole role = MemberRole::Member;
    uint64_t roster_epoch = 0;

    bool operator==(const MemberRoleChangedPayload&) const = default;
  };
  static Roe<std::string> EncodeMemberRoleChanged(const MemberRoleChangedPayload& payload);
  static Roe<MemberRoleChangedPayload> DecodeMemberRoleChanged(const std::string& detail_json);
  static Roe<MemberRoleChangedPayload> DecodeMemberRoleChangedFromMessage(const ThreadMessage& message);
  /** The owner set the group Open or Managed (the owner-signed roster rides it too). */
  struct GroupPresetChangedPayload {
    std::string group_id;
    GroupPreset preset = GroupPreset::Open;
    uint64_t roster_epoch = 0;

    bool operator==(const GroupPresetChangedPayload&) const = default;
  };
  static Roe<std::string> EncodeGroupPresetChanged(const GroupPresetChangedPayload& payload);
  static Roe<GroupPresetChangedPayload> DecodeGroupPresetChanged(const std::string& detail_json);
  static Roe<GroupPresetChangedPayload> DecodeGroupPresetChangedFromMessage(const ThreadMessage& message);

  static Roe<std::string> EncodeGroupRenamed(const std::string& group_id, const std::string& title,
                                             uint64_t roster_epoch, uint64_t title_version);
  struct GroupRenamedPayload {
    std::string group_id;
    std::string title;
    uint64_t roster_epoch = 0;
    uint64_t title_version = 0;

    bool operator==(const GroupRenamedPayload&) const = default;
  };
  static Roe<GroupRenamedPayload> DecodeGroupRenamed(const std::string& detail_json);
  static Roe<GroupRenamedPayload> DecodeGroupRenamedFromMessage(const ThreadMessage& message);

  /** The detail of a device's own `group_picture_changed` line; who set it is the line's sender. */
  struct GroupPictureChangedPayload {
    std::string group_id;
    /** The picture was taken away. */
    bool taken_away = false;

    bool operator==(const GroupPictureChangedPayload&) const = default;
  };
  static std::string EncodeGroupPictureChanged(const GroupPictureChangedPayload& payload);
  static Roe<GroupPictureChangedPayload> DecodeGroupPictureChangedFromMessage(const ThreadMessage& message);
  /** One change of a device's own `group_changes_lost` line. */
  struct LostChange {
    /** `Other`: of a kind this build does not know. */
    enum class Kind { Other, Add, Remove, Rename, LinkAdd, LinkRevoke };
    Kind kind = Kind::Other;
    /** The account an add or a removal is about. */
    std::string member;
    /** An add of someone who came by a link of ours: nobody added them by hand. */
    bool by_link = false;
    /** A rename's title. */
    std::string title;
    /** The link that was made or taken back. */
    std::string link_id;
    bool operator==(const LostChange&) const = default;
  };
  /**
   * The detail of a device's own `group_changes_lost` line: changes made on this device that the owner's roster settled
   * and that the group does not show (ChangesLost), oldest first. Each is told once.
   */
  struct GroupChangesLostPayload {
    std::string group_id;
    std::vector<LostChange> lost;

    bool operator==(const GroupChangesLostPayload&) const = default;
  };
  static std::string EncodeGroupChangesLost(const GroupChangesLostPayload& payload);
  static Roe<GroupChangesLostPayload> DecodeGroupChangesLostFromMessage(const ThreadMessage& message);
  static Roe<std::string> EncodeGroupForked(const GroupForkPayload& payload);
  /**
   * The group's own "dissolved" line: `{ group_id, owner }`, no signature. The wire form is the owner-signed roster
   * (`group_roster_sync_codec::EncodeStatement`); this is what the group's chat keeps.
   */
  static Roe<std::string> EncodeGroupDissolved(const std::string& group_id, const std::string& owner_identity);

  static Roe<ThreadMessage> BuildSystemMessage(const std::string& thread_id, GroupMembershipControlType type,
                                               const std::string& display_text, const std::string& detail_json,
                                               const std::string& sender_contact_id);

  static std::vector<TranscriptChatAction> BuildInviteChatActions(const GroupInvitePayload& invite);
  static std::vector<TranscriptChatAction> BuildOwnerUnreachableChatActions(const std::string& group_id,
                                                                            const std::string& owner_identity);
  /** Mark an invite system message as accepted/declined/blocked; clears chat_actions. */
  static void ApplyInviteResolution(ThreadMessage& message, InviteStatus status, const std::string& status_text);
  static std::optional<InviteStatus> InviteResolutionFromMessage(const ThreadMessage& message);

  /** Local advisory card: owner unreachable (payload control_type=group_owner_unreachable). */
  static bool IsOwnerUnreachableAdvisory(const ThreadMessage& message);
  static void ApplyOwnerUnreachableResolution(ThreadMessage& message);
  static bool IsOwnerUnreachableResolved(const ThreadMessage& message);

  static std::optional<GroupMembershipControlType> ControlTypeFromMessage(const ThreadMessage& message);
  /**
   * Whether a membership event of `type` is news to its reader in the direct chat it travels in (preview, unread,
   * notice, and the push its send wakes them with): its kind declares a News line (MessageKinds) — the invitation.
   */
  static bool IsNewsInDirectThread(GroupMembershipControlType type);
  /**
   * How a membership event of `type` is sent to the direct chat it travels in (`payload_json`: its system payload;
   * `sender`: our account): a system row, in our preview and waking its reader only when it is news there.
   */
  static SendRelayOptions DirectSendOptions(GroupMembershipControlType type, std::string payload_json,
                                            const std::string& sender);
  static Roe<GroupInvitePayload> DecodeInviteFromMessage(const ThreadMessage& message);

  static Roe<GroupPolicy> DecodeGroupPolicy(const std::string& policy_json);
  static std::string EncodeGroupPolicy(const GroupPolicy& policy);
};

} // namespace pp::conversation
