#pragma once

#include "conversation/types/ThreadTypes.h"
#include "delivery/types/ChatPayloadTypes.h"
#include "messaging/types/AttachmentDownloadState.h"
#include "messaging/types/FileOfferResult.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include "messaging/types/Names.h"

namespace pp::messaging {

// What drawing a transcript reads (the screens' view of the messages): an attachment card's state, a voice bubble's,
// the mark beside a message of ours, and the facts a transcript needs besides its entries.

/**
 * A received file the fetch could not get: asking its sender for it (ConversationsHub::AskForFile), read by the rule
 * the ask goes by (FileAskStandingOf). All empty for any other card. In memory on this device: a restart forgets them.
 */
struct TranscriptFileAsk {
  /** "Ask the sender" is offered: a received file, the sender's app answers asks, not asked today (or the place failed). */
  bool can_ask = false;
  /** When this device asked about the file (Unix ms); 0: not asked. */
  int64_t asked_at = 0;
  /** The sender's last answer that gave no place (Gone, Busy, CannotPlace); none once a place is offered. */
  std::optional<FileOfferResult> refusal;
  /** Busy: when the sender says to ask again (seconds); 0 otherwise. */
  int64_t retry_after_s = 0;
};

/** What a message's attachment card shows: its download state, the files on disk and, failed, its file ask. */
struct TranscriptAttachmentView {
  AttachmentDownloadState state = AttachmentDownloadState::Pending;
  /** The viewable file (empty: none on disk, or a large private video kept off disk until opened). */
  std::string local_path;
  /** A video's poster frame, or a sound file's cover from its own tags (empty: none). */
  std::string poster_path;
  /** A sound file's own title and artist and its length, read on this device from its tags (empty / 0: none). */
  std::string audio_title;
  std::string audio_artist;
  int64_t audio_duration_ms = 0;
  /**
   * False for a picture that must not be decoded for display: its header is unreadable or declares more pixels
   * than AttachmentLimits::max_image_pixels. Such a card is a file row with "Open".
   */
  bool inline_image_ok = true;
  /** A picture's size in pixels the right way up (its EXIF orientation applied); 0 when unknown. */
  int image_width = 0;
  int image_height = 0;
  /**
   * A picture whose preview is not made yet: the bubble is a placeholder of the picture's size (the fallback size,
   * kPicturePlaceholderFallback*, when it is not known without decrypting) and `local_path` is empty; the preview has
   * been asked for. A picture's bubble never shows the full picture once it is longer than the preview.
   */
  bool picture_placeholder = false;
  /**
   * A file above the direct size: stored encrypted, shown as a file row (a video: a placeholder with its size)
   * with Open until an Open has made its view for this session. `local_path` is that view, empty before.
   */
  bool on_demand = false;
  /** Percent of a download in progress (0..100), -1 when not downloading or not yet known. */
  int download_percent = -1;
  /** The file's key in messaging's attachment downloads (AttachmentFetchWorkflow::JobKeyFor), set while it is not downloaded yet: `dl-key`, `dl-card`. */
  std::string download_key;
  /** State Failed: the file ask's facts. */
  TranscriptFileAsk ask;
};

/**
 * A large picture's placeholder size before its preview exists (its own size is read from the preview: the large file
 * is not decrypted to draw a bubble): the bubble's width, 4:3.
 */
inline constexpr int kPicturePlaceholderFallbackWidth = 1600;
inline constexpr int kPicturePlaceholderFallbackHeight = 1200;

/** What a voice message's bubble shows while it plays (all zero when it is not the one playing). */
struct VoiceBubbleState {
  bool playing = false;
  bool paused = false;
  int64_t position_ms = 0;
  int64_t duration_ms = 0;
};

/**
 * The mark beside a message of ours: a clock while a send of it is under way, the red mark when it did not go out,
 * nothing once it is out. The presenter decides it; the transcript draws it.
 */
enum class SendMark { None, Queued, Failed };

/** What drawing a transcript needs besides its entries: names, control lines, attachment state. */
struct TranscriptFacts {
  std::function<std::string(const std::string& contact_id)> sender_label;
  /** Local file of a sender's cached profile photo; empty: none cached, the letter avatar shows. */
  std::function<std::string(const std::string& contact_id)> sender_icon;
  /** The id a sender's letter-avatar colour is seeded with (the person's account id when known). */
  std::function<std::string(const std::string& contact_id)> sender_stable_id;
  /**
   * The Account ID of a contact card message that passes the check a tap makes (ContactCardExchange::Check), else empty.
   * Checked once per message and kept (InboxController); the bubble's photo and colour come only from a card that
   * passes. Unset: no card passes.
   */
  std::function<std::string(const std::string& message_id, const ChatContactCardFields& card)> card_account;
  /** A feature's control message line, names included; none: the message's own text. */
  std::function<std::optional<std::string>(const ThreadMessage&)> control_line;
  std::function<TranscriptAttachmentView(const ThreadMessage&)> attachment;
  /** A group member's public name (card nickname, then directory nickname, then short id; never a local remark). */
  std::function<std::string(const std::string& account_id)> member_name;
  /** This account's id: a group line about it reads "you". */
  std::string local_account;
  /**
   * Voice messages: drawn as a play / pause bubble when this build can play them (false on Linux: a file row),
   * with the length clamped to `voice_max_seconds` and the progress `voice_state` gives. The GUI sets these.
   */
  bool voice_supported = false;
  int voice_max_seconds = 120;
  std::function<VoiceBubbleState(const std::string& message_id)> voice_state;
  /** Sound files (an MP3 sent as a file) play in place with the voice controls, not in the system's viewer. */
  bool audio_files_play = false;
  /** The open chat is a group (or a broadcast / AI thread, not a 1:1): its call records are not tappable. The GUI sets this. */
  bool thread_is_group = false;
  /** "Edit" is offered on this message now (the message menu's own condition); the wide layout's hover bar shows a pencil for it. Optional. The GUI sets this. */
  std::function<bool(const std::string& message_id)> can_edit;
  /**
   * What the message menu offers on this message beyond Edit (the same decision, MessageMenuSlots.h): a reaction row, a
   * Reply. The wide layout's hover bar draws only these. Unset: neither. The GUI sets this.
   */
  struct MessageBarOffer {
    bool react = false;
    bool reply = false;
  };
  std::function<MessageBarOffer(const std::string& message_id)> bar_offer;
  /** The send mark on a message (none when unset). The GUI sets this. */
  std::function<SendMark(const ThreadMessage&)> send_mark;
  /**
   * The words of a "did not go out" line (a local send_failure row) when they depend on the message it is under (how a
   * tap on its red mark goes on); none: the reason's own words. The GUI sets this.
   */
  std::function<std::optional<std::string>(const ThreadMessage& failure_row)> send_failure_line;
};

} // namespace pp::messaging
