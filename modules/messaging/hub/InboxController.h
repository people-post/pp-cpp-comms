#pragma once

#include "delivery/types/SystemControl.h"

#include "common/Module.h"
#include "delivery/types/ChatPayloadTypes.h"
#include "messaging/types/IThreadMentionsStore.h"
#include "core/people/ContactsStore.h"
#include "messaging/TranscriptAssembly.h"
#include "conversation/types/IThreadStore.h"
#include "conversation/types/ThreadTypes.h"
#include "core/people/DirectoryShadowCache.h"
#include "messaging/attachments/AttachmentFetchWorkflow.h"
#include "messaging/hub/PeerDisplaySources.h"
#include "messaging/types/TranscriptViews.h"

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::conversation {
class GroupMembershipWorkflow;
} // namespace pp::conversation

namespace pp::messaging {

/** Stored title of a new AI thread until its first question names it (shown localized by the GUI). */
inline constexpr const char* kDefaultAiThreadTitle = "New chat";

/**
 * An inbound message counts as unread in `thread_id`: always, unless it is the open chat and the user is looking at
 * the app (`attentive`). Shared by the unread count and the "you were mentioned" marker.
 */
inline bool CountsAsUnread(const std::string& thread_id, const std::string& active_thread_id, bool attentive) {
  return thread_id != active_thread_id || !attentive;
}

class InboxController : public Module {
public:
  InboxController(IThreadStore& store, ContactsStore& contacts, PeerDisplayResolver& labels,
                  DirectoryShadowCache* shadows = nullptr);

  void SetGroupMembership(GroupMembershipWorkflow* groups);
  /** The system-control families features bind: how their messages show (hidden, worded). Not owned. */
  void SetSystemControls(const SystemControlRegistry* controls) { controls_ = controls; }
  void SetCardCheckForTest(std::function<Roe<std::string>(const ChatContactCardFields&)> check) {
    check_card_ = std::move(check);
  }

  /** The chats the user has (a direct chat made only by a group's events is left out until it is theirs). */
  Roe<std::vector<Thread>> ListThreads();
  /** The user did something with this chat (opened, pinned it): it is listed from now on. */
  void KeepListed(const std::string& thread_id);
  Roe<Thread> GetActiveThread() const;
  const std::string& ActiveThreadId() const { return active_thread_id_; }

  Roe<Thread> OpenThread(const std::string& thread_id);
  void ClearActiveThread();
  Roe<Thread> CreateNewAiThread();
  /** A new AI thread, stored but not opened (the open chat stays as it is). */
  Roe<Thread> CreateAiThread();
  Roe<Thread> CreateDirectThread(const std::string& contact_id, ThreadChannel channel);
  Roe<Thread> FindOrCreateDirectThread(const std::string& contact_id);
  Roe<Thread> FindOrCreateDirectThread(const std::string& contact_id, ThreadChannel channel);
  /**
   * The same chat FindOrCreateDirectThread finds or makes, but not opened: it does not become the active thread, is not
   * marked read and is not listed on its own (a call from a contact's page reads the thread id and nothing else).
   */
  Roe<Thread> FindOrCreateDirectThreadQuietly(const std::string& contact_id, ThreadChannel channel);
  Roe<Thread> CreateGroup(const std::string& title, const std::vector<std::string>& member_contact_ids);
  Roe<void> SetThreadLocalTitle(const std::string& thread_id, const std::string& local_title);
  /**
   * Names an AI thread after its first question (`first_message` is the raw text; the title is cut to
   * kAiThreadTitleMaxChars display characters, and a sensitive message keeps the default title). Applies only
   * while the thread still has kDefaultAiThreadTitle; does not notify (the caller refreshes the list as part of
   * the send).
   */
  Roe<void> NameAiThreadFromFirstMessage(const std::string& thread_id, const std::string& first_message);

  Roe<void> CloseThread(const std::string& thread_id);
  Roe<void> ClearThreadHistory(const std::string& thread_id, bool forget_memory);
  /**
   * "Delete for me": the message's content and its attachment / image bytes are deleted from this device;
   * an id-only tombstone stays so sync cannot bring it back, and the bubble shows "This message was deleted".
   * Nothing is sent.
   */
  Roe<void> DeleteMessageForMe(const std::string& thread_id, const std::string& message_id);
  /**
   * After a message's row became a tombstone (here, or by its sender's retract): delete its bytes, forget a
   * summary that folded it in, and stop the list preview from showing its text.
   */
  void AfterMessageDeleted(const std::string& thread_id, const ThreadMessage& original);
  /**
   * After a message's text was replaced by an edit (its sender's, or ours): its mention marker goes (the edited text is
   * plain), a summary that folded it in is forgotten, and the list preview shows the new text when it is the newest
   * message. The chat does not move up the list.
   */
  void AfterMessageEdited(const std::string& thread_id, const ThreadMessage& before, const ThreadMessage& after);
  Roe<void> ForgetThreadMemory(const std::string& thread_id);

  void MarkThreadRead(const std::string& thread_id);
  /** `even_if_active`: count it although it is the active thread (the user left its page, e.g. back to the list). */
  void IncrementUnread(const std::string& thread_id, int delta = 1, bool even_if_active = false);
  /**
   * `attentive`: the user is looking at the app right now (AppLifecycle::IsUserAttentive(), taken by the caller). The
   * open thread counts as unread when nobody is looking at it; no default, so a caller cannot forget to decide. The
   * chat's place in the list is the store's, from the message as it was stored (IMessageRows::AppendMessage).
   */
  void OnInboundMessagePersisted(const std::string& thread_id, const std::optional<std::string>& preview,
                                 bool attentive);
  /** The same for something that happened here now (a group ended, we were removed): the chat moves to now. */
  void OnLocalEvent(const std::string& thread_id, const std::string& preview, bool attentive);
  int SumUnread() const;
  /** SumUnread(), or empty when the thread list could not be read (0 would then look like "all read"). */
  std::optional<int> SumUnreadIfKnown() const;
  int SumUnreadForContact(const std::string& contact_id) const;
  /** `assistant_text`: an AI answer, shown as is (only the user's own text is checked for codes and pasted blobs). */
  Roe<void> UpdatePreview(const std::string& thread_id, const std::string& preview, bool assistant_text = false);

  /**
   * The thread's transcript entries, drawn by the GUI with Facts().
   * @param oldest_inclusive when set, load pages until this display_order is included
   *        (expanded window after scroll-up); otherwise newest page only.
   */
  std::vector<TranscriptRow> BuildTranscript(const std::string& thread_id,
                                             std::optional<int64_t> oldest_inclusive = std::nullopt,
                                             std::optional<int64_t> newest_inclusive = std::nullopt) const;
  /** Bound to this controller; valid while it lives. */
  TranscriptFacts Facts() const;
  /** True when local transcript has rows older than the given display_order. */
  bool HasLocalMessagesBefore(const std::string& thread_id, int64_t before_display_order) const;

  PeerDisplayLabel ResolveThreadLabel(const Thread& thread) const;
  PeerDisplayResolver& Labels() { return labels_; }
  const PeerDisplayResolver& Labels() const { return labels_; }
  DirectoryShadowCache* Shadows() { return shadows_; }

  using ThreadChangedCallback = std::function<void()>;
  /**
   * Any thread; nullptr unwires it. Unwiring does not stop a call NotifyThreadChanged already posted, which runs the
   * callback it copied: an app clears it behind its runtime's teardown gate (posted tasks from before it never run), or
   * makes the callback safe to run once more.
   */
  void SetOnThreadChanged(ThreadChangedCallback callback);
  /** The thread list changed: the callback runs on the UI thread (posted while the runtime runs, from any thread). */
  void NotifyThreadChanged();

  using ChatOrderMovedCallback = std::function<void(const std::string& thread_id)>;
  /**
   * A message was filed among the older rows of a chat (IThreadTranscript::InsertMessageBefore): the `display_order` of
   * every later row moved by one, so one read before (a pager's cursor, a search hit) is read again. On the UI thread,
   * before the messages-changed callback. Wiring and unwiring as SetOnThreadChanged.
   */
  void SetOnChatOrderMoved(ChatOrderMovedCallback callback);
  void NotifyChatOrderMoved(const std::string& thread_id);

  void SetProfileDataDir(std::string profile_dir);
  void SetAttachmentDownloads(AttachmentFetchWorkflow* downloads);
  /** The unread-mention marker: a thread's rows go when it is opened or deleted, a message's when it is. */
  void SetThreadMentions(IThreadMentionsStore* mentions) { mentions_ = mentions; }
  /**
   * Drops a message's queued send (MeshDeliveryOrchestrator::CancelPendingSend): an edit of ours not sent yet goes
   * nowhere once its message is deleted here (DeleteMessageForMe).
   */
  void SetCancelPendingSend(std::function<void(const std::string& message_id)> cancel) {
    cancel_pending_send_ = std::move(cancel);
  }
  /**
   * Whether a sender's app answers file asks (its account lists kDeviceFeatureFileAsk): a failed card's
   * TranscriptAttachmentView::ask reads it. Unset: no sender does, and no card offers an ask.
   */
  void SetFileAskSenders(std::function<bool(const std::string& sender)> answers) {
    file_ask_senders_ = std::move(answers);
  }

private:
  std::string ResolveSenderLabel(const std::string& sender_contact_id) const;
  std::optional<std::string> ControlLine(const ThreadMessage& message) const;
  TranscriptAttachmentView AttachmentView(const ThreadMessage& message) const;

  IThreadStore& store_;
  ContactsStore& contacts_;
  PeerDisplayResolver& labels_;
  const SystemControlRegistry* controls_ = nullptr;
  DirectoryShadowCache* shadows_ = nullptr;
  GroupMembershipWorkflow* groups_ = nullptr;
  std::string profile_data_dir_;
  AttachmentFetchWorkflow* attachment_downloads_ = nullptr;
  /** Pixel-cap verdict and upright size per view file, so a render does not re-read the head of every picture. */
  struct InlineImageFacts {
    bool ok = false;
    int width = 0;
    int height = 0;
  };
  mutable std::unordered_map<std::string, InlineImageFacts> inline_image_ok_;
  /**
   * Contact card messages already checked: message id -> the checked Account ID, empty for a card that failed. Checked on
   * the first draw of a message, forgotten when the open chat changes and whenever it passes kMaxCheckedCards (so it
   * never outgrows one chat's visible cards by much).
   */
  mutable std::mutex checked_cards_mu_;
  mutable std::unordered_map<std::string, std::string> checked_cards_;
  static constexpr size_t kMaxCheckedCards = 256;
  /** The check itself; ContactCardExchange::Check unless a test says otherwise. */
  std::function<Roe<std::string>(const ChatContactCardFields&)> check_card_;
  std::string CheckedCardAccount(const std::string& message_id, const ChatContactCardFields& card) const;
  std::string active_thread_id_;
  /**
   * Held around each read-modify-write of one thread row here (GetThread ... UpsertThread): the ingest threads add
   * unread / preview while the UI thread marks read, and a lost update would resurrect unread or keep a stale
   * preview. Never held across a callback or another locked method (not recursive).
   */
  std::mutex thread_row_mu_;
  IThreadMentionsStore* mentions_ = nullptr;
  std::function<void(const std::string&)> cancel_pending_send_;
  std::function<bool(const std::string&)> file_ask_senders_;
  /** One unread more (when it counts) and `preview`; with `moved_to`, the chat's time. */
  void NoteNews(const std::string& thread_id, const std::optional<std::string>& preview, bool attentive,
                std::optional<int64_t> moved_to);
  // The callback now (a copy): set on the owner's thread, read on any.
  ThreadChangedCallback ThreadChangedCallbackNow() const;
  // The list changed by a call on the caller's own thread (the UI's): the callback runs here, now.
  void ThreadChangedHere() const;
  mutable std::mutex on_thread_changed_mu_;
  ThreadChangedCallback on_thread_changed_;
  ChatOrderMovedCallback on_chat_order_moved_; // on_thread_changed_mu_
};

} // namespace pp::messaging
