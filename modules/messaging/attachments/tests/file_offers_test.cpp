// The asker's side of the file ask (FileOfferBook, projects/file-delivery fd6): an ask once a day per file unless the
// place last offered failed; the places offered kept once each, newest first, until they expire; an answer with no
// place kept for the person until a place comes. The ladder takes an offered place after the reference's own, and
// tells a place that did not give the file. A card reads its ask by the same rule the ask goes by, and is told of
// an ask and of a refusal for it.
#include "messaging/attachments/AttachmentFetch.h"
#include "messaging/attachments/FileOffers.h"

#include "content/testing/InMemoryStoreRelay.h"
#include "core/crypto/CryptoConstants.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/types/MessageRecordTypes.h"
#include "core/net/testing/FakeRelaySigner.h"

#include <gtest/gtest.h>

#include <limits>
#include <memory>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kNow = 1'800'000'000'000;
constexpr int64_t kHour = 60LL * 60 * 1000;

RelayId Relay(const uint8_t fill) {
  return *RelayId::FromRaw(std::vector<uint8_t>(kRelayIdBytes, fill));
}

const AskedFile kFile{.blob_id = "blob:file"};

FileOffer Placed(const std::string& relay, const std::string& url, const int64_t expires_at) {
  return FileOffer{.message_id = "m1",
                   .file = kFile,
                   .result = relay.empty() ? FileOfferResult::Url : FileOfferResult::Node,
                   .relay_id = relay,
                   .url = url,
                   .expires_at = expires_at};
}

TEST(FileOffersTest, AnAskOnceADayUnlessThePlaceOfferedFailed) {
  FileOfferBook book;
  EXPECT_TRUE(book.MayAsk(kFile, kNow));
  book.NoteAsked(kFile, AskedMessage{.thread_id = "t1", .message_id = "m1"}, kNow);
  EXPECT_FALSE(book.MayAsk(kFile, kNow + kHour));
  EXPECT_TRUE(book.MayAsk(AskedFile{.blob_id = "blob:other"}, kNow + kHour)) << "per file";
  EXPECT_TRUE(book.MayAsk(kFile, kNow + FileOfferBook::kAskAgainMs));

  auto asked = book.Take(Placed("", "https://relay.invalid/f/1", kNow + 10 * kHour), kNow + kHour);
  ASSERT_TRUE(asked) << "this device asked: it fetches again";
  EXPECT_EQ(asked->thread_id, "t1");
  EXPECT_EQ(asked->message_id, "m1");
  EXPECT_FALSE(book.MayAsk(kFile, kNow + kHour));
  book.PlaceFailed(kFile, OfferedPlace{.url = "https://relay.invalid/f/1", .expires_at = kNow + 10 * kHour});
  EXPECT_TRUE(book.MayAsk(kFile, kNow + kHour)) << "the place failed: ask again at once";
  EXPECT_TRUE(book.Places(kFile, kNow + kHour).empty()) << "a failed place is not tried again";

  FileOfferBook sibling;
  EXPECT_FALSE(sibling.Take(Placed("", "https://relay.invalid/f/1", kNow + kHour), kNow))
      << "another device of ours asked: the place is kept, nothing to fetch again here";
  EXPECT_EQ(sibling.Places(kFile, kNow).size(), 1u);
}

TEST(FileOffersTest, PlacesNewestFirstOnceEachUntilTheyExpire) {
  FileOfferBook book;
  const std::string relay = Relay(1).ToString();
  (void)book.Take(Placed("", "https://relay.invalid/f/1", kNow + 2 * kHour), kNow);
  (void)book.Take(Placed(relay, "", kNow + 5 * kHour), kNow);
  (void)book.Take(Placed(relay, "", kNow + 5 * kHour), kNow); // the lane brought it again
  std::vector<OfferedPlace> places = book.Places(kFile, kNow);
  ASSERT_EQ(places.size(), 2u);
  EXPECT_EQ(places[0].relay_id, relay);
  EXPECT_EQ(places[1].url, "https://relay.invalid/f/1");

  places = book.Places(kFile, kNow + 3 * kHour);
  ASSERT_EQ(places.size(), 1u) << "the link expired";
  EXPECT_EQ(places[0].relay_id, relay);

  (void)book.Take(FileOffer{.message_id = "m1", .file = kFile, .result = FileOfferResult::Url, .url = "https://x"},
                  kNow);
  EXPECT_EQ(book.Places(kFile, kNow + FileOfferBook::kDefaultPlaceMs - 1).size(), 1u)
      << "an offer with no end lives as a link does";
}

// Whatever end an offer states, a place is kept no longer than one of its kind lives: a share link a week, a node's
// hold 30 days, and the skew between two clocks.
TEST(FileOffersTest, APlaceIsKeptNoLongerThanItsKindLives) {
  constexpr int64_t kSkew = 5LL * 60 * 1000;
  constexpr int64_t kDay = 24 * kHour;
  struct Kind {
    std::string relay;
    std::string url;
    int64_t longest_ms;
  };
  for (const Kind& kind : {Kind{"", "https://relay.invalid/f/1", 7 * kDay}, Kind{Relay(1).ToString(), "", 30 * kDay}}) {
    const int64_t last = kNow + kind.longest_ms + kSkew;
    for (const int64_t stated : {last, last + 1, std::numeric_limits<int64_t>::max()}) {
      SCOPED_TRACE(kind.url + " " + std::to_string(stated));
      FileOfferBook book;
      (void)book.Take(Placed(kind.relay, kind.url, stated), kNow);
      EXPECT_EQ(book.Places(kFile, last - 1).size(), 1u);
      (void)book.Take(Placed(kind.relay, kind.url, stated), last - 1); // the lane brought it again
      EXPECT_TRUE(book.Places(kFile, last).empty());
    }
    for (const int64_t none : {std::numeric_limits<int64_t>::min(), int64_t{-1}, int64_t{0}}) {
      SCOPED_TRACE(kind.url + " " + std::to_string(none));
      FileOfferBook book;
      (void)book.Take(Placed(kind.relay, kind.url, none), kNow);
      EXPECT_EQ(book.Places(kFile, kNow + 7 * kDay - 1).size(), 1u) << "no end stated: a week";
      EXPECT_TRUE(book.Places(kFile, kNow + 7 * kDay).empty());
    }
  }
}

TEST(FileOffersTest, AnAnswerWithNoPlaceIsKeptUntilAPlaceComes) {
  FileOfferBook book;
  EXPECT_FALSE(book.LastRefusal(kFile));
  (void)book.Take(FileOffer{.message_id = "m1", .file = kFile, .result = FileOfferResult::Busy, .retry_after_s = 60},
                  kNow);
  ASSERT_TRUE(book.LastRefusal(kFile));
  EXPECT_EQ(book.LastRefusal(kFile)->result, FileOfferResult::Busy);
  EXPECT_TRUE(book.Places(kFile, kNow).empty());
  (void)book.Take(Placed("", "https://relay.invalid/f/1", kNow + kHour), kNow);
  EXPECT_FALSE(book.LastRefusal(kFile));
}

TEST(FileOffersTest, AVersion1FileIsNamedByItsHash) {
  ContentRef v1;
  v1.content_hash = std::vector<uint8_t>(32, 0xab);
  std::string hex;
  for (int i = 0; i < 32; ++i) {
    hex += "ab";
  }
  EXPECT_EQ(AskedFileOf(v1).content_hash, hex);
  EXPECT_TRUE(AskedFileOf(v1).blob_id.empty());
  ContentRef v2;
  v2.version = kContentRefVersion2;
  v2.blob_id = BlobId::Of(std::vector<uint8_t>{1, 2, 3});
  EXPECT_EQ(AskedFileOf(v2).blob_id, v2.blob_id.ToString());
  EXPECT_TRUE(AskedFileOf(v2).content_hash.empty());
}

TEST(FileOffersTest, TheLadderTakesAnOfferedPlaceAndTellsOneThatFailed) {
  std::vector<uint8_t> sealed(kBlobChunkBytes + 9);
  for (size_t k = 0; k < sealed.size(); ++k) {
    sealed[k] = static_cast<uint8_t>(k * 7);
  }
  auto relay = content::testing::InMemoryStoreRelay::Make();
  relay->Register("account:sender");
  relay->Register("account:reader");
  relay->Seed("account:sender", sealed, kNow + kHour);
  ContentRef fields;
  fields.version = kContentRefVersion2;
  fields.blob_id = BlobId::Of(sealed);
  fields.blob_length = sealed.size();
  fields.byte_length = 10 * 1024 * 1024; // large: the sender's device is not asked

  AttachmentFetchContext context;
  context.node_stores = [relay](const RelayId& relay_id) -> std::shared_ptr<content::NodeRelayStore> {
    if (relay_id != Relay(2)) {
      return nullptr; // the first place offered is not reachable
    }
    return std::make_shared<content::NodeRelayStore>(
        content::NodeRelayStore::Parts{.relay_id = relay_id,
                                       .transport = relay->Transport(),
                                       .audience = std::make_shared<FixedRelayAudience>("12D3KooWNodeRelay"),
                                       .opener = relay->Opener(),
                                       .account_id = "account:reader",
                                       .sign = test::FakeRelaySigner(),
                                       .now_ms = [] { return kNow; }});
  };
  EXPECT_FALSE(CanFetchAttachment(fields, context)) << "no place yet";
  const std::vector<OfferedPlace> offered = {OfferedPlace{.relay_id = Relay(1).ToString(), .expires_at = kNow + 1},
                                             OfferedPlace{.relay_id = Relay(2).ToString(), .expires_at = kNow + 1}};
  std::vector<OfferedPlace> failed;
  context.offered_places = [&](const ContentRef&) { return offered; };
  context.offered_place_failed = [&](const ContentRef&, const OfferedPlace& place) { failed.push_back(place); };
  EXPECT_TRUE(CanFetchAttachment(fields, context));
  auto got = FetchAttachmentCiphertext(fields, context);
  ASSERT_TRUE(got) << got.error().message;
  EXPECT_EQ(*got, sealed);
  ASSERT_EQ(failed.size(), 1u);
  EXPECT_EQ(failed[0], offered[0]);
}

// --- What a card shows of its ask (the transcript's TranscriptAttachmentView::ask, ChatFiles::AskForFile) -------------

ThreadMessage ReceivedFile(const std::string& sender) {
  ContentRef fields;
  fields.url = "https://relay.invalid/f/1";
  fields.mime = "application/pdf";
  fields.filename = "doc.pdf";
  fields.byte_length = 3;
  fields.content_hash.assign(32, 7);
  fields.content_key.assign(kSessionKeySize, 1);
  fields.blob_nonce.assign(kAeadNonceSize, 2);
  ThreadMessage row;
  row.id = "m1";
  row.thread_id = "t1";
  row.sender_contact_id = sender;
  row.content_type = ChatContentType::Attachment;
  row.payload_json = ChatPayloadCodec::AttachmentFieldsToJson(fields);
  return row;
}

TEST(FileAskStandingTest, OneRuleSaysWhyNoAskMayGo) {
  FileOfferBook book;
  const auto answers = [](const std::string& sender) { return sender == "alice"; };
  FileAskStanding standing = FileAskStandingOf(book, ReceivedFile("alice"), answers, kNow);
  EXPECT_FALSE(standing.why_not);
  EXPECT_EQ(standing.asked_at, 0);
  EXPECT_FALSE(standing.refusal);

  EXPECT_EQ(FileAskStandingOf(book, ReceivedFile(""), answers, kNow).why_not, FileAskBlocked::NotReceived);
  EXPECT_EQ(FileAskStandingOf(book, ReceivedFile(kLocalSelfContactId), answers, kNow).why_not,
            FileAskBlocked::NotReceived);
  ThreadMessage text = ReceivedFile("alice");
  text.payload_json = "{}";
  EXPECT_EQ(FileAskStandingOf(book, text, answers, kNow).why_not, FileAskBlocked::NotReceived);
  EXPECT_EQ(FileAskStandingOf(book, ReceivedFile("bob"), answers, kNow).why_not, FileAskBlocked::SenderCannotAnswer)
      << "the sender's app cannot answer an ask";
  EXPECT_EQ(FileAskStandingOf(book, ReceivedFile("alice"), nullptr, kNow).why_not, FileAskBlocked::SenderCannotAnswer);

  book.NoteAsked(standing.file, AskedMessage{.thread_id = "t1", .message_id = "m1"}, kNow);
  standing = FileAskStandingOf(book, ReceivedFile("alice"), answers, kNow + kHour);
  EXPECT_EQ(standing.why_not, FileAskBlocked::AskedToday);
  EXPECT_EQ(standing.asked_at, kNow);
  (void)book.Take(FileOffer{.message_id = "m1", .file = standing.file, .result = FileOfferResult::Gone}, kNow + kHour);
  standing = FileAskStandingOf(book, ReceivedFile("alice"), answers, kNow + FileOfferBook::kAskAgainMs);
  EXPECT_FALSE(standing.why_not) << "a day later";
  ASSERT_TRUE(standing.refusal);
  EXPECT_EQ(standing.refusal->result, FileOfferResult::Gone);
}

TEST(FileOffersTest, AnAskAndARefusalForItAreTold) {
  FileOfferBook book;
  std::vector<std::string> told;
  book.SetOnAskChanged(
      [&](const AskedMessage& message) { told.push_back(message.thread_id + "/" + message.message_id); });
  book.NoteAsked(kFile, AskedMessage{.thread_id = "t1", .message_id = "m1"}, kNow);
  EXPECT_EQ(told, std::vector<std::string>{"t1/m1"}) << "asked: the card shows it";
  EXPECT_EQ(book.AskedAt(kFile), kNow);

  (void)book.Take(FileOffer{.message_id = "m1", .file = kFile, .result = FileOfferResult::Busy, .retry_after_s = 600},
                  kNow + 1);
  EXPECT_EQ(told, (std::vector<std::string>{"t1/m1", "t1/m1"})) << "refused: the card shows why";
  (void)book.Take(Placed("", "https://relay.invalid/f/1", kNow + kHour), kNow + 2);
  EXPECT_EQ(told.size(), 2u) << "a place is not told here: the fetch starts again, and that is told";

  const AskedFile other{.blob_id = "blob:not-asked"};
  (void)book.Take(FileOffer{.message_id = "m9", .file = other, .result = FileOfferResult::Gone}, kNow + 3);
  EXPECT_EQ(told.size(), 2u) << "no message of this device asked about it";
  EXPECT_EQ(book.AskedAt(other), 0);
  ASSERT_TRUE(book.LastRefusal(other)) << "kept, as before, for a card that reads it";
}

} // namespace
} // namespace pp::messaging
