// The 1:1 call-media control channel's wire messages, byte for byte: the session's (LiveControlCodec, comms') and the
// path messages, which the mesh's live paths write since pp-dude capability-repos CR031 step 8 (no wire change: a call
// between a comms on LiveLinkCoordinator, v0.2, and one on the live paths moves, keeps and releases its paths).
#include "live/LiveControlCodec.h"
#include "mesh/live/LivePathMessages.h"

#include <gtest/gtest.h>

#include <string>
#include "live/types/Names.h"

namespace pp::live {
namespace {

TEST(LiveControlCodecTest, EachMessageRoundTrips) {
  auto hello = DecodeLiveControl(EncodeLiveHello("call:1", 3, /*offerer=*/true));
  ASSERT_TRUE(hello);
  EXPECT_EQ(hello->type, LiveControlType::Hello);
  EXPECT_EQ(hello->session_id, "call:1");
  EXPECT_EQ(hello->media_epoch, 3u);
  EXPECT_TRUE(hello->sender_offerer);
  EXPECT_FALSE(DecodeLiveControl(EncodeLiveHello("call:1", 3, false))->sender_offerer);

  auto nack = DecodeLiveControl(EncodeLiveHelloAck(false, "busy"));
  EXPECT_EQ(nack->type, LiveControlType::HelloAck);
  EXPECT_FALSE(nack->ok);
  EXPECT_EQ(nack->error, "busy");
  EXPECT_TRUE(DecodeLiveControl(EncodeLiveHelloAck(true))->ok);
  EXPECT_EQ(DecodeLiveControl(EncodeLiveBye())->type, LiveControlType::Bye);
}

// Each session message byte for byte (live-sessions S2, LS004): the leg's control channel is a wire both ends of a 1:1
// call read, so a change here is a wire change (DESIGN § Wire), not a refactor. And each decodes back to what was sent.
TEST(LiveControlCodecTest, EachMessageIsPinned) {
  const std::string hello = EncodeLiveHello("call:pin", 3, /*offerer=*/true);
  EXPECT_EQ(hello, R"({"v":1,"type":"hello","call_id":"call:pin","media_epoch":3,"role":"offerer"})");
  EXPECT_EQ(EncodeLiveHello("call:pin", 4294967295u, /*offerer=*/false),
            R"({"v":1,"type":"hello","call_id":"call:pin","media_epoch":4294967295,"role":"answerer"})");
  const auto hello_in = DecodeLiveControl(hello);
  ASSERT_TRUE(hello_in);
  EXPECT_EQ(hello_in->type, LiveControlType::Hello);
  EXPECT_EQ(hello_in->session_id, "call:pin");
  EXPECT_EQ(hello_in->media_epoch, 3u);
  EXPECT_TRUE(hello_in->sender_offerer);
  EXPECT_EQ(DecodeLiveControl(EncodeLiveHello("call:pin", 4294967295u, false))->media_epoch, 4294967295u);

  EXPECT_EQ(EncodeLiveHelloAck(true), R"({"v":1,"type":"hello_ack","ok":true})");
  EXPECT_EQ(EncodeLiveHelloAck(true, "ignored when ok"), R"({"v":1,"type":"hello_ack","ok":true})");
  EXPECT_EQ(EncodeLiveHelloAck(false), R"({"v":1,"type":"hello_ack","ok":false})");
  const std::string nack = EncodeLiveHelloAck(false, "busy");
  EXPECT_EQ(nack, R"({"v":1,"type":"hello_ack","ok":false,"error":"busy"})");
  const auto nack_in = DecodeLiveControl(nack);
  ASSERT_TRUE(nack_in);
  EXPECT_EQ(nack_in->type, LiveControlType::HelloAck);
  EXPECT_FALSE(nack_in->ok);
  EXPECT_EQ(nack_in->error, "busy");

  EXPECT_EQ(EncodeLiveBye(), R"({"v":1,"type":"bye"})");
}

// The path messages as comms' LiveControlCodec wrote them up to v0.2.0 (these strings are that test's pins), now the
// mesh's: the same bytes, so a peer on either side reads the other. The bye the live paths send on a hang-up is the
// session's. And none of them reaches the call: they decode here as no session message.
TEST(LiveControlCodecTest, ThePathMessagesTheMeshWritesAreTheOnesCommsWrote) {
  EXPECT_EQ(mesh::EncodeLivePathHeartbeat(true), R"({"v":1,"type":"hb","active":true})");
  EXPECT_EQ(mesh::EncodeLivePathHeartbeat(false), R"({"v":1,"type":"hb"})");
  EXPECT_EQ(mesh::EncodeLivePathMigrate("call:pin", 3, 7, /*standby_only=*/false),
            R"({"v":1,"type":"migrate","call_id":"call:pin","media_epoch":3,"path_gen":7})");
  EXPECT_EQ(mesh::EncodeLivePathMigrate("call:pin", 4294967295u, 4294967295u, false),
            R"({"v":1,"type":"migrate","call_id":"call:pin","media_epoch":4294967295,"path_gen":4294967295})");
  EXPECT_EQ(mesh::EncodeLivePathMigrate("call:pin", 3, 8, /*standby_only=*/true),
            R"({"v":1,"type":"path_add","call_id":"call:pin","media_epoch":3,"path_gen":8})");
  EXPECT_EQ(mesh::EncodeLivePathMigrateAck(true, 7), R"({"v":1,"type":"migrate_ack","ok":true,"path_gen":7})");
  EXPECT_EQ(mesh::EncodeLivePathMigrateAck(false, 7, "no link"),
            R"({"v":1,"type":"migrate_ack","ok":false,"path_gen":7,"error":"no link"})");
  EXPECT_EQ(mesh::EncodeLivePathRelease(false, 4), R"({"v":1,"type":"path_release","path_gen":4})");
  EXPECT_EQ(mesh::EncodeLivePathRelease(true, 4), R"({"v":1,"type":"path_release_ack","path_gen":4})");
  EXPECT_EQ(mesh::EncodeLivePathBye(), EncodeLiveBye());

  for (const std::string& path_message :
       {mesh::EncodeLivePathHeartbeat(true), mesh::EncodeLivePathMigrate("call:pin", 3, 7, false),
        mesh::EncodeLivePathMigrate("call:pin", 3, 8, true), mesh::EncodeLivePathMigrateAck(true, 7),
        mesh::EncodeLivePathRelease(false, 4), mesh::EncodeLivePathRelease(true, 4)}) {
    const auto in = DecodeLiveControl(path_message);
    ASSERT_TRUE(in) << path_message;
    EXPECT_EQ(in->type, LiveControlType::Unknown) << path_message;
  }
  // The session's own pass the mesh up unread: it decodes hello, hello_ack and bye as no path message.
  for (const std::string& session_message :
       {EncodeLiveHello("call:pin", 3, true), EncodeLiveHelloAck(false, "busy"), std::string(EncodeLiveBye())}) {
    const auto in = mesh::DecodeLivePathMessage(session_message);
    ASSERT_TRUE(in) << session_message;
    EXPECT_EQ(in->type, mesh::LivePathMessageType::Other) << session_message;
  }
}

TEST(LiveControlCodecTest, DefaultsAndJunk) {
  EXPECT_FALSE(DecodeLiveControl("not json"));
  EXPECT_EQ(DecodeLiveControl(R"({"type":"later"})")->type, LiveControlType::Unknown);
  EXPECT_EQ(DecodeLiveControl(R"({"type":"hello","call_id":"c"})")->media_epoch, 1u) << "hello: epoch 1";
}

} // namespace
} // namespace pp::live
