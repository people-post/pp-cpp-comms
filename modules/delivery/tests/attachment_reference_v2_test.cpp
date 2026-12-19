// Reference version 2 in the ChatPayload attachment tail (projects/file-delivery DESIGN § The reference, version 2):
// the round trip, what a newer app's reference becomes (kept as received), and what is malformed.

#include "delivery/ChatPayloadCodec.h"
#include "delivery/ChatPayloadValidator.h"

#include "common/Serialize.hpp"
#include "core/crypto/AttachmentContentHash.h"
#include "core/crypto/RelayId.h"
#include "core/crypto/blob/BlobId.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

std::vector<uint8_t> Bytes(const size_t n, const uint8_t fill) {
  return std::vector<uint8_t>(n, fill);
}

RelayId Relay(const uint8_t fill) {
  return *RelayId::FromRaw(Bytes(kRelayIdBytes, fill));
}

ContentRef Version2() {
  ContentRef fields;
  fields.version = kContentRefVersion2;
  fields.url = "https://files.example/s/abc";
  fields.mime = "image/png";
  fields.filename = "diagram.png";
  fields.byte_length = 3 * 1024 * 1024 + 7;
  fields.content_hash = Bytes(kAttachmentContentHashSize, 0x11);
  fields.content_key = Bytes(32, 0x22);
  fields.blob_nonce = Bytes(24, 0x33);
  fields.blob_length = fields.byte_length + 16;
  fields.blob_id = BlobId::Of(Bytes(64, 0x44));
  fields.holders = {Relay(0x55), Relay(0x66)};
  return fields;
}

std::vector<uint8_t> RawId(const BlobId& id) {
  return std::vector<uint8_t>(id.raw().begin(), id.raw().end());
}

/** A version 2 tail written by hand, each part changeable, to build what an encoder never would. */
struct RawVersion2 {
  uint8_t sub_version = kContentRefVersion2;
  uint8_t seal = kContentSealWholeFile;
  std::vector<uint8_t> blob_id = RawId(BlobId::Of(Bytes(8, 1)));
  uint8_t holder_count = 1;
  std::vector<uint8_t> ext_entries;
  std::vector<uint8_t> trailing;

  std::vector<uint8_t> Encode() const {
    std::ostringstream oss;
    OutputArchive ar(oss);
    ar& uint8_t{1};
    ar& uint8_t{5};
    WireLenUtf8 text{"f"};
    ar & text;
    ar & sub_version;
    ar & seal;
    WireLenBytes key{Bytes(32, 2)};
    ar & key;
    WireLenBytes params{Bytes(24, 3)};
    ar & params;
    WireLenUtf8 mime{"text/plain"};
    ar & mime;
    WireLenUtf8 filename{"f.txt"};
    ar & filename;
    ar& uint64_t{8};
    WireLenBytes hash{Bytes(kAttachmentContentHashSize, 4)};
    ar & hash;
    WireLenBytes id{blob_id};
    ar & id;
    ar& uint64_t{24};
    ar & holder_count;
    for (uint8_t i = 0; i < holder_count; ++i) {
      for (size_t b = 0; b < kRelayIdBytes; ++b) {
        ar& static_cast<uint8_t>(i + 1);
      }
    }
    WireLenUtf8 url{""};
    ar & url;
    WireLenBytes ext{ext_entries};
    ar & ext;
    for (const uint8_t byte : trailing) {
      ar & byte;
    }
    const std::string data = oss.str();
    return std::vector<uint8_t>(data.begin(), data.end());
  }
};

/** One entry of the entries form: u16 type ‖ u32 length ‖ value. */
std::vector<uint8_t> Entry(const uint16_t type, const std::vector<uint8_t>& value) {
  std::vector<uint8_t> out{static_cast<uint8_t>(type >> 8),   static_cast<uint8_t>(type), 0, 0, 0,
                           static_cast<uint8_t>(value.size())};
  out.insert(out.end(), value.begin(), value.end());
  return out;
}

void ExpectNewer(const std::vector<uint8_t>& payload) {
  auto message = ChatPayloadCodec::DecodeToMessageFields(payload);
  ASSERT_TRUE(static_cast<bool>(message));
  EXPECT_EQ(message->content_type, ChatContentType::Unsupported);
  // Kept as received, so a newer app reads the row.
  auto row = ChatPayloadCodec::EncodeToRow(*message);
  ASSERT_TRUE(static_cast<bool>(row));
  EXPECT_EQ(*row, payload);
}

TEST(AttachmentReferenceV2Test, RoundTripsThroughTheRow) {
  const ContentRef fields = Version2();
  auto bytes = ChatPayloadCodec::EncodeAttachment(fields, "diagram.png");
  ASSERT_TRUE(static_cast<bool>(bytes));

  auto message = ChatPayloadValidator::DecodeValidated(*bytes);
  ASSERT_TRUE(static_cast<bool>(message));
  EXPECT_EQ(message->content_type, ChatContentType::Attachment);
  auto decoded = ChatPayloadCodec::DecodeAttachmentJson(message->payload_json);
  ASSERT_TRUE(static_cast<bool>(decoded));
  EXPECT_TRUE(decoded->IsVersion2());
  EXPECT_EQ(decoded->url, fields.url);
  EXPECT_EQ(decoded->content_key, fields.content_key);
  EXPECT_EQ(decoded->blob_nonce, fields.blob_nonce);
  EXPECT_EQ(decoded->blob_id, fields.blob_id);
  EXPECT_EQ(decoded->blob_length, fields.blob_length);
  EXPECT_EQ(decoded->holders, fields.holders);
  EXPECT_TRUE(decoded->ext.empty());

  // The stored row encodes back to the same bytes.
  auto row = ChatPayloadCodec::EncodeToRow(*message);
  ASSERT_TRUE(static_cast<bool>(row));
  EXPECT_EQ(*row, *bytes);
}

TEST(AttachmentReferenceV2Test, NoHoldersAndNoUrlAreValid) {
  ContentRef fields = Version2();
  fields.holders.clear();
  auto with_url = ChatPayloadCodec::EncodeAttachment(fields, "");
  ASSERT_TRUE(static_cast<bool>(with_url));
  auto message = ChatPayloadValidator::DecodeValidated(*with_url);
  ASSERT_TRUE(static_cast<bool>(message));
  EXPECT_EQ(message->content_type, ChatContentType::Attachment);

  fields.url.clear();
  auto neither = ChatPayloadCodec::EncodeAttachment(fields, "");
  ASSERT_TRUE(static_cast<bool>(neither));
  EXPECT_TRUE(static_cast<bool>(ChatPayloadValidator::DecodeValidated(*neither)));
}

TEST(AttachmentReferenceV2Test, AnUnknownNonCriticalEntryIsKeptAndWrittenBack) {
  ContentRef fields = Version2();
  fields.ext = *ExtArea::FromEntries({{.type = 0x0123, .value = {9, 8, 7}}});
  auto bytes = ChatPayloadCodec::EncodeAttachment(fields, "");
  ASSERT_TRUE(static_cast<bool>(bytes));
  auto message = ChatPayloadCodec::DecodeToMessageFields(*bytes);
  ASSERT_TRUE(static_cast<bool>(message));
  EXPECT_EQ(message->content_type, ChatContentType::Attachment);
  auto decoded = ChatPayloadCodec::DecodeAttachmentJson(message->payload_json);
  ASSERT_TRUE(static_cast<bool>(decoded));
  EXPECT_EQ(decoded->ext, fields.ext);
  auto row = ChatPayloadCodec::EncodeToRow(*message);
  ASSERT_TRUE(static_cast<bool>(row));
  EXPECT_EQ(*row, *bytes);
}

TEST(AttachmentReferenceV2Test, ANewerAppsReferenceIsKeptAsReceived) {
  RawVersion2 seal;
  seal.seal = 2;
  ExpectNewer(seal.Encode());

  RawVersion2 scheme;
  scheme.blob_id = Bytes(40, 0x02);
  ExpectNewer(scheme.Encode());

  RawVersion2 critical;
  critical.ext_entries = Entry(0x8001, {1});
  ExpectNewer(critical.Encode());

  RawVersion2 sub_version;
  sub_version.sub_version = 3;
  ExpectNewer(sub_version.Encode());
}

TEST(AttachmentReferenceV2Test, MalformedTailsAreRefused) {
  const auto refused = [](const RawVersion2& raw) { return !ChatPayloadCodec::DecodeToMessageFields(raw.Encode()); };
  ASSERT_FALSE(refused(RawVersion2{}));

  RawVersion2 five_holders;
  five_holders.holder_count = 5;
  EXPECT_TRUE(refused(five_holders));

  RawVersion2 trailing;
  trailing.trailing = {0};
  EXPECT_TRUE(refused(trailing));

  RawVersion2 scheme_zero;
  scheme_zero.blob_id = Bytes(33, 0);
  EXPECT_TRUE(refused(scheme_zero));

  RawVersion2 no_id;
  no_id.blob_id.clear();
  EXPECT_TRUE(refused(no_id));

  RawVersion2 short_id;
  short_id.blob_id.resize(20);
  EXPECT_TRUE(refused(short_id));

  RawVersion2 unsorted;
  unsorted.ext_entries = Entry(0x0002, {});
  const auto second = Entry(0x0001, {});
  unsorted.ext_entries.insert(unsorted.ext_entries.end(), second.begin(), second.end());
  EXPECT_TRUE(refused(unsorted));

  auto truncated = RawVersion2{}.Encode();
  truncated.resize(truncated.size() - 3);
  EXPECT_FALSE(static_cast<bool>(ChatPayloadCodec::DecodeToMessageFields(truncated)));
}

TEST(AttachmentReferenceV2Test, TheEncoderRefusesWhatItCannotWrite) {
  ContentRef no_id = Version2();
  no_id.blob_id = BlobId{};
  EXPECT_FALSE(static_cast<bool>(ChatPayloadCodec::EncodeAttachment(no_id, "")));

  ContentRef five = Version2();
  five.holders.assign(5, Relay(1));
  EXPECT_FALSE(static_cast<bool>(ChatPayloadCodec::EncodeAttachment(five, "")));
}

TEST(AttachmentReferenceV2Test, TheRowsJsonIsChecked) {
  const std::string good = ChatPayloadCodec::AttachmentFieldsToJson(Version2());
  ASSERT_TRUE(static_cast<bool>(ChatPayloadCodec::DecodeAttachmentJson(good)));

  ContentRef no_length = Version2();
  no_length.blob_length = 0;
  EXPECT_FALSE(
      static_cast<bool>(ChatPayloadCodec::DecodeAttachmentJson(ChatPayloadCodec::AttachmentFieldsToJson(no_length))));

  // Version 1 has none of the fields and is unchanged.
  ContentRef v1 = Version2();
  v1.version = kContentRefVersion1;
  auto decoded = ChatPayloadCodec::DecodeAttachmentJson(ChatPayloadCodec::AttachmentFieldsToJson(v1));
  ASSERT_TRUE(static_cast<bool>(decoded));
  EXPECT_FALSE(decoded->IsVersion2());
  EXPECT_TRUE(decoded->blob_id.empty());
}

} // namespace
} // namespace pp::delivery
