// A message whose recipient no https relay knows ends with the recipient's node relays' answer: delivered when one took
// it (pp-specs contracts/relay/CARD_ENTRIES.md § delivery), else over links as with no node relay. One whose https relays
// failed themselves does too, and is queued when no node relay took it; when one did, the tries it has left go on
// quietly. Any other send, and the control lane, waits for no such answer.

#include "delivery/NodeRelayAnswer.h"

#include "delivery/DeliveryOutbox.h"
#include "delivery/OurNodeRelays.h"
#include "delivery/RelaySendCoordinator.h"

#include "common/Utilities.h"
#include "common/runtime/AppRuntime.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/error/AppError.h"
#include "core/net/OrgBackendClients.h"
#include "delivery/OutboundMessage.h"
#include "delivery/DeliveryRowMark.h"
#include "delivery/testing/InMemoryDeliveryStores.h"
#include "delivery/types/MessagingLimits.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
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
    if (on_send) {
      on_send(envelope);
    }
    std::lock_guard lock(mu_);
    sent_.push_back(envelope.message_id);
    with_grant_only_.push_back(envelope.relay_with_grant_only);
    if (envelope.relay_with_grant_only && envelope.relay_as_stranger) {
      return AppError::Auth(Err::Auth::StrangerQuota, "not without the recipient's grant"); // as RelayMailboxClient
    }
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
  std::vector<bool> WithGrantOnly() {
    std::lock_guard lock(mu_);
    return with_grant_only_;
  }
  /** Before it answers; set before anything is sent. */
  std::function<void(const RelayEnvelope&)> on_send;
  Roe<RelayPollResult> PollInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> AckInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> ClearInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest&) override { return Error("unused"); }

private:
  std::mutex mu_;
  std::optional<Error> always_;
  std::deque<Error> next_;
  std::vector<std::string> sent_;
  std::vector<bool> with_grant_only_;
};

/** Links to `linked`'s devices; each takes what it is sent, at once or, held, when released. */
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
      if (held_) {
        waiting_.push_back(std::move(on_done));
        return;
      }
    }
    on_done(DirectSendRoe());
  }
  void Hold() {
    std::lock_guard lock(mu_);
    held_ = true;
  }
  void Release() {
    std::vector<std::function<void(DirectSendRoe)>> waiting;
    {
      std::lock_guard lock(mu_);
      held_ = false;
      waiting.swap(waiting_);
    }
    for (const auto& on_done : waiting) {
      on_done(DirectSendRoe());
    }
  }
  std::vector<std::string> Sent() const {
    std::lock_guard lock(mu_);
    return sent_;
  }

private:
  mutable std::mutex mu_;
  bool held_ = false;
  std::vector<std::function<void(DirectSendRoe)>> waiting_;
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

  /** Carol's message `id`, in her chat: no relay knows her, and she has no node relay. */
  static DeliveryRequest ToCarol(const std::string& id) {
    DeliveryRequest message = Message(id);
    message.thread_id = "t2";
    message.envelope.recipient_account_id = "account:carol";
    message.relay_recipient = message.amp_fallback_key = "account:carol";
    return message;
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

  https_->Next(AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded")); // an answer, and not the last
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

  https_->Next(Down());
  DeliveryRequest ring = Message("ring");
  ring.thread_id.clear();
  ring.critical_lane = true;
  Outbox().Send(std::move(ring));
  Drain();
  EXPECT_EQ(NodeCopiesWaiting(), 1u);
  ASSERT_EQ(Outcomes().size(), 2u);
  EXPECT_TRUE(Outcomes()[1].retrying) << "on its own backoff, whatever a node relay says";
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

// A retry goes on with its other chats while one waits for them; that chat's own next message goes when it ended, and
// nothing passes it meanwhile.
TEST_F(NodeRelayAnswerTest, ARetryHoldsOnlyTheChatThatWaits) {
  https_->Next(Down());
  first_->Next(Down()); // no relay took the first try
  second_->Next(Down());
  Outbox().Send(Message("b1"));
  Outbox().Send(Message("b2"));
  Drain();
  RunNodeCopies();
  https_->Next(Down());
  Outbox().Send(ToCarol("c1"));
  Outbox().Send(ToCarol("c2"));
  Drain();
  const size_t before = Outcomes().size();

  Outbox().Retry();
  Drain();
  EXPECT_TRUE(Outbox().SendStartedMs("b1")) << "waits";
  ASSERT_EQ(Outcomes().size(), before + 2) << "the other chat's went on meanwhile, in order";
  EXPECT_EQ(Outcomes()[before].message_id, "c1");
  EXPECT_EQ(Outcomes()[before + 1].message_id, "c2");
  Outbox().Send(Message("b3"));
  Outbox().Retry(); // another one meanwhile
  Drain();
  EXPECT_EQ(NodeCopiesWaiting(), 1u) << "b1's; none behind it was sent";

  for (int i = 0; i < 3; ++i) {
    RunNodeCopies();
  }
  ASSERT_EQ(Outcomes().size(), before + 5);
  EXPECT_EQ(Outcomes()[before + 2].message_id, "b1");
  EXPECT_EQ(Outcomes()[before + 3].message_id, "b2");
  EXPECT_EQ(Outcomes()[before + 4].message_id, "b3");
  EXPECT_EQ(first_->Sent(), (std::vector<std::string>{"b1", "b1", "b2", "b3"}));
}

// A message in two records: one is to be tried again, the other waits. The next message stays behind the first of them,
// whichever ends first, the wait or the retry's other chats.
TEST_F(NodeRelayAnswerTest, WhatIsToBeTriedAgainStillHoldsTheChatWhenTheWaitEnded) {
  for (const bool others_last : {false, true}) {
    SCOPED_TRACE(others_last);
    const std::string id = others_last ? "n" : "m";
    for (int n = 0; n < 2; ++n) {
      https_->Next(Down());
      first_->Next(Down());
      second_->Next(Down());
      Outbox().Send(Message(id + "1"));
    }
    Outbox().Send(Message(id + "2"));
    Drain();
    if (others_last) {
      https_->Next(Down());
      DeliveryRequest one = ToCarol("c1"); // one copy: tried again over its device's link first
      one.envelope.body.e2e.copies.resize(1);
      one.envelope.body.e2e.copies[0].recipient_device = "tablet";
      Outbox().Send(std::move(one));
      Drain();
      links_->Link("tablet");
      links_->Hold(); // it stays on its way there
    }
    RunNodeCopies();
    const size_t tried = https_->Sent().size();
    https_->Next(Down()); // the first record again, taken by none; the second is not known there, and waits
    first_->Next(Down());
    second_->Next(Down());
    Outbox().Retry();
    Drain();
    RunNodeCopies();
    RunNodeCopies();
    EXPECT_EQ(https_->Sent().size(), tried + 2);
    const std::vector<std::string> sent = https_->Sent();
    EXPECT_EQ(std::count(sent.begin(), sent.end(), id + "2"), 0) << "not tried";
    EXPECT_TRUE(Outbox().SendStartedMs(id + "2"));
    if (others_last) {
      EXPECT_EQ(links_->Sent(), std::vector<std::string>{"tablet c1"});
    }
    links_->Release();
    Drain();
    Outbox().Retry();
    for (int i = 0; i < 3; ++i) {
      Drain();
      RunNodeCopies();
    }
    EXPECT_FALSE(Outbox().SendStartedMs(id + "1"));
    EXPECT_FALSE(Outbox().SendStartedMs(id + "2"));
    EXPECT_EQ(https_->Sent().back(), id + "2");
  }
}

// Its chat goes on after a cancel, for a first send and for one tried again.
TEST_F(NodeRelayAnswerTest, CancelledWhileItWaitsNothingIsToldAndTheNextGoes) {
  for (const bool retried : {false, true}) {
    SCOPED_TRACE(retried);
    if (retried) {
      https_->Next(Down());
      first_->Next(Down());
      second_->Next(Down());
    }
    Outbox().Send(Message("m1"));
    Outbox().Send(Message("m2"));
    Drain();
    if (retried) {
      RunNodeCopies();
      Outbox().Retry();
      Drain();
    }
    const size_t before = Outcomes().size();
    Outbox().Cancel("m1");
    for (int i = 0; i < 3; ++i) {
      RunNodeCopies();
    }
    ASSERT_EQ(Outcomes().size(), before + 1);
    EXPECT_EQ(Outcomes().back().message_id, "m2");
    EXPECT_TRUE(Outcomes().back().ok);
  }
}

TEST_F(NodeRelayAnswerTest, CancelledWhileItWaitsItGoesOverNoLink) {
  links_->Link("phone");
  first_->Next(Down());
  second_->Next(Down());
  Outbox().Send(Message("m1"));
  Drain();
  Outbox().Cancel("m1");
  RunNodeCopies();
  EXPECT_EQ(first_->Sent().size() + second_->Sent().size(), 2u) << "refused by both";
  EXPECT_TRUE(links_->Sent().empty());
  EXPECT_TRUE(Outcomes().empty());
  EXPECT_FALSE(Outbox().SendStartedMs("m1")) << "ended";
}

// One that takes it after the wait: the message failed, and sent again it goes to that relay, not to the one that did
// not answer.
TEST_F(NodeRelayAnswerTest, SentAgainAfterALateAnswerItGoesToThatRelayFirst) {
  Outbox().SetNodeRelayAnswerWaitForTest(std::chrono::milliseconds(1));
  Outbox().Send(Message("m1"));
  ASSERT_TRUE(Ended("m1"));
  first_->Next(Down());
  RunNodeCopies();
  ASSERT_EQ(second_->Sent().size(), 1u) << "taken there, late";
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_FALSE(Outcomes()[0].ok);

  Outbox().SetNodeRelayAnswerWaitForTest(DeliveryOutbox::kNodeRelayAnswerWait);
  Outbox().Send(Message("m1"));
  Drain();
  RunNodeCopies();
  ASSERT_EQ(Outcomes().size(), 2u);
  EXPECT_TRUE(Outcomes()[1].ok);
  EXPECT_EQ(first_->Sent().size(), 1u) << "not asked again";
  EXPECT_EQ(second_->Sent().size(), 2u);
}

TEST_F(NodeRelayAnswerTest, AnAnswerAfterTheOutboxIsGoneReachesNothing) {
  Outbox().Send(Message("m1"));
  Drain();
  outbox_.reset();
  RunNodeCopies();
  EXPECT_TRUE(Outcomes().empty());
}

/** Bob's https relay does not work (Down) until `Up`; his node relays do. */
class RelayDownTest : public NodeRelayAnswerTest {
protected:
  void SetUp() override {
    NodeRelayAnswerTest::SetUp();
    UseHttps(Down());
  }
  void UseHttps(std::optional<Error> always) {
    https_ = std::make_shared<ScriptedRelay>(std::move(always));
    sender_.SetOurRelays({{"https://ours.example/api/relay", https_}});
  }
  /** `id` sent, and taken by a node relay: its quiet tries are left. */
  void SendTaken(const std::string& id) {
    Outbox().Send(Message(id));
    Drain();
    RunNodeCopies();
    ASSERT_FALSE(Outbox().SendStartedMs(id));
    ASSERT_FALSE(Outcomes().empty());
    ASSERT_TRUE(Outcomes().back().ok);
  }
  /** The inbox syncs `times`: what may be tried is. */
  void Sync(const int times = 1) {
    for (int i = 0; i < times; ++i) {
      Outbox().Retry();
      Drain();
      RunNodeCopies();
    }
  }
};

TEST_F(RelayDownTest, AMessageANodeRelayTookIsDeliveredAndTheChatGoesOn) {
  const std::vector<Error> failures = {Down(), AppError::Network(Err::Network::Timeout, "no answer"),
                                       AppError::Network(Err::Network::HttpError, "503")};
  for (size_t i = 0; i < failures.size(); ++i) {
    for (const char* member : {"", kBob}) {
      const std::string id = "m" + std::to_string(i) + member;
      SCOPED_TRACE(id);
      UseHttps(failures[i]);
      const size_t before = Outcomes().size();
      Outbox().Send(Message(id, member));
      Outbox().Send(Message(id + "-next", member));
      Drain();
      EXPECT_EQ(Outcomes().size(), before) << "no answer yet: nothing is told";
      EXPECT_TRUE(Outbox().SendStartedMs(id));
      RunNodeCopies();
      RunNodeCopies();
      ASSERT_EQ(Outcomes().size(), before + 2) << "the next went with no sync";
      if (*member == '\0') { // a group member's keep no order between two messages
        EXPECT_EQ(Outcomes()[before].message_id, id);
      }
      for (size_t at = before; at < before + 2; ++at) {
        const DeliveryOutcome outcome = Outcomes()[at];
        EXPECT_TRUE(outcome.ok);
        EXPECT_EQ(outcome.transport, MessageTransport::Relay);
        EXPECT_EQ(outcome.relay_recipient, kBob);
        EXPECT_EQ(outcome.group_member, member);
        EXPECT_FALSE(Outbox().SendStartedMs(outcome.message_id));
      }
    }
  }
}

TEST_F(RelayDownTest, TakenByNoneOrUnansweredItIsQueuedAndTriedAgain) {
  for (const bool answered : {true, false}) {
    SCOPED_TRACE(answered);
    const std::string id = answered ? "m1" : "m2";
    if (answered) {
      first_->Next(Down());
      second_->Next(Down());
    } else {
      Outbox().SetNodeRelayAnswerWaitForTest(std::chrono::milliseconds(1));
    }
    const size_t before = Outcomes().size();
    Outbox().Send(Message(id));
    Drain();
    if (answered) {
      RunNodeCopies();
    } else {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (Outcomes().size() == before && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      Outbox().SetNodeRelayAnswerWaitForTest(DeliveryOutbox::kNodeRelayAnswerWait);
      Drain();
    }
    ASSERT_EQ(Outcomes().size(), before + 1);
    EXPECT_FALSE(Outcomes()[before].ok);
    EXPECT_TRUE(Outcomes()[before].retrying);
    EXPECT_EQ(Outcomes()[before].detail, Down().message);
    EXPECT_TRUE(Outbox().SendStartedMs(id)) << "queued";
    Sync();
    RunNodeCopies();
    ASSERT_EQ(Outcomes().size(), before + 2);
    EXPECT_TRUE(Outcomes()[before + 1].ok) << "a node relay took the next try";
    EXPECT_FALSE(Outbox().SendStartedMs(id));
  }
}

// The tries left go on to the https relay, with the grant or not at all, and leave no other copy with the node relays.
TEST_F(RelayDownTest, TheTriesLeftGoOnQuietlyUntilARelayTakesIt) {
  SendTaken("m1");
  const size_t told = Outcomes().size();
  Sync(2);
  EXPECT_EQ(https_->Sent(), (std::vector<std::string>{"m1", "m1", "m1"}));
  EXPECT_EQ(https_->WithGrantOnly(), (std::vector<bool>{false, true, true}));
  UseHttps(std::nullopt);
  Sync(3);
  EXPECT_EQ(https_->Sent(), std::vector<std::string>{"m1"}) << "taken: no more";
  EXPECT_EQ(first_->Sent(), std::vector<std::string>{"m1"}) << "one copy there";
  EXPECT_TRUE(second_->Sent().empty());
  EXPECT_EQ(Outcomes().size(), told) << "nothing is told";
}

// As many tries as with no node relay, whichever of them a node relay took it at; the last one's failure leaves the row
// sent.
TEST_F(RelayDownTest, WhenTheTriesAreUsedUpTheMessageStaysSent) {
  for (const int taken_at : {0, 1, kMaxOutboxRetryAttempts}) {
    SCOPED_TRACE(taken_at);
    UseHttps(Down());
    InMemoryMessageRows rows;
    ThreadMessage row;
    row.id = "m" + std::to_string(taken_at);
    row.thread_id = "t1";
    row.sender_contact_id = kLocalSelfContactId;
    row.text = "hello";
    row.timestamp = util::NowUnixMs();
    row.delivery = MessageDelivery::Pending;
    row.relay_visible = true;
    ASSERT_TRUE(rows.AppendMessage(row));
    bool failed = false;
    Outbox().SetOnOutcome([&](const DeliveryOutcome& outcome) {
      std::lock_guard lock(mu_);
      const bool under_way = Outbox().SendStartedMs(outcome.message_id).has_value();
      failed = ApplyOutcomeToRow(rows, outcome, under_way).failed || failed;
      outcomes_.push_back(outcome);
    });
    const auto delivery = [&] { return rows.GetMessage("t1", row.id).value()->delivery; };
    for (int refused = 0; refused < taken_at; ++refused) {
      first_->Next(Down());
      second_->Next(Down());
    }
    Outbox().Send(Message(row.id));
    Drain();
    RunNodeCopies();
    for (int sync = 0; sync < taken_at; ++sync) {
      EXPECT_EQ(delivery(), MessageDelivery::Pending);
      Sync();
    }
    EXPECT_EQ(delivery(), MessageDelivery::Relayed);
    const size_t told = Outcomes().size();
    Sync(kMaxOutboxRetryAttempts + 3);
    EXPECT_EQ(https_->Sent().size(), static_cast<size_t>(kMaxOutboxRetryAttempts + 1));
    EXPECT_EQ(delivery(), MessageDelivery::Relayed);
    EXPECT_FALSE(failed);
    EXPECT_EQ(Outcomes().size(), told);
    EXPECT_FALSE(Outbox().SendStartedMs(row.id));
  }
}

// A relay that answers a quiet try ends it, whatever it says: no payment, no wait for the quota, no try as a stranger.
TEST_F(RelayDownTest, AnyAnswerEndsTheQuietTries) {
  const std::vector<std::pair<const char*, Error>> answers = {
      {"price", AppError::Network(Err::Network::PaymentRequired, "payment_required initiation_floor=5")},
      {"quota", AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded")},
      {"grant", AppError::Auth(Err::Auth::Forbidden, "invalid_grant")},
      {"refused", AppError::Network(Err::Network::HttpRejected, "400")},
      {"unknown", NotRegistered()},
  };
  for (const auto& [name, answer] : answers) {
    SCOPED_TRACE(name);
    UseHttps(Down());
    SendTaken(name);
    const size_t told = Outcomes().size();
    UseHttps(answer);
    Sync();
    const std::vector<bool> with_grant_only = https_->WithGrantOnly();
    ASSERT_FALSE(with_grant_only.empty()) << "tried";
    EXPECT_EQ(std::count(with_grant_only.begin(), with_grant_only.end(), false), 0);
    Outbox().ReleaseHeldFor(kBob);
    Sync(3);
    EXPECT_EQ(https_->Sent().size(), with_grant_only.size()) << "and not again";
    EXPECT_EQ(Outcomes().size(), told) << "nothing is told";
  }
}

// A copy of one attempt (DeliveryRequest::once) ends with their answer too, and has no tries left either way.
TEST_F(RelayDownTest, ACopyOfOneAttemptIsNotTriedOn) {
  for (const bool taken : {true, false}) {
    SCOPED_TRACE(taken);
    if (!taken) {
      first_->Next(Down());
      second_->Next(Down());
    }
    const size_t before = Outcomes().size();
    DeliveryRequest copy = Message(taken ? "m1" : "m2");
    copy.once = true;
    Outbox().Send(std::move(copy));
    Drain();
    EXPECT_EQ(Outcomes().size(), before) << "no answer yet";
    RunNodeCopies();
    ASSERT_EQ(Outcomes().size(), before + 1);
    EXPECT_TRUE(Outcomes()[before].once);
    EXPECT_EQ(Outcomes()[before].ok, taken);
    EXPECT_FALSE(Outcomes()[before].retrying);
    const size_t tried = https_->Sent().size();
    Sync(2);
    EXPECT_EQ(https_->Sent().size(), tried);
    EXPECT_EQ(Outcomes().size(), before + 1);
  }
}

// Past the window the copy's wake is no longer wanted: the next sync drops the message's tries, and nothing is told.
TEST_F(RelayDownTest, TheQuietTriesEndWithTheirWindow) {
  EXPECT_EQ(DeliveryOutbox::kQuietTriesWindow, std::chrono::hours(1));
  SendTaken("m1");
  Sync();
  ASSERT_EQ(https_->Sent().size(), 2u) << "within it";
  const size_t told = Outcomes().size();
  Outbox().SetQuietTriesWindowForTest(std::chrono::milliseconds(0));
  Sync();
  EXPECT_EQ(https_->Sent().size(), 2u);
  Outbox().SetQuietTriesWindowForTest(DeliveryOutbox::kQuietTriesWindow);
  UseHttps(std::nullopt);
  Sync(2);
  EXPECT_TRUE(https_->Sent().empty()) << "gone, not waiting";
  EXPECT_EQ(Outcomes().size(), told);
}

// A group's messages to a member do not wait for each other, here as at any other send.
TEST_F(RelayDownTest, AGroupMembersNextMessageDoesNotWaitForOneThatDoes) {
  Outbox().Send(Message("m1", kBob));
  Drain();
  EXPECT_TRUE(Outcomes().empty()) << "waits for the node relays";
  UseHttps(std::nullopt);
  Outbox().Send(Message("m2", kBob));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_EQ(Outcomes()[0].message_id, "m2");
  RunNodeCopies();
  ASSERT_EQ(Outcomes().size(), 2u);
  EXPECT_EQ(Outcomes()[1].message_id, "m1");
  EXPECT_TRUE(Outcomes()[1].ok);
}

TEST_F(RelayDownTest, AQuietTryHoldsNothingUp) {
  SendTaken("m1");
  std::mutex gate_mu;
  std::condition_variable gate;
  bool open = false;
  bool held = false;
  UseHttps(std::nullopt);
  https_->on_send = [&](const RelayEnvelope& envelope) {
    if (envelope.message_id == "m1") {
      std::unique_lock lock(gate_mu);
      held = true;
      gate.notify_all();
      gate.wait(lock, [&] { return open; });
    }
  };
  Outbox().Retry();
  {
    std::unique_lock lock(gate_mu);
    ASSERT_TRUE(gate.wait_for(lock, std::chrono::seconds(10), [&] { return held; }));
  }
  const size_t told = Outcomes().size();
  Outbox().Retry();             // a sync meanwhile starts no second round
  Outbox().Send(Message("m2")); // the same chat's next
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (Outcomes().size() == told && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(Outcomes().size(), told + 1) << "delivered while the quiet try is on its way";
  {
    std::lock_guard lock(gate_mu);
    open = true;
  }
  gate.notify_all();
  Drain();
  EXPECT_EQ(https_->Sent(), (std::vector<std::string>{"m2", "m1"}));
  Sync();
  EXPECT_EQ(https_->Sent().size(), 2u);
}

TEST_F(RelayDownTest, EachQuietMessageIsTriedOnceASync) {
  SendTaken("m1");
  SendTaken("m2");
  SendTaken("m3");
  const size_t before = https_->Sent().size();
  Sync();
  Sync();
  const std::vector<std::string> sent = https_->Sent();
  EXPECT_EQ(std::vector<std::string>(sent.begin() + static_cast<std::ptrdiff_t>(before), sent.end()),
            (std::vector<std::string>{"m1", "m2", "m3", "m1", "m2", "m3"}));
}

TEST_F(RelayDownTest, ACancelEndsItWhileItWaitsAndWhenItsTriesAreQuiet) {
  Outbox().Send(Message("m1"));
  Outbox().Send(Message("m2"));
  Drain();
  Outbox().Cancel("m1");
  RunNodeCopies();
  RunNodeCopies();
  ASSERT_EQ(Outcomes().size(), 1u) << "nothing is told of m1";
  EXPECT_EQ(Outcomes()[0].message_id, "m2");
  Outbox().Cancel("m2");
  Sync(2);
  EXPECT_EQ(https_->Sent(), (std::vector<std::string>{"m1", "m2"})) << "no quiet try of either";

  SendTaken("m3");
  https_->on_send = [this](const RelayEnvelope& envelope) { Outbox().Cancel(envelope.message_id); };
  Sync(2);
  EXPECT_EQ(https_->Sent(), (std::vector<std::string>{"m1", "m2", "m3", "m3"})) << "cancelled on its way: no other";
}

TEST_F(RelayDownTest, AChatPurgedOrPausedIsNotTriedOn) {
  SendTaken("m1");
  Outbox().PurgeThread("t1");
  Sync();
  EXPECT_EQ(https_->Sent().size(), 1u);

  std::atomic<bool> paused{false};
  Outbox().SetThreadPaused([&paused](const std::string&) { return paused.load(); });
  SendTaken("m2");
  const size_t told = Outcomes().size();
  paused = true;
  Sync();
  paused = false;
  Sync();
  EXPECT_EQ(https_->Sent().size(), 2u) << "dropped, as a queued one is";
  EXPECT_EQ(Outcomes().size(), told);
  Outbox().SetThreadPaused(nullptr);
}

// A message tried again ends the same way, and so does the one behind it; the retry's other chats go on meanwhile.
TEST_F(RelayDownTest, ARetryThatMeetsItWaitsForThemToo) {
  first_->Next(Down());
  second_->Next(Down());
  Outbox().Send(Message("b1"));
  Outbox().Send(Message("b2"));
  Outbox().Send(ToCarol("c1"));
  Drain();
  RunNodeCopies();
  const size_t before = Outcomes().size();
  Outbox().Retry();
  Drain();
  EXPECT_EQ(https_->Sent().back(), "c1") << "carol's went on meanwhile";
  EXPECT_EQ(Outcomes().size(), before) << "and is queued again, which is not told twice";
  EXPECT_TRUE(Outbox().SendStartedMs("b1")) << "waits";
  RunNodeCopies();
  RunNodeCopies();
  ASSERT_EQ(Outcomes().size(), before + 2);
  EXPECT_EQ(Outcomes()[before].message_id, "b1");
  EXPECT_TRUE(Outcomes()[before].ok);
  EXPECT_EQ(Outcomes()[before + 1].message_id, "b2");
  EXPECT_TRUE(Outcomes()[before + 1].ok);
}

// With no https relay to go to there is none to try on: taken by a node relay it is delivered, at the first try or a
// later one, and by none it is queued and fails at the last.
TEST_F(RelayDownTest, WithNoHttpsRelayTheNodeRelaysAnswerIsTheSends) {
  sender_.SetOurRelays({});
  for (const char* member : {"", kBob}) {
    SCOPED_TRACE(member);
    const size_t before = Outcomes().size();
    const std::string id = std::string("m1") + member;
    Outbox().Send(Message(id, member));
    Drain();
    EXPECT_EQ(Outcomes().size(), before) << "no answer yet: nothing is told";
    RunNodeCopies();
    ASSERT_EQ(Outcomes().size(), before + 1);
    EXPECT_TRUE(Outcomes()[before].ok);
    EXPECT_EQ(Outcomes()[before].group_member, member);
    EXPECT_FALSE(Outbox().SendStartedMs(id));
  }
  const size_t taken = first_->Sent().size();
  UseHttps(std::nullopt); // one is set up later: what is delivered is not sent to it
  Sync(2);
  EXPECT_TRUE(https_->Sent().empty());
  EXPECT_EQ(first_->Sent().size(), taken);

  sender_.SetOurRelays({});
  first_->Next(Down());
  second_->Next(Down());
  Outbox().Send(Message("m2"));
  Drain();
  RunNodeCopies();
  EXPECT_TRUE(Outcomes().back().retrying);
  Sync();
  EXPECT_EQ(Outcomes().back().message_id, "m2");
  EXPECT_TRUE(Outcomes().back().ok) << "at a later try";

  for (int i = 0; i <= kMaxOutboxRetryAttempts; ++i) {
    first_->Next(Down());
    second_->Next(Down());
  }
  Outbox().Send(Message("m3"));
  Drain();
  RunNodeCopies();
  Sync(kMaxOutboxRetryAttempts);
  EXPECT_EQ(Outcomes().back().message_id, "m3");
  EXPECT_FALSE(Outcomes().back().ok);
  EXPECT_FALSE(Outcomes().back().retrying);
}

// No node relay takes the retry: the message is tried again later, or failed when that was its last, as with none.
TEST_F(RelayDownTest, ARetryTheyDoNotTakeIsTriedAgainAndFailsAtTheLast) {
  for (int i = 0; i <= kMaxOutboxRetryAttempts; ++i) {
    first_->Next(Down());
    second_->Next(Down());
  }
  Outbox().Send(Message("m1"));
  Outbox().Send(Message("m2"));
  Drain();
  RunNodeCopies();
  for (int sync = 1; sync <= kMaxOutboxRetryAttempts; ++sync) {
    EXPECT_TRUE(Outbox().SendStartedMs("m1"));
    EXPECT_EQ(Outcomes().size(), 1u) << "told once, until it ends";
    Sync();
  }
  RunNodeCopies();
  ASSERT_EQ(Outcomes().size(), 3u);
  EXPECT_EQ(Outcomes()[1].message_id, "m1");
  EXPECT_FALSE(Outcomes()[1].ok);
  EXPECT_FALSE(Outcomes()[1].retrying);
  EXPECT_EQ(Outcomes()[2].message_id, "m2");
  EXPECT_TRUE(Outcomes()[2].ok);
}

// While a message waits for them, a sync sends nothing of its chat past it.
TEST_F(RelayDownTest, ASyncMeanwhileLetsNothingPass) {
  Outbox().Send(Message("m1"));
  Outbox().Send(Message("m2"));
  Outbox().Send(Message("m3"));
  Drain();
  Outbox().Retry();
  Drain();
  EXPECT_EQ(https_->Sent(), std::vector<std::string>{"m1"});
  for (int i = 0; i < 3; ++i) {
    RunNodeCopies();
  }
  EXPECT_EQ(https_->Sent(), (std::vector<std::string>{"m1", "m2", "m3"}));
  ASSERT_EQ(Outcomes().size(), 3u);
}

TEST_F(RelayDownTest, AnAnswerOrASyncAfterTheOutboxIsGoneReachesNothing) {
  SendTaken("m1");
  Outbox().Send(Message("m2"));
  Drain();
  const size_t told = Outcomes().size();
  Outbox().Retry();
  outbox_.reset();
  RunNodeCopies();
  EXPECT_EQ(Outcomes().size(), told);
}

TEST(QuietTryAgainTest, OnlyWhileTheRelaysFailThemselvesAndTriesAreLeft) {
  for (const auto code :
       {Err::Network::Generic, Err::Network::Unreachable, Err::Network::Timeout, Err::Network::HttpError,
        Err::Network::DnsFailed, Err::Network::ConnectFailed, Err::Network::TlsFailed}) {
    EXPECT_TRUE(QuietTryAgain(kMaxOutboxRetryAttempts - 1, AppError::Network(code, "down")));
    EXPECT_FALSE(QuietTryAgain(kMaxOutboxRetryAttempts, AppError::Network(code, "down")));
  }
  for (const Error& answer :
       {AppError::Network(Err::Network::HttpRejected, "400"), AppError::Network(Err::Network::PaymentRequired, "402"),
        NotRegistered(), AppError::Auth(Err::Auth::StrangerQuota, "quota"), AppError::Auth(Err::Auth::Forbidden, "no"),
        AppError::Config(Err::Config::MissingKey, "none"), Error("other")}) {
    EXPECT_FALSE(QuietTryAgain(1, answer)) << answer.message;
  }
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
    EXPECT_FALSE(answer.Taken());
    answer.End(true);
    answer.End(false);
    EXPECT_TRUE(answer.Taken());
    if (!asked_first) {
      answer.WhenEnded([&told](const bool taken) { told.push_back(taken); });
    }
    EXPECT_EQ(told, std::vector<bool>{true});
  }
}

} // namespace
} // namespace pp::delivery
