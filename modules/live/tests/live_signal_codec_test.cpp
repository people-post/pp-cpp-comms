// Live's signals inside the session (live-products LP002, DESIGN § Signals inside the session): the bytes of one
// signal, pinned; each kind's largest body within the limit; the signature over the session and the message.

#include "live/LiveSignalCodec.h"
#include "live/LiveDataTrack.h"

#include "crypto/MlDsa.h"

#include <gtest/gtest.h>

#include <algorithm>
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
  s.body = LiveSignal{LiveSeatNotice{"QmRelay", "/ip4/1.2.3.4/udp/443/p2p/QmRelay", 0x01020304}};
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
    EXPECT_EQ(read->signal.body, LiveInBandBody{signal}) << LiveSignalName(signal);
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

// --- Joining in band -------------------------------------------------------------------------------------------------

TEST(LiveSignalCodecTest, AJoinAsksAndARefusalsBytesArePinned) {
  auto ask = EncodeLiveSignalUnsigned(LiveInBandSignal{7, "", LiveJoinAsk{ByteVector{'h', 'i'}}});
  ASSERT_TRUE(ask) << ask.error().message;
  // [kind 6][number 7][to ""][body 4: note length 2, "hi"].
  EXPECT_EQ(Hex(*ask),
            "06070000000004000200"
            "6869");
  auto refused = EncodeLiveSignalUnsigned(LiveInBandSignal{7, "J", LiveJoinRefused{"full"}});
  ASSERT_TRUE(refused) << refused.error().message;
  // [kind 7][number 7][to "J"][body 5: reason "full"].
  EXPECT_EQ(Hex(*refused),
            "070700000001"
            "4a"
            "0500"
            "0466756c6c");
}

TEST(LiveSignalCodecTest, AnIdentityKeysBytesArePinnedAndReadBack) {
  const auto keys = pp::crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  auto bytes = EncodeLiveIdentityKey(LiveIdentityKey{"J", keys->public_key});
  ASSERT_TRUE(bytes) << bytes.error().message;
  // [kind 8][id "J"][key length 1952][the key]: unsigned, its own layout.
  EXPECT_EQ(Hex(std::span<const uint8_t>(*bytes).first(5)), "08014aa007");
  EXPECT_TRUE(std::equal(keys->public_key.begin(), keys->public_key.end(), bytes->begin() + 5));
  EXPECT_EQ(bytes->size(), 1u + 2u + 2u + kLiveIdentityKeyBytes);
  EXPECT_TRUE(IsLiveIdentityKeyMessage(*bytes));
  EXPECT_LE(bytes->size(), kLiveDataMaxMessageBytes);
  auto read = DecodeLiveIdentityKey(*bytes);
  ASSERT_TRUE(read) << read.error().message;
  EXPECT_EQ(*read, (LiveIdentityKey{"J", keys->public_key}));
  EXPECT_FALSE(DecodeLiveSignal(*bytes)) << "not a signed message";
}

TEST(LiveSignalCodecTest, JoiningMessagesReadBackAndFit) {
  const auto keys = pp::crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  const std::string id(51, 'i');
  for (const LiveInBandBody& body :
       {LiveInBandBody{LiveJoinAsk{ByteVector(kLiveJoinNoteMax, 0xAB)}}, LiveInBandBody{LiveJoinAsk{}},
        LiveInBandBody{LiveJoinRefused{std::string(kLiveSignalErrorMax, 'r')}}}) {
    auto unsigned_message = EncodeLiveSignalUnsigned(LiveInBandSignal{0xFFFFFFFF, id, body});
    ASSERT_TRUE(unsigned_message) << LiveInBandBodyName(body) << ": " << unsigned_message.error().message;
    auto message = SignLiveSignal("game:t1", keys->secret_key, std::move(*unsigned_message));
    ASSERT_TRUE(message);
    EXPECT_LE(message->size(), kLiveDataMaxMessageBytes) << LiveInBandBodyName(body);
    EXPECT_FALSE(IsLiveIdentityKeyMessage(*message));
    auto read = DecodeLiveSignal(*message);
    ASSERT_TRUE(read) << LiveInBandBodyName(body) << ": " << read.error().message;
    EXPECT_EQ(read->signal.body, body) << LiveInBandBodyName(body);
    EXPECT_TRUE(VerifyLiveSignal("game:t1", keys->public_key, *read));
  }
}

TEST(LiveSignalCodecTest, AJoinMessageOutOfBoundsIsRefused) {
  EXPECT_FALSE(EncodeLiveSignalUnsigned(LiveInBandSignal{1, "", LiveJoinAsk{ByteVector(kLiveJoinNoteMax + 1, 0)}}))
      << "a note over the cap";
  auto cut = EncodeLiveSignalUnsigned(LiveInBandSignal{1, "J", LiveJoinRefused{std::string(500, 'r')}});
  ASSERT_TRUE(cut) << "a long reason is cut, not refused";
  const auto keys = pp::crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(keys);
  ByteVector short_key(keys->public_key.begin(), keys->public_key.end() - 1);
  EXPECT_FALSE(EncodeLiveIdentityKey(LiveIdentityKey{"J", short_key})) << "a key not ML-DSA-65's";
  EXPECT_FALSE(EncodeLiveIdentityKey(LiveIdentityKey{"", keys->public_key})) << "no id";
  auto bytes = *EncodeLiveIdentityKey(LiveIdentityKey{"J", keys->public_key});
  bytes.push_back(0);
  EXPECT_FALSE(DecodeLiveIdentityKey(bytes)) << "trailing bytes";
  bytes.resize(bytes.size() - 2);
  EXPECT_FALSE(DecodeLiveIdentityKey(bytes)) << "a key cut short";
}

} // namespace
} // namespace pp::live
