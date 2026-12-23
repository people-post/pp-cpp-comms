#include "live/hub/LiveReachSignaling.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

/** A product's carrier as a test writes it: what it was asked to send, and whether anyone is there. */
class FakeCarrier final : public ILiveReachCarrier {
public:
  std::optional<LiveSessionId> ActiveSession() const override { return session; }
  Roe<void> SendPunch(const bool offer, const LivePunchSignal& signal) override {
    (offer ? offers : answers).push_back(signal);
    return {};
  }
  bool SendRelayHint(const LiveRelayHint& hint) override {
    if (!session) {
      return false;
    }
    hints.push_back(hint.relay);
    return true;
  }

  std::optional<LiveSessionId> session = std::string("call:1");
  std::vector<LivePunchSignal> offers;
  std::vector<LivePunchSignal> answers;
  std::vector<std::string> hints;
};

class LiveReachSignalingTest : public ::testing::Test {
protected:
  void SetUp() override {
    LiveReachSignaling::NetworkPorts network;
    network.punch_burst = [this](const std::vector<std::string>& addrs, int /*window_ms*/,
                                 std::function<void(Roe<void>)> done) {
      bursts.push_back(addrs);
      done({});
    };
    network.local_punch_addrs = [] { return std::vector<std::string>{"/ip4/192.0.2.1/udp/4001"}; };
    network.prefer_late_reserve = [this](const std::string& relay) { preferred.push_back(relay); };
    signals.SetNetworkPorts(std::move(network));
    LiveReachSignaling::DevicePorts device;
    device.local_peer_id = [] { return std::string("12D3KooWSelf"); };
    device.may_learn_our_address = [](const std::string& sender) { return sender != "account:stranger"; };
    signals.SetDevicePorts(std::move(device));
  }

  FakeCarrier carrier;
  LiveReachSignaling signals{carrier};
  std::vector<std::vector<std::string>> bursts;
  std::vector<std::string> preferred;
};

// H012: our offer goes out through the carrier in live's words; the peer's answer bursts and ends the epoch.
TEST_F(LiveReachSignalingTest, APunchIsOfferedThroughTheCarrierAndEndsOnTheAnswer) {
  std::optional<Roe<void>> done;
  signals.RequestPunch("12D3KooWPeer", {"/ip4/192.0.2.1/udp/4001"}, [&done](Roe<void> r) { done = std::move(r); });
  ASSERT_EQ(carrier.offers.size(), 1u);
  EXPECT_EQ(carrier.offers[0].addrs, (std::vector<std::string>{"/ip4/192.0.2.1/udp/4001"}));
  EXPECT_FALSE(done.has_value());

  LivePunchSignal answer;
  answer.epoch_id = carrier.offers[0].epoch_id;
  answer.window_ms = carrier.offers[0].window_ms;
  answer.addrs = {"/ip4/198.51.100.7/udp/4001"};
  answer.peer_id = "12D3KooWPeer";
  ASSERT_TRUE(signals.OnPunchAnswer(answer));
  ASSERT_EQ(bursts.size(), 1u);
  EXPECT_EQ(bursts[0], answer.addrs);
  ASSERT_TRUE(done.has_value());
  EXPECT_TRUE(*done);
}

// The peer's offer is answered with our candidates, only to a sender who may learn our address.
TEST_F(LiveReachSignalingTest, AnOfferIsAnsweredOnlyToASenderWhoMayLearnOurAddress) {
  LivePunchSignal offer;
  offer.epoch_id = "e1";
  offer.window_ms = 2000;
  offer.addrs = {"/ip4/198.51.100.7/udp/4001"};
  offer.peer_id = "12D3KooWPeer";
  (void)signals.OnPunchOffer(offer, "account:stranger");
  EXPECT_TRUE(carrier.answers.empty());
  ASSERT_TRUE(signals.OnPunchOffer(offer, "account:peer"));
  ASSERT_EQ(carrier.answers.size(), 1u);
  EXPECT_EQ(carrier.answers[0].epoch_id, "e1");
  EXPECT_EQ(carrier.answers[0].peer_id, "12D3KooWSelf");
}

// H011: a hint with nobody to tell is kept and sent at the flush; the peer's hint goes to our late reserve.
TEST_F(LiveReachSignalingTest, ARelayHintWaitsForSomeoneToTellAndThePeersIsPreferred) {
  carrier.session.reset();
  signals.AnnounceRelay("12D3KooWRelay");
  EXPECT_TRUE(carrier.hints.empty());
  carrier.session = "call:1";
  signals.FlushRelayHint();
  EXPECT_EQ(carrier.hints, (std::vector<std::string>{"12D3KooWRelay"}));
  signals.OnRelayHint(LiveRelayHint{"12D3KooWTheirs"});
  EXPECT_EQ(preferred, (std::vector<std::string>{"12D3KooWTheirs"}));
}

} // namespace
} // namespace pp::live
