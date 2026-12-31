// A message whose recipient no https relay knows ends with the recipient's node relays' answer: delivered when one took
// it (pp-specs contracts/relay/CARD_ENTRIES.md § delivery), else over links as with no node relay. Any other send, and
// the control lane, waits for no such answer.

#include "delivery/NodeRelayAnswer.h"

#include "delivery/DeliveryOutbox.h"
#include "delivery/OurNodeRelays.h"
#include "delivery/RelaySendCoordinator.h"

#include "common/Utilities.h"
#include "common/runtime/AppRuntime.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/error/AppError.h"
#include "core/net/OrgBackendClients.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

constexpr const char kBob[] = "account:bob";

Error NotRegistered() {
  return AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered");
}
Error Down() {
  return AppError::Network(Err::Network::ConnectFailed, "connect failed");
}

/** Answers each send with the next scripted refusal, then with `always` (none: it takes the send). */
class ScriptedRelay final : public IRelayClient {
public:
  explicit ScriptedRelay(std::optional<Error> always = std::nullopt) : always_(std::move(always)) {}
  void Next(Error refusal) {
    std::lock_guard lock(mu_);
    next_.push_back(std::move(refusal));
  }
  Roe<void> Send(const RelayEnvelope& envelope) override {
    std::lock_guard lock(mu_);
    sent_.push_back(envelope.message_id);
    if (!next_.empty()) {
      const Error refusal = next_.front();
      next_.pop_front();
      return refusal;
    }
    if (always_) {
      return *always_;
    }
    return {};
  }
  std::vector<std::string> Sent() {
    std::lock_guard lock(mu_);
    return sent_;
  }
  Roe<RelayPollResult> PollInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> AckInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> ClearInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest&) override { return Error("unused"); }

private:
  std::mutex mu_;
  std::optional<Error> always_;
  std::deque<Error> next_;
  std::vector<std::string> sent_;
};

/** Links to `linked`'s devices; each takes what it is sent. */
class Links final : public IDirectMessageClient {
public:
  void Link(const std::string& key) {
    std::lock_guard lock(mu_);
    linked_.push_back(key);
  }
  bool IsPeerReachable(const std::string& key) const override {
    std::lock_guard lock(mu_);
    return std::find(linked_.begin(), linked_.end(), key) != linked_.end();
  }
  bool IsPeerConnected(const std::string& key) const override { return IsPeerReachable(key); }
  void SendEnvelopeAsync(const std::string& key, const RelayEnvelope& envelope,
                         std::function<void(DirectSendRoe)> on_done) override {
    {
      std::lock_guard lock(mu_);
      sent_.push_back(key + " " + envelope.message_id);
    }
    on_done(DirectSendRoe());
  }
  std::vector<std::string> Sent() const {
    std::lock_guard lock(mu_);
    return sent_;
  }

private:
  mutable std::mutex mu_;
  std::vector<std::string> linked_;
  std::vector<std::string> sent_;
};

/** The outbox over the real sender. Bob lists two node relays; what goes to them waits until RunNodeCopies. */
class NodeRelayAnswerTest : public ::testing::Test {
protected:
  void SetUp() override {
    AppRuntime::Initialize(AppRuntimeConfig{});
    sender_.SetOurRelays({{"https://ours.example/api/relay", https_}});
    sender_.SetAmpClients([this](const AmpRelay& relay) -> std::shared_ptr<IRelayClient> {
      return relay.relay_id == NodeId(1) ? first_ : second_;
    });
    sender_.SetBackground([this](std::function<void()> copy) {
      std::lock_guard lock(mu_);
      copies_.push_back(std::move(copy));
    });
    RelayRoutes routes;
    routes.amp_relays_of = [](const std::string& account) {
      return account == kBob ? std::vector<AmpRelay>{{.relay_id = NodeId(1)}, {.relay_id = NodeId(2)}}
                             : std::vector<AmpRelay>{};
    };
    routes.grant_held = [this](const std::string&) { return grant_held_.load(); };
    sender_.SetRoutes(std::move(routes));
    outbox_.emplace([links = links_]() -> std::shared_ptr<IDirectMessageClient> { return links; });
    Outbox().SetRelayClient(&sender_);
    Outbox().SetOnOutcome([this](const DeliveryOutcome& outcome) {
      std::lock_guard lock(mu_);
      outcomes_.push_back(outcome);
    });
  }
  void TearDown() override {
    outbox_.reset();
    AppRuntime::Shutdown();
  }

  static RelayId NodeId(const uint8_t fill) { return RelayId::FromRaw(ByteVector(kRelayIdBytes, fill)).value(); }
  DeliveryOutbox& Outbox() { return **outbox_; }

  /** Bob's message `id`, by the relay; `member`: a group's, to him. */
  static DeliveryRequest Message(const std::string& id, const std::string& member = {}) {
    DeliveryRequest request;
    request.envelope.message_id = id;
    request.envelope.timestamp = util::NowUnixMs();
    request.envelope.recipient_account_id = kBob;
    for (const char* device : {"phone", "laptop"}) {
      RelayCopy copy;
      copy.recipient_device = device;
      copy.payload_b64 = "cA==";
      request.envelope.body.e2e.copies.push_back(std::move(copy));
    }
    request.thread_id = "t1";
    request.message_id = id;
    request.relay_recipient = kBob;
    request.amp_fallback_key = kBob;
    request.group_member = member;
    request.copy_device = member.empty() ? "relay" : "";
    return request;
  }

  void Drain() { ASSERT_TRUE(AppRuntime::DrainWorkersThenUI()); }
  /** The copies for node relays posted so far run now, as their worker runs them. */
  void RunNodeCopies() {
    std::vector<std::function<void()>> copies;
    {
      std::lock_guard lock(mu_);
      copies.swap(copies_);
    }
    for (const auto& copy : copies) {
      copy();
    }
    Drain();
  }
  size_t NodeCopiesWaiting() {
    std::lock_guard lock(mu_);
    return copies_.size();
  }
  std::vector<DeliveryOutcome> Outcomes() {
    std::lock_guard lock(mu_);
    return outcomes_;
  }
  /** Until message `id` has ended (the wait's timer runs on the coordinator). */
  bool Ended(const std::string& id) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (Outbox().SendStartedMs(id)) {
      if (std::chrono::steady_clock::now() > deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return AppRuntime::DrainWorkersThenUI();
  }

  std::shared_ptr<ScriptedRelay> https_ = std::make_shared<ScriptedRelay>(NotRegistered());
  std::shared_ptr<ScriptedRelay> first_ = std::make_shared<ScriptedRelay>();
  std::shared_ptr<ScriptedRelay> second_ = std::make_shared<ScriptedRelay>();
  std::shared_ptr<Links> links_ = std::make_shared<Links>();
  std::atomic<bool> grant_held_{true};
  std::mutex mu_;
  std::vector<std::function<void()>> copies_;
  std::vector<DeliveryOutcome> outcomes_;
  RelaySendCoordinator sender_;
  std::optional<test::TestOwner<DeliveryOutbox>> outbox_;
};

TEST_F(NodeRelayAnswerTest, AMessageANodeRelayTookIsDeliveredByRelay) {
  for (const char* member : {"", kBob}) { // a chat's message, a group's
    SCOPED_TRACE(member);
    const std::string id = std::string("m") + member;
    const size_t before = Outcomes().size();
    Outbox().Send(Message(id, member));
    Drain();
    EXPECT_EQ(Outcomes().size(), before) << "no answer yet: nothing is told";
    EXPECT_TRUE(Outbox().SendStartedMs(id));
    RunNodeCopies();
    EXPECT_FALSE(Outbox().SendStartedMs(id));
    ASSERT_EQ(Outcomes().size(), before + 1);
    const DeliveryOutcome outcome = Outcomes().back();
    EXPECT_TRUE(outcome.ok);
    EXPECT_EQ(outcome.transport, MessageTransport::Relay);
    EXPECT_EQ(outcome.relay_recipient, kBob);
    EXPECT_EQ(outcome.group_member, member);
  }
  EXPECT_TRUE(second_->Sent().empty()) << "the first healthy one, as the recipient's delivery says";
}

// The node relay answers before the https relay's word is in: the same end.
TEST_F(NodeRelayAnswerTest, AnAnswerThatCameFirstCountsToo) {
  sender_.SetBackground(nullptr); // inline: ended before the send returns
  Outbox().Send(Message("m1"));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_TRUE(Outcomes()[0].ok);
}

TEST_F(NodeRelayAnswerTest, RefusedByAllItGoesOverLinksAndFailsWithoutOne) {
  for (const bool linked : {false, true}) {
    SCOPED_TRACE(linked);
    const std::string id = linked ? "m2" : "m1";
    if (linked) {
      links_->Link("phone");
    }
    first_->Next(Down());
    second_->Next(Down());
    Outbox().Send(Message(id));
    Drain();
    EXPECT_TRUE(links_->Sent().empty()) << "their answer first";
    RunNodeCopies();
    EXPECT_FALSE(Outbox().SendStartedMs(id));
    ASSERT_FALSE(Outcomes().empty());
    const DeliveryOutcome outcome = Outcomes().back();
    EXPECT_EQ(outcome.message_id, id);
    EXPECT_EQ(outcome.ok, linked);
    if (linked) {
      EXPECT_EQ(outcome.transport, MessageTransport::Direct);
      EXPECT_EQ(links_->Sent(), std::vector<std::string>{"phone m2"});
    } else {
      EXPECT_EQ(outcome.detail, NotRegistered().message) << "the relay's reason";
      EXPECT_FALSE(outcome.retrying);
    }
  }
}

// A node relay that does not answer holds the message for the wait and no longer; its late answer changes nothing.
TEST_F(NodeRelayAnswerTest, TheWaitForThemEnds) {
  EXPECT_EQ(DeliveryOutbox::kNodeRelayAnswerWait, std::chrono::seconds(20));
  constexpr auto kWait = std::chrono::milliseconds(60);
  Outbox().SetNodeRelayAnswerWaitForTest(kWait);
  links_->Link("phone");
  const int64_t sent_ms = util::MonotonicNowMs();
  Outbox().Send(Message("m1"));
  ASSERT_TRUE(Ended("m1"));
  EXPECT_GE(util::MonotonicNowMs() - sent_ms, kWait.count() - 20) << "less a coarse clock's step";
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_TRUE(Outcomes()[0].ok);
  EXPECT_EQ(Outcomes()[0].transport, MessageTransport::Direct) << "over a link then, as with no node relay";
  ASSERT_EQ(NodeCopiesWaiting(), 1u);
  RunNodeCopies();
  EXPECT_EQ(Outcomes().size(), 1u);
}

// No copy is left with a node relay (no grant of the recipient's): nothing is waited for.
TEST_F(NodeRelayAnswerTest, WithNoCopyLeftWithThemTheSendEndsAtOnce) {
  grant_held_ = false;
  Outbox().Send(Message("m1"));
  Drain();
  EXPECT_EQ(NodeCopiesWaiting(), 0u);
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_FALSE(Outcomes()[0].ok);
}

// An https relay answers for the send: its end does not wait for the node relays' copy, which stays in the background.
TEST_F(NodeRelayAnswerTest, WhereAnHttpsRelayAnswersTheNodeCopyStaysInTheBackground) {
  https_ = std::make_shared<ScriptedRelay>();
  sender_.SetOurRelays({{"https://ours.example/api/relay", https_}});
  Outbox().Send(Message("m1"));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_TRUE(Outcomes()[0].ok);
  EXPECT_EQ(NodeCopiesWaiting(), 1u) << "not run yet";
  first_->Next(Down());
  second_->Next(Down());
  RunNodeCopies();
  EXPECT_EQ(Outcomes().size(), 1u) << "its answer is nobody's";

  https_->Next(Down()); // not a word about the recipient: tried again, as ever
  Outbox().Send(Message("m2"));
  Drain();
  ASSERT_EQ(Outcomes().size(), 2u);
  EXPECT_TRUE(Outcomes()[1].retrying);
}

// A call's control, the control lane: its copy leaves when it did, and its end waits for nothing.
TEST_F(NodeRelayAnswerTest, TheControlLaneDoesNotWait) {
  DeliveryRequest invite = Message("invite");
  invite.thread_id.clear();
  invite.amp_fallback_key.clear();
  invite.copy_device.clear();
  invite.critical_lane = true;
  Outbox().Send(std::move(invite));
  Drain();
  EXPECT_EQ(NodeCopiesWaiting(), 1u) << "on its way as the https relay answered";
  ASSERT_EQ(Outcomes().size(), 1u) << "ended with that copy still on its way";
  EXPECT_FALSE(Outcomes()[0].retrying);
  RunNodeCopies();
  EXPECT_EQ(first_->Sent(), std::vector<std::string>{"invite"});
  EXPECT_EQ(Outcomes().size(), 1u);
}

// A message tried again, and one that waited behind it, end the same way, in order.
TEST_F(NodeRelayAnswerTest, ARetriedMessageAndTheOneBehindItEndWithThemToo) {
  https_->Next(Down());
  first_->Next(Down()); // the first try: no relay took it
  second_->Next(Down());
  Outbox().Send(Message("m1"));
  Outbox().Send(Message("m2"));
  Drain();
  RunNodeCopies();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_TRUE(Outcomes()[0].retrying);
  Outbox().Retry();
  for (int i = 0; i < 4; ++i) {
    Drain();
    RunNodeCopies();
  }
  ASSERT_EQ(Outcomes().size(), 3u);
  EXPECT_EQ(Outcomes()[1].message_id, "m1");
  EXPECT_TRUE(Outcomes()[1].ok);
  EXPECT_EQ(Outcomes()[2].message_id, "m2");
  EXPECT_TRUE(Outcomes()[2].ok);
}

TEST_F(NodeRelayAnswerTest, CancelledWhileItWaitsNothingIsToldAndTheNextGoes) {
  Outbox().Send(Message("m1"));
  Drain();
  Outbox().Cancel("m1");
  Outbox().Send(Message("m2"));
  for (int i = 0; i < 3; ++i) {
    Drain();
    RunNodeCopies();
  }
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_EQ(Outcomes()[0].message_id, "m2");
}

TEST_F(NodeRelayAnswerTest, AnAnswerAfterTheOutboxIsGoneReachesNothing) {
  Outbox().Send(Message("m1"));
  Drain();
  outbox_.reset();
  RunNodeCopies();
  EXPECT_TRUE(Outcomes().empty());
}

TEST(NodeRelayAnswerWordTest, TheFirstWordStandsAndIsToldOnce) {
  for (const bool asked_first : {true, false}) {
    NodeRelayAnswer answer;
    EXPECT_FALSE(answer.Asked());
    answer.Ask();
    EXPECT_TRUE(answer.Asked());
    std::vector<bool> told;
    if (asked_first) {
      answer.WhenEnded([&told](const bool taken) { told.push_back(taken); });
      EXPECT_TRUE(told.empty());
    }
    answer.End(true);
    answer.End(false);
    if (!asked_first) {
      answer.WhenEnded([&told](const bool taken) { told.push_back(taken); });
    }
    EXPECT_EQ(told, std::vector<bool>{true});
  }
}

} // namespace
} // namespace pp::delivery
