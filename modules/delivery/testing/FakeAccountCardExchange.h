#pragma once

// The account-card exchange in memory, for records' tests (never linked into an app or a serving node).

#include "delivery/IAccountCardExchange.h"

#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** Fetches answer at once, as `SetReply` says (none: every device is not reached); asks reach the set answer. */
class FakeAccountCardExchange final : public IAccountCardExchange {
public:
  using Reply = std::function<Roe<AccountCardReply>(const std::string& peer_id, const AccountCardRequest& request)>;

  void SetReply(Reply reply) {
    std::lock_guard lock(mu_);
    reply_ = std::move(reply);
  }
  /** A device `remote_peer_id` asks us: what the answer set by the records gives (none set: "not_available"). */
  AccountCardReply Ask(const AccountCardRequest& request, const std::string& remote_peer_id) {
    Answer answer;
    {
      std::lock_guard lock(mu_);
      answer = answer_;
    }
    return answer ? answer(request, remote_peer_id) : AccountCardReply{.error = "not_available"};
  }
  bool Answers() const {
    std::lock_guard lock(mu_);
    return static_cast<bool>(answer_);
  }
  /** The devices asked, in order. */
  std::vector<std::string> Asked() const {
    std::lock_guard lock(mu_);
    return asked_;
  }

  void SetAnswer(Answer answer) override {
    std::lock_guard lock(mu_);
    answer_ = std::move(answer);
  }
  void FetchAsync(const std::string& peer_id, const AccountCardRequest& request,
                  std::function<void(Roe<AccountCardReply>)> on_done) override {
    Reply reply;
    {
      std::lock_guard lock(mu_);
      asked_.push_back(peer_id);
      reply = reply_;
    }
    if (on_done) {
      on_done(reply ? reply(peer_id, request) : Roe<AccountCardReply>(Error("not reached")));
    }
  }

private:
  mutable std::mutex mu_;
  Reply reply_;
  Answer answer_;
  std::vector<std::string> asked_;
};

} // namespace pp::delivery
