#pragma once

#include "common/Error.h"
#include "delivery/types/MessageKinds.h"
#include "delivery/types/MessageRecordTypes.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** Who sent an inbound system-control message, and when the relay saw it. */
struct SystemControlContext {
  std::string sender_identity;
  std::optional<int64_t> relay_created_at_ms;
  std::optional<int64_t> relay_server_time_ms;
  /** The sending device's PeerId (its key signed the envelope); empty when not known. */
  std::string sender_device;
};

/** How a transcript names people in a family's lines. */
struct SystemControlLabels {
  /** A peer's display label; empty when unknown. */
  std::function<std::string(const std::string& identity)> peer;
};

/**
 * How long the relay keeps a control-lane record (`ttl_s`): the longest any family waits for one (an hour — card
 * and copy asks; a call's signaling five minutes) and a minute more. Without it lane records sat 90 days.
 */
inline constexpr int64_t kControlLaneRelayTtlMs = 61 * 60 * 1000;

/**
 * `ttl_s` tiers of the shortest-lived lane records. Fixed values, not exact ones: the relay sees the field, so an
 * exact value would fingerprint the sender. A live session's signaling (a call's: the `call_` control types) is stale
 * after two minutes; a device list waits a day.
 */
inline constexpr int64_t kLiveSessionSignalRelayTtlS = 120;
inline constexpr int64_t kDeviceListRelayTtlS = 7 * 24 * 60 * 60;

/**
 * File delivery's notices: a device's features to the account's other devices, a file asked for and its answer. The
 * named exception to the lane's hour (pp-cpp-comms projects/file-delivery FD009): the relay keeps them a week, as a
 * device list, and their families take them up to that age (`SystemControlFamily::week_lane`) — the asked device may
 * be off for days.
 */
inline constexpr const char kDeviceFeaturesControlType[] = "device_features";
inline constexpr const char kFileAskControlType[] = "file_ask";
inline constexpr const char kFileOfferControlType[] = "file_offer";
/** The longest a week-lane family waits for a message: the relay keeps it kDeviceListRelayTtlS. */
inline constexpr int64_t kWeekLaneMaxAgeMs = kDeviceListRelayTtlS * 1000;
/** A declared kind (MessageKinds) whose lane records the relay keeps a week: its tier (RelayTtlSecondsOf). */
bool KeptAWeek(std::string_view control_type);

/**
 * A family of system-control messages a feature owns (call control, billing, …): system messages
 * whose payload names a `control_type`. Messaging routes them here by what the family claims,
 * without knowing what they mean. They travel one of two ways:
 *
 * - **The chat stream** (default): end to end, ordered, stored as transcript rows — history the user
 *   reads (a call summary, a payment receipt).
 * - **The control lane** (`on_lane`): signaling with no place in a transcript (call invite, accept,
 *   media keys, reach hints …). Same E2E session, outside the ordered stream; never stored; applied
 *   at most once, and only while fresh.
 */
struct SystemControlFamily {
  /** For logs and receive-failure notices ("call"). */
  std::string name;
  /**
   * The `control_type`s it owns, each declared in MessageKinds (DeclareKinds): what its lane age and week tier derive
   * from, and what the registry checks a sender against (Admit). Empty only in a test's family.
   */
  std::vector<std::string> kinds;
  /** Whether a message is this family's. */
  std::function<bool(const ThreadMessage&)> owns;
  /** An inbound message's side effects. An error refuses the message. */
  std::function<Roe<void>(ThreadMessage& message, const SystemControlContext& context)> apply;
  /**
   * Whether one of the family's messages travels on the control lane. A lane message that arrives in
   * the chat stream is dropped (never applied, never stored). None: all in the stream.
   */
  std::function<bool(const ThreadMessage&)> on_lane;
  /**
   * Lane: how long a message may have waited in the relay (relay clock) and still apply. The lane
   * also bounds the sender's signed time and drops a repeated id. At most kControlLaneRelayTtlMs: the relay
   * drops lane records after that (a longer one is clamped on Bind); a week-lane family's, kWeekLaneMaxAgeMs.
   */
  int64_t lane_max_age_ms = 5 * 60 * 1000;
  /**
   * Its lane messages are of the control types kept a week (KeptAWeek): it may wait up to kWeekLaneMaxAgeMs. Such a
   * family applies a message twice to the same effect: the seen-store keeps ids hours, not a week
   * (IControlLaneSeenStore::kRetentionMs), so a redelivery days later is applied again.
   */
  bool week_lane = false;
  /**
   * A stream message shown, but with no unread count, preview or notice: it is not news. Only a ByMessage kind needs
   * it (a Quiet kind is quiet by its declaration, QuietByKind).
   */
  std::function<bool(const ThreadMessage&)> quiet;
  /** A stream message's transcript line, names included; none: the message's own text. */
  std::function<std::optional<std::string>(const ThreadMessage&, const SystemControlLabels&)> line;
  /**
   * While true, the family has a live exchange running (a call): messaging holds key rotation (it
   * would strand lane messages in flight) and defers background history sync (the lane must not
   * queue behind it).
   */
  std::function<bool()> live;
};

/**
 * `family` owns `kinds` (each declared in MessageKinds): its lane age is the longest they are taken at
 * (AcceptedAgeMsOf), and it waits beyond the lane's hour when one of them is kept a week or longer.
 */
void DeclareKinds(SystemControlFamily& family, std::vector<std::string> kinds);

/** What the registry asks to check a sender against its kind's rule (MessageSender). */
struct SenderRulePorts {
  /** Our Account ID ("": not known yet: OwnAccount refuses). */
  std::function<std::string()> own_account;
  /** `account` is a contact of ours, not blocked. */
  std::function<bool(const std::string& account)> contact;
  /** `account` shares a chat with us (a contact, or a member of a group of ours), not blocked. */
  std::function<bool(const std::string& account)> peer;
};

/**
 * The families messaging routes to. Bound and unbound from any thread (a feature rebuilds itself);
 * readers take an immutable snapshot.
 */
class SystemControlRegistry {
public:
  using Families = std::vector<SystemControlFamily>;

  /** Add `family`, or replace the one of the same name. */
  void Bind(SystemControlFamily family);
  void Unbind(const std::string& name);
  std::shared_ptr<const Families> Snapshot() const;

  /** The family that owns `message`; none for a plain message or an unbound family. */
  std::optional<SystemControlFamily> Find(const ThreadMessage& message) const;
  /** True when a bound family owns `message` and sends it on the control lane. */
  bool OnLane(const ThreadMessage& message) const;
  bool Quiet(const ThreadMessage& message) const;
  /** The name of a family with a live exchange running; none when all are idle. */
  std::optional<std::string> LiveFamily() const;

  /** The ports Admit checks a sender with; a rule whose port is unset refuses (Admit fails closed). */
  void SetSenderRules(SenderRulePorts rules);
  /**
   * Whether `context`'s sender may send `message` by its kind's MessageSender: OwnAccount, Contact and Peer are checked
   * here, and refused when the rule's port is not bound (SetSenderRules); GroupMember and CallParticipant by the family
   * (it reads the group, the call); AnyAccount always. An error names the rule. A kind not declared is refused when its family declares kinds (a family that does not, a test's,
   * is let through).
   */
  Roe<void> Admit(const SystemControlFamily& family, const ThreadMessage& message,
                  const SystemControlContext& context) const;

private:
  mutable std::mutex mutex_;
  std::shared_ptr<const SenderRulePorts> rules_;
  std::shared_ptr<const Families> families_ = std::make_shared<const Families>();
};

} // namespace pp::delivery
