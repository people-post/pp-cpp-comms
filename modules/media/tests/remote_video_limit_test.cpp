#include "media/MediaEngine.h"
#include "media/RemoteVideoLimit.h"
#include "mesh/types/MediaChannel.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef PP_EXPECTED_REMOTE_VIDEO_LIMIT
#error "the media test target must define this platform's expected remote video limit"
#endif

namespace pp::media {
namespace {

class FrameDecoder final : public IVideoCodec {
public:
  std::string BackendName() const override { return "remote-video-limit-test"; }
  bool HasEncoder() const override { return false; }
  bool HasDecoder() const override { return true; }
  Roe<void> ConfigureEncoder(int, int, int) override { return Error("no encoder"); }
  Roe<void> ConfigureDecoder() override { return {}; }
  Roe<EncodedAccessUnit> Encode(const VideoFrameI420&, bool) override { return Error("no encoder"); }
  Roe<std::optional<VideoFrameRgba>> Decode(const uint8_t*, size_t) override {
    VideoFrameRgba frame;
    frame.width = 2;
    frame.height = 2;
    frame.rgba.assign(2u * 2u * 4u, 0xff);
    return std::optional<VideoFrameRgba>(std::move(frame));
  }
  void ResetEncoder() override {}
  void ResetDecoder() override {}
};

class RemoteVideoLimitTest : public ::testing::Test {
protected:
  void SetUp() override {
    engine_.SetSkipDeviceOpenForTest(true);
    engine_.SetVideoCodecFactoryForTest([] { return std::make_unique<FrameDecoder>(); });
    ASSERT_TRUE(engine_.Start("remote-video-limit", MediaEngine::SessionSpec::PlaybackOnly(), {}));
  }

  void TearDown() override { engine_.Stop(); }

  void Deliver(const uint32_t stream_id) {
    MediaEngine::MediaPacket video;
    video.stream_id = stream_id;
    video.channel_id = mesh::VideoChannel(mesh::kDefaultVideoLevel);
    video.seq = ++seq_[stream_id];
    video.payload = {0, 0, 0, 1, 0x65, 0x88};
    engine_.OnInboundPacket(video);
    engine_.WaitForVideoDecodeForTest();
  }

  MediaEngine engine_;
  std::unordered_map<uint32_t, uint32_t> seq_;
  static constexpr uint32_t kFirstStream = 41001;
};

TEST_F(RemoteVideoLimitTest, UsesThePlatformCapAndPromotesAWaitingStreamAfterALeaver) {
  constexpr std::size_t expected = PP_EXPECTED_REMOTE_VIDEO_LIMIT;
  ASSERT_EQ(MaxRemoteVideoDecoders(), expected);

  for (uint32_t i = 0; i < expected; ++i) {
    Deliver(kFirstStream + i);
    ASSERT_TRUE(engine_.HasRemoteVideoForStream(kFirstStream + i)) << "admitted stream " << i;
  }

  const uint32_t waiting = kFirstStream + static_cast<uint32_t>(expected);
  Deliver(waiting);
  EXPECT_FALSE(engine_.HasRemoteVideoForStream(waiting)) << "the stream past the cap has no decoder";
  for (uint32_t i = 0; i < expected; ++i) {
    EXPECT_TRUE(engine_.HasRemoteVideoForStream(kFirstStream + i)) << "overflow did not disturb stream " << i;
  }

  engine_.ReleaseRemoteStream(kFirstStream);
  EXPECT_FALSE(engine_.HasRemoteVideoForStream(kFirstStream)) << "the leaver's frame is cleared";
  Deliver(waiting); // Rejected packets are not queued; the publisher's next packet claims the free slot.
  EXPECT_TRUE(engine_.HasRemoteVideoForStream(waiting));
  for (uint32_t i = 1; i < expected; ++i) {
    Deliver(kFirstStream + i);
    EXPECT_TRUE(engine_.HasRemoteVideoForStream(kFirstStream + i)) << "existing stream " << i << " keeps decoding";
  }
}

} // namespace
} // namespace pp::media
