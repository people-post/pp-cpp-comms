#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"
#include "delivery/PskBundleCodec.h"

#include <gtest/gtest.h>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

ByteVector TestPskBytes() {
  const auto bytes = HexToBytes("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
  EXPECT_TRUE(bytes);
  return *bytes;
}

} // namespace

TEST(PskBundleCodecTest, DecodeRawBase64RoundTrip) {
  const std::string b64 = Base64Encode(TestPskBytes());
  auto decoded = PskBundleCodec::DecodeRawBase64(b64);
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->master_psk_b64, b64);
  EXPECT_EQ(decoded->master_psk, TestPskBytes());
}

TEST(PskBundleCodecTest, BundleSerializeParseRoundTrip) {
  PskBundleV1 bundle;
  bundle.channel = CryptoChannel::E2e;
  bundle.active_epoch = 3;
  bundle.master_psk_b64 = Base64Encode(TestPskBytes());
  RetiredPskEntry retired;
  retired.epoch = 2;
  retired.master_psk_b64 = bundle.master_psk_b64;
  retired.retired_at = 1;
  bundle.retired_epochs.push_back(retired);

  auto json = PskBundleCodec::SerializeBundle(bundle);
  ASSERT_TRUE(json);
  auto parsed = PskBundleCodec::ParseBundleJson(*json);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->active_epoch, 3u);
  EXPECT_EQ(parsed->retired_epochs.size(), 1u);
  EXPECT_EQ(parsed->retired_epochs.front().epoch, 2u);
}

TEST(PskBundleCodecTest, AnEpochOutOfRangeIsRefused) {
  const std::string key = Base64Encode(TestPskBytes());
  const auto bundle = [&key](const std::string& active, const std::string& retired) {
    return R"({"format":"pp-browser-psk-bundle-v1","channel":"e2e","active_epoch":)" + active +
           R"(,"master_psk_b64":")" + key + R"(","retired_epochs":[{"epoch":)" + retired + R"(,"master_psk_b64":")" +
           key + R"(","retired_at":1}]})";
  };
  EXPECT_TRUE(PskBundleCodec::ParseBundleJson(bundle("4294967295", "4294967294")));
  EXPECT_FALSE(PskBundleCodec::ParseBundleJson(bundle("4294967299", "2"))) << "2^32 + 3 is not 3";
  EXPECT_FALSE(PskBundleCodec::ParseBundleJson(bundle("3", "4294967298"))) << "2^32 + 2 is not 2";
}

TEST(PskBundleCodecTest, CapRetiredTailKeepsMostRecent) {
  std::vector<RetiredPskEntry> retired;
  for (uint32_t epoch = 1; epoch <= 10; ++epoch) {
    RetiredPskEntry entry;
    entry.epoch = epoch;
    entry.master_psk_b64 = Base64Encode(TestPskBytes());
    retired.push_back(entry);
  }
  PskBundleCodec::CapRetiredTail(retired, 11);
  EXPECT_EQ(retired.size(), kMaxRetiredPskEpochs);
  EXPECT_EQ(retired.front().epoch, 3u);
  EXPECT_EQ(retired.back().epoch, 10u);
}

} // namespace pp::delivery
