#include "delivery/types/MessageKinds.h"

#include "delivery/types/IControlLaneSeenStore.h"
#include "common/ValueJson.h"

#include <algorithm>
#include <array>
#include <cctype>
#include "delivery/types/Names.h"

namespace pp::delivery {

namespace {

using C = MessageCategory;
using A = MessageAudience;
using S = MessageSender;
using L = MessageLine;

constexpr int64_t kMinute = 60 * 1000;
constexpr int64_t kHour = 60 * kMinute;
constexpr int64_t kWeek = 7 * 24 * kHour;
constexpr int64_t kFull = kRelayFullWindowMs;

/** The fixed `ttl_s` tiers a lane record may name (RelayTtlSecondsOf). */
constexpr int64_t kTwoMinuteTierS = 120;
constexpr int64_t kHourTierS = 61 * 60;
constexpr int64_t kWeekTierS = 7 * 24 * 60 * 60;

/** A released Fact on the stream: a group's event in the 1:1 chat with its sender (the group's chat has its line). */
constexpr MessageKind Membership(std::string_view type, S sender, L line = L::None) {
  return {.control_type = type,
          .owner = "group membership",
          .category = C::Fact,
          .sender = sender,
          .lifetime_ms = kFull,
          .line = line,
          .released = true,
          .stays_on_stream = true};
}

constexpr MessageKind CallSignal(std::string_view type) {
  return {.control_type = type,
          .owner = "call",
          .category = C::Signal,
          .sender = S::CallParticipant,
          .lifetime_ms = 2 * kMinute,
          .released = true};
}

constexpr MessageKind Paid(std::string_view type, std::string_view owner) {
  return {.control_type = type,
          .owner = owner,
          .category = C::Fact,
          .sender = S::AnyAccount,
          .lifetime_ms = kFull,
          .line = L::News,
          .released = true};
}

constexpr MessageKind LinkJoin(std::string_view type) {
  return {.control_type = type,
          .owner = "group join",
          .category = C::Ask,
          .sender = S::AnyAccount,
          .lifetime_ms = 10 * kMinute,
          .released = true};
}

constexpr MessageKind Local(std::string_view type, std::string_view owner, LocalScope scope, L line = L::Quiet) {
  return {.control_type = type,
          .owner = owner,
          .category = C::LocalLine,
          .audience = A::OwnDevices,
          .sender = S::NoOne,
          .line = line,
          .local = scope};
}

constexpr std::array kKinds = {
    // --- Group membership: Facts in the 1:1 chat with the sender (released; the stream; no line there but the invite).
    Membership("group_invite", S::AnyAccount, L::News),
    Membership("group_invite_accept", S::AnyAccount),
    Membership("group_invite_decline", S::AnyAccount),
    Membership("group_invite_refused", S::GroupMember),
    Membership("member_joined", S::GroupMember),
    Membership("member_left", S::GroupMember),
    Membership("member_removed", S::GroupMember),
    Membership("member_role_changed", S::GroupMember),
    Membership("owner_transferred", S::GroupMember),
    Membership("group_renamed", S::GroupMember),
    Membership("group_preset_changed", S::GroupMember),
    Membership("group_roster_statement", S::GroupMember),
    Membership("group_change", S::GroupMember),
    Membership("group_dissolved", S::GroupMember),
    // A group's roster checked with its members (lane), and a dissolve told to our other devices.
    MessageKind{.control_type = "group_roster_request",
                .owner = "group roster",
                .category = C::Ask,
                .sender = S::GroupMember,
                .lifetime_ms = 5 * kMinute,
                .released = true},
    MessageKind{.control_type = "group_roster_reply",
                .owner = "group roster",
                .category = C::Ask,
                .sender = S::GroupMember,
                .lifetime_ms = 5 * kMinute,
                .released = true},
    MessageKind{.control_type = "group_dissolved_sibling",
                .owner = "group roster",
                .category = C::Fact,
                .audience = A::OwnDevices,
                .sender = S::OwnAccount,
                .lifetime_ms = 5 * kMinute,
                .released = true},
    Local("group_owner_unreachable", "group membership", LocalScope::Device, L::News),
    Local("group_forked", "group membership", LocalScope::Device),
    Local("group_changes_lost", "group membership", LocalScope::Device),
    // --- Joining a group by its link: a stranger's ask and its answers (lane).
    LinkJoin("group_join_request"),
    LinkJoin("group_join_preview"),
    LinkJoin("group_join_refused"),
    LinkJoin("group_join_confirm"),
    // --- Calls: live signaling (lane), and the summary line (stream).
    CallSignal("call_invite"),
    CallSignal("call_accept"),
    CallSignal("call_decline"),
    CallSignal("call_leave"),
    CallSignal("call_roster"),
    CallSignal("call_media_key"),
    CallSignal("call_ended"),
    CallSignal("call_sfu_attach"),
    CallSignal("call_sfu_attach_failed"),
    CallSignal("call_hop_refuse"),
    CallSignal("call_video_refresh"),
    CallSignal("call_circuit_r1"),
    CallSignal("call_punch_offer"),
    CallSignal("call_punch_answer"),
    CallSignal("call_join_request"),
    MessageKind{.control_type = "call_answered_elsewhere",
                .owner = "call",
                .category = C::Signal,
                .audience = A::OwnDevices,
                .sender = S::OwnAccount,
                .lifetime_ms = 2 * kMinute,
                .released = true},
    CallSignal("call_caps_update"),
    CallSignal("call_connect_give_up"),
    CallSignal("call_remove"),
    CallSignal("call_group_relay"),
    MessageKind{.control_type = "call_summary",
                .owner = "call",
                .category = C::Fact,
                .sender = S::CallParticipant,
                .lifetime_ms = kFull,
                .line = L::ByMessage,
                .released = true},
    // --- Paying to reach an account, and payment promises (stream lines).
    Paid("initiation_offer", "billing"),
    Paid("initiation_accept", "billing"),
    Paid("charge_required", "billing"),
    Paid("promise_offer", "payment promise"),
    Paid("promise_accept", "payment promise"),
    Paid("promise_outcome", "payment promise"),
    // --- Messages: a card or a copy asked for (lane), what we sent shown on our other devices, a file asked for.
    MessageKind{.control_type = "card_ask",
                .owner = "card_ask",
                .category = C::Ask,
                .sender = S::AnyAccount,
                .lifetime_ms = kHour,
                .released = true},
    MessageKind{.control_type = "copy_ask",
                .owner = "copy_ask",
                .category = C::Ask,
                .sender = S::AnyAccount,
                .lifetime_ms = kHour,
                .released = true},
    MessageKind{.control_type = "sent_copy",
                .owner = "sent copy",
                .category = C::Fact,
                .audience = A::OwnDevices,
                .sender = S::OwnAccount,
                .lifetime_ms = kFull,
                .released = true,
                .applies_twice_alike = true},
    MessageKind{.control_type = "file_ask",
                .owner = "file_ask",
                .category = C::Ask,
                .sender = S::AnyAccount,
                .lifetime_ms = kWeek,
                .released = true,
                .applies_twice_alike = true},
    MessageKind{.control_type = "file_offer",
                .owner = "file_offer",
                .category = C::Ask,
                .audience = A::Both,
                .sender = S::AnyAccount,
                .lifetime_ms = kWeek,
                .released = true,
                .applies_twice_alike = true},
    Local("receive_failure", "receive", LocalScope::Device, L::News),
    // --- Delivery: our devices' list and features, relay grants, a public chat's key rotation, a send's local notes.
    MessageKind{.control_type = "device_list",
                .owner = "account cards",
                .category = C::Fact,
                .audience = A::OwnDevices,
                .sender = S::OwnAccount,
                .lifetime_ms = kWeek,
                .released = true,
                .applies_twice_alike = true},
    MessageKind{.control_type = "device_features",
                .owner = "device_features",
                .category = C::Fact,
                .audience = A::OwnDevices,
                .sender = S::OwnAccount,
                .lifetime_ms = kWeek,
                .released = true,
                .applies_twice_alike = true},
    MessageKind{.control_type = "relay_grant",
                .owner = "relay_grant",
                .category = C::Fact,
                .sender = S::AnyAccount,
                .lifetime_ms = kHour,
                .released = true,
                .applies_twice_alike = true},
    MessageKind{.control_type = "relay_grant_ack",
                .owner = "relay_grant",
                .category = C::Fact,
                .sender = S::AnyAccount,
                .lifetime_ms = kHour,
                .released = true,
                .applies_twice_alike = true},
    MessageKind{.control_type = "relay_grant_ask",
                .owner = "relay_grant",
                .category = C::Ask,
                .sender = S::AnyAccount,
                .lifetime_ms = kHour,
                .released = true},
    MessageKind{.control_type = "psk_rotate",
                .owner = "public chat keys",
                .category = C::Fact,
                .sender = S::AnyAccount,
                .lifetime_ms = kFull,
                .released = true,
                .stays_on_stream = true},
    Local("send_failure", "delivery", LocalScope::Device),
    Local("stranger_held", "delivery", LocalScope::Device),
    // --- Node relays: an invite (its opening; the relay holds membership), and what paying for one came to.
    MessageKind{.control_type = "node_invite",
                .owner = "node_invite",
                .category = C::Fact,
                .audience = MessageAudience::Contact,
                .sender = S::Contact,
                .lifetime_ms = kFull,
                .line = L::News,
                .fallback_text = "Node invitation. Update the app to see it.",
                .stale = StaleRule::StaleSafe},
    Local("relay_pay_card", "node_invite", LocalScope::Account, L::News),
    Local("relay_pay_seen", "node_invite", LocalScope::Account),
    Local("relay_pay_ending", "node_invite", LocalScope::Account, L::News),
    Local("relay_node_stops", "node_invite", LocalScope::Account, L::News),
};

/** Retired control types (MK001), with what replaced them. */
constexpr std::array<std::string_view, 3> kRetired = {
    "relay_invite",     // the control-lane invite to a node relay; node_invite since v0.46.0
    "relay_invite_ack", // its answer; none since v0.47.0 (the relay holds membership)
    "relay_invite_end", // its end; none since v0.47.0 (the relay tells the invitee)
};

} // namespace

std::span<const MessageKind> MessageKinds() {
  return kKinds;
}

std::span<const std::string_view> RetiredControlTypes() {
  return kRetired;
}

const MessageKind* DeclaredUnderRetiredName(const std::span<const MessageKind> kinds) {
  for (const MessageKind& kind : kinds) {
    if (std::find(kRetired.begin(), kRetired.end(), kind.control_type) != kRetired.end()) {
      return &kind;
    }
  }
  return nullptr;
}

const MessageKind* FindMessageKind(const std::string_view control_type) {
  const auto found = std::find_if(kKinds.begin(), kKinds.end(), [control_type](const MessageKind& kind) {
    return kind.control_type == control_type;
  });
  return found == kKinds.end() ? nullptr : &*found;
}

std::string ControlTypeOf(const ThreadMessage& message) {
  if (message.content_type != ChatContentType::System || message.payload_json.empty()) {
    return {};
  }
  const auto payload = TryParseObject(message.payload_json);
  return payload ? payload->getString("control_type").value_or("") : std::string();
}

const MessageKind* KindOf(const ThreadMessage& message) {
  const std::string type = ControlTypeOf(message);
  return type.empty() ? nullptr : FindMessageKind(type);
}

MessageCarrier CarrierOf(const MessageKind& kind) {
  switch (kind.category) {
    case MessageCategory::Signal:
    case MessageCategory::Ask:
      return MessageCarrier::Lane;
    case MessageCategory::LocalLine:
      return MessageCarrier::None;
    case MessageCategory::Fact:
      break;
  }
  // A line is history: the stream. A no-line Fact goes on the lane, where an app that does not know its kind drops it
  // unseen — but for the released ones apps already read on the stream (a group's events, a key rotation).
  return kind.line != MessageLine::None || kind.stays_on_stream ? MessageCarrier::Stream : MessageCarrier::Lane;
}

int64_t RelayTtlSecondsOf(const MessageKind& kind) {
  if (CarrierOf(kind) != MessageCarrier::Lane) {
    return 0;
  }
  const int64_t lifetime_s = kind.lifetime_ms / 1000;
  for (const int64_t tier : {kTwoMinuteTierS, kHourTierS, kWeekTierS}) {
    if (lifetime_s <= tier) {
      return tier;
    }
  }
  return 0;
}

int64_t AcceptedAgeMsOf(const MessageKind& kind) {
  return kind.lifetime_ms;
}

int64_t RetryWindowMsOf(const MessageKind& kind) {
  return kind.lifetime_ms;
}

int64_t SeenRetentionMsOf(const MessageKind& kind) {
  return std::min(kind.lifetime_ms, IControlLaneSeenStore::kRetentionMs);
}

bool KeptAWeek(const MessageKind& kind) {
  return RelayTtlSecondsOf(kind) == kWeekTierS;
}

bool KeptAWeek(const std::string_view control_type) {
  const MessageKind* kind = FindMessageKind(control_type);
  return kind != nullptr && KeptAWeek(*kind);
}

bool UnknownKindWithoutFallback(const ThreadMessage& message) {
  const std::string type = ControlTypeOf(message);
  if (type.empty() || FindMessageKind(type) != nullptr) {
    return false;
  }
  return std::all_of(message.text.begin(), message.text.end(),
                     [](const unsigned char c) { return std::isspace(c) != 0; });
}

bool InTimeline(const ThreadMessage& message, const bool direct_thread) {
  const MessageKind* kind = KindOf(message);
  if (kind == nullptr) {
    return !UnknownKindWithoutFallback(message); // MK009: shown by its fallback, or not at all
  }
  switch (kind->category) {
    case MessageCategory::Signal:
    case MessageCategory::Ask:
      return false;
    case MessageCategory::LocalLine:
      return true;
    case MessageCategory::Fact:
      break;
  }
  if (CarrierOf(*kind) == MessageCarrier::Lane) {
    return false; // never stored; an old store may hold one
  }
  // In a group's chat, a membership type's row is the line its receiver wrote there (a Local line).
  return !direct_thread || kind->line != MessageLine::None;
}

bool HiddenInDirectThread(const ThreadMessage& message) {
  const MessageKind* kind = KindOf(message);
  if (kind == nullptr) {
    return UnknownKindWithoutFallback(message);
  }
  return kind->category == MessageCategory::Fact && !InTimeline(message, true);
}

bool QuietByKind(const ThreadMessage& message) {
  const MessageKind* kind = KindOf(message);
  if (kind == nullptr) {
    return UnknownKindWithoutFallback(message);
  }
  return kind->line == MessageLine::Quiet;
}

bool MayWakeByKind(const ThreadMessage& message) {
  const MessageKind* kind = KindOf(message);
  if (kind == nullptr) {
    return !UnknownKindWithoutFallback(message);
  }
  return kind->line != MessageLine::None && kind->line != MessageLine::Quiet;
}

std::string LocalLineId(const std::string_view control_type, const std::string_view subject) {
  std::string id = "local-";
  id.append(control_type);
  id.push_back('-');
  id.append(subject);
  return id;
}

} // namespace pp::delivery
