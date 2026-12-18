#include "media/MediaEngine.h"
#include "media/RemoteVideoLimit.h"
#include "media/types/IMediaSessionEngine.h"
#include "mesh/types/MediaChannel.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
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

TEST_F(RemoteVideoLimitTest, TheCeilingIsThePlatforms) {
  EXPECT_EQ(RemoteVideoCeiling(), static_cast<std::size_t>(PP_EXPECTED_REMOTE_VIDEO_LIMIT));
  EXPECT_EQ(engine_.RemoteVideoCeiling(), RemoteVideoCeiling());
}

TEST_F(RemoteVideoLimitTest, WithNoWishTheFirstToSendAreDecodedAndAWaitingStreamTakesAFreedSlot) {
  const std::size_t first_come = std::min(kDefaultRemoteVideoDecoders, RemoteVideoCeiling());
  for (uint32_t i = 0; i < first_come; ++i) {
    Deliver(kFirstStream + i);
    ASSERT_TRUE(engine_.HasRemoteVideoForStream(kFirstStream + i)) << "admitted stream " << i;
  }

  const uint32_t waiting = kFirstStream + static_cast<uint32_t>(first_come);
  Deliver(waiting);
  EXPECT_FALSE(engine_.HasRemoteVideoForStream(waiting)) << "the stream past the default has no decoder";
  for (uint32_t i = 0; i < first_come; ++i) {
    EXPECT_TRUE(engine_.HasRemoteVideoForStream(kFirstStream + i)) << "overflow did not disturb stream " << i;
  }

  engine_.ReleaseRemoteStream(kFirstStream);
  EXPECT_FALSE(engine_.HasRemoteVideoForStream(kFirstStream)) << "the leaver's frame is cleared";
  Deliver(waiting); // Rejected packets are not queued; the publisher's next packet claims the free slot.
  EXPECT_TRUE(engine_.HasRemoteVideoForStream(waiting));
  for (uint32_t i = 1; i < first_come; ++i) {
    Deliver(kFirstStream + i);
    EXPECT_TRUE(engine_.HasRemoteVideoForStream(kFirstStream + i)) << "existing stream " << i << " keeps decoding";
  }
}

TEST_F(RemoteVideoLimitTest, AWishDecodesOnlyItsStreamsAndFreesTheOthersAtOnce) {
  const uint32_t a = kFirstStream;
  const uint32_t b = kFirstStream + 1;
  const uint32_t c = kFirstStream + 2;
  Deliver(a);
  Deliver(b);
  ASSERT_TRUE(engine_.HasRemoteVideoForStream(a));
  ASSERT_TRUE(engine_.HasRemoteVideoForStream(b));

  engine_.SetWantedRemoteVideo(std::vector<uint32_t>{b, c});
  EXPECT_FALSE(engine_.HasRemoteVideoForStream(a)) << "a stream no longer wanted loses its decoder and frame";
  EXPECT_TRUE(engine_.HasRemoteVideoForStream(b));
  Deliver(a);
  EXPECT_FALSE(engine_.HasRemoteVideoForStream(a)) << "dropped before decode";
  Deliver(c);
  EXPECT_TRUE(engine_.HasRemoteVideoForStream(c)) << "a newly wanted stream is decoded";

  engine_.SetWantedRemoteVideo(std::nullopt);
  Deliver(a);
  EXPECT_TRUE(engine_.HasRemoteVideoForStream(a)) << "no wish: first come again";
}

TEST_F(RemoteVideoLimitTest, AWishIsCutToTheCeiling) {
  const std::size_t ceiling = RemoteVideoCeiling();
  std::vector<uint32_t> wanted;
  for (uint32_t i = 0; i < ceiling + 2; ++i) {
    wanted.push_back(kFirstStream + i);
  }
  engine_.SetWantedRemoteVideo(wanted);
  for (uint32_t i = 0; i < ceiling + 2; ++i) {
    Deliver(kFirstStream + i);
    EXPECT_EQ(engine_.HasRemoteVideoForStream(kFirstStream + i), i < ceiling) << "stream " << i;
  }
}

TEST_F(RemoteVideoLimitTest, AnEmptyWishDecodesNoVideo) {
  engine_.SetWantedRemoteVideo(std::vector<uint32_t>{});
  Deliver(kFirstStream);
  EXPECT_FALSE(engine_.HasRemoteVideoForStream(kFirstStream));
}

} // namespace
} // namespace pp::media
