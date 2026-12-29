#pragma once

#include "conversation/GroupChange.h"
#include "conversation/GroupRosterStatement.h"
#include "conversation/types/ThreadTypes.h"
#include "delivery/types/MessagingLimits.h"
#include "common/Error.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** Wire for the roster sync controls and the statement roster events carry. */
namespace group_roster_sync_codec {

struct RosterRequest {
  std::string group_id;
  std::string request_id;
  /** The roster epoch the asker holds (informational). */
  uint64_t roster_epoch = 0;
  /** The epoch of the owner's statement the asker holds, and the hash of its unfolded changes. */
  uint64_t statement_epoch = 0;
  std::string changes_hash;
  /** A reply that said `more`: send the changes after this id (in id order). Empty: from the first. */
  std::string after;

  bool operator==(const RosterRequest&) const = default;
};

struct RosterReply {
  std::string group_id;
  std::string request_id;
  /** The latest owner-signed roster the replier holds; none when it holds none yet. */
  std::optional<GroupRosterStatement> statement;
  /** The replier knows the asker is no longer a member. */
  bool removed = false;
  /**
   * The unfolded changes the replier holds (after the request's `after`, in id order), when its changes hash differs
   * from the asker's; bounded (kMaxReplyChanges, kReplyChangesBudgetBytes).
   */
  std::vector<GroupChange> changes;
  /** More changes than one reply carries: ask again `after` the last one. */
  bool more = false;
};

/** Beside a detail, a message has its control type and the line older apps show. */
inline constexpr size_t kBesideDetailBytes = 1024;
/** A detail of at most this many bytes reaches every device of its recipient, whatever account card rides with it. */
inline constexpr size_t kMaxDetailBytes = delivery::kMaxCopyPlaintextBytes - kBesideDetailBytes;
/** Kept free beside a statement: what proves a join (an add without its signer's card), or a member's change. */
inline constexpr size_t kBesideStatementBytes = 9000;
/**
 * The most an owner's statement has, encoded: with the account card gone ahead (delivery's CardAhead) a relay keeps it, and
 * so whoever holds it can hand it on, whatever their own card.
 */
inline constexpr size_t kMaxStatementBytes =
    delivery::MaxCopyPlaintextBytes(0) - kBesideDetailBytes - kBesideStatementBytes;
/** What a detail of `bytes` leaves of `most`. */
constexpr size_t RoomBeside(const size_t bytes, const size_t most = kMaxDetailBytes) {
  return bytes < most ? most - bytes : 0;
}

/** At most this many changes ride one member check reply. */
inline constexpr size_t kMaxReplyChanges = 64;
/** And at most this many bytes of them, or what the statement leaves of a message (RoomBeside) when that is less. */
inline constexpr size_t kReplyChangesBudgetBytes = 96 * 1024;

/**
 * Who an inviter's `add` brings in, riding the `group_change` that carries it to the members — their account card (as
 * the inviter keeps it; unchecked here: kept once it proves itself and the add counts), so members key the newcomer
 * with no lookup (its Account ID is its relay inbox). Not signed.
 */
struct ChangeNewcomer {
  std::string member_identity;
  std::optional<Object> card;
};

/** `group_change` detail: `{ group_id, change, newcomer? }`, the change as GroupChange JSON. */
std::string EncodeChange(const GroupChange& change, const std::optional<ChangeNewcomer>& newcomer = std::nullopt);
Roe<GroupChange> DecodeChange(const std::string& detail_json);
/** The newcomer a `group_change` detail carries, if any. */
std::optional<ChangeNewcomer> NewcomerIn(const std::string& detail_json);

/** Changes carried by a join bundle (`member_joined` to the newcomer), `more` when not all fit. */
struct CarriedChanges {
  std::vector<GroupChange> changes;
  bool more = false;
};
/** A detail with `changes` (and `more`) added. */
Roe<std::string> WithChanges(const std::string& detail_json, const CarriedChanges& carried);
/** The changes a detail carries for `group_id` (one that does not parse is skipped). */
CarriedChanges ChangesIn(const std::string& detail_json, const std::string& group_id);

/** `group_roster_statement` detail: `{ group_id, roster_statement }`. */
std::string EncodeStatement(const GroupRosterStatement& statement);
Roe<GroupRosterStatement> DecodeStatement(const std::string& detail_json);

std::string EncodeRequest(const RosterRequest& request);
Roe<RosterRequest> DecodeRequest(const std::string& detail_json);

std::string EncodeReply(const RosterReply& reply);
Roe<RosterReply> DecodeReply(const std::string& detail_json);

/** A roster event's detail with the owner's newly signed statement added as `roster_statement`. */
Roe<std::string> WithStatement(const std::string& detail_json, const GroupRosterStatement& statement);
/** An `owner_transferred` detail with the giving owner's signed transfer added as `owner_transfer`. */
Roe<std::string> WithTransfer(const std::string& detail_json, const GroupOwnerTransfer& transfer);
/** The statement / transfer an event's detail carries, if any (not checked here). */
std::optional<GroupRosterStatement> StatementIn(const std::string& detail_json);
std::optional<GroupOwnerTransfer> TransferIn(const std::string& detail_json);

/** The `detail` JSON a membership system message carries. */
std::optional<std::string> DetailOf(const ThreadMessage& message);

} // namespace group_roster_sync_codec

} // namespace pp::conversation
