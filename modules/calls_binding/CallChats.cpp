#include "calls_binding/CallChats.h"

#include "calls_binding/CallWords.h"

#include <utility>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

namespace {

class CallChats final : public calls::ICallChats {
public:
  explicit CallChats(const conversation::IThreadCatalog& threads) : threads_(threads) {}

  Roe<std::optional<calls::CallChat>> ChatOf(const std::string& chat_id) const override {
    const auto thread = threads_.GetThread(chat_id);
    if (!thread) {
      return thread.error();
    }
    return *thread ? std::optional<calls::CallChat>(CallChatOf(**thread)) : std::optional<calls::CallChat>();
  }

private:
  const conversation::IThreadCatalog& threads_;
};

class CallConversation final : public calls::ICallConversation {
public:
  explicit CallConversation(std::shared_ptr<conversation::ILiveSessionConversation> conversation)
      : conversation_(std::move(conversation)) {}

  Roe<std::optional<std::string>> ChatFor(const std::string& peer,
                                          const std::optional<std::string>& group_id) override {
    return conversation_->ThreadFor(peer, group_id);
  }

  std::optional<std::set<std::string>> GroupMembers(const std::string& group_id) const override {
    return conversation_->GroupMembers(group_id);
  }

  std::optional<calls::CallGroupStanding> StandingIn(const std::string& group_id,
                                                     const std::string& account) const override {
    const auto standing = conversation_->StandingIn(group_id, account);
    if (!standing) {
      return std::nullopt;
    }
    return calls::CallGroupStanding{.member = standing->member,
                                    .may_bring_guest = standing->may_bring_guest,
                                    .may_remove_guest = standing->may_remove_guest,
                                    .may_invite_to_group = standing->may_invite_to_group};
  }

  std::optional<calls::CallGroupCopy> CopyOf(const std::string& group_id) const override {
    const auto copy = conversation_->CopyStateOf(group_id);
    if (!copy) {
      return std::nullopt;
    }
    return calls::CallGroupCopy{.statement_epoch = copy->statement_epoch, .changes_hash = copy->changes_hash};
  }

  calls::CallGroupCopyOrder NoteCopy(const std::string& group_id, const calls::CallGroupCopy& theirs,
                                     const std::string& peer) override {
    return CopyOrderOf(conversation_->NoteCopyState(
        group_id, {.statement_epoch = theirs.statement_epoch, .changes_hash = theirs.changes_hash}, peer));
  }

private:
  const std::shared_ptr<conversation::ILiveSessionConversation> conversation_;
};

} // namespace

calls::CallChat CallChatOf(const conversation::Thread& thread) {
  return {.id = thread.id,
          .kind = ChatKindOf(thread.kind),
          .peer = thread.peer_identity_value,
          .group_id = thread.group_id};
}

std::shared_ptr<const calls::ICallChats> MakeCallChats(const conversation::IThreadCatalog& threads) {
  return std::make_shared<CallChats>(threads);
}

std::shared_ptr<calls::ICallConversation> MakeCallConversation(
    std::shared_ptr<conversation::ILiveSessionConversation> conversation) {
  return conversation ? std::make_shared<CallConversation>(std::move(conversation)) : nullptr;
}

} // namespace pp::calls_binding
