#pragma once

#include <cstddef>
#include <cstdint>
#include "delivery/types/Names.h"

namespace pp::delivery {

/**
 * The most a text we send may have, a message's, a caption's or an edit's: bytes of UTF-8, checked before anything is
 * stored. What a composer counts against.
 */
inline constexpr size_t kMaxSentTextBytes = 48 * 1024;
/** The most a stored message's text has, a received one's too (an older app sends as much). */
inline constexpr size_t kMaxComposeTextBytes = 64 * 1024;
/** What a device still reads as one plaintext. What it sends stays within kMaxCopyPlaintextBytes. */
inline constexpr size_t kMaxE2ePlaintextBytes = 128 * 1024;
inline constexpr size_t kMaxRelayEnvelopeBytes = 256 * 1024;
inline constexpr size_t kMaxRelayEnvelopeJsonBytes = 256 * 1024;
/** What a relay keeps as one record: an envelope as it is sent (pp-specs contracts/relay/AMP.md, Limits). */
inline constexpr size_t kMaxRelayRecordBytes = 128 * 1024;
/**
 * What a builder of large messages counts against: a plaintext of this size, sealed for one device, fits a relay record
 * by itself with the largest account card beside it (relay_records_test.cpp builds that card), however many devices the
 * recipient has. Nothing holds a send to it: a larger one goes as it is, and a relay that refuses it ends it. A text at
 * its most is well within it, with the ranges it marks and what a group's copy adds.
 */
inline constexpr size_t kMaxCopyPlaintextBytes = 56 * 1024;
/** The same beside an account card of `card_bytes` (as JSON), when that is known: ours, as it rides. */
constexpr size_t MaxCopyPlaintextBytes(const size_t card_bytes) {
  constexpr size_t kAround = 8 * 1024; // the envelope's own fields and signature, the session's opener
  const size_t taken = card_bytes + kAround;
  // Sealed bytes travel as base64: four characters for three.
  const size_t left = taken < kMaxRelayRecordBytes ? (kMaxRelayRecordBytes - taken) / 4 * 3 : 0;
  return left > kMaxCopyPlaintextBytes ? left : kMaxCopyPlaintextBytes;
}
inline constexpr size_t kMaxPollBatchMessages = 100;
/** A group holds at most this many members (the owner's device checks it; a hard stop may come). */
inline constexpr int kGroupMemberLimit = 50;
/** WorkManager backup when alerts on (milliseconds). */
inline constexpr uint64_t kWorkManagerAlertsOnBackupIntervalMs = 3ULL * 60ULL * 60ULL * 1000ULL;
/** WorkManager when alerts off (~15 min Android minimum). */
inline constexpr uint64_t kWorkManagerAlertsOffIntervalMs = 15ULL * 60ULL * 1000ULL;
inline constexpr int kMaxOutboxRetryAttempts = 5;
/** The highest number a message may have (`sender_seq`), ours and a peer's: one above it is refused. */
inline constexpr uint64_t kMaxSenderSeq = uint64_t{1} << 62;
/** The most numbers one gap repair of a public chat names (a private chat's names the whole gap). */
inline constexpr uint64_t kMaxGapRepairSeqSpan = 500;
inline constexpr size_t kDefaultTailSyncLimit = 50;
/** One older-history page per user-initiated sync. */
inline constexpr size_t kUserSyncOlderHistoryLimit = 25;
inline constexpr size_t kDefaultMessagesPageSize = 100;
/**
 * Shown messages a chat opens with when switched to: a direct or AI chat, a group. Older ones come a page
 * (kDefaultMessagesPageSize) at a time when scrolled up, or when the screen is not filled.
 */
inline constexpr size_t kChatFirstScreenMessagesDirect = 30;
inline constexpr size_t kChatFirstScreenMessagesGroup = 50;
/**
 * Stored rows a scroll to the top of the chat loads at a time (the fill of a screen the rows do not fill still loads
 * kDefaultMessagesPageSize). Device data 2026-11-12: a page of 95 rows cost a 203 ms frame.
 */
inline constexpr size_t kChatOlderPageMessages = 40;
/** Cap on chat transcript rows kept in the Rml `messages` data-for window. */
inline constexpr size_t kMaxMessagesDomWindow = 200;
/**
 * Rows dropped at once when a pinned transcript goes over the cap. The list is bound by index, so every
 * drop makes the UI re-parse all rows; dropping one row per new message meant that for every message.
 */
inline constexpr size_t kMessagesDomWindowTrimBatch = 50;
inline constexpr size_t kMaxOpenThreadDbs = 16;
/** Cap merged annotations per target message. */
inline constexpr size_t kMaxAnnotationsPerTarget = 32;

/**
 * Largest plaintext attachment sent or answered peer-to-peer (`/pp/blob/1.0.0`, 15 s timeout), whatever the
 * account's tier: a bigger one goes through the server only. The send, receive and auto-download limits live
 * in `AttachmentLimits` (lib/messaging).
 */
inline constexpr uint64_t kMaxDirectAttachmentBytes = 4ULL * 1024ULL * 1024ULL;

/** AI compaction (v3). */
inline constexpr int kCompactionTurnThreshold = 20;
inline constexpr size_t kMaxSummaryBytes = 8 * 1024;
inline constexpr int kCompactionMinTurnsKept = 6;

} // namespace pp::delivery
