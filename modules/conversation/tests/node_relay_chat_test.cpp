// A node relay in the 1:1 chat: the invite's opening sent there, this device's marks on its line, and the invitee's
// Local pay lines — derived from what the relay answers, the same on every device of the account, with deterministic
// ids, written only when a read finds a fact the chat does not hold yet.

#include "conversation/NodeRelayChat.h"

#include "conversation/testing/InMemoryConversationStore.h"
#include "core/crypto/CryptoUtil.h"
#include "core/directory/DirectoryCodecs.h"
#include "delivery/RelayInviteFact.h"
#include "delivery/RelayPayLines.h"
#include "delivery/types/MessageKinds.h"
#include "delivery/types/NodeRelayLines.h"
#include "delivery/types/ThreadChannel.h"

#include <gtest/gtest.h>

#include <map>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

constexpr int64_t kNow = 1'800'000'000'000;
constexpr int64_t kDayMs = 24LL * 60 * 60 * 1000;

RelayId IdOf(const uint8_t fill) {
  return RelayId::FromRaw(ByteVector(kRelayIdBytes, fill)).value();
}

/** People's contact book, in memory: what the resolution reads (a contact's id and name). */
class FakeContactBook : public IContactBook {
public:
  Roe<std::vector<Contact>> List() const override {
    std::vector<Contact> all;
    for (const auto& [identity, contact] : by_identity_) {
      all.push_back(contact);
    }
    return all;
  }
  Roe<std::optional<Contact>> FindByIdentity(const std::string& identity_value,
                                             std::optional<core::ContactIdKind> /*kind*/) const override {
    const auto it = by_identity_.find(identity_value);
    return it == by_identity_.end() ? std::optional<Contact>() : std::optional<Contact>(it->second);
  }
  Roe<Contact> Upsert(const Contact& contact) override { return contact; }

  void Add(const std::string& identity, const std::string& id, const std::string& display_name,
           const std::string& server_nickname) {
    Contact contact;
    contact.id = id;
    contact.display_name = display_name;
    contact.server_nickname = server_nickname;
    by_identity_[identity] = contact;
  }

private:
  std::map<std::string, Contact> by_identity_;
};

/** One device of the invitee's account: its chat store, and what it sent. */
struct Device {
  explicit Device(const int64_t* now) {
    contacts.Add("account:ann", "c-ann", "Ann", "");
    chat = std::make_unique<NodeRelayChat>(
        store, contacts,
        NodeRelayChat::Ports{
            .send = [this](const std::string& thread_id, const std::string& text,
                           const SendRelayOptions& options) -> Roe<ThreadMessage> {
              sent.push_back(options);
              ThreadMessage row;
              row.id = "sent-" + std::to_string(sent.size());
              row.thread_id = thread_id;
              row.text = text;
              row.content_type = ChatContentType::System;
              row.payload_json = options.payload_json.value_or("");
              row.sender_contact_id = kLocalSelfContactId;
              EXPECT_TRUE(store.AppendMessage(row));
              return row;
            },
            .owner_of = [](const RelayId&) -> std::optional<std::string> { return std::string("account:ann"); },
            .changed = [this](const std::string&) { ++changes; },
            .now_ms = [now] { return *now; }});
  }

  std::vector<ThreadMessage> Lines() {
    std::vector<ThreadMessage> lines;
    auto threads = store.ListThreads();
    EXPECT_TRUE(threads);
    for (const Thread& thread : threads ? *threads : std::vector<Thread>{}) {
      auto rows = store.GetMessages(thread.id);
      EXPECT_TRUE(rows);
      for (const ThreadMessage& row : rows ? *rows : std::vector<ThreadMessage>{}) {
        if (relay_pay_line::IsPayLine(row)) {
          lines.push_back(row);
        }
      }
    }
    return lines;
  }

  InMemoryConversationStore store;
  FakeContactBook contacts;
  std::unique_ptr<NodeRelayChat> chat;
  std::vector<SendRelayOptions> sent;
  int changes = 0;
};

RelayPayQuote Pending() {
  RelayPayQuote quote;
  quote.state = RelayPayState::kPending;
  quote.reference = "ref-1";
  quote.network = "devnet";
  quote.amount = 300;
  quote.expires_at = kNow + kDayMs;
  return quote;
}

TEST(NodeRelayChatTest, APayReadWritesOnlyNewFactsAndTheCardMovesInPlace) {
  int64_t now = kNow;
  Device device(&now);
  device.chat->NotePayment(IdOf(0x21), Pending(), true);
  auto lines = device.Lines();
  ASSERT_EQ(lines.size(), 1u) << "the card";
  EXPECT_EQ(lines[0].id, LocalLineId(relay_pay_line::kCardControlType, IdOf(0x21).ToString() + "-ref-1"));
  EXPECT_EQ(lines[0].delivery, MessageDelivery::Local);
  EXPECT_FALSE(lines[0].relay_visible) << "never sent";
  ASSERT_EQ(lines[0].chat_actions.size(), 1u) << "Pay…";
  EXPECT_EQ(device.changes, 1);

  device.chat->NotePayment(IdOf(0x21), Pending(), true);
  EXPECT_EQ(device.Lines().size(), 1u);
  EXPECT_EQ(device.changes, 1) << "the same read again: nothing written";

  RelayPayQuote credited = Pending();
  credited.state = RelayPayState::kCredited;
  credited.received = 300;
  credited.paid_until = kNow + 5 * kDayMs;
  device.chat->NotePayment(IdOf(0x21), credited, false);
  lines = device.Lines();
  ASSERT_EQ(lines.size(), 3u) << "the card (in place), seen until, and the paid time ending (5 days left)";
  EXPECT_EQ(lines[0].id, LocalLineId(relay_pay_line::kCardControlType, IdOf(0x21).ToString() + "-ref-1"));
  EXPECT_TRUE(lines[0].chat_actions.empty()) << "paid: no Pay… on the card";
  const auto card = ReadNodeRelayLine(lines[0]);
  ASSERT_TRUE(card);
  EXPECT_EQ(card->kind, NodeRelayLineKind::PayCard);
  EXPECT_EQ(card->card_state, NodePayCardState::Credited);
  EXPECT_EQ(card->owner, "account:ann");
  EXPECT_EQ(card->amount, "300");
  EXPECT_EQ(card->network, "devnet");
  EXPECT_FALSE(card->payable);
  EXPECT_TRUE(lines[0].text.empty()) << "data, no words";
  EXPECT_EQ(ReadNodeRelayLine(lines[1])->kind, NodeRelayLineKind::PaySeen);
  EXPECT_EQ(ReadNodeRelayLine(lines[1])->until, credited.paid_until);
  EXPECT_EQ(ReadNodeRelayLine(lines[2])->kind, NodeRelayLineKind::PayEnding);
  EXPECT_EQ(ReadNodeRelayLine(lines[2])->until, credited.paid_until);
  EXPECT_EQ(lines[2].chat_actions.size(), 1u) << "Pay… on the ending line";

  RelayOffersAnswer offers;
  offers.end = RelayEndNotice{.provider = "account:ann", .relay_id = IdOf(0x21), .ends_at = kNow + 30 * kDayMs};
  device.chat->NoteOffers(IdOf(0x21), offers);
  device.chat->NoteOffers(IdOf(0x21), offers);
  ASSERT_EQ(device.Lines().size(), 4u) << "the node stops: once";
  const auto stops = ReadNodeRelayLine(device.Lines()[3]);
  ASSERT_TRUE(stops);
  EXPECT_EQ(stops->kind, NodeRelayLineKind::NodeStops);
  EXPECT_EQ(stops->ends_at, kNow + 30 * kDayMs);
  offers.end->ends_at = 0;
  device.chat->NoteOffers(IdOf(0x21), offers);
  EXPECT_EQ(device.Lines().size(), 4u) << "a withdrawn notice writes nothing";
}

// Local lines are derivable on every device: two devices of the account that read the same answers write the same
// lines, with the same ids, whatever order they read in.
TEST(NodeRelayChatTest, TwoDevicesThatReadTheSameAnswersWriteTheSameLines) {
  int64_t now = kNow;
  Device phone(&now);
  Device laptop(&now);
  RelayPayQuote credited = Pending();
  credited.state = RelayPayState::kCredited;
  credited.received = 300;
  credited.paid_until = kNow + 40 * kDayMs;
  phone.chat->NotePayment(IdOf(0x21), Pending(), true);
  phone.chat->NotePayment(IdOf(0x21), credited, false);
  laptop.chat->NotePayment(IdOf(0x21), credited, false); // it never saw the quote pending
  std::vector<std::string> phone_ids;
  std::vector<std::string> laptop_ids;
  for (const ThreadMessage& line : phone.Lines()) {
    phone_ids.push_back(line.id + "|" + line.payload_json);
  }
  for (const ThreadMessage& line : laptop.Lines()) {
    laptop_ids.push_back(line.id + "|" + line.payload_json);
  }
  EXPECT_EQ(phone_ids, laptop_ids);
}

// The paid time ending stores its end, not the days left: two devices that read a day apart write the same line, and
// the app counts the days from the end it reads (ReadNodeRelayLine).
TEST(NodeRelayChatTest, TheEndingLineStoresTheEndSoEveryDeviceStoresTheSameLine) {
  int64_t phone_now = kNow;
  int64_t laptop_now = kNow + kDayMs + kDayMs / 2;
  Device phone(&phone_now);
  Device laptop(&laptop_now);
  RelayPayQuote credited = Pending();
  credited.state = RelayPayState::kCredited;
  credited.received = 300;
  credited.paid_until = kNow + 5 * kDayMs;
  phone.chat->NotePayment(IdOf(0x21), credited, false);
  laptop.chat->NotePayment(IdOf(0x21), credited, false);
  auto ending_of = [](Device& device) -> std::optional<ThreadMessage> {
    for (const ThreadMessage& line : device.Lines()) {
      if (ReadNodeRelayLine(line)->kind == NodeRelayLineKind::PayEnding) {
        return line;
      }
    }
    return std::nullopt;
  };
  const auto on_phone = ending_of(phone);
  const auto on_laptop = ending_of(laptop);
  ASSERT_TRUE(on_phone && on_laptop);
  EXPECT_EQ(on_phone->id, on_laptop->id);
  EXPECT_EQ(on_phone->payload_json, on_laptop->payload_json) << "a day and a half apart: the same line";
  EXPECT_EQ(on_phone->payload_json.find("days"), std::string::npos) << "no day count stored";
  EXPECT_EQ(ReadNodeRelayLine(*on_phone)->until, credited.paid_until) << "the end, for the app to count the days from";
}

TEST(NodeRelayChatTest, TheOpeningIsNewsAndThisDevicesMarkSetsItsLine) {
  int64_t now = kNow;
  Device owner(&now);
  const RelayInvite invite{.relay_id = IdOf(0x21),
                           .provider = "account:own",
                           .invitee_account_id = "account:ann",
                           .issued_at = kNow,
                           .expires_at = kNow + kDayMs,
                           .signature = Base64Encode(ByteVector(3310, 1))};
  ThreadMessage opening =
      relay_invite::BuildOpening(invite, NodeRelayLink{.peer_id = "QmOwnRelay", .relay_id = IdOf(0x21), .addrs = {}})
          .value();
  EXPECT_EQ(opening.text, "Node invitation. Update the app to see it.");
  ASSERT_TRUE(owner.chat->Open("account:ann", opening));
  ASSERT_EQ(owner.sent.size(), 1u);
  EXPECT_TRUE(owner.sent[0].wake.value_or(false));
  EXPECT_TRUE(owner.sent[0].update_preview);
  EXPECT_EQ(owner.sent[0].content_type, ChatContentType::System);

  owner.chat->Mark("account:ann", IdOf(0x21), "account:ann", {.through = kNow}, relay_invite::LineState::Joined);
  EXPECT_EQ(owner.changes, 1);
  owner.chat->Mark("account:ann", IdOf(0x21), "account:ann", {.through = kNow}, relay_invite::LineState::Joined);
  EXPECT_EQ(owner.changes, 1) << "the same mark: nothing changes";
  auto threads = owner.store.ListThreads();
  ASSERT_TRUE(threads);
  ASSERT_EQ(threads->size(), 1u);
  auto row = owner.store.GetMessage((*threads)[0].id, "sent-1");
  ASSERT_TRUE(row && *row);
  auto line = relay_invite::Parse(**row);
  ASSERT_TRUE(line && *line);
  EXPECT_EQ((*line)->state, relay_invite::LineState::Joined);
  EXPECT_FALSE((*line)->to_us) << "the owner's line";
  const auto read = ReadNodeRelayLine(**row); // the app's read: data only
  ASSERT_TRUE(read);
  EXPECT_EQ(read->kind, NodeRelayLineKind::Invite);
  EXPECT_EQ(read->relay_id, IdOf(0x21));
  EXPECT_EQ(read->owner, "account:own");
  EXPECT_EQ(read->invitee, "account:ann");
  EXPECT_FALSE(read->to_us);
  EXPECT_EQ(read->invite_state, NodeInviteLineState::Joined);
  EXPECT_EQ(read->invite_expires_at, kNow + kDayMs);
}

} // namespace
} // namespace pp::conversation
