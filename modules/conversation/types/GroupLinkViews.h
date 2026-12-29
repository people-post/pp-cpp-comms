#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {

// What the screens show of invite links: a group's live links, and where a join by link of ours stands, with the
// preview and the refusal it may bring.

/**
 * Why a join by link was refused (the wire's `reason`). Only a request whose secret matched is ever answered: one for
 * a link this device does not know, or with a wrong secret, gets no reply at all (JudgeJoin's Drop) — a stranger can
 * neither make our devices write to any account nor learn whether a link exists.
 */
enum class GroupJoinRefusal : uint8_t {
  Expired,
  /** Revoked, or its maker is no longer in the group (the link died with them). */
  Revoked,
  /** It reached its `max_uses`. */
  UsedUp,
  /** The joiner was removed from the group: only an owner's or admin's invite brings them back. */
  Removed,
  GroupFull,
  /** The link's answerer took 20 requests for it this hour. */
  Rate,
};

/**
 * The answerer's preview, once the link checks out: the group's name and member count (never the members), and what the
 * joiner needs to take the join bundle — the group's id and owner (the statement must verify for it, as an invite's
 * `owner_identity`) and the answering device (the confirm names it, so one of the maker's devices admits).
 */
struct GroupJoinPreview {
  std::string request_id;
  std::string group_id;
  std::string owner_identity;
  std::string group_title;
  uint64_t member_count = 0;
  std::string device;

  bool operator==(const GroupJoinPreview&) const = default;
};

/** A live invite link of a group, as group info lists it. */
struct GroupLinkRow {
  std::string link_id;
  std::string maker;
  int64_t expires_at = 0;
  uint64_t max_uses = 0;
  uint64_t uses = 0;
  /** Its text (`pp://join/…`) when this device made it and keeps its secret; else empty. */
  std::string text;
  /** We may revoke it: its maker, or the owner or an admin. */
  bool can_revoke = false;
};

/** Where a join by link of ours stands (the joiner's side). */
struct GroupJoinState {
  enum class Phase : uint8_t {
    /** The request is out; no answer yet. */
    Asking,
    /** The maker's device previewed the group: Join / Cancel. */
    Preview,
    Refused,
    /**
     * No answer within kAnswerTimeoutMs: the maker's devices may be offline (the link names nobody else), or the link
     * is mistyped or not one they know — a request for an unknown link, or with a wrong secret, gets no reply.
     */
    NoAnswer,
    /** Confirmed: we are in the group's chat, waiting for the join bundle. */
    Joined,
    Cancelled,
  };
  std::string request_id;
  std::string maker;
  Phase phase = Phase::Asking;
  std::optional<GroupJoinPreview> preview;
  GroupJoinRefusal reason = GroupJoinRefusal::Revoked;
  std::string thread_id;
};

} // namespace pp::conversation
