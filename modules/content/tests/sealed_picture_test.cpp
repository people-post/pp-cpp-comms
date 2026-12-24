// A small picture sealed for a relay's store (content/SealedPicture.h): its type is what its bytes say, its length is
// bounded, and only the bytes named open; and which relays a device asks without being told to.
#include "content/SealedPicture.h"

#include "content/NodeRelayStore.h"
#include "content/testing/InMemoryStoreRelay.h"
#include "core/net/testing/FakeRelaySigner.h"

#include <gtest/gtest.h>

#include <memory>
#include <vector>
#include "content/types/Names.h"

namespace pp::content {
namespace {

ByteVector Jpeg(const size_t size) {
  ByteVector bytes(size, 0x5a);
  bytes[0] = 0xFF;
  bytes[1] = 0xD8;
  bytes[2] = 0xFF;
  return bytes;
}

RelayId Relay(const uint8_t fill) {
  return *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, fill));
}

TEST(SealedPictureTest, TheTypeIsWhatTheBytesSay) {
  EXPECT_EQ(PictureTypeOf(Jpeg(3)), PictureType::Jpeg);
  EXPECT_EQ(PictureTypeOf(ByteVector{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A}), PictureType::Png);
  EXPECT_EQ(PictureTypeOf(ByteVector{'R', 'I', 'F', 'F', 1, 2, 3, 4, 'W', 'E', 'B', 'P'}), PictureType::Webp);
  EXPECT_EQ(PictureTypeOf(ByteVector{'R', 'I', 'F', 'F', 1, 2, 3, 4, 'W', 'A', 'V', 'E'}), std::nullopt);
  EXPECT_EQ(PictureTypeOf(ByteVector{'G', 'I', 'F', '8', '9', 'a'}), std::nullopt);
  EXPECT_EQ(PictureTypeOf(ByteVector{'<', 's', 'v', 'g'}), std::nullopt);
  EXPECT_EQ(PictureTypeOf(ByteVector{0xFF, 0xD8}), std::nullopt) << "too short to say";
  EXPECT_EQ(PictureTypeOf({}), std::nullopt);
}

TEST(SealedPictureTest, ItOpensAsItWasAndTwoSealsShareNothing) {
  const ByteVector picture = Jpeg(40'000);
  const auto one = SealPicture(picture);
  const auto two = SealPicture(picture);
  ASSERT_TRUE(one && two);
  EXPECT_EQ(one->picture.type, PictureType::Jpeg);
  EXPECT_EQ(one->picture.blob_length, one->sealed.size());
  EXPECT_NE(one->picture.key, two->picture.key);
  EXPECT_NE(one->picture.blob_id, two->picture.blob_id) << "a relay cannot tell the same picture in two groups";
  const auto opened = OpenPicture(one->picture, one->sealed);
  ASSERT_TRUE(opened) << opened.error().message;
  EXPECT_EQ(*opened, picture);
}

TEST(SealedPictureTest, TheLongestPictureFitsAndOneByteMoreDoesNot) {
  const auto longest = SealPicture(Jpeg(kMaxSealedPictureBytes - 16));
  ASSERT_TRUE(longest) << longest.error().message;
  EXPECT_EQ(longest->picture.blob_length, kMaxSealedPictureBytes);
  EXPECT_FALSE(SealPicture(Jpeg(kMaxSealedPictureBytes - 15)));
  EXPECT_FALSE(SealPicture(ByteVector(100, 'x'))) << "no picture";
  EXPECT_FALSE(SealPicture({}));
}

TEST(SealedPictureTest, OnlyTheBytesNamedOpen) {
  const auto sealed = SealPicture(Jpeg(5000));
  ASSERT_TRUE(sealed);
  ByteVector changed = sealed->sealed;
  changed[10] ^= 1;
  EXPECT_FALSE(OpenPicture(sealed->picture, changed));
  EXPECT_FALSE(OpenPicture(sealed->picture, {}));
  SealedPicture other = sealed->picture;
  other.blob_id = BlobId::Of(changed); // whoever names other bytes still needs the seal to hold
  EXPECT_FALSE(OpenPicture(other, changed));
  other = sealed->picture;
  other.blob_length += 1;
  EXPECT_FALSE(OpenPicture(other, sealed->sealed));
  other = sealed->picture;
  other.key[0] ^= 1;
  EXPECT_FALSE(OpenPicture(other, sealed->sealed));
  other = sealed->picture;
  other.key.pop_back();
  EXPECT_FALSE(OpenPicture(other, sealed->sealed));
  other = sealed->picture;
  other.nonce.clear();
  EXPECT_FALSE(OpenPicture(other, sealed->sealed));
  other = sealed->picture;
  other.type = PictureType::Png;
  EXPECT_FALSE(OpenPicture(other, sealed->sealed)) << "a JPEG named a PNG";
}

TEST(SealedPictureTest, SealedAgainItIsTheSameBlob) {
  const ByteVector picture = Jpeg(9000);
  const auto sealed = SealPicture(picture);
  ASSERT_TRUE(sealed);
  const auto again = SealAgain(sealed->picture, picture);
  ASSERT_TRUE(again) << again.error().message;
  EXPECT_EQ(*again, sealed->sealed);
  EXPECT_FALSE(SealAgain(sealed->picture, Jpeg(9001))) << "another file under the same key is never made";
  SealedPicture other = sealed->picture;
  other.key.pop_back();
  EXPECT_FALSE(SealAgain(other, picture));
}

TEST(SealedPictureTest, ARelayIsAskedOnlyWhenItIsNamedAndOurs) {
  const std::vector<RelayId> named{Relay(3), Relay(1), Relay(9), Relay(1)};
  EXPECT_EQ(RelaysToAsk(named, std::vector<RelayId>{Relay(1), Relay(2), Relay(3)}),
            (std::vector<RelayId>{Relay(3), Relay(1)}))
      << "the namer's order, each once; relay 9 is a stranger's word";
  EXPECT_TRUE(RelaysToAsk(named, {}).empty());
  EXPECT_TRUE(RelaysToAsk({}, named).empty()) << "one of ours that was not named is not asked either";
}

TEST(SealedPictureTest, ItGoesToAStoreAndComesBack) {
  const auto relay = testing::InMemoryStoreRelay::Make();
  relay->limits.anyone_allowed = true;
  relay->Register("account:us");
  NodeRelayStore store{NodeRelayStore::Parts{.relay_id = Relay(7),
                                             .transport = relay->Transport(),
                                             .audience = std::make_shared<FixedRelayAudience>("12D3KooWNodeRelay"),
                                             .opener = relay->Opener(),
                                             .account_id = "account:us",
                                             .sign = test::FakeRelaySigner(),
                                             .now_ms = [] { return int64_t{1'800'000'000'000}; }}};
  const ByteVector picture = Jpeg(9000);
  const auto sealed = SealPicture(picture);
  ASSERT_TRUE(sealed);
  const BlobTree tree = BlobIdBuilder().Update(sealed->sealed).Finish();
  ASSERT_EQ(tree.id(), sealed->picture.blob_id);
  MemoryChunkSource source(sealed->sealed);
  ASSERT_TRUE(store.Put(tree, source, 0, {}, StoreRead::kAnyone)->complete);
  MemoryChunkSink sink;
  const auto got = store.Get(sealed->picture.blob_id, sink, {.expected_length = sealed->picture.blob_length}, {},
                             StoreReader::Anyone);
  ASSERT_TRUE(got && got->complete());
  const auto opened = OpenPicture(sealed->picture, sink.Take());
  ASSERT_TRUE(opened) << opened.error().message;
  EXPECT_EQ(*opened, picture);
}

} // namespace
} // namespace pp::content
