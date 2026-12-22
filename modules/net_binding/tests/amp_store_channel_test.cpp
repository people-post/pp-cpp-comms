// The store's bytes channels over a real Amp pair (delivery/AmpStoreChannel.h, projects/file-delivery fd2): B serves
// `/pp/relay-store/1.0.0` and answers each message, A opens, sends and receives as a transfer does on a worker.

#include "net_binding/AmpStoreChannel.h"

#include "amp/L3/ChannelSession.h"
#include "peer_rpc/PeerPort.h"
#include "delivery/testing/PumpInBackground.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

using ::pp::core::kBlobChunkBytes;
using ::pp::core::kRelayStoreProtocol;

class AmpStoreChannelTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = mesh::test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created));
    mesh_ = std::move(*created);
    ports_a_ = AmpPeerPorts(*mesh_->runtime_a);
    ports_b_ = AmpPeerPorts(*mesh_->runtime_b);
    port_a_ = ports_a_->Port(std::string(kRelayStoreProtocol), RelayStoreChannelPolicy());
    server_ = ports_b_->Port(std::string(kRelayStoreProtocol), RelayStoreChannelPolicy());
    // Each message is answered with its size; "chunk" is answered with a chunk's worth of bytes.
    ASSERT_TRUE(server_->Serve([this](pp::amp::PortChannel channel) {
      std::shared_ptr<pp::amp::ChannelSession> own = channel.session;
      ++channels_;
      channel.session->SetFrameHandler([own](Roe<std::vector<uint8_t>> frame) {
        if (!frame) {
          return false;
        }
        const std::string text(frame->begin(), frame->end());
        if (text == "chunk") {
          (void)own->Send(std::vector<uint8_t>(kBlobChunkBytes, 0x5a));
        } else {
          const std::string size = std::to_string(frame->size());
          (void)own->Send(std::vector<uint8_t>(size.begin(), size.end()));
        }
        return true;
      });
    }));
    pump_ = std::make_unique<test::PumpInBackground>([this] { mesh_->PumpBoth(); });
  }

  void TearDown() override {
    pump_.reset();
    server_->StopServing();
    server_.reset();
    port_a_.reset();
    ports_a_.reset();
    ports_b_.reset();
    mesh_.reset();
  }

  static std::string Text(const std::vector<uint8_t>& bytes) { return std::string(bytes.begin(), bytes.end()); }

  std::unique_ptr<mesh::test::AmpMeshHarness> mesh_;
  std::unique_ptr<PeerPorts> ports_a_;
  std::unique_ptr<PeerPorts> ports_b_;
  std::shared_ptr<PeerPort> port_a_;
  std::shared_ptr<PeerPort> server_;
  std::unique_ptr<test::PumpInBackground> pump_;
  std::atomic<int> channels_{0};
};

TEST_F(AmpStoreChannelTest, AChannelCarriesMessagesBothWaysAChunkIncluded) {
  AmpStoreChannelOpener opener(port_a_, mesh_->peer_id_b, {mesh_->ma_b});
  auto opened = opener.Open();
  ASSERT_TRUE(static_cast<bool>(opened)) << opened.error().message;
  ASSERT_FALSE(opened->relayed);
  ASSERT_NE(opened->channel, nullptr);
  auto& channel = *opened->channel;

  const std::string hello = R"({"op":"get"})";
  ASSERT_TRUE(static_cast<bool>(channel.Send(std::vector<uint8_t>(hello.begin(), hello.end()))));
  auto first = channel.Receive(std::chrono::seconds(5));
  ASSERT_TRUE(static_cast<bool>(first)) << first.error().message;
  EXPECT_EQ(Text(*first), std::to_string(hello.size()));

  // A chunk's bytes up, then a chunk's bytes down.
  ASSERT_TRUE(static_cast<bool>(channel.Send(std::vector<uint8_t>(kBlobChunkBytes, 1))));
  auto size = channel.Receive(std::chrono::seconds(5));
  ASSERT_TRUE(static_cast<bool>(size));
  EXPECT_EQ(Text(*size), std::to_string(kBlobChunkBytes));
  const std::string ask = "chunk";
  ASSERT_TRUE(static_cast<bool>(channel.Send(std::vector<uint8_t>(ask.begin(), ask.end()))));
  auto chunk = channel.Receive(std::chrono::seconds(5));
  ASSERT_TRUE(static_cast<bool>(chunk));
  EXPECT_EQ(chunk->size(), kBlobChunkBytes);

  channel.Close();
  EXPECT_FALSE(static_cast<bool>(channel.Send(std::vector<uint8_t>{1})));
  EXPECT_EQ(channels_.load(), 1);
}

TEST_F(AmpStoreChannelTest, NothingArrivingIsATimeoutNotAHang) {
  AmpStoreChannelOpener opener(port_a_, mesh_->peer_id_b, {mesh_->ma_b});
  auto opened = opener.Open();
  ASSERT_TRUE(static_cast<bool>(opened));
  ASSERT_NE(opened->channel, nullptr);
  auto silent = opened->channel->Receive(std::chrono::milliseconds(200));
  EXPECT_FALSE(static_cast<bool>(silent));
}

TEST_F(AmpStoreChannelTest, EachOpenIsAChannelOfItsOwn) {
  AmpStoreChannelOpener opener(port_a_, mesh_->peer_id_b, {mesh_->ma_b});
  for (int i = 0; i < 2; ++i) {
    auto opened = opener.Open();
    ASSERT_TRUE(static_cast<bool>(opened));
    ASSERT_NE(opened->channel, nullptr);
    const std::vector<uint8_t> one{1};
    ASSERT_TRUE(static_cast<bool>(opened->channel->Send(one)));
    ASSERT_TRUE(static_cast<bool>(opened->channel->Receive(std::chrono::seconds(5))));
  }
  EXPECT_EQ(channels_.load(), 2);
}

TEST_F(AmpStoreChannelTest, NoPeerIdOpensNothing) {
  AmpStoreChannelOpener opener(port_a_, "", {});
  EXPECT_FALSE(static_cast<bool>(opener.Open()));
}

} // namespace
} // namespace pp::net_binding
