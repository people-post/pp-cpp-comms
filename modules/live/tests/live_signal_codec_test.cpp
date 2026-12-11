// Live's signals inside the session (live-products LP002, DESIGN § Signals inside the session): the bytes of one
// signal, pinned; each kind's largest body within the limit; the signature over the session and the message.

#include "live/LiveSignalCodec.h"
#include "live/LiveDataTrack.h"

#include "crypto/MlDsa.h"

#include <gtest/gtest.h>

#include <iomanip>
#include <sstream>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

std::string Hex(const std::span<const uint8_t> bytes) {
  std::ostringstream out;
  for (const uint8_t b : bytes) {
    out << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(b);
  }
  return out.str();
}

LiveInBandSignal Notice() {
  LiveInBandSignal s;
  s.number = 7;
  s.to = "B";
  s.signal = LiveSeatNotice{"QmRelay", "/ip4/1.2.3.4/udp/443/p2p/QmRelay", 0x01020304};
  return s;
}

TEST(LiveSignalCodecTest, ASeatNoticesBytesArePinned) {
  auto bytes = EncodeLiveSignalUnsigned(Notice());
  ASSERT_TRUE(bytes) << bytes.error().message;
  // [kind 1][number 7][to "B"][body 45: "QmRelay", its address, stream 0x01020304], little-endian.
  EXPECT_EQ(Hex(*bytes),
            "010700000001422d0007516d52656c6179202f6970342f312e322e332e342f7564702f3434332f7032702f516d52"
            "656c617904030201");
  EXPECT_EQ(Hex(LiveSignalSignedBytes("game:t1", *bytes)).substr(0, 60),
            "6c6976652d7369676e616c7c67616d653a74317c010700000001422d0007")
      << "what is signed: live-signal|, the session id, |, the message";
}

TEST(LiveSignalCodecTest, EveryKindInBandReadsBackAsSent) {
  std::vector<LiveSignal> signals{
      LiveSeatNotice{"QmRelay", "/ip4/1.2.3.4/udp/443/p2p/QmRelay", 9},
      LiveSeatTrouble{"QmRelay", "dial timeout", {"QmA", "QmB"}, "r-1"},
      LiveSeatRefused{"account:x", LiveSeatRefusal::NoSharedRelay, "r-1"},
      LiveKeyframeWanted{77},
      LiveCaps{true, MobilityClass::Mobile},
  };
  const auto keys = pp::crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  for (const LiveSignal& signal : signals) {
    LiveInBandSignal out{3, "", signal};
    auto unsigned_message = EncodeLiveSignalUnsigned(out);
    ASSERT_TRUE(unsigned_message) << LiveSignalName(signal);
    auto message = SignLiveSignal("game:t1", keys->secret_key, std::move(*unsigned_message));
    ASSERT_TRUE(message);
    auto read = DecodeLiveSignal(*message);
    ASSERT_TRUE(read) << LiveSignalName(signal) << ": " << read.error().message;
    EXPECT_EQ(read->signal.signal, signal) << LiveSignalName(signal);
    EXPECT_EQ(read->signal.number, 3u);
    EXPECT_TRUE(read->signal.to.empty());
    EXPECT_TRUE(VerifyLiveSignal("game:t1", keys->public_key, *read)) << LiveSignalName(signal);
  }
}

TEST(LiveSignalCodecTest, TheSignatureHoldsOnlyForItsSessionItsKeyAndItsBytes) {
  const auto keys = pp::crypto::MlDsa::GenerateKeyPair();
  const auto other = pp::crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys && other);
  auto message = SignLiveSignal("game:t1", keys->secret_key, *EncodeLiveSignalUnsigned(Notice()));
  ASSERT_TRUE(message);
  auto read = DecodeLiveSignal(*message);
  ASSERT_TRUE(read);
  EXPECT_TRUE(VerifyLiveSignal("game:t1", keys->public_key, *read));
  EXPECT_FALSE(VerifyLiveSignal("game:t2", keys->public_key, *read)) << "another session's: no replay across sessions";
  EXPECT_FALSE(VerifyLiveSignal("game:t1", other->public_key, *read)) << "another member's key";
  std::vector<uint8_t> tampered = *message;
  tampered[1] ^= 0x01; // its number
  auto tampered_read = DecodeLiveSignal(tampered);
  ASSERT_TRUE(tampered_read);
  EXPECT_FALSE(VerifyLiveSignal("game:t1", keys->public_key, *tampered_read)) << "a changed number";
}

// DESIGN § It fits: each kind's largest body within kLiveSignalBodyMax, and the whole message within a data message.
TEST(LiveSignalCodecTest, EachKindsLargestFitsOneDataMessage) {
  const std::string relay(52, 'R');
  const std::string addr(kLiveSignalAddrMax, 'a');
  const std::string id(51, 'i');
  std::vector<LiveSignal> largest{
      LiveSeatNotice{relay, addr, 0xFFFFFFFF},
      LiveSeatTrouble{relay, std::string(kLiveSignalErrorMax, 'e'), std::vector<std::string>(kLiveSignalAddrsMax, addr),
                      std::string(36, 'r')},
      LiveSeatRefused{id, LiveSeatRefusal::NoSharedRelay, std::string(36, 'r')},
      LiveKeyframeWanted{0xFFFFFFFF},
      LiveCaps{true, MobilityClass::Mobile},
  };
  for (const LiveSignal& signal : largest) {
    auto bytes = EncodeLiveSignalUnsigned(LiveInBandSignal{0xFFFFFFFF, id, signal});
    ASSERT_TRUE(bytes) << LiveSignalName(signal) << ": " << bytes.error().message;
    EXPECT_LE(bytes->size() + kLiveSignalSignatureBytes, kLiveDataMaxMessageBytes) << LiveSignalName(signal);
  }
}

TEST(LiveSignalCodecTest, WhatDoesNotFitOrTravelInBandIsRefused) {
  EXPECT_FALSE(EncodeLiveSignalUnsigned(LiveInBandSignal{1, "", LivePunch{}})) << "a pair's signal";
  EXPECT_FALSE(EncodeLiveSignalUnsigned(LiveInBandSignal{1, "", LiveGaveUpReaching{}}));
  EXPECT_FALSE(EncodeLiveSignalUnsigned(
      LiveInBandSignal{1, "", LiveSeatNotice{"QmRelay", std::string(kLiveSignalAddrMax + 1, 'a'), 1}}))
      << "an address over the cap";
  EXPECT_FALSE(EncodeLiveSignalUnsigned(LiveInBandSignal{
      1, "", LiveSeatTrouble{"QmRelay", "", std::vector<std::string>(kLiveSignalAddrsMax + 1, "QmA"), ""}}))
      << "more reachable entries than the cap";
  auto cut =
      EncodeLiveSignalUnsigned(LiveInBandSignal{1, "", LiveSeatTrouble{"QmRelay", std::string(500, 'e'), {}, ""}});
  ASSERT_TRUE(cut) << "long error words are cut, not refused";
}

TEST(LiveSignalCodecTest, AMalformedMessageIsNotRead) {
  const auto keys = pp::crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  auto message = SignLiveSignal("game:t1", keys->secret_key, *EncodeLiveSignalUnsigned(Notice()));
  ASSERT_TRUE(message);
  EXPECT_FALSE(DecodeLiveSignal(std::span<const uint8_t>(*message).first(kLiveSignalSignatureBytes))) << "too short";
  std::vector<uint8_t> bad_kind = *message;
  bad_kind[0] = 9;
  EXPECT_FALSE(DecodeLiveSignal(bad_kind)) << "a kind not in band";
  std::vector<uint8_t> extra = *EncodeLiveSignalUnsigned(Notice());
  extra.push_back(0);
  extra.insert(extra.end(), message->end() - kLiveSignalSignatureBytes, message->end());
  EXPECT_FALSE(DecodeLiveSignal(extra)) << "a body longer than it says";
}

} // namespace
} // namespace pp::live
