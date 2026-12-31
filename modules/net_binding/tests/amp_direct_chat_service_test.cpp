#include "net_binding/AmpDirectChatTransport.h"
#include "DirectSendWait.h"

#include "delivery/types/MessagingJson.h"
#include "delivery/testing/TypedBlobFakes.h"
#include "mesh/testing/mesh_test_harness.h"
#include "peer_rpc/PeerPort.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

RelayEnvelope MakeTestEnvelope(const std::string& message_id, const std::string& text) {
  RelayEnvelope envelope;
  envelope.envelope_version = kRelayEnvelopeVersion;
  envelope.message_id = message_id;
  envelope.sender_contact_id = "account:sender";
  envelope.sender_device = "QmTestDevice";
  envelope.route.kind = "direct";
  envelope.route.channel = ThreadChannel::E2e;
  envelope.body.e2e.payload_b64 = test::FakePayloadOfB64(text); // an AEAD blob, as the wire carries (envelope v4)
  envelope.timestamp = 1;
  return envelope;
}

class AmpDirectChatTransportTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = mesh::test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created));
    harness_ = std::move(*created);

    // A port opens by PeerId: each peer's address is booked under its PeerId.
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_a->RegisterEndpoint(harness_->peer_id_b, harness_->ma_b)));
    ASSERT_TRUE(static_cast<bool>(harness_->runtime_b->RegisterEndpoint(harness_->peer_id_a, harness_->ma_a)));

    ports_a_ = AmpPeerPorts(*harness_->runtime_a);
    ports_b_ = AmpPeerPorts(*harness_->runtime_b);
    a_chat_ = std::make_unique<AmpDirectChatTransport>(
        ports_a_->Port(kDirectChatProtocolId, AmpDirectChatTransport::OpenPolicy()));
    b_chat_ = std::make_unique<AmpDirectChatTransport>(
        ports_b_->Port(kDirectChatProtocolId, AmpDirectChatTransport::OpenPolicy()));
    a_chat_->SetTargets(PeerTargets::Itself(PeerReach::Full));
    b_chat_->SetTargets(PeerTargets::Itself(PeerReach::Full));
    a_chat_->Start();
    b_chat_->Start();
  }

  void TearDown() override {
    a_chat_->Stop();
    b_chat_->Stop();
    a_chat_.reset();
    b_chat_.reset();
    ports_a_.reset();
    ports_b_.reset();
    harness_.reset();
  }

  std::unique_ptr<mesh::test::AmpMeshHarness> harness_;
  std::unique_ptr<PeerPorts> ports_a_;
  std::unique_ptr<PeerPorts> ports_b_;
  std::unique_ptr<AmpDirectChatTransport> a_chat_;
  std::unique_ptr<AmpDirectChatTransport> b_chat_;
};

TEST_F(AmpDirectChatTransportTest, SendEnvelopeRoundTrip) {
  std::mutex mu;
  std::condition_variable cv;
  bool got = false;
  RelayEnvelope received;

  b_chat_->SetInboundHandler([&](RelayEnvelope envelope, std::string /*from_peer_id*/) {
    std::lock_guard lock(mu);
    received = std::move(envelope);
    got = true;
    cv.notify_one();
  });

  const auto sent = test::SendAndWait(*a_chat_, harness_->peer_id_b, MakeTestEnvelope("msg-1", "hello direct"),
                                      [this] { harness_->PumpBoth(); });
  ASSERT_TRUE(sent) << sent.error().message;

  {
    std::unique_lock lock(mu);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return got; }));
  }
  EXPECT_EQ(received.message_id, "msg-1");
}

// A send to an account goes over a link to one of its known devices (a port opens by PeerId only: the account is
// resolved first); the receiver learns which device sent it.
TEST_F(AmpDirectChatTransportTest, AnAccountIsReachedThroughItsKnownDevices) {
  std::mutex mu;
  std::condition_variable cv;
  bool got = false;
  std::string from;
  b_chat_->SetInboundHandler([&](RelayEnvelope, std::string from_peer_id) {
    std::lock_guard lock(mu);
    from = std::move(from_peer_id);
    got = true;
    cv.notify_one();
  });
  EXPECT_FALSE(a_chat_->IsPeerReachable("account:bob")) << "no devices known yet";
  PeerTargets targets = PeerTargets::Itself(PeerReach::Full);
  targets.peer_ids_of = [this](const std::string& key) {
    return key == "account:bob" ? std::vector<std::string>{harness_->peer_id_b} : std::vector<std::string>{key};
  };
  a_chat_->SetTargets(targets);
  EXPECT_EQ(a_chat_->ReachableKey("account:bob"), harness_->peer_id_b);
  const auto sent = test::SendAndWait(*a_chat_, "account:bob", MakeTestEnvelope("msg-3", "via a device"),
                                      [this] { harness_->PumpBoth(); });
  ASSERT_TRUE(sent) << sent.error().message;
  {
    std::unique_lock lock(mu);
    ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return got; }));
  }
  EXPECT_EQ(from, harness_->peer_id_a) << "the link's authenticated PeerId";
}

// A send to a peer with no address, or with the transport stopped, says so by its code.
TEST_F(AmpDirectChatTransportTest, FailuresCarryTheirCode) {
  const auto unknown = test::SendAndWait(*a_chat_, "nobody-registered", MakeTestEnvelope("msg-2", "x"),
                                         [this] { harness_->PumpBoth(); });
  ASSERT_FALSE(unknown);
  EXPECT_EQ(unknown.error().GetCode(), DirectSendErr::NoAddress);
  a_chat_->Stop();
  const auto stopped = test::SendAndWait(*a_chat_, harness_->peer_id_b, MakeTestEnvelope("msg-3", "x"),
                                         [this] { harness_->PumpBoth(); });
  ASSERT_FALSE(stopped);
  EXPECT_EQ(stopped.error().GetCode(), DirectSendErr::NotStarted);
}

// A peer outside the audience is reached only over a link already up: with none, the send says NoAddress at once and
// nothing is dialed; once a link is up (the peer reached us), the send goes over it.
TEST_F(AmpDirectChatTransportTest, APeerReachedOnlyOverAnExistingLinkIsNeverDialed) {
  a_chat_->SetTargets(PeerTargets::Itself(PeerReach::ExistingLinkOnly));
  EXPECT_FALSE(a_chat_->IsPeerReachable(harness_->peer_id_b)) << "an address it may not dial";
  const auto refused = test::SendAndWait(*a_chat_, harness_->peer_id_b, MakeTestEnvelope("msg-4", "x"),
                                         [this] { harness_->PumpBoth(); });
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().GetCode(), DirectSendErr::NoAddress);
  EXPECT_FALSE(harness_->runtime_a->IsReachable(harness_->peer_id_b)) << "nothing dialed";

  // B dials A (B's own send): the link is up, and A's gated send goes over it.
  harness_->runtime_a->SetAcceptInbound(true);
  bool got = false;
  a_chat_->SetInboundHandler([&](RelayEnvelope, std::string) { got = true; });
  const auto from_b = test::SendAndWait(*b_chat_, harness_->peer_id_a, MakeTestEnvelope("msg-5", "hi"),
                                        [this] { harness_->PumpBoth(); });
  ASSERT_TRUE(from_b) << from_b.error().message;
  EXPECT_TRUE(got);
  EXPECT_TRUE(a_chat_->IsPeerReachable(harness_->peer_id_b));
  const auto over_link = test::SendAndWait(*a_chat_, harness_->peer_id_b, MakeTestEnvelope("msg-6", "back"),
                                           [this] { harness_->PumpBoth(); });
  EXPECT_TRUE(over_link) << over_link.error().message;
}

// The open's failures, as the direct send's: what the chat notice can tell the user. The mesh's reach names its own
// failure in the message, which keeps the finer codes the dial had.
TEST(AmpDirectChatTransportCodesTest, OpenFailuresMapToDirectSendCodes) {
  using pp::amp::PortOpenErr;
  const auto wrap = [](const PortOpenErr code, const std::string& message = "x") {
    return AmpDirectChatTransport::WrapOpenFailure(pp::amp::PortOpenFailure::Of(code, message)).GetCode();
  };
  EXPECT_EQ(wrap(PortOpenErr::NoAddress), DirectSendErr::NoAddress);
  EXPECT_EQ(wrap(PortOpenErr::Busy, "reach failed [DialInBackoff]"), DirectSendErr::DialInBackoff);
  EXPECT_EQ(wrap(PortOpenErr::Busy, "reach failed [DialBusy]"), DirectSendErr::DialBusy);
  EXPECT_EQ(wrap(PortOpenErr::Unreachable), DirectSendErr::NoAnswer);
  EXPECT_EQ(wrap(PortOpenErr::Unreachable, "reach failed [TransportFailed]"), DirectSendErr::TransportFailed);
  EXPECT_EQ(wrap(PortOpenErr::Timeout), DirectSendErr::NoAnswer);
  EXPECT_EQ(wrap(PortOpenErr::HandshakeFailed), DirectSendErr::Refused);
  EXPECT_EQ(wrap(PortOpenErr::Refused), DirectSendErr::ChannelFailed);
  EXPECT_EQ(wrap(PortOpenErr::RefusedNoHandler), DirectSendErr::ChannelFailed);
  EXPECT_EQ(wrap(PortOpenErr::LinkGone), DirectSendErr::ChannelFailed);
  // The peer answered in another version: an update is needed, not a retry (pp-cpp-mesh v10.1.0 reports it).
  EXPECT_EQ(wrap(PortOpenErr::VersionMismatch), DirectSendErr::VersionMismatch);
}

} // namespace
} // namespace pp::net_binding
