#include "delivery/OutboundMessage.h"
#include "delivery/RelayClients.h"
#include "delivery/CardAhead.h"
#include "delivery/DeliveryOutbox.h"
#include "delivery/NodeRelayAnswer.h"
#include "delivery/DeliveryRowMark.h"
#include "delivery/testing/InMemoryDeliveryStores.h"

#include "common/runtime/AppRuntime.h"
#include "delivery/types/Names.h"
#include "common/runtime/AppRuntime.h"
#include "delivery/types/MessagingLimits.h"
#include "core/error/AppError.h"
#include "core/net/OrgBackendClients.h"
#include "common/Logger.h"
#include "common/Utilities.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/runtime/BackgroundActivity.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace pp::delivery {
namespace {

/**
 * A relay that refuses the first `failures` sends (with `failure`: by default one that is retried), and every send to
 * a recipient in `down` (RecipientDown).
 */
class FakeRelay final : public IRelayClient {
public:
  explicit FakeRelay(int failures, Error failure = Error("relay unreachable"))
      : failure_(std::move(failure)), failures_(failures) {}
  Roe<void> Send(const RelayEnvelope& envelope) override {
    std::lock_guard lock(mu_);
    sent.push_back(envelope.message_id);
    recipients.push_back(envelope.recipient_account_id.value_or(""));
    row_threads.push_back(envelope.row_thread_id);
    if (envelope.recipient_account_id && down_.count(*envelope.recipient_account_id) != 0) {
      return failure_;
    }
    if (failures_ > 0) {
      --failures_;
      return failure_;
    }
    return {};
  }
  void RecipientDown(const std::string& recipient, const bool down) {
    std::lock_guard lock(mu_);
    if (down) {
      down_.insert(recipient);
    } else {
      down_.erase(recipient);
    }
  }
  size_t SentCount() {
    std::lock_guard lock(mu_);
    return sent.size();
  }
  Roe<RelayPollResult> PollInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> AckInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> ClearInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest&) override { return Error("unused"); }

  std::vector<std::string> sent;
  /** Each send's recipient, in order. */
  std::vector<std::string> recipients;
  /** Each send's envelope's row thread (RelayEnvelope::row_thread_id), in order. */
  std::vector<std::string> row_threads;

private:
  std::mutex mu_;
  Error failure_;
  int failures_;
  std::set<std::string> down_;
};

/** A relay whose sends wait while it is held (an offline send waiting out its timeout), then fail or go through. */
class GatedRelay final : public IRelayClient {
public:
  Roe<void> Send(const RelayEnvelope& envelope) override {
    std::unique_lock lock(mu_);
    sent_.push_back(envelope.message_id);
    entered_.notify_all();
    released_.wait(lock, [this] { return !held_; });
    if (fail_) {
      return Error("relay unreachable");
    }
    return {};
  }
  void Hold() {
    std::lock_guard lock(mu_);
    held_ = true;
  }
  /** Lets the waiting sends (and every later one) finish: refused when `fail`. */
  void Release(const bool fail) {
    std::lock_guard lock(mu_);
    fail_ = fail;
    held_ = false;
    released_.notify_all();
  }
  void SetFail(const bool fail) {
    std::lock_guard lock(mu_);
    fail_ = fail;
  }
  /** Until `count` sends have started. */
  bool WaitForSends(const size_t count) {
    std::unique_lock lock(mu_);
    return entered_.wait_for(lock, std::chrono::seconds(5), [&] { return sent_.size() >= count; });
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
  std::condition_variable entered_;
  std::condition_variable released_;
  std::vector<std::string> sent_;
  bool held_ = false;
  bool fail_ = true;
};

/** A direct-chat transport with a live link (or not) to the peer; records what it carried. */
class FakeDirect final : public IDirectMessageClient {
public:
  explicit FakeDirect(bool connected) : connected_(connected) {}
  bool IsPeerReachable(const std::string&) const override { return true; }
  bool IsPeerConnected(const std::string&) const override { return connected_; }
  void SendEnvelopeAsync(const std::string&, const RelayEnvelope& envelope,
                         std::function<void(DirectSendRoe)> on_done) override {
    {
      std::lock_guard lock(mu_);
      sent.push_back(envelope.message_id);
    }
    if (on_done) {
      on_done(envelope.message_id == fails ? DirectSendRoe(DirectSendFailure::Of(DirectSendErr::NotConfirmed, "gone"))
                                           : DirectSendRoe());
    }
  }
  std::string fails; // the message this link does not carry
  std::vector<std::string> Sent() {
    std::lock_guard lock(mu_);
    return sent;
  }

private:
  bool connected_;
  std::mutex mu_;
  std::vector<std::string> sent;
};

/** A link to every peer that keeps each send's answer until Answer (none at all while `up` is false). */
class LateLink final : public IDirectMessageClient {
public:
  bool IsPeerReachable(const std::string&) const override { return up; }
  bool IsPeerConnected(const std::string&) const override { return up; }
  void SendEnvelopeAsync(const std::string&, const RelayEnvelope&,
                         std::function<void(DirectSendRoe)> on_done) override {
    std::lock_guard lock(mu_);
    waiting_.push_back(std::move(on_done));
  }
  /** Every send waiting is answered now, here: taken, or that its channel ended. How many there were. */
  size_t Answer(const bool taken) {
    std::vector<std::function<void(DirectSendRoe)>> waiting;
    {
      std::lock_guard lock(mu_);
      waiting.swap(waiting_);
    }
    for (const auto& on_done : waiting) {
      on_done(taken ? DirectSendRoe()
                    : DirectSendRoe(DirectSendFailure::Of(DirectSendErr::ChannelFailed, "the channel ended")));
    }
    return waiting.size();
  }

  std::atomic<bool> up{true};

private:
  std::mutex mu_;
  std::vector<std::function<void(DirectSendRoe)>> waiting_;
};

class DeliveryOutboxTest : public ::testing::Test {
protected:
  void SetUp() override { AppRuntime::Initialize(AppRuntimeConfig{}); }
  void TearDown() override { AppRuntime::Shutdown(); }

  void Drain() { ASSERT_TRUE(AppRuntime::DrainWorkersThenUI()); }

  /** Freed like the app frees it (before the runtime stops): it posts raw `this` onto the workers. */
  test::TestOwner<DeliveryOutbox> MakeOutbox(IRelayClient& relay) {
    test::TestOwner<DeliveryOutbox> outbox([]() -> std::shared_ptr<IDirectMessageClient> { return nullptr; });
    outbox->SetRelayClient(&relay);
    outbox->SetOnOutcome([this](const DeliveryOutcome& outcome) {
      std::lock_guard lock(mu_);
      outcomes_.push_back(outcome);
    });
    return outbox;
  }

  static DeliveryRequest ToRelay(const std::string& thread, const std::string& message) {
    DeliveryRequest request;
    request.envelope.message_id = message;
    request.envelope.timestamp = util::NowUnixMs();
    request.thread_id = thread;
    request.message_id = message;
    request.relay_recipient = "account:bob";
    return request;
  }

  static DeliveryRequest Control(const std::string& message) {
    DeliveryRequest request;
    request.envelope.message_id = message;
    request.envelope.timestamp = util::NowUnixMs();
    request.message_id = message;
    request.relay_recipient = "account:bob";
    request.critical_lane = true;
    return request;
  }

  /** Until `done`, or false after `budget`: a retry's timer runs on the coordinator. */
  static bool WaitFor(const std::function<bool()>& done, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!done()) {
      if (std::chrono::steady_clock::now() > deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
  }

  std::vector<DeliveryOutcome> Outcomes() {
    std::lock_guard lock(mu_);
    return outcomes_;
  }

  std::mutex mu_;
  std::vector<DeliveryOutcome> outcomes_;
};

TEST_F(DeliveryOutboxTest, OverALinkWhatGoesAheadGoesFirstAndWithoutItTheMessageDoesNotGo) {
  RelayEnvelope notice;
  notice.message_id = "notice";
  notice.timestamp = util::NowUnixMs();
  for (const char* fails : {"", "notice"}) {
    FakeRelay relay(0);
    auto direct = std::make_shared<FakeDirect>(true);
    direct->fails = fails;
    test::TestOwner<DeliveryOutbox> outbox([direct]() -> std::shared_ptr<IDirectMessageClient> { return direct; });
    outbox->SetRelayClient(&relay);
    DeliveryRequest request = ToRelay("t1", "m1");
    request.amp_peer_key = "device";
    request.envelope.ahead = std::make_shared<CardAhead>(notice);
    outbox->Send(std::move(request));
    Drain();
    if (std::string(fails).empty()) {
      EXPECT_EQ(direct->Sent(), (std::vector<std::string>{"notice", "m1"}));
      EXPECT_EQ(relay.SentCount(), 0u);
    } else {
      EXPECT_EQ(direct->Sent(), std::vector<std::string>{"notice"});
      EXPECT_EQ(relay.SentCount(), 1u) << "the relay next, with what goes ahead of it";
    }
  }
}

/** One send over a link that waits for its answer, each way the outbox has to one. */
class LinkAnswerTest : public DeliveryOutboxTest {
protected:
  enum class Way { ControlBesideTheRelay, Message, MessageAfterANotice, Retry, RecipientTheRelayDoesNotKnow };
  static constexpr Way kWays[] = {Way::ControlBesideTheRelay, Way::Message, Way::MessageAfterANotice, Way::Retry,
                                  Way::RecipientTheRelayDoesNotKnow};

  /** A fresh outbox whose send of `way` waits at `link_`. */
  std::unique_ptr<DeliveryOutbox> SendBy(const Way way) {
    relay_ = way == Way::RecipientTheRelayDoesNotKnow
                 ? std::make_unique<FakeRelay>(
                       1, AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered"))
                 : std::make_unique<FakeRelay>(way == Way::Retry ? 1 : 0);
    link_ = std::make_shared<LateLink>();
    auto outbox =
        std::make_unique<DeliveryOutbox>([link = link_]() -> std::shared_ptr<IDirectMessageClient> { return link; });
    outbox->SetRelayClient(relay_.get());
    outbox->SetOnOutcome([this](const DeliveryOutcome& outcome) {
      std::lock_guard lock(mu_);
      outcomes_.push_back(outcome);
    });
    DeliveryRequest request = way == Way::ControlBesideTheRelay ? Control("m1") : ToRelay("t1", "m1");
    if (way == Way::RecipientTheRelayDoesNotKnow) {
      request.amp_fallback_key = "account:bob";
    } else {
      request.amp_peer_key = "device";
    }
    if (way == Way::MessageAfterANotice) {
      RelayEnvelope notice;
      notice.message_id = "notice";
      notice.timestamp = util::NowUnixMs();
      request.envelope.ahead = std::make_shared<CardAhead>(notice);
    }
    link_->up = way != Way::Retry;
    outbox->Send(std::move(request));
    Drain();
    if (way == Way::Retry) { // the relay failed it once; the link is there for the next try
      link_->up = true;
      outbox->Retry();
      Drain();
    }
    return outbox;
  }

  std::unique_ptr<FakeRelay> relay_;
  std::shared_ptr<LateLink> link_;
};

// A link may answer a send once the outbox that made it is gone (a node that runs on after it): the answer ends nothing
// and reaches nothing of the outbox, whichever way the send went to the link. Run under the sanitizers.
TEST_F(LinkAnswerTest, AnAnswerAfterTheOutboxIsGoneReachesNothingOfIt) {
  for (const Way way : kWays) {
    for (const bool taken : {true, false}) {
      SCOPED_TRACE(std::to_string(static_cast<int>(way)) + (taken ? " taken" : " not taken"));
      auto outbox = SendBy(way);
      const size_t told = Outcomes().size();
      ASSERT_TRUE(test::FreeLikeTheApp(outbox));

      EXPECT_EQ(link_->Answer(taken), 1u);
      Drain();
      EXPECT_EQ(Outcomes().size(), told);
      EXPECT_EQ(link_->Answer(taken), 0u) << "nothing more was sent";
    }
  }
}

// An answer that comes while the outbox is there and the runtime is closed for its end: the step it would post is
// dropped by the runtime's gate, then and after the runtime opened again. Run under the sanitizers.
TEST_F(LinkAnswerTest, AnAnswerInsideTheTeardownStartsNoStepOnTheOutbox) {
  for (const Way way : kWays) {
    for (const bool taken : {true, false}) {
      SCOPED_TRACE(std::to_string(static_cast<int>(way)) + (taken ? " taken" : " not taken"));
      auto outbox = SendBy(way);
      const size_t told = Outcomes().size();
      ASSERT_TRUE(AppRuntime::QuiesceForTeardown(test::kTeardownQuiesceBudget));
      EXPECT_EQ(link_->Answer(taken), 1u);
      outbox.reset();
      AppRuntime::ReopenAfterTeardown();
      Drain();
      EXPECT_EQ(Outcomes().size(), told);
    }
  }
}

// The step an answer posts may still wait for a worker when the outbox goes: it does nothing. The outbox is freed here
// without the runtime's quiesce, as a host that has none would. Run under the sanitizers.
TEST_F(LinkAnswerTest, AStepStillQueuedWhenTheOutboxGoesDoesNothing) {
  for (const Way way : {Way::Message, Way::Retry, Way::RecipientTheRelayDoesNotKnow}) {
    for (const bool taken : {true, false}) {
      SCOPED_TRACE(std::to_string(static_cast<int>(way)) + (taken ? " taken" : " not taken"));
      auto outbox = SendBy(way);
      const size_t told = Outcomes().size();
      std::promise<void> go_on;
      const std::shared_future<void> may_go_on = go_on.get_future().share();
      for (int i = 0; i < 64; ++i) { // more than there are workers: what is posted next waits behind them
        AppRuntime::PostWorkerNormal([may_go_on] { may_go_on.wait(); });
      }
      EXPECT_EQ(link_->Answer(taken), 1u);
      outbox.reset();
      go_on.set_value();
      Drain();
      EXPECT_EQ(Outcomes().size(), told);
    }
  }
}

/** Holds the outbox's line about a control copy that failed, and with it the answer that writes it, while `hold`. */
class HeldLine final : public logging::Handler {
public:
  void emit(logging::Level, const std::string&, const std::string& message) override {
    if (message.find("control direct copy failed") == std::string::npos || !hold) {
      return;
    }
    entered.set_value();
    go_on.get_future().wait();
    ended = true;
  }
  std::atomic<bool> hold{false};
  std::promise<void> entered;
  std::promise<void> go_on;
  std::atomic<bool> ended{false};
};

// A link's answer may be running on the link's thread as the outbox is freed: the free waits for it.
TEST_F(LinkAnswerTest, FreeingTheOutboxWaitsForAnAnswerThatIsRunning) {
  FakeRelay relay(0);
  auto link = std::make_shared<LateLink>();
  const auto line = std::make_shared<HeldLine>();
  logging::getLogger("DeliveryOutbox").addHandler(line);
  test::TestOwner<DeliveryOutbox> outbox([link]() -> std::shared_ptr<IDirectMessageClient> { return link; });
  outbox->SetRelayClient(&relay);
  DeliveryRequest request = Control("m1");
  request.amp_peer_key = "device";
  outbox->Send(std::move(request));
  Drain();
  line->hold = true;
  std::thread links([link] { link->Answer(/*taken=*/false); });
  if (line->entered.get_future().wait_for(std::chrono::seconds(20)) != std::future_status::ready) {
    line->go_on.set_value();
    links.join();
    FAIL() << "the answer wrote no line to hold it at";
  }
  // Let go of a moment later: a free that did not wait would be through before the answer ended.
  std::thread later([line] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    line->go_on.set_value();
  });
  EXPECT_TRUE(outbox.Free());
  EXPECT_TRUE(line->ended);
  links.join();
  later.join();
  line->hold = false;
}

TEST_F(DeliveryOutboxTest, ARelaySendReportsDelivered) {
  FakeRelay relay(0);
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_TRUE(Outcomes()[0].ok);
  EXPECT_EQ(Outcomes()[0].transport, MessageTransport::Relay);
}

// A send's envelope names its row's thread, where the relays that accept a copy are noted; the control lane has none.
TEST_F(DeliveryOutboxTest, ASendsEnvelopeNamesItsRowsThread) {
  FakeRelay relay(0);
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  outbox->Send(Control("ctl-1"));
  Drain();
  EXPECT_EQ(relay.row_threads, (std::vector<std::string>{"t1", ""}));
}

// Call control to a peer with a live link goes over it at once as well as by the relay (an inbox can lag tens of
// seconds); without a live link, the relay alone as before.
TEST_F(DeliveryOutboxTest, CallControlAlsoGoesOverALiveLinkAtOnce) {
  for (const bool connected : {true, false}) {
    FakeRelay relay(0);
    FakeDirect direct(connected);
    test::TestOwner<DeliveryOutbox> outbox(
        [&direct]() { return std::shared_ptr<IDirectMessageClient>(std::shared_ptr<void>(), &direct); });
    outbox->SetRelayClient(&relay);
    DeliveryRequest control;
    control.envelope.message_id = "ctl-1";
    control.envelope.timestamp = util::NowUnixMs();
    control.message_id = "ctl-1";
    control.amp_peer_key = "account:bob";
    control.relay_recipient = "account:bob";
    control.critical_lane = true;
    outbox->Send(control);
    // On the send itself, not a drain marker: the critical lane has more than one thread, so the marker can run
    // while the send still does. The direct copy goes before the relay's.
    ASSERT_TRUE(WaitFor([&] { return relay.SentCount() == 1u; }, std::chrono::seconds(5)))
        << "the relay copy always goes, connected=" << connected;
    EXPECT_EQ(direct.Sent().size(), connected ? 1u : 0u) << "connected=" << connected;
  }
}

TEST_F(DeliveryOutboxTest, ARefusedSendIsReportedFailedThenDeliveredByARetry) {
  FakeRelay relay(1);
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_FALSE(Outcomes()[0].ok);
  EXPECT_TRUE(Outcomes()[0].retrying) << "queued for a retry: the row stays queued";
  outbox->Retry();
  Drain();
  ASSERT_EQ(Outcomes().size(), 2u);
  EXPECT_TRUE(Outcomes()[1].ok);
  EXPECT_EQ(relay.sent.size(), 2u);
}

TEST_F(DeliveryOutboxTest, AGroupMembersCopyReportsForThatMemberThroughItsRetry) {
  FakeRelay relay(1);
  auto outbox = MakeOutbox(relay);
  DeliveryRequest request = ToRelay("group-thread", "m1");
  request.group_member = "account:carol";
  outbox->Send(std::move(request));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_FALSE(Outcomes()[0].ok);
  EXPECT_EQ(Outcomes()[0].group_member, "account:carol") << "the member missed, not the message";
  outbox->Retry();
  Drain();
  ASSERT_EQ(Outcomes().size(), 2u);
  EXPECT_TRUE(Outcomes()[1].ok);
  EXPECT_EQ(Outcomes()[1].group_member, "account:carol");
}

TEST_F(DeliveryOutboxTest, CancelAndPurgeDropQueuedSends) {
  FakeRelay relay(2);
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  outbox->Send(ToRelay("t2", "m2"));
  Drain();
  outbox->Cancel("m1");
  outbox->PurgeThread("t2");
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.sent.size(), 2u) << "nothing was sent again";
}

// Signaling is live: a control send the relay failed goes again within a second, not on the next
// inbox wake; the failure shows at once and the retry's delivery after it.
TEST_F(DeliveryOutboxTest, AFailedControlSendIsRetriedPromptlyWithoutAWake) {
  FakeRelay relay(1);
  auto outbox = MakeOutbox(relay);
  outbox->Send(Control("ctl-1"));
  ASSERT_TRUE(WaitFor([&] { return Outcomes().size() == 2u; }, std::chrono::seconds(5)));
  EXPECT_FALSE(Outcomes()[0].ok);
  EXPECT_TRUE(Outcomes()[1].ok);
  EXPECT_EQ(relay.SentCount(), 2u);
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.SentCount(), 2u) << "nothing was left for the wake";
}

// A call invite refused for the stranger quota waits on its retry timer; if the recipient's grant arrives meanwhile,
// it goes at once, before anything sent after it with the grant (its `call_ended`): the lab's redial storm rang the
// callee for a call already over when the invite's timer fired after the end.
TEST_F(DeliveryOutboxTest, AGrantSendsAQuotaHeldControlRetryAtOnceAndInOrder) {
  FakeRelay relay(2, AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded"));
  auto outbox = MakeOutbox(relay);
  outbox->Send(Control("invite"));
  ASSERT_TRUE(WaitFor([&] { return Outcomes().size() == 1u; }, std::chrono::seconds(2))); // refused first
  outbox->Send(Control("ringing"));
  ASSERT_TRUE(WaitFor([&] { return Outcomes().size() == 2u; }, std::chrono::seconds(2)));
  outbox->ReleaseHeldFor("account:carol");
  EXPECT_EQ(relay.SentCount(), 2u) << "another recipient's grant releases nothing";
  outbox->ReleaseHeldFor("account:bob");
  ASSERT_EQ(relay.SentCount(), 4u) << "both at once, not on their timers";
  EXPECT_EQ(relay.sent[2], "invite");
  EXPECT_EQ(relay.sent[3], "ringing");
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  EXPECT_EQ(relay.SentCount(), 4u) << "their timers send nothing again";
}

TEST_F(DeliveryOutboxTest, CancelStopsAControlRetry) {
  FakeRelay relay(1);
  auto outbox = MakeOutbox(relay);
  outbox->Send(Control("ctl-1"));
  ASSERT_TRUE(WaitFor([&] { return Outcomes().size() == 1u; }, std::chrono::seconds(2)));
  outbox->Cancel("ctl-1");
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  EXPECT_EQ(relay.SentCount(), 1u);
}

TEST_F(DeliveryOutboxTest, APausedThreadsRetriesAreDropped) {
  FakeRelay relay(1);
  auto outbox = MakeOutbox(relay);
  outbox->SetThreadPaused([](const std::string& thread_id) { return thread_id == "t1"; });
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.sent.size(), 1u);
}

TEST_F(DeliveryOutboxTest, NoRouteAndNoDirectTransportFailsAsNoAddress) {
  FakeRelay relay(0);
  auto outbox = MakeOutbox(relay);
  DeliveryRequest request = ToRelay("t1", "m1");
  request.relay_recipient.reset();
  request.amp_peer_key = "account:bob";
  outbox->Send(std::move(request));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_FALSE(Outcomes()[0].ok);
  EXPECT_EQ(Outcomes()[0].failure, SendFailure::NoAddress);
  EXPECT_TRUE(relay.sent.empty());
}

// While a row's send is under way (first try or a queued retry) the outbox says since when, so the chat shows a clock;
// once its last request ends — however it ends — it says nothing, so the chat shows the red mark or nothing. What is
// reported and when it is retried stays as above.

TEST_F(DeliveryOutboxTest, AFailedFirstSendStaysActiveUntilItsRetriesAreUsedUp) {
  FakeRelay relay(100);
  auto outbox = MakeOutbox(relay);
  const int64_t before = util::MonotonicNowMs();
  outbox->Send(ToRelay("t1", "m1"));
  const std::optional<int64_t> started = outbox->SendStartedMs("m1");
  ASSERT_TRUE(started) << "active from the Send call itself";
  EXPECT_GE(*started, before);
  EXPECT_LE(*started, util::MonotonicNowMs());
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_FALSE(Outcomes()[0].ok);
  EXPECT_EQ(outbox->SendStartedMs("m1"), started) << "queued for a retry: still under way";
  for (int retry = 1; retry < kMaxOutboxRetryAttempts; ++retry) {
    outbox->Retry();
    Drain();
    EXPECT_EQ(outbox->SendStartedMs("m1"), started) << "retry " << retry << ": the first start stands";
  }
  EXPECT_EQ(Outcomes().size(), 1u) << "a retry queued again reports nothing (as before)";
  outbox->Retry();
  Drain();
  EXPECT_FALSE(outbox->SendStartedMs("m1")) << "the retries are used up";
  ASSERT_EQ(Outcomes().size(), 2u);
  EXPECT_FALSE(Outcomes()[1].ok);
  EXPECT_EQ(relay.SentCount(), static_cast<size_t>(1 + kMaxOutboxRetryAttempts));
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.SentCount(), static_cast<size_t>(1 + kMaxOutboxRetryAttempts)) << "nothing left to retry";
}

TEST_F(DeliveryOutboxTest, ASuccessfulRetryEndsTheActiveSend) {
  FakeRelay relay(1);
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  EXPECT_TRUE(outbox->SendStartedMs("m1"));
  outbox->Retry();
  Drain();
  ASSERT_EQ(Outcomes().size(), 2u);
  EXPECT_TRUE(Outcomes()[1].ok);
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
}

TEST_F(DeliveryOutboxTest, ARefusedSendEndsItAtOnce) {
  FakeRelay relay(1, AppError::Network(Err::Network::HttpRejected, "400"));
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_FALSE(Outcomes()[0].ok);
  EXPECT_FALSE(outbox->SendStartedMs("m1")) << "not queued: nothing is under way";
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.SentCount(), 1u);
}

// A recipient not registered on our relay is a final refusal, worded as such — no route to look up again (the Account
// ID is the address), nothing queued.
TEST_F(DeliveryOutboxTest, ARecipientNotOnTheRelayFailsAtOnceAndIsNotQueued) {
  FakeRelay relay(1, AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered"));
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_FALSE(Outcomes()[0].ok);
  EXPECT_EQ(Outcomes()[0].failure, SendFailure::RecipientNotOnRelay);
  EXPECT_EQ(Outcomes()[0].relay_recipient, "account:bob");
  EXPECT_FALSE(outbox->SendStartedMs("m1")) << "final: nothing is queued";
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.SentCount(), 1u);
}

// A record the relay should carry to every device names the peer as its Amp fallback: when the peer is not on our
// relay, it goes over a link to it instead (a desktop reachable without the relay).
TEST_F(DeliveryOutboxTest, ARecipientNotOnTheRelayIsReachedOverALinkWhenOneCanBeHad) {
  FakeRelay relay(1, AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered"));
  FakeDirect direct(false);
  test::TestOwner<DeliveryOutbox> outbox(
      [&direct]() { return std::shared_ptr<IDirectMessageClient>(std::shared_ptr<void>(), &direct); });
  outbox->SetRelayClient(&relay);
  outbox->SetOnOutcome([this](const DeliveryOutcome& outcome) {
    std::lock_guard lock(mu_);
    outcomes_.push_back(outcome);
  });
  DeliveryRequest request = ToRelay("t1", "m1");
  request.amp_fallback_key = "account:bob";
  outbox->Send(std::move(request));
  ASSERT_TRUE(WaitFor([&] { return !Outcomes().empty(); }, std::chrono::seconds(5)));
  EXPECT_TRUE(Outcomes()[0].ok);
  EXPECT_EQ(Outcomes()[0].transport, MessageTransport::Direct);
  EXPECT_EQ(direct.Sent(), (std::vector<std::string>{"m1"}));
}

// A stranger's send to a recipient that charges is refused with the price; final, and the outcome carries the floor so
// the chat can show it.
TEST_F(DeliveryOutboxTest, APaymentRequiredIsFinalAndCarriesTheFloor) {
  FakeRelay relay(1, AppError::Network(Err::Network::PaymentRequired,
                                       "Relay send: the recipient charges strangers initiation_floor=250"));
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_EQ(Outcomes()[0].failure, SendFailure::PaymentRequired);
  EXPECT_EQ(Outcomes()[0].initiation_floor, 250);
  EXPECT_EQ(Outcomes()[0].relay_recipient, "account:bob");
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
}

// A stranger's quota spent is worth trying again — later: a retry before its backoff does not send it.
TEST_F(DeliveryOutboxTest, AStrangerQuotaRefusalWaitsOutItsBackoff) {
  FakeRelay relay(1, AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded"));
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_EQ(Outcomes()[0].failure, SendFailure::NotAddedYet);
  EXPECT_TRUE(Outcomes()[0].stranger_quota);
  EXPECT_TRUE(outbox->SendStartedMs("m1")) << "queued: still under way";
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.SentCount(), 1u) << "not again before its backoff";
  EXPECT_TRUE(outbox->SendStartedMs("m1"));
  outbox->ReleaseHeldFor("account:carol");
  Drain();
  EXPECT_EQ(relay.SentCount(), 1u) << "another recipient's grant releases nothing";
  outbox->ReleaseHeldFor("account:bob");
  Drain();
  EXPECT_EQ(relay.SentCount(), 2u) << "Bob's grant arrived: a contact's send now, at once";
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_EQ(StrangerQuotaRetryAfter(1), std::chrono::minutes(1));
  EXPECT_EQ(StrangerQuotaRetryAfter(3), std::chrono::minutes(4));
  EXPECT_EQ(StrangerQuotaRetryAfter(12), std::chrono::minutes(16));
}

TEST_F(DeliveryOutboxTest, ASendThatEndsAtOnceLeavesNothingActive) {
  FakeRelay relay(0);
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "delivered"));
  DeliveryRequest no_route = ToRelay("t1", "no-route");
  no_route.relay_recipient.reset();
  outbox->Send(std::move(no_route));
  Drain();
  EXPECT_FALSE(outbox->SendStartedMs("delivered"));
  EXPECT_FALSE(outbox->SendStartedMs("no-route"));

  test::TestOwner<DeliveryOutbox> no_relay([]() -> std::shared_ptr<IDirectMessageClient> { return nullptr; });
  no_relay->Send(ToRelay("t1", "no-relay"));
  Drain();
  EXPECT_FALSE(no_relay->SendStartedMs("no-relay"));
}

TEST_F(DeliveryOutboxTest, ADirectDeliveryEndsTheActiveSend) {
  FakeRelay relay(0);
  FakeDirect direct(false);
  test::TestOwner<DeliveryOutbox> outbox(
      [&direct]() { return std::shared_ptr<IDirectMessageClient>(std::shared_ptr<void>(), &direct); });
  outbox->SetRelayClient(&relay);
  DeliveryRequest request = ToRelay("t1", "m1");
  request.amp_peer_key = "account:bob";
  outbox->Send(std::move(request));
  ASSERT_TRUE(
      WaitFor([&] { return direct.Sent().size() == 1u && !outbox->SendStartedMs("m1"); }, std::chrono::seconds(5)));
  EXPECT_TRUE(relay.sent.empty()) << "it went over the link";
}

TEST_F(DeliveryOutboxTest, CancelAndPurgeEndTheActiveSend) {
  FakeRelay relay(2);
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  outbox->Send(ToRelay("t2", "m2"));
  Drain();
  EXPECT_TRUE(outbox->SendStartedMs("m1"));
  EXPECT_TRUE(outbox->SendStartedMs("m2"));
  outbox->Cancel("m1");
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_TRUE(outbox->SendStartedMs("m2"));
  outbox->PurgeThread("t2");
  EXPECT_FALSE(outbox->SendStartedMs("m2"));
}

TEST_F(DeliveryOutboxTest, APausedThreadsRetriesEndTheActiveSend) {
  // Dropped when the retry starts.
  {
    FakeRelay relay(1);
    auto outbox = MakeOutbox(relay);
    outbox->SetThreadPaused([](const std::string& thread_id) { return thread_id == "t1"; });
    outbox->Send(ToRelay("t1", "m1"));
    Drain();
    EXPECT_TRUE(outbox->SendStartedMs("m1"));
    outbox->Retry();
    Drain();
    EXPECT_FALSE(outbox->SendStartedMs("m1"));
  }
  // Paused while its retry was on the way (the worker drops it).
  {
    FakeRelay relay(1);
    auto outbox = MakeOutbox(relay);
    auto asked = std::make_shared<std::atomic<int>>(0);
    outbox->SetThreadPaused([asked](const std::string&) { return asked->fetch_add(1) > 0; });
    outbox->Send(ToRelay("t1", "m1"));
    Drain();
    EXPECT_TRUE(outbox->SendStartedMs("m1"));
    outbox->Retry();
    Drain();
    EXPECT_GE(asked->load(), 2) << "asked when the retry started and again on the worker";
    EXPECT_FALSE(outbox->SendStartedMs("m1"));
    EXPECT_EQ(relay.SentCount(), 1u);
  }
}

TEST_F(DeliveryOutboxTest, AGroupMessageIsActiveUntilItsLastMemberRequestEnds) {
  FakeRelay relay(0);
  relay.RecipientDown("carol", true);
  auto outbox = MakeOutbox(relay);
  auto member = [](const std::string& who) {
    DeliveryRequest request = ToRelay("group-thread", "m1");
    request.group_member = "account:" + who;
    request.envelope.recipient_account_id = who;
    return request;
  };
  // Carol's copy first: her relay is down, so her request cannot end before the retry below, whenever the workers run
  // (bob's first, with a relay that answers at once, could end before the check: TEST_STRATEGY § Deterministic tests).
  outbox->Send(member("carol"));
  const std::optional<int64_t> started = outbox->SendStartedMs("m1");
  ASSERT_TRUE(started);
  outbox->Send(member("bob"));
  Drain();
  EXPECT_EQ(outbox->SendStartedMs("m1"), started) << "bob's copy is out, carol's is queued: still under way";
  relay.RecipientDown("carol", false);
  outbox->Retry();
  Drain();
  EXPECT_FALSE(outbox->SendStartedMs("m1")) << "the last member's request ended";
  ASSERT_EQ(Outcomes().size(), 3u);
}

TEST_F(DeliveryOutboxTest, TheControlLaneIsNotTracked) {
  FakeRelay relay(0);
  auto outbox = MakeOutbox(relay);
  outbox->Send(Control("ctl-1"));
  EXPECT_FALSE(outbox->SendStartedMs("ctl-1"));
  ASSERT_TRUE(WaitFor([&] { return Outcomes().size() == 1u; }, std::chrono::seconds(5)));
  EXPECT_FALSE(outbox->SendStartedMs("ctl-1"));
}

// A cancelled message starts no new send attempt, wherever its request is when Cancel comes: queued, its first send
// on the way, or held by a Retry. Only the attempt already handed to the relay can still go out. Nothing more is
// reported for it, and the record of the cancel goes once its last request ends.

TEST_F(DeliveryOutboxTest, CancelWhileTheFirstSendIsOnTheWayStopsItsRetries) {
  GatedRelay relay;
  relay.Hold();
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  ASSERT_TRUE(relay.WaitForSends(1));
  outbox->Cancel("m1");
  EXPECT_EQ(outbox->CancelledCountForTest(), 1u) << "the attempt on the way is remembered as cancelled";
  relay.Release(/*fail=*/true);
  Drain();
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.Sent().size(), 1u) << "the failed send was not queued again";
  EXPECT_TRUE(Outcomes().empty()) << "a cancelled request reports nothing more";
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_EQ(outbox->CancelledCountForTest(), 0u) << "the record goes with the last request";
}

TEST_F(DeliveryOutboxTest, CancelReachesEveryGroupMemberCopyOnTheWay) {
  GatedRelay relay;
  relay.Hold();
  auto outbox = MakeOutbox(relay);
  for (const std::string who : {"bob", "carol"}) {
    DeliveryRequest request = ToRelay("group-thread", "m1");
    request.group_member = "account:" + who;
    outbox->Send(std::move(request));
  }
  ASSERT_TRUE(relay.WaitForSends(1));
  outbox->Cancel("m1");
  relay.Release(/*fail=*/true);
  Drain();
  const size_t first_round = relay.Sent().size();
  EXPECT_LE(first_round, 2u);
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.Sent().size(), first_round) << "no member's copy was sent again";
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_EQ(outbox->CancelledCountForTest(), 0u);
}

TEST_F(DeliveryOutboxTest, CancelOfTheItemARetryHoldsKeepsItOutOfTheQueue) {
  GatedRelay relay;
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  ASSERT_EQ(relay.Sent().size(), 1u);
  relay.Hold();
  outbox->Retry();
  ASSERT_TRUE(relay.WaitForSends(2));
  outbox->Cancel("m1");
  relay.Release(/*fail=*/true);
  Drain();
  relay.SetFail(false);
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.Sent().size(), 2u) << "the retry's failure was not put back";
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_EQ(outbox->CancelledCountForTest(), 0u);
}

TEST_F(DeliveryOutboxTest, CancelOfALaterItemInARetrySkipsItAndLeavesTheOthers) {
  GatedRelay relay;
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  outbox->Send(ToRelay("t2", "m2")); // another chat: within one chat m2 would wait behind m1, untried
  Drain();
  ASSERT_EQ(relay.Sent(), (std::vector<std::string>{"m1", "m2"}));
  relay.Hold();
  outbox->Retry();
  ASSERT_TRUE(relay.WaitForSends(3)); // m1's retry, m2 behind it in the batch
  outbox->Cancel("m2");
  relay.Release(/*fail=*/true);
  Drain();
  EXPECT_EQ(relay.Sent(), (std::vector<std::string>{"m1", "m2", "m1"})) << "m2 was not tried";
  relay.SetFail(false);
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.Sent(), (std::vector<std::string>{"m1", "m2", "m1", "m1"})) << "m1 goes on as before";
  ASSERT_FALSE(Outcomes().empty());
  EXPECT_TRUE(Outcomes().back().ok);
  EXPECT_EQ(Outcomes().back().message_id, "m1");
  EXPECT_FALSE(outbox->SendStartedMs("m2"));
  EXPECT_EQ(outbox->CancelledCountForTest(), 0u);
}

// As before: a cancel ends what was sent until then; a Send of the same id afterwards is a new request and goes.
TEST_F(DeliveryOutboxTest, ASendOfTheSameIdAfterACancelGoesAsUsual) {
  GatedRelay relay;
  relay.Hold();
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  ASSERT_TRUE(relay.WaitForSends(1));
  outbox->Cancel("m1");
  outbox->Send(ToRelay("t1", "m1"));
  relay.Release(/*fail=*/true);
  Drain();
  ASSERT_EQ(relay.Sent().size(), 2u) << "the new request was tried";
  ASSERT_EQ(Outcomes().size(), 1u) << "only the new request reports";
  EXPECT_FALSE(Outcomes()[0].ok);
  EXPECT_TRUE(outbox->SendStartedMs("m1")) << "the new request is queued for a retry";
  relay.SetFail(false);
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.Sent().size(), 3u) << "only the new request was retried";
  ASSERT_EQ(Outcomes().size(), 2u);
  EXPECT_TRUE(Outcomes()[1].ok);
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_EQ(outbox->CancelledCountForTest(), 0u);
}

TEST_F(DeliveryOutboxTest, CancelOfAMessageWithNothingUnderWayRemembersNothing) {
  FakeRelay relay(0);
  auto outbox = MakeOutbox(relay);
  outbox->Send(ToRelay("t1", "m1"));
  Drain();
  outbox->Cancel("m1");
  outbox->Cancel("never-sent");
  EXPECT_EQ(outbox->CancelledCountForTest(), 0u);
}

// A message shows "queued" while the outbox still tries and "failed" only once it gives up. The row is marked as the
// app marks it (ApplyOutcomeToRow, from the outcome handler, the outbox asked whether anything of the message is still
// under way), and every state it takes is recorded.

class OutboxRowTest : public DeliveryOutboxTest {
protected:
  void SetUp() override {
    DeliveryOutboxTest::SetUp();
    ThreadMessage row;
    row.id = "m1";
    row.thread_id = thread_id_;
    row.sender_contact_id = kLocalSelfContactId;
    row.content_type = ChatContentType::Attachment;
    row.text = "photo.jpg";
    row.timestamp = util::NowUnixMs();
    row.delivery = MessageDelivery::Pending;
    row.relay_visible = true;
    ASSERT_TRUE(store_.AppendMessage(row));
  }

  test::TestOwner<DeliveryOutbox> MakeRowOutbox(IRelayClient& relay) {
    test::TestOwner<DeliveryOutbox> outbox([]() -> std::shared_ptr<IDirectMessageClient> { return nullptr; });
    outbox->SetRelayClient(&relay);
    DeliveryOutbox* raw = &*outbox;
    outbox->SetOnOutcome([this, raw](const DeliveryOutcome& outcome) {
      const RowMarkResult marked =
          ApplyOutcomeToRow(store_, outcome, raw->SendStartedMs(outcome.message_id).has_value());
      std::lock_guard lock(mu_);
      outcomes_.push_back(outcome);
      if (marked.failed) {
        failed_reasons_.push_back(outcome.failure);
      }
      states_.push_back(Delivery());
    });
    return outbox;
  }

  DeliveryRequest Request(const std::string& copy_device = {}) const {
    DeliveryRequest request = ToRelay(thread_id_, "m1");
    request.copy_device = copy_device;
    return request;
  }

  MessageDelivery Delivery() const {
    auto row = store_.GetMessage(thread_id_, "m1");
    return row && *row ? (*row)->delivery : MessageDelivery::Local;
  }

  std::vector<MessageDelivery> States() {
    std::lock_guard lock(mu_);
    return states_;
  }

  std::vector<SendFailure> FailedReasons() {
    std::lock_guard lock(mu_);
    return failed_reasons_;
  }

  static bool EverFailed(const std::vector<MessageDelivery>& states) {
    return std::find(states.begin(), states.end(), MessageDelivery::Failed) != states.end();
  }

  InMemoryMessageRows store_;
  std::string thread_id_ = "thread-bob";
  std::vector<MessageDelivery> states_;
  std::vector<SendFailure> failed_reasons_;
};

TEST_F(OutboxRowTest, AStrangerQuotaRefusalStaysQueuedUntilARetryDeliversIt) {
  FakeRelay relay(1, AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded"));
  auto outbox = MakeRowOutbox(relay);
  outbox->Send(Request("relay"));
  Drain();
  ASSERT_EQ(Outcomes().size(), 1u);
  EXPECT_TRUE(Outcomes()[0].retrying);
  EXPECT_EQ(Delivery(), MessageDelivery::Pending) << "the 429 is not the end: queued, not failed";
  EXPECT_TRUE(outbox->SendStartedMs("m1")) << "the chat shows the clock (under way)";
  outbox->ReleaseHeldFor("account:bob"); // its backoff over (here: the grant), the retry goes
  Drain();
  EXPECT_EQ(Delivery(), MessageDelivery::Relayed);
  EXPECT_FALSE(EverFailed(States())) << "never shown failed on the way";
  EXPECT_TRUE(FailedReasons().empty()) << "nothing told";
}

TEST_F(OutboxRowTest, AStrangerQuotaUntilTheRetriesAreUsedUpFailsTheRowOnceWithItsReason) {
  FakeRelay relay(1000, AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded"));
  auto outbox = MakeRowOutbox(relay);
  outbox->Send(Request());
  Drain();
  for (int backoff = 0; backoff < 20 && outbox->SendStartedMs("m1"); ++backoff) {
    EXPECT_EQ(Delivery(), MessageDelivery::Pending) << "after backoff " << backoff << ": still queued";
    outbox->ReleaseHeldFor("account:bob"); // each backoff over
    Drain();
  }
  EXPECT_GE(relay.SentCount(), static_cast<size_t>(kMaxStrangerQuotaAttempts));
  EXPECT_EQ(Delivery(), MessageDelivery::Failed) << "the outbox gave up";
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_EQ(FailedReasons(), (std::vector<SendFailure>{SendFailure::NotAddedYet})) << "failed once, with why";
  const std::vector<MessageDelivery> states = States();
  EXPECT_EQ(std::count(states.begin(), states.end(), MessageDelivery::Failed), 1);
  EXPECT_EQ(states.back(), MessageDelivery::Failed);
}

TEST_F(OutboxRowTest, ARelayThatDoesNotAnswerStaysQueuedThroughItsRetries) {
  FakeRelay relay(1000); // a network error: retried on each inbox sync
  auto outbox = MakeRowOutbox(relay);
  outbox->Send(Request());
  Drain();
  for (int retry = 1; retry <= kMaxOutboxRetryAttempts; ++retry) {
    EXPECT_EQ(Delivery(), MessageDelivery::Pending) << "before retry " << retry;
    outbox->Retry();
    Drain();
  }
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_EQ(Delivery(), MessageDelivery::Failed);
  EXPECT_EQ(FailedReasons().size(), 1u);
}

TEST_F(OutboxRowTest, AFinalRefusalFailsAtOnce) {
  FakeRelay relay(1, AppError::Network(Err::Network::HttpRejected, "400"));
  auto outbox = MakeRowOutbox(relay);
  outbox->Send(Request());
  Drain();
  EXPECT_EQ(Delivery(), MessageDelivery::Failed) << "refused for good: nothing more is tried";
  EXPECT_EQ(FailedReasons().size(), 1u);
}

TEST_F(OutboxRowTest, AQueuedSendDroppedForAPausedChatFailsWithItsLastReason) {
  FakeRelay relay(1, AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded"));
  auto outbox = MakeRowOutbox(relay);
  outbox->Send(Request());
  Drain();
  EXPECT_EQ(Delivery(), MessageDelivery::Pending);
  outbox->SetThreadPaused([](const std::string&) { return true; });
  outbox->ReleaseHeldFor("account:bob");
  Drain();
  EXPECT_EQ(Delivery(), MessageDelivery::Failed) << "dropped: not left queued forever";
  EXPECT_EQ(FailedReasons(), (std::vector<SendFailure>{SendFailure::NotAddedYet}));
}

// A relay that takes the message while the app is going to the background. The send already on its way holds the app
// awake (BackgroundActivity) and its answer is written on the worker that sent it — no later task, which a paused app
// would not run, is needed to record it.
TEST_F(OutboxRowTest, AnAnswerThatComesAfterTheAppWentToTheBackgroundIsRecorded) {
  GatedRelay relay;
  relay.Hold();
  auto outbox = MakeRowOutbox(relay);
  outbox->Send(Request());
  ASSERT_TRUE(relay.WaitForSends(1));
  AppRuntime::PauseBackgroundWork(); // "Background: work paused (push only)"
  relay.Release(/*fail=*/false);     // the relay's answer, late
  EXPECT_TRUE(WaitFor([&] { return Delivery() == MessageDelivery::Relayed; }, std::chrono::seconds(5)))
      << "recorded while the app's work is paused";
  AppRuntime::ResumeBackgroundWork();
  Drain();
  EXPECT_EQ(Delivery(), MessageDelivery::Relayed);
}

TEST_F(OutboxRowTest, ARetryAnsweredAfterTheAppWentToTheBackgroundIsRecorded) {
  GatedRelay relay;
  auto outbox = MakeRowOutbox(relay);
  outbox->Send(Request());
  Drain();
  ASSERT_EQ(Delivery(), MessageDelivery::Pending) << "the first try failed: queued";
  relay.Hold();
  outbox->Retry();
  ASSERT_TRUE(relay.WaitForSends(2));
  AppRuntime::PauseBackgroundWork();
  relay.Release(/*fail=*/false);
  EXPECT_TRUE(WaitFor([&] { return Delivery() == MessageDelivery::Relayed; }, std::chrono::seconds(5)));
  AppRuntime::ResumeBackgroundWork();
  Drain();
  EXPECT_FALSE(EverFailed(States()));
}

/** No relay that knows anybody; `before` runs in each send, ahead of the answer. */
class HeldRelay final : public IRelayClient {
public:
  explicit HeldRelay(std::function<void()> before) : before_(std::move(before)) {}
  Roe<void> Send(const RelayEnvelope&) override {
    before_();
    return AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered");
  }
  Roe<RelayPollResult> PollInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> AckInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> ClearInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest&) override { return Error("unused"); }

private:
  std::function<void()> before_;
};

/** A link to "phone" that takes everything; `before` runs in each send, ahead of the answer. */
class HeldLink final : public IDirectMessageClient {
public:
  explicit HeldLink(std::function<void()> before) : before_(std::move(before)) {}
  bool IsPeerReachable(const std::string& key) const override { return key == "phone"; }
  bool IsPeerConnected(const std::string& key) const override { return key == "phone"; }
  void SendEnvelopeAsync(const std::string&, const RelayEnvelope&,
                         std::function<void(DirectSendRoe)> on_done) override {
    before_();
    on_done(DirectSendRoe());
  }

private:
  std::function<void()> before_;
};

// A message to two devices is two requests, which may end at the same moment on two workers. One that got there is enough
// for the row, whichever outcome is handled first.
TEST_F(OutboxRowTest, ACopyThatFailsAsAnotherGetsThereDoesNotFailTheMessage) {
  enum class Order { LinkEndsFirst, RelayEndsFirst, RelayBeginsAfterTheLinkEnded };
  for (const Order order : {Order::LinkEndsFirst, Order::RelayEndsFirst, Order::RelayBeginsAfterTheLinkEnded}) {
    SCOPED_TRACE(static_cast<int>(order));
    ASSERT_TRUE(store_.UpdateMessageDelivery(thread_id_, "m1", MessageDelivery::Pending, std::nullopt, false));
    std::promise<void> link_ended;
    std::promise<void> relay_ended;
    std::promise<void> relay_marked;
    const std::shared_future<void> link_has_ended = link_ended.get_future().share();
    const std::shared_future<void> relay_has_ended = relay_ended.get_future().share();
    const std::shared_future<void> relay_has_marked = relay_marked.get_future().share();
    const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    HeldRelay relay([&] { // the laptop's copy: no relay knows it
      if (order != Order::RelayEndsFirst) {
        EXPECT_EQ(link_has_ended.wait_until(by), std::future_status::ready);
      }
    });
    HeldLink link([&] { // the phone's: its link takes it
      if (order == Order::RelayEndsFirst) {
        EXPECT_EQ(relay_has_ended.wait_until(by), std::future_status::ready);
      }
    });
    test::TestOwner<DeliveryOutbox> outbox(
        [&link]() { return std::shared_ptr<IDirectMessageClient>(std::shared_ptr<void>(), &link); });
    outbox->SetRelayClient(&relay);
    DeliveryOutbox* raw = &*outbox;
    std::atomic<bool> told_failed{false};
    outbox->SetOnOutcome([&, raw](const DeliveryOutcome& outcome) {
      if (outcome.ok) {
        link_ended.set_value();
        EXPECT_EQ(relay_has_marked.wait_until(by), std::future_status::ready); // ended, and not marked yet
      } else {
        relay_ended.set_value();
        EXPECT_EQ(link_has_ended.wait_until(by), std::future_status::ready);
      }
      const RowMarkResult marked = ApplyOutcomeToRow(store_, outcome, raw->SendStartedMs("m1").has_value());
      if (marked.failed) {
        told_failed = true;
      }
      if (!outcome.ok) {
        EXPECT_EQ(Delivery(), MessageDelivery::Pending) << "the other copy decides";
        relay_marked.set_value();
      }
    });
    DeliveryRequest to_phone = Request("phone");
    to_phone.amp_peer_key = "phone";
    outbox->Send(std::move(to_phone));
    if (order == Order::RelayBeginsAfterTheLinkEnded) {
      ASSERT_EQ(link_has_ended.wait_until(by), std::future_status::ready);
      ASSERT_FALSE(outbox->SendStartedMs("m1"));
    }
    outbox->Send(Request("laptop"));
    Drain();
    EXPECT_EQ(Delivery(), MessageDelivery::Relayed);
    EXPECT_FALSE(told_failed);
    EXPECT_FALSE(outbox->SendStartedMs("m1"));
  }
}

TEST_F(OutboxRowTest, WhenNoCopyGetsThereTheLastToEndFailsTheMessageOnce) {
  FakeRelay relay(1000, AppError::Network(Err::Network::HttpRejected, "400"));
  auto outbox = MakeRowOutbox(relay);
  outbox->Send(Request("phone"));
  outbox->Send(Request("laptop"));
  Drain();
  EXPECT_EQ(Delivery(), MessageDelivery::Failed);
  EXPECT_EQ(FailedReasons().size(), 1u);
}

// A delivery that was told to its end decides nothing about what is sent later.
TEST_F(OutboxRowTest, ASendAfterADeliveryIsJudgedOnItsOwn) {
  HeldRelay relay([] {});
  HeldLink link([] {});
  test::TestOwner<DeliveryOutbox> outbox(
      [&link]() { return std::shared_ptr<IDirectMessageClient>(std::shared_ptr<void>(), &link); });
  outbox->SetRelayClient(&relay);
  std::atomic<int> others{0};
  outbox->SetOnOutcome([&](const DeliveryOutcome& outcome) {
    (void)ApplyOutcomeToRow(store_, outcome, false);
    others += outcome.others_decide ? 1 : 0;
  });
  DeliveryRequest to_phone = Request("phone");
  to_phone.amp_peer_key = "phone";
  outbox->Send(std::move(to_phone));
  Drain();
  ASSERT_EQ(Delivery(), MessageDelivery::Relayed);
  ASSERT_TRUE(store_.UpdateMessageDelivery(thread_id_, "m1", MessageDelivery::Pending, std::nullopt, false));
  outbox->Send(Request("laptop"));
  Drain();
  EXPECT_EQ(Delivery(), MessageDelivery::Failed);
  EXPECT_EQ(others, 0);
}

/** A direct transport that takes every send and never answers it (a dial that hangs); `drop` throws the callback away. */
class SilentDirect final : public IDirectMessageClient {
public:
  explicit SilentDirect(const bool drop) : drop_(drop) {}
  bool IsPeerReachable(const std::string&) const override { return true; }
  bool IsPeerConnected(const std::string&) const override { return false; }
  void SendEnvelopeAsync(const std::string&, const RelayEnvelope&,
                         std::function<void(DirectSendRoe)> on_done) override {
    if (on_send) {
      on_send();
    }
    std::lock_guard lock(mu_);
    ++sends;
    if (!drop_) {
      kept_.push_back(std::move(on_done)); // held, never called
    }
  }
  int sends = 0;
  std::function<void()> on_send; // set before the first send

private:
  bool drop_;
  std::mutex mu_;
  std::vector<std::function<void(DirectSendRoe)>> kept_;
};

// A direct send the transport never answers (or whose callback it drops) ends after the outbox's own timeout as a
// retryable failure: the relay goes next, the row is marked, nothing stays "under way" for ever.
TEST_F(OutboxRowTest, ADirectSendThatIsNeverAnsweredEndsAndTheRelayGoesNext) {
  for (const bool drop : {false, true}) {
    ASSERT_TRUE(store_.UpdateMessageDelivery(thread_id_, "m1", MessageDelivery::Pending, std::nullopt, false));
    SilentDirect direct(drop);
    FakeRelay relay(0);
    test::TestOwner<DeliveryOutbox> outbox(
        [&direct]() { return std::shared_ptr<IDirectMessageClient>(std::shared_ptr<void>(), &direct); });
    outbox->SetRelayClient(&relay);
    outbox->SetDirectSendTimeoutForTest(std::chrono::milliseconds(100));
    DeliveryOutbox* raw = &*outbox;
    outbox->SetOnOutcome([this, raw](const DeliveryOutcome& outcome) {
      (void)ApplyOutcomeToRow(store_, outcome, raw->SendStartedMs(outcome.message_id).has_value());
    });
    DeliveryRequest request = Request();
    request.amp_peer_key = "account:bob";
    outbox->Send(std::move(request));
    ASSERT_TRUE(WaitFor([&] { return Delivery() == MessageDelivery::Relayed; }, std::chrono::seconds(5)))
        << "drop=" << drop;
    EXPECT_EQ(direct.sends, 1);
    EXPECT_EQ(relay.SentCount(), 1u) << "the relay after the unanswered link";
    EXPECT_TRUE(WaitFor([&] { return !outbox->SendStartedMs("m1"); }, std::chrono::seconds(5)));
  }
}

TEST_F(OutboxRowTest, ARetryOverALinkThatNeverAnswersStillEnds) {
  SilentDirect direct(/*drop=*/true);
  FakeRelay relay(1000);
  test::TestOwner<DeliveryOutbox> outbox(
      [&direct]() { return std::shared_ptr<IDirectMessageClient>(std::shared_ptr<void>(), &direct); });
  outbox->SetRelayClient(&relay);
  outbox->SetDirectSendTimeoutForTest(std::chrono::milliseconds(50));
  DeliveryOutbox* raw = &*outbox;
  outbox->SetOnOutcome([this, raw](const DeliveryOutcome& outcome) {
    (void)ApplyOutcomeToRow(store_, outcome, raw->SendStartedMs(outcome.message_id).has_value());
  });
  DeliveryRequest request = Request();                   // no amp key: the relay first, refused, queued
  request.envelope.recipient_account_id = "account:bob"; // a retry dials the recipient's link first
  outbox->Send(std::move(request));
  Drain();
  for (int retry = 1; retry <= kMaxOutboxRetryAttempts && outbox->SendStartedMs("m1"); ++retry) {
    outbox->Retry(); // each retry dials the (silent) link first, then the relay
    ASSERT_TRUE(WaitFor([&] { return relay.SentCount() >= static_cast<size_t>(retry + 1); }, std::chrono::seconds(5)))
        << "retry " << retry << " went on past the silent link";
    Drain();
  }
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_EQ(Delivery(), MessageDelivery::Failed) << "ended, not a clock for ever";
}

// Queued sends retried while no relay is set count their tries and end, instead of waiting for ever.
TEST_F(OutboxRowTest, RetriesWithNoRelayCountAndEnd) {
  FakeRelay relay(1);
  auto outbox = MakeRowOutbox(relay);
  outbox->Send(Request());
  Drain();
  ASSERT_EQ(Delivery(), MessageDelivery::Pending);
  outbox->SetRelayClient(nullptr);
  for (int retry = 1; retry <= kMaxOutboxRetryAttempts + 1 && outbox->SendStartedMs("m1"); ++retry) {
    outbox->Retry();
    Drain();
  }
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_EQ(Delivery(), MessageDelivery::Failed);
  EXPECT_EQ(FailedReasons().size(), 1u);
}

// Every path lets its BackgroundActivity go once the attempt has ended (iOS would otherwise keep the app's background
// time until the system ends it).
TEST_F(OutboxRowTest, EveryPathLetsItsBackgroundTimeGo) {
  ASSERT_EQ(BackgroundActivity::HeldCount(), 0);
  {
    FakeRelay delivered(0);
    auto outbox = MakeRowOutbox(delivered);
    outbox->Send(Request()); // delivered at once
    Drain();
    EXPECT_EQ(BackgroundActivity::HeldCount(), 0) << "delivered";
  }
  {
    FakeRelay refused(1000);
    auto outbox = MakeRowOutbox(refused);
    outbox->Send(Request()); // queued for a retry
    Drain();
    EXPECT_EQ(BackgroundActivity::HeldCount(), 0) << "queued: nothing held while it waits";
    outbox->Retry();
    Drain();
    EXPECT_EQ(BackgroundActivity::HeldCount(), 0) << "a retry batch";
    outbox->Cancel("m1");
    outbox->Retry();
    Drain();
    EXPECT_EQ(BackgroundActivity::HeldCount(), 0) << "cancelled";
  }
  {
    FakeRelay final_refusal(1, AppError::Network(Err::Network::HttpRejected, "400"));
    auto outbox = MakeRowOutbox(final_refusal);
    outbox->Send(Request());
    Drain();
    EXPECT_EQ(BackgroundActivity::HeldCount(), 0) << "refused for good";
  }
  {
    FakeRelay quota(1, AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded"));
    auto outbox = MakeRowOutbox(quota);
    outbox->Send(Request());
    Drain();
    outbox->SetThreadPaused([](const std::string&) { return true; });
    outbox->ReleaseHeldFor("account:bob");
    Drain();
    EXPECT_EQ(BackgroundActivity::HeldCount(), 0) << "dropped for a paused chat";
  }
  {
    FakeDirect linked(false);
    FakeRelay relay(0);
    test::TestOwner<DeliveryOutbox> outbox(
        [&linked]() { return std::shared_ptr<IDirectMessageClient>(std::shared_ptr<void>(), &linked); });
    outbox->SetRelayClient(&relay);
    DeliveryRequest request = Request();
    request.amp_peer_key = "account:bob";
    outbox->Send(std::move(request));
    ASSERT_TRUE(WaitFor([&] { return BackgroundActivity::HeldCount() == 0 && !outbox->SendStartedMs("m1"); },
                        std::chrono::seconds(5)))
        << "over a link";
  }
  {
    SilentDirect silent(/*drop=*/false);
    FakeRelay relay(0);
    test::TestOwner<DeliveryOutbox> outbox(
        [&silent]() { return std::shared_ptr<IDirectMessageClient>(std::shared_ptr<void>(), &silent); });
    outbox->SetRelayClient(&relay);
    outbox->SetDirectSendTimeoutForTest(std::chrono::milliseconds(50));
    DeliveryRequest request = Request();
    request.amp_peer_key = "account:bob";
    outbox->Send(std::move(request));
    EXPECT_TRUE(WaitFor([&] { return BackgroundActivity::HeldCount() == 0 && !outbox->SendStartedMs("m1"); },
                        std::chrono::seconds(5)))
        << "a link that never answered (the transport still holds its callback)";
  }
}

// A message goes as several records (a device's copy over its link, the relay record for the rest). One ending in
// failure while another is still tried leaves it queued; the last one decides.
TEST_F(OutboxRowTest, OneCopyFailingWhileAnotherIsTriedLeavesTheRowQueued) {
  for (const bool second_gets_through : {false, true}) {
    ASSERT_TRUE(store_.UpdateMessageDelivery(thread_id_, "m1", MessageDelivery::Pending, std::nullopt, false));
    {
      std::lock_guard lock(mu_);
      states_.clear();
      failed_reasons_.clear();
    }
    FakeRelay relay(1000); // the relay record: refused (network) on every try until it is let through
    auto outbox = MakeRowOutbox(relay);
    DeliveryRequest no_route = Request("device-1"); // a copy that fails for good at once
    no_route.relay_recipient.reset();
    outbox->Send(Request("relay"));
    outbox->Send(std::move(no_route));
    Drain();
    EXPECT_EQ(Delivery(), MessageDelivery::Pending) << "one copy failed, the other is still tried";
    EXPECT_TRUE(FailedReasons().empty());
    FakeRelay through(0);
    for (int retry = 1; retry <= kMaxOutboxRetryAttempts; ++retry) {
      if (second_gets_through && retry == kMaxOutboxRetryAttempts) {
        outbox->SetRelayClient(&through);
      }
      outbox->Retry();
      Drain();
    }
    if (second_gets_through) {
      EXPECT_EQ(Delivery(), MessageDelivery::Relayed);
      EXPECT_FALSE(EverFailed(States()));
      EXPECT_TRUE(FailedReasons().empty());
    } else {
      EXPECT_EQ(Delivery(), MessageDelivery::Failed);
      EXPECT_EQ(FailedReasons().size(), 1u) << "told once, not per copy";
    }
  }
}

// --- A chat's messages arrive in the order they were sent ---------------------------------------------------------

/**
 * A relay that records each send in order; a message named in `refusals` is refused (with its error) that many times
 * first; while held, sends wait.
 */
class ScriptedRelay final : public IRelayClient {
public:
  Roe<void> Send(const RelayEnvelope& envelope) override {
    std::unique_lock lock(mu_);
    sent_.push_back(envelope.message_id);
    released_.wait(lock, [this] { return !held_; });
    auto refusal = refusals_.find(envelope.message_id);
    if (refusal != refusals_.end() && refusal->second.first > 0) {
      --refusal->second.first;
      return refusal->second.second;
    }
    if (all_refused_) {
      return *all_refused_;
    }
    return {};
  }
  void Refuse(const std::string& id, int times, Error error) {
    std::lock_guard lock(mu_);
    refusals_[id] = {times, std::move(error)};
  }
  void RefuseAll(std::optional<Error> error) {
    std::lock_guard lock(mu_);
    all_refused_ = std::move(error);
  }
  void Hold(const bool held) {
    std::lock_guard lock(mu_);
    held_ = held;
    released_.notify_all();
  }
  std::vector<std::string> Sent() {
    std::lock_guard lock(mu_);
    return sent_;
  }
  /** The ids in the order they were last sent, each once (what the recipient stores, in its order of arrival). */
  std::vector<std::string> Accepted() {
    std::lock_guard lock(mu_);
    return accepted_order_;
  }
  void NoteAccepted(const std::string& id) {
    std::lock_guard lock(mu_);
    accepted_order_.push_back(id);
  }
  Roe<RelayPollResult> PollInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> AckInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> ClearInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest&) override { return Error("unused"); }

private:
  std::mutex mu_;
  std::condition_variable released_;
  bool held_ = false;
  std::optional<Error> all_refused_;
  std::map<std::string, std::pair<int, Error>> refusals_;
  std::vector<std::string> sent_;
  std::vector<std::string> accepted_order_;
};

class OutboxOrderTest : public DeliveryOutboxTest {
protected:
  test::TestOwner<DeliveryOutbox> MakeOrderedOutbox(ScriptedRelay& relay) {
    test::TestOwner<DeliveryOutbox> outbox([]() -> std::shared_ptr<IDirectMessageClient> { return nullptr; });
    outbox->SetRelayClient(&relay);
    outbox->SetOnOutcome([this, &relay](const DeliveryOutcome& outcome) {
      if (outcome.ok) {
        relay.NoteAccepted(outcome.message_id);
      }
      std::lock_guard lock(mu_);
      outcomes_.push_back(outcome);
    });
    return outbox;
  }
  static std::vector<std::string> Ids(const std::string& prefix, int n) {
    std::vector<std::string> ids;
    for (int i = 1; i <= n; ++i) {
      ids.push_back(prefix + std::to_string(i));
    }
    return ids;
  }
};

TEST_F(OutboxOrderTest, FiveMessagesHeldByTheStrangerQuotaGoInTheOrderSentOnceTheGrantComes) {
  ScriptedRelay relay;
  auto outbox = MakeOrderedOutbox(relay);
  relay.RefuseAll(AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded"));
  for (const std::string& id : Ids("m", 5)) {
    outbox->Send(ToRelay("t1", id));
  }
  Drain();
  EXPECT_EQ(relay.Sent(), (std::vector<std::string>{"m1"})) << "the later ones wait behind the first, untried";
  for (const std::string& id : Ids("m", 5)) {
    EXPECT_TRUE(outbox->SendStartedMs(id)) << id << " still queued (a clock)";
  }
  relay.RefuseAll(std::nullopt);
  outbox->ReleaseHeldFor("account:bob"); // their grant
  Drain();
  EXPECT_EQ(relay.Accepted(), Ids("m", 5)) << "accepted, so stored by the recipient, in the order sent";
}

TEST_F(OutboxOrderTest, ARetryableFailureOfTheFirstKeepsTheOthersWaitingUntilItIsThrough) {
  ScriptedRelay relay;
  auto outbox = MakeOrderedOutbox(relay);
  relay.Refuse("m1", 2, Error("relay unreachable")); // its first send and its first retry
  for (const std::string& id : Ids("m", 5)) {
    outbox->Send(ToRelay("t1", id));
  }
  Drain();
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.Sent(), (std::vector<std::string>{"m1", "m1"})) << "m2..m5 never overtook it";
  EXPECT_TRUE(relay.Accepted().empty());
  outbox->Retry();
  Drain();
  EXPECT_EQ(relay.Accepted(), Ids("m", 5));
}

TEST_F(OutboxOrderTest, AFinalFailureOfTheFirstLetsTheOthersGoInOrder) {
  ScriptedRelay relay;
  auto outbox = MakeOrderedOutbox(relay);
  relay.Hold(true);
  relay.Refuse("m1", 1, AppError::Network(Err::Network::HttpRejected, "400"));
  for (const std::string& id : Ids("m", 5)) {
    outbox->Send(ToRelay("t1", id));
  }
  relay.Hold(false);
  ASSERT_TRUE(WaitFor([&] { return relay.Accepted().size() == 4u; }, std::chrono::seconds(5)))
      << "the first's end sends the rest at once, no retry needed";
  EXPECT_EQ(relay.Accepted(), (std::vector<std::string>{"m2", "m3", "m4", "m5"}));
  Drain();
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
}

TEST_F(OutboxOrderTest, AnotherChatIsNotHeldBackByThisOnesQueue) {
  ScriptedRelay relay;
  auto outbox = MakeOrderedOutbox(relay);
  relay.Refuse("a1", 100, AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded"));
  outbox->Send(ToRelay("chat-a", "a1"));
  outbox->Send(ToRelay("chat-a", "a2"));
  Drain();
  outbox->Send(ToRelay("chat-b", "b1"));
  outbox->Send(ToRelay("chat-b", "b2"));
  Drain();
  outbox->Retry(); // a1 not due yet: chat-a waits, chat-b is not touched by that
  Drain();
  EXPECT_EQ(relay.Accepted(), (std::vector<std::string>{"b1", "b2"}));
  EXPECT_TRUE(outbox->SendStartedMs("a1"));
  EXPECT_TRUE(outbox->SendStartedMs("a2"));
}

TEST_F(OutboxOrderTest, ALaterMessageSentWhileTheFirstIsOnItsWayGoesRightAfterIt) {
  ScriptedRelay relay;
  auto outbox = MakeOrderedOutbox(relay);
  relay.Hold(true);
  outbox->Send(ToRelay("t1", "m1"));
  ASSERT_TRUE(WaitFor([&] { return relay.Sent().size() == 1u; }, std::chrono::seconds(5)));
  outbox->Send(ToRelay("t1", "m2"));
  outbox->Send(ToRelay("t1", "m3"));
  relay.Hold(false);
  ASSERT_TRUE(WaitFor([&] { return relay.Accepted().size() == 3u; }, std::chrono::seconds(5)));
  EXPECT_EQ(relay.Accepted(), Ids("m", 3));
}

// Pre-PR review 3: a cancel (a deleted message) ends the one the chat's later messages waited behind; they go at once,
// not at the next inbox sync.
TEST_F(OutboxOrderTest, ACancelOfTheQueuedFirstSendsTheWaitingOnesAtOnce) {
  ScriptedRelay relay;
  auto outbox = MakeOrderedOutbox(relay);
  relay.Refuse("m1", 100, AppError::Auth(Err::Auth::StrangerQuota, "stranger_quota_exceeded"));
  for (const std::string& id : Ids("m", 3)) {
    outbox->Send(ToRelay("t1", id));
  }
  Drain();
  ASSERT_EQ(relay.Sent(), (std::vector<std::string>{"m1"})) << "m2, m3 wait behind it, untried";
  outbox->Cancel("m1"); // the probe deleted
  Drain();
  EXPECT_EQ(relay.Accepted(), (std::vector<std::string>{"m2", "m3"})) << "no Retry() was needed";
  EXPECT_FALSE(outbox->SendStartedMs("m2"));
  EXPECT_FALSE(outbox->SendStartedMs("m3"));
}

TEST_F(OutboxOrderTest, ACancelWhileTheFirstIsOnItsWaySendsTheWaitingOnesWhenItEnds) {
  ScriptedRelay relay;
  auto outbox = MakeOrderedOutbox(relay);
  relay.Hold(true);
  relay.Refuse("m1", 1, Error("relay unreachable")); // retryable: it would be queued again
  outbox->Send(ToRelay("t1", "m1"));
  ASSERT_TRUE(WaitFor([&] { return relay.Sent().size() == 1u; }, std::chrono::seconds(5)));
  outbox->Send(ToRelay("t1", "m2"));
  outbox->Send(ToRelay("t1", "m3"));
  outbox->Cancel("m1"); // on its way: it goes no further
  relay.Hold(false);
  ASSERT_TRUE(WaitFor([&] { return relay.Accepted().size() == 2u; }, std::chrono::seconds(5)))
      << "m1's end (cancelled, not queued again) lets them go without a Retry()";
  EXPECT_EQ(relay.Accepted(), (std::vector<std::string>{"m2", "m3"}));
  Drain();
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_EQ(relay.Sent().size(), 3u) << "m1 not sent again";
}

// --- A record goes over a link only to a device one of its copies is for --------------------------------------------

/** A direct-chat transport with links to some of an account's devices; each send as "key message". */
class DeviceLinks final : public IDirectMessageClient {
public:
  /** A link to `key`; `refusing`: what is sent there is not taken. */
  void Link(const std::string& key, const bool refusing = false) {
    std::lock_guard lock(mu_);
    linked_[key] = refusing;
  }
  bool IsPeerReachable(const std::string& key) const override {
    std::lock_guard lock(mu_);
    return linked_.count(key) != 0;
  }
  bool IsPeerConnected(const std::string& key) const override { return IsPeerReachable(key); }
  void SendEnvelopeAsync(const std::string& key, const RelayEnvelope& envelope,
                         std::function<void(DirectSendRoe)> on_done) override {
    bool refused = false;
    {
      std::lock_guard lock(mu_);
      sent_.push_back(key + " " + envelope.message_id);
      const auto link = linked_.find(key);
      refused = link == linked_.end() || link->second;
    }
    on_done(refused ? DirectSendRoe(DirectSendFailure::Of(DirectSendErr::NotConfirmed, "gone")) : DirectSendRoe());
  }
  std::vector<std::string> Sent() const {
    std::lock_guard lock(mu_);
    return sent_;
  }

private:
  mutable std::mutex mu_;
  std::map<std::string, bool> linked_; // key -> refusing
  std::vector<std::string> sent_;
};

/** Bob has several devices; his account's key is reachable when any of them is, as the transport answers. */
class OutboxDeviceTest : public DeliveryOutboxTest {
protected:
  test::TestOwner<DeliveryOutbox> MakeDeviceOutbox(IRelayClient& relay) {
    test::TestOwner<DeliveryOutbox> outbox(
        [links = links_]() -> std::shared_ptr<IDirectMessageClient> { return links; });
    outbox->SetRelayClient(&relay);
    outbox->SetOnOutcome([this](const DeliveryOutcome& outcome) {
      std::lock_guard lock(mu_);
      outcomes_.push_back(outcome);
    });
    return outbox;
  }
  void Link(const std::string& device, const bool refusing = false) {
    links_->Link(device, refusing);
    links_->Link("account:bob");
  }
  /** The relay record of `message` with a copy for each of `devices`; `member`: a group's. */
  static DeliveryRequest Record(const std::string& message, const std::vector<std::string>& devices,
                                const std::string& member = {}) {
    DeliveryRequest request = ToRelay("t1", message);
    request.envelope.recipient_account_id = "account:bob";
    for (const std::string& device : devices) {
      RelayCopy copy;
      copy.recipient_device = device;
      copy.payload_b64 = "cA==";
      request.envelope.body.e2e.copies.push_back(std::move(copy));
    }
    request.amp_fallback_key = "account:bob";
    request.group_member = member;
    request.copy_device = member.empty() ? "relay" : "";
    return request;
  }
  /** `device`'s own copy, over its link first. */
  static DeliveryRequest OverLink(const std::string& message, const std::string& device,
                                  const std::string& member = {}) {
    DeliveryRequest request = Record(message, {device}, member);
    request.amp_peer_key = device;
    request.amp_fallback_key.clear();
    request.copy_device = member.empty() ? device : "";
    return request;
  }

  std::shared_ptr<DeviceLinks> links_ = std::make_shared<DeviceLinks>();
};

// The phone took its copy over its link; the laptop's, which the relay did not take, stays owed until the relay does.
TEST_F(OutboxDeviceTest, OneDevicesAnswerLeavesAnotherDevicesCopyOwed) {
  for (const char* member : {"", "account:bob"}) { // a chat's message, a group's
    SCOPED_TRACE(member);
    FakeRelay relay(1);
    links_ = std::make_shared<DeviceLinks>();
    Link("phone");
    auto outbox = MakeDeviceOutbox(relay);
    outbox->Send(OverLink("m1", "phone", member));
    Drain();
    ASSERT_EQ(links_->Sent(), std::vector<std::string>{"phone m1"});
    outbox->Send(Record("m1", {"laptop"}, member));
    Drain();
    EXPECT_TRUE(outbox->SendStartedMs("m1")) << "the laptop's copy is still owed after the phone's answer";
    outbox->Retry();
    Drain();
    EXPECT_EQ(links_->Sent(), std::vector<std::string>{"phone m1"}) << "the phone has no copy in that record";
    EXPECT_EQ(relay.SentCount(), 2u);
    EXPECT_FALSE(outbox->SendStartedMs("m1"));
    ASSERT_FALSE(Outcomes().empty());
    EXPECT_TRUE(Outcomes().back().ok);
    EXPECT_EQ(Outcomes().back().transport, MessageTransport::Relay);
  }
}

// A message that waited behind an earlier one of its chat: each record goes to the devices it is for.
TEST_F(OutboxDeviceTest, AWaitingMessagesRecordsGoToTheDevicesTheyAreFor) {
  GatedRelay relay;
  relay.Hold();
  Link("phone");
  auto outbox = MakeDeviceOutbox(relay);
  outbox->Send(Record("m1", {"laptop"}));
  ASSERT_TRUE(relay.WaitForSends(1));
  outbox->Send(OverLink("m2", "phone"));
  outbox->Send(Record("m2", {"laptop"}));
  relay.Release(false);
  ASSERT_TRUE(WaitFor([&] { return !outbox->SendStartedMs("m2"); }, std::chrono::seconds(5)));
  EXPECT_EQ(relay.Sent(), (std::vector<std::string>{"m1", "m2"}));
  EXPECT_EQ(links_->Sent(), std::vector<std::string>{"phone m2"});
}

// Tried again, a record for one device goes over that device's link; one for several devices goes by the relay.
TEST_F(OutboxDeviceTest, ARecordTriedAgainGoesOverItsOneDevicesLink) {
  FakeRelay relay(2);
  auto outbox = MakeDeviceOutbox(relay);
  outbox->Send(Record("m1", {"laptop"}));
  Drain();
  DeliveryRequest several = Record("m2", {"laptop", "tablet"});
  several.thread_id = "t2";
  outbox->Send(std::move(several));
  Drain();
  Link("laptop");
  outbox->Retry();
  Drain();
  EXPECT_EQ(links_->Sent(), std::vector<std::string>{"laptop m1"});
  EXPECT_EQ(relay.sent, (std::vector<std::string>{"m1", "m2", "m2"}));
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_FALSE(outbox->SendStartedMs("m2"));
}

// A record with a device's copy and an account copy holds two: it goes by the relay, whoever is linked.
TEST_F(OutboxDeviceTest, ARecordWithADevicesCopyAndAnAccountCopyGoesByTheRelay) {
  FakeRelay relay(1);
  auto outbox = MakeDeviceOutbox(relay);
  outbox->Send(Record("m1", {"phone", ""}));
  Drain();
  Link("phone");
  outbox->Retry();
  Drain();
  EXPECT_TRUE(links_->Sent().empty());
  EXPECT_EQ(relay.SentCount(), 2u);
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
}

// An account copy names no device: it goes by the account's key.
TEST_F(OutboxDeviceTest, AnAccountCopyTriedAgainGoesByTheAccount) {
  FakeRelay relay(1);
  auto outbox = MakeDeviceOutbox(relay);
  outbox->Send(Record("m1", {""}));
  Drain();
  Link("phone");
  outbox->Retry();
  Drain();
  EXPECT_EQ(links_->Sent(), std::vector<std::string>{"account:bob m1"});
  EXPECT_EQ(relay.SentCount(), 1u);
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
}

// The relay does not know the recipient: each linked device the record has a copy for gets it, and no other device. The
// request ends when all of them have answered: delivered when one device took it, else failed with the relay's reason; a
// device that did not take it is not tried again, and is named.
TEST_F(OutboxDeviceTest, ARecipientNotOnTheRelayGetsTheRecordOnEachLinkedDeviceItIsFor) {
  struct Case {
    std::vector<std::string> linked;
    std::vector<std::string> refusing;
    std::vector<std::string> sent;
    bool ok;
    std::vector<std::string> unreached;
  };
  const std::vector<Case> cases = {
      {{"phone", "laptop"}, {}, {"phone m1", "laptop m1"}, true, {}},
      {{"phone"}, {}, {"phone m1"}, true, {"laptop"}},
      {{"laptop"}, {"phone"}, {"phone m1", "laptop m1"}, true, {"phone"}},
      {{"phone"}, {"laptop"}, {"phone m1", "laptop m1"}, true, {"laptop"}},
      {{}, {"phone"}, {"phone m1"}, false, {"phone", "laptop"}},
      {{"watch"}, {}, {}, false, {"phone", "laptop"}}, // his too, with no copy in the record
      {{}, {}, {}, false, {"phone", "laptop"}},
  };
  for (const bool waited : {false, true}) { // sent at once, or after waiting behind an earlier message
    for (size_t i = 0; i < cases.size(); ++i) {
      SCOPED_TRACE((waited ? "waited, case " : "at once, case ") + std::to_string(i));
      links_ = std::make_shared<DeviceLinks>();
      for (const std::string& device : cases[i].linked) {
        Link(device);
      }
      for (const std::string& device : cases[i].refusing) {
        Link(device, /*refusing=*/true);
      }
      ScriptedRelay relay;
      relay.Refuse("m1", 1, AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered"));
      auto outbox = MakeDeviceOutbox(relay);
      relay.Hold(waited);
      if (waited) {
        outbox->Send(Record("m0", {"tablet"}));
      }
      outbox->Send(Record("m1", {"phone", "laptop"}));
      relay.Hold(false);
      ASSERT_TRUE(WaitFor([&] { return !outbox->SendStartedMs("m1"); }, std::chrono::seconds(5)));
      Drain();
      EXPECT_EQ(links_->Sent(), cases[i].sent);
      const std::vector<DeliveryOutcome> outcomes = Outcomes();
      ASSERT_FALSE(outcomes.empty());
      EXPECT_EQ(outcomes.back().message_id, "m1");
      EXPECT_EQ(outcomes.back().ok, cases[i].ok);
      EXPECT_FALSE(outcomes.back().retrying);
      EXPECT_EQ(outcomes.back().unreached_devices, cases[i].unreached);
      if (cases[i].ok) {
        EXPECT_EQ(outcomes.back().transport, MessageTransport::Direct);
      } else {
        EXPECT_EQ(outcomes.back().relay_recipient, "account:bob") << "the relay's reason";
      }
      outbox->Retry();
      Drain();
      EXPECT_EQ(links_->Sent(), cases[i].sent) << "ended: nothing is sent again";
    }
  }
}

// Devices are named only when no relay knows the recipient: a relay that took the record, or may take it later, reaches
// them; and an account's copy is for no device by name.
TEST_F(OutboxDeviceTest, NoDeviceIsNamedWhereTheRelayMayReachThem) {
  ScriptedRelay relay;
  relay.Refuse("m1", 1, AppError::Network(Err::Network::Timeout, "no answer"));
  relay.Refuse("m3", 1, AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered"));
  auto outbox = MakeDeviceOutbox(relay);
  outbox->Send(Record("m1", {"phone"}));
  outbox->Send(Record("m2", {"phone"}, "account:bob"));
  outbox->Send(Record("m3", {""}, "account:carol"));
  Drain();
  EXPECT_EQ(Outcomes().size(), 3u);
  for (const DeliveryOutcome& outcome : Outcomes()) {
    EXPECT_TRUE(outcome.unreached_devices.empty()) << outcome.message_id;
  }
}

// A request for one attempt ends with it: whatever the relay answers, nothing of it is queued.
TEST_F(OutboxDeviceTest, ARequestForOneAttemptIsNotQueued) {
  const std::vector<Error> refusals = {
      AppError::Network(Err::Network::Timeout, "no answer"),
      AppError::Auth(Err::Auth::StrangerQuota, "stranger quota"),
      AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered"),
  };
  for (const Error& refusal : refusals) {
    SCOPED_TRACE(refusal.message);
    ScriptedRelay relay;
    relay.Refuse("m1", 1, refusal);
    auto outbox = MakeDeviceOutbox(relay);
    DeliveryRequest request = Record("m1", {"phone"});
    request.amp_fallback_key.clear();
    request.once = true;
    outbox->Send(request);
    Drain();
    const std::vector<DeliveryOutcome> ended = Outcomes();
    ASSERT_FALSE(ended.empty());
    EXPECT_FALSE(ended.back().ok);
    EXPECT_FALSE(ended.back().retrying);
    EXPECT_FALSE(outbox->SendStartedMs("m1"));
    outbox->Retry();
    Drain();
    EXPECT_EQ(Outcomes().size(), ended.size()) << "nothing was left to retry";
  }
}

/** A relay that answers as it is told. */
class AnsweringRelay final : public IRelayClient {
public:
  explicit AnsweringRelay(std::function<Roe<void>(const RelayEnvelope&)> answer) : answer_(std::move(answer)) {}
  Roe<void> Send(const RelayEnvelope& envelope) override {
    ++asked_;
    return answer_(envelope);
  }
  size_t Asked() const { return asked_; }
  Roe<RelayPollResult> PollInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> AckInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<RelayDeleteResult> ClearInbox(const std::string&, const std::string&) override { return Error("unused"); }
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest&) override { return Error("unused"); }

private:
  std::function<Roe<void>(const RelayEnvelope&)> answer_;
  std::atomic<size_t> asked_{0};
};

// Who sends for one attempt waits for its end: there is always one, and only one, whatever ends it.
TEST_F(OutboxDeviceTest, ARequestForOneAttemptAlwaysEndsWithOneOutcome) {
  enum class Link { None, Takes, Refuses, Silent };
  using Answer = std::function<Roe<void>(const RelayEnvelope&)>;
  DeliveryOutbox* running = nullptr;
  const auto says = [](const Error& error) -> Answer {
    return [error](const RelayEnvelope&) -> Roe<void> { return error; };
  };
  const Error unknown = AppError::Network(Err::Network::RecipientNotRegistered, "recipient_not_registered");
  const Error down = AppError::Network(Err::Network::ConnectFailed, "connect failed");
  const auto node_relays = [](const Error& error, const std::optional<bool> taken) -> Answer {
    return [error, taken](const RelayEnvelope& envelope) -> Roe<void> {
      envelope.node_relays->Ask();
      if (taken) {
        envelope.node_relays->End(*taken);
      }
      return error;
    };
  };
  const Answer takes = [](const RelayEnvelope&) { return Roe<void>{}; };
  struct Case {
    const char* name;
    Link link;
    Answer relay; // none: no relay to send to
    bool ok;
    enum { Never, BeforeItsWork, WhileTheLinkIsAsked } call_off = Never;
    bool no_client = false;
  };
  const std::vector<Case> cases = {
      {"the link takes it", Link::Takes, nullptr, true},
      {"the link refuses it, no relay", Link::Refuses, nullptr, false},
      {"the link never answers, no relay", Link::Silent, nullptr, false},
      {"no way at all", Link::None, nullptr, false},
      {"no relay set up", Link::None, takes, false, Case::Never, true},
      {"the link refuses it, the relay takes it", Link::Refuses, takes, true},
      {"the relay takes it", Link::None, takes, true},
      {"the relay does not answer", Link::None, says(AppError::Network(Err::Network::Timeout, "no answer")), false},
      {"the relay refuses it", Link::None, says(AppError::Network(Err::Network::HttpRejected, "400")), false},
      {"the relay asks a price", Link::None, says(AppError::Network(Err::Network::PaymentRequired, "402")), false},
      {"the stranger quota", Link::None, says(AppError::Auth(Err::Auth::StrangerQuota, "quota")), false},
      {"the relay refuses the grant", Link::None, says(AppError::Auth(Err::Auth::Forbidden, "grant")), false},
      {"the recipient is unknown", Link::None, says(unknown), false},
      {"unknown, a node relay took it", Link::None, node_relays(unknown, true), true},
      {"unknown, no node relay took it", Link::None, node_relays(unknown, false), false},
      {"unknown, no node relay answers", Link::None, node_relays(unknown, std::nullopt), false},
      {"down, a node relay took it", Link::None, node_relays(down, true), true},
      {"down, no node relay took it", Link::None, node_relays(down, false), false},
      {"down, no node relay answers", Link::None, node_relays(down, std::nullopt), false},
      {"called off before its work began", Link::Takes, takes, false, Case::BeforeItsWork},
      {"called off while the link is silent", Link::Silent, takes, false, Case::WhileTheLinkIsAsked},
      {"called off while the relay answers", Link::None,
       [&running, unknown](const RelayEnvelope& envelope) -> Roe<void> {
         running->Cancel(envelope.message_id);
         return unknown;
       },
       false},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    {
      std::lock_guard lock(mu_);
      outcomes_.clear();
    }
    links_ = std::make_shared<DeviceLinks>();
    if (c.link == Link::Takes || c.link == Link::Refuses) {
      links_->Link("phone", c.link == Link::Refuses);
    }
    AnsweringRelay relay(c.relay ? c.relay : takes);
    SilentDirect silent(/*drop=*/false);
    if (c.call_off == Case::WhileTheLinkIsAsked) {
      silent.on_send = [&running] { running->Cancel("m1"); };
    }
    test::TestOwner<DeliveryOutbox> outbox([&]() -> std::shared_ptr<IDirectMessageClient> {
      return c.link == Link::Silent ? std::shared_ptr<IDirectMessageClient>(std::shared_ptr<void>(), &silent) : links_;
    });
    running = &*outbox;
    outbox->SetRelayClient(c.no_client ? nullptr : &relay);
    outbox->SetDirectSendTimeoutForTest(std::chrono::milliseconds(30));
    outbox->SetNodeRelayAnswerWaitForTest(std::chrono::milliseconds(30));
    outbox->SetOnOutcome([this](const DeliveryOutcome& outcome) {
      std::lock_guard lock(mu_);
      outcomes_.push_back(outcome);
    });
    DeliveryRequest request = OverLink("m1", "phone");
    request.once = true;
    if (!c.relay) {
      request.relay_recipient.reset();
    }
    std::promise<void> workers_free;
    if (c.call_off == Case::BeforeItsWork) {
      const std::shared_future<void> freed = workers_free.get_future().share();
      for (size_t i = 0; i < WorkerPool::kDefaultThreadCount; ++i) {
        ASSERT_TRUE(AppRuntime::PostWorkerNormal([freed] { freed.wait(); }));
      }
    }
    outbox->Send(std::move(request));
    if (c.call_off == Case::BeforeItsWork) {
      outbox->Cancel("m1");
    }
    workers_free.set_value();
    ASSERT_TRUE(WaitFor([&] { return !Outcomes().empty(); }, std::chrono::seconds(5)));
    Drain();
    ASSERT_EQ(Outcomes().size(), 1u);
    const DeliveryOutcome ended = Outcomes().front();
    EXPECT_EQ(ended.ok, c.ok);
    EXPECT_TRUE(ended.once);
    EXPECT_FALSE(ended.retrying);
    EXPECT_EQ(ended.copy_device, "phone");
    EXPECT_EQ(ended.message_id, "m1");
    EXPECT_FALSE(outbox->SendStartedMs("m1"));
    const size_t asked = relay.Asked();
    outbox->Retry();
    Drain();
    EXPECT_EQ(relay.Asked(), asked) << "one attempt, and no quiet one";
  }
}

// Requests for one attempt keep no order in their chat: a message sent after them does not wait for them, nor they for one
// before them, so each has its attempt and none is queued.
TEST_F(OutboxDeviceTest, RequestsForOneAttemptHoldNothingUp) {
  ScriptedRelay relay;
  relay.Hold(true);
  relay.RefuseAll(AppError::Network(Err::Network::Timeout, "no answer"));
  auto outbox = MakeDeviceOutbox(relay);
  for (const char* id : {"m1", "m2"}) {
    DeliveryRequest request = Record(id, {"phone"});
    request.once = true;
    outbox->Send(request);
  }
  outbox->Send(Record("m3", {"phone"}));
  const std::vector<std::string> all = {"m1", "m2", "m3"};
  const auto sent = [&relay] {
    std::vector<std::string> ids = relay.Sent();
    std::sort(ids.begin(), ids.end());
    return ids;
  };
  EXPECT_TRUE(WaitFor([&] { return sent() == all; }, std::chrono::seconds(5)))
      << "each goes while the others have no answer yet";
  relay.Hold(false);
  Drain();
  EXPECT_EQ(sent(), all);
  EXPECT_FALSE(outbox->SendStartedMs("m1"));
  EXPECT_FALSE(outbox->SendStartedMs("m2"));
  EXPECT_TRUE(outbox->SendStartedMs("m3")) << "an ordinary message is tried again";
  for (const DeliveryOutcome& outcome : Outcomes()) {
    EXPECT_EQ(outcome.once, outcome.message_id != "m3");
  }
}

} // namespace
} // namespace pp::delivery
