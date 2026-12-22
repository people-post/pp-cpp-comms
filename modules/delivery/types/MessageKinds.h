#pragma once

#include "delivery/types/MessageRecordTypes.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include "delivery/types/Names.h"

// Every system message kind declares what it is (docs/architecture/MESSAGE_CATEGORIES.md): its category, who it is
// for, how long it lives, who may send it and whether it is a line in the chat. How it travels and for how long — the
// relay's tier, the age it is taken at, how long its sender tries, how long its id is remembered — is derived from
// that, not chosen per feature. A kind that is not declared here is not sent.

namespace pp::delivery {

/** What a kind guarantees (docs/architecture/MESSAGE_CATEGORIES.md § Categories). */
enum class MessageCategory : uint8_t {
  /** Fresh or lost: live signaling (a call's). Sent on the lane; never a line; nobody waits for a lost one. */
  Signal,
  /** A machine question with a machine answer (a card, a copy, a file asked for), and the answer. Never a line. */
  Ask,
  /** Must arrive or expire at its lifetime, and is applied once (or applies again to the same effect). */
  Fact,
  /** Never sent: a line the receiving device writes into a chat from what it knows. */
  LocalLine,
};

/** Who a kind is for. */
enum class MessageAudience : uint8_t {
  /** Another account (a contact, a group's member, a call's participant). */
  Contact,
  /** This account's other devices. */
  OwnDevices,
  /** Either. */
  Both,
};

/** Who may send a kind: the receiver refuses anyone else (SystemControlRegistry::Admit, or the family). */
enum class MessageSender : uint8_t {
  /** One of this account's devices. Checked by the registry. */
  OwnAccount,
  /** An account in our contacts, not blocked. Checked by the registry. */
  Contact,
  /** An account we share a chat with (a contact, or a member of a group of ours), not blocked. Checked by the registry. */
  Peer,
  /** A member of the group the message names. Checked by its family (only it reads the group). */
  GroupMember,
  /** A participant of the call the message names. Checked by its family. */
  CallParticipant,
  /** Any account: a stranger's first step (a link's join, a group invite, a paid first message). Its family judges. */
  AnyAccount,
  /** Nobody: a Local line is never received. */
  NoOne,
};

/** How it travels. Derived (CarrierOf) from the category, the line and whether released apps read it. */
enum class MessageCarrier : uint8_t {
  /** The chat stream: ordered, stored as a row, sent again as the row is (a line's history). */
  Stream,
  /** The control lane: never stored, applied while fresh and once, a copy per device. */
  Lane,
  /** Not sent. */
  None,
};

/** Whether a Fact (or a Local line) is a line in the chat, and whether that line is news. */
enum class MessageLine : uint8_t {
  /** No line: not in the timeline (not read, counted, previewed, searched, synced or exported as a message). */
  None,
  /** A line, but not news: no unread count, preview, notice or wake. */
  Quiet,
  /** A line, and news. */
  News,
  /** A line; whether it is news is the message's (its family's `quiet`: a missed call is, a finished one is not). */
  ByMessage,
};

/** How a device that missed what became of a Fact learns it. */
enum class StaleRule : uint8_t {
  /** Nothing becomes of it: an event. */
  NotState,
  /** Safe when what became of it never arrived: acting on it ends in a clear refusal (and a line saying so). */
  StaleSafe,
};

/** Where a Local line's fact comes from. */
enum class LocalScope : uint8_t {
  /** Not a Local line. */
  None,
  /** What this device saw (a send or a read of its own that failed): never synced, no other device writes it. */
  Device,
  /** Derivable on every device of the account from what each reads: written with a deterministic id (LocalLineId). */
  Account,
};

/** One kind: a `control_type` and what it declares. */
struct MessageKind {
  /** The wire's `control_type`. */
  std::string_view control_type;
  /** The family (SystemControlFamily::name) or codec that owns it. */
  std::string_view owner;
  MessageCategory category = MessageCategory::Fact;
  MessageAudience audience = MessageAudience::Contact;
  MessageSender sender = MessageSender::Contact;
  /** How long it is worth delivering (Unix ms span); 0 for a Local line. Everything time-bound derives from it. */
  int64_t lifetime_ms = 0;
  MessageLine line = MessageLine::None;
  /** An app already released reads it: its wire bytes are fixed, and it needs no fallback. */
  bool released = false;
  /**
   * A visible Fact an older app does not read: the English `text` it carries, which such an app shows as the line. It
   * names neither "you" nor the sender: the sender's own older devices get it too.
   */
  std::string_view fallback_text;
  StaleRule stale = StaleRule::NotState;
  /**
   * Applied twice, it has the same effect (a newer version is kept, a duplicate id dropped): needed when it lives longer
   * than the lane's seen-store keeps ids (IControlLaneSeenStore::kRetentionMs).
   */
  bool applies_twice_alike = false;
  LocalScope local = LocalScope::None;
  /**
   * A released no-line Fact that apps already read on the chat stream (a group's events, a key rotation): it stays
   * there. A new no-line Fact goes on the lane (CarrierOf).
   */
  bool stays_on_stream = false;
};

/** The relay's own window for a record that names no `ttl_s`: a chat stream's, or a lane record's kept full. */
inline constexpr int64_t kRelayFullWindowMs = 90LL * 24 * 60 * 60 * 1000;

/** Every declared kind. */
std::span<const MessageKind> MessageKinds();
const MessageKind* FindMessageKind(std::string_view control_type);
/** `message`'s `control_type` (a System message's payload); empty when it names none. */
std::string ControlTypeOf(const ThreadMessage& message);
/** The declared kind of `message`; none for a message that is not a System one, names no type, or an undeclared one. */
const MessageKind* KindOf(const ThreadMessage& message);
/**
 * Control types once sent and no longer declared. A control type's name is never reused (MK001): apps out there may
 * still send or drop a retired type by its old meaning, so no kind takes its name again.
 */
std::span<const std::string_view> RetiredControlTypes();
/** The first of `kinds` declared under a retired name; none when no kind is. The registry's own check. */
const MessageKind* DeclaredUnderRetiredName(std::span<const MessageKind> kinds);

// --- What a declaration derives --------------------------------------------------------------------------------

MessageCarrier CarrierOf(const MessageKind& kind);
/**
 * The relay's `ttl_s` for a lane record of `kind`: the shortest fixed tier that holds its lifetime — two minutes, an
 * hour (and a minute), a week — or 0 (the relay's full window) for a longer one. Fixed values, not exact ones: the
 * relay sees the field, so an exact value would fingerprint the sender. A stream record names none (0).
 */
int64_t RelayTtlSecondsOf(const MessageKind& kind);
/** How long a lane record of `kind` may have waited (relay clock) and still be taken: its lifetime. */
int64_t AcceptedAgeMsOf(const MessageKind& kind);
/** How long its sender tries to get a lane record of `kind` through: its lifetime. */
int64_t RetryWindowMsOf(const MessageKind& kind);
/**
 * How long the lane's seen-store remembers a record of `kind`: its lifetime, at most the store's retention (beyond it,
 * the kind declares applies_twice_alike).
 */
int64_t SeenRetentionMsOf(const MessageKind& kind);
/** A lane record of `kind` is kept a week by the relay (the tier of device lists and file asks). */
bool KeptAWeek(const MessageKind& kind);

// --- The one timeline rule ------------------------------------------------------------------------------------

/**
 * Whether the stored row `message` is in the timeline of its chat (`direct_thread`: a 1:1 chat): a line someone reads,
 * counts as unread, previews, finds, syncs and exports. One rule for all of them:
 *
 * - a Signal or an Ask never is (an old store may still hold one);
 * - a Fact is its line in the direct chat it travels in: none when it declares no line (a group's event in the 1:1 chat
 *   with its sender: the group's own chat has its line — a Local line its receiver wrote);
 * - a Local line always is;
 * - a type this app does not know is, by its fallback text; with none, it is not (MK009);
 * - anything else (not System, no type) is, as its own text.
 */
bool InTimeline(const ThreadMessage& message, bool direct_thread);
/**
 * A System message of a type this app does not declare, carrying no fallback text (MK009): no line, never news, never
 * a wake. Received, it is dropped unseen with its seq consumed. One of an unknown type with a fallback shows by it.
 */
bool UnknownKindWithoutFallback(const ThreadMessage& message);
/**
 * A System row with no line in a 1:1 chat: `!InTimeline(message, true)` for a declared Fact, and an unknown kind without
 * a fallback (MK009; in any chat).
 */
bool HiddenInDirectThread(const ThreadMessage& message);
/**
 * A line that is not news, by its kind (Quiet); a ByMessage kind's answer is its family's. True for an unknown kind
 * without a fallback (MK009).
 */
bool QuietByKind(const ThreadMessage& message);
/**
 * A send of `message` may wake its recipient by its kind: never a no-line or a quiet one. True for an undeclared one
 * with a fallback text; never for one without (MK009).
 */
bool MayWakeByKind(const ThreadMessage& message);

/** A Local line's id: the same on every device of the account for the same fact (`kind` + its subject parts). */
std::string LocalLineId(std::string_view control_type, std::string_view subject);

} // namespace pp::delivery
