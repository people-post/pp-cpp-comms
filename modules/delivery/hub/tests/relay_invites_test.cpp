// Invites to node relays, one state Fact (relay_invite): the owner's opening is a line in the 1:1 chat; the invitee
// keeps an invite its owner signed and joins or declines it; the later states (a renewal, a revoke, an answer) go on the
// lane; a Join of an invite the relay no longer takes is refused with a line.

#include "delivery/hub/RelayInvites.h"

#include "delivery/types/MessageKinds.h"

#include "core/crypto/CryptoUtil.h"
#include "core/crypto/MlDsa.h"
#include "core/crypto/TypedBlob.h"
#include "crypto/PeerId.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <filesystem>
#include <map>
#include <set>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

namespace fs = std::filesystem;

constexpr int64_t kNow = 1'800'000'000'000;
constexpr int64_t kDayMs = 24LL * 60 * 60 * 1000;

struct Account {
  MlDsaKeyPair keys;
  std::string id;
  std::string key_b64;

  static Account Of(const uint8_t seed) {
    Account a;
    a.keys = MlDsa::GenerateKeyPairFromSeed(ByteVector(pp::crypto::kMlDsa65SeedBytes, seed)).value();
    a.id = AccountIdFromMlDsaPublicKey(a.keys.public_key).value();
    a.key_b64 = Base64Encode(TypedSigningPublicKey(a.keys.public_key).value());
    return a;
  }
  ProviderBytesSigner Signer() const {
    return [secret = keys.secret_key](const ByteVector& bytes) -> Roe<std::string> {
      auto signature = MlDsa::Sign(secret, bytes);
      return signature ? Roe<std::string>(Base64Encode(*signature)) : Roe<std::string>(signature.error());
    };
  }
};

RelayId IdOf(const uint8_t fill) {
  return RelayId::FromRaw(ByteVector(kRelayIdBytes, fill)).value();
}

/** One side: its account, its node relays' list, its invites, and what it sent (to whom), by carrier. */
struct Side {
  Side(Account account, const std::string& dir) : me(std::move(account)), store(dir) { store.Load(); }

  RelayInvites::Ports Ports(std::map<std::string, Account>* known) {
    RelayInvites::Ports ports;
    ports.account_id = [this] { return me.id; };
    ports.sign = me.Signer();
    ports.account_key = [known](const std::string& account) -> std::optional<std::string> {
      const auto it = known->find(account);
      return it == known->end() ? std::nullopt : std::optional<std::string>(it->second.key_b64);
    };
    ports.open = [this](const std::string& to, const ThreadMessage& message) -> Roe<void> {
      opened.emplace_back(to, message);
      return {};
    };
    ports.send = [this](const std::string& to, const ThreadMessage& message, LaneHanded on_handed) -> Roe<void> {
      if (lane_refuses) {
        return Error("control lane: no session with the peer");
      }
      sent.emplace_back(to, message);
      if (hand_over) {
        on_handed(true); // the relay took it
      } else {
        waiting.push_back(std::move(on_handed)); // still on its way
      }
      return {};
    };
    ports.notify_own = [this](const ThreadMessage& message, LaneHanded on_handed) -> Roe<void> {
      own.push_back(message);
      if (hand_over) {
        on_handed(true);
      } else {
        waiting.push_back(std::move(on_handed));
      }
      return {};
    };
    ports.mark = [this](const std::string& account, const relay_invite::Fact& fact) {
      marked.emplace_back(account, fact);
    };
    ports.revoke_at_relay = [this](const OurNodeRelay& relay, const std::string& invitee,
                                   bool delete_mail) -> Roe<void> {
      if (relay_down) {
        return Error("relay down");
      }
      revoked.push_back(invitee + (delete_mail ? " +mail" : ""));
      return {};
    };
    ports.still_admitted = [this](const RelayId&) -> Roe<bool> {
      ++asked;
      if (!admitted) {
        return Error("relay unreachable");
      }
      return *admitted;
    };
    ports.join = [this](const RelayId& relay_id) -> Roe<void> {
      joined.push_back(relay_id);
      return {};
    };
    ports.invitable = [this](const std::string& account) { return !blocked.count(account); };
    ports.drop_relay = [this](const RelayId& relay_id) { dropped.push_back(relay_id); };
    ports.now_ms = [this] { return now; };
    return ports;
  }

  Account me;
  OurNodeRelaysStore store;
  std::vector<std::pair<std::string, ThreadMessage>> opened;
  std::vector<std::pair<std::string, ThreadMessage>> sent;
  /** What it sent our own other devices. */
  std::vector<ThreadMessage> own;
  std::vector<std::pair<std::string, relay_invite::Fact>> marked;
  /** The rows this side stored of what it took in. */
  std::vector<ThreadMessage> rows;
  std::vector<std::string> revoked;
  std::vector<RelayId> dropped;
  std::vector<RelayId> joined;
  std::set<std::string> blocked;
  std::optional<bool> admitted = true;
  int asked = 0;
  bool relay_down = false;
  bool lane_refuses = false;
  /** The relay takes each lane record at once; false: they wait in `waiting` (an app stopped drops them). */
  bool hand_over = true;
  std::vector<LaneHanded> waiting;
  int64_t now = kNow;
};

class RelayInvitesTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    fs::remove_all(dir_);
    known_[ann_.me.id] = ann_.me;
    known_[bob_.me.id] = bob_.me;
    // Ann owns a node relay.
    OurNodeRelaysList list;
    list.relays.push_back(OurNodeRelay{.relay_id = IdOf(0x21),
                                       .peer_id = "QmAnnsRelay",
                                       .addrs = {"/ip4/10.0.0.2/udp/443/adp/2/p2p/QmAnnsRelay"},
                                       .owner = ann_.me.id});
    ASSERT_TRUE(ann_.store.Replace(list));
  }
  void TearDown() override { fs::remove_all(dir_); }

  /**
   * Delivers what `from` opened and sent since last time to each device in `to` of the account it went to (what it sent
   * our own other devices: to those of its own account); each keeps the rows.
   */
  void Deliver(Side& from, const std::vector<std::pair<RelayInvites*, Side*>>& to) {
    auto opened = std::exchange(from.opened, {});
    auto sent = std::exchange(from.sent, {});
    for (const ThreadMessage& message : std::exchange(from.own, {})) {
      sent.emplace_back(from.me.id, message);
    }
    for (auto* carried : {&opened, &sent}) {
      for (auto& [account, carried_message] : *carried) {
        for (auto& [invites, side] : to) {
          if (account != side->me.id || side == &from) {
            continue;
          }
          ThreadMessage message = carried_message;
          auto fact = relay_invite::Parse(message);
          ASSERT_TRUE(fact && *fact);
          ASSERT_TRUE(invites->OnFact(**fact, from.me.id, message)) << "taken";
          side->rows.push_back(message);
        }
      }
    }
  }
  void Deliver(Side& from, RelayInvites& to_invites, Side& to) { Deliver(from, {{&to_invites, &to}}); }

  fs::path dir_ = fs::temp_directory_path() / ("relay_invites_" + std::to_string(std::random_device{}()));
  std::map<std::string, Account> known_;
  Side ann_{Account::Of(0x41), (dir_ / "ann").string()};
  Side bob_{Account::Of(0x42), (dir_ / "bob").string()};
};

TEST_F(RelayInvitesTest, TheOwnersInviteIsALineTheInviteeJoinsAndTheOwnerHearsOfIt) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ASSERT_EQ(ann_.opened.size(), 1u) << "the opening: a line in the chat";
  EXPECT_TRUE(ann_.sent.empty()) << "nothing on the lane";
  const ThreadMessage& opening = ann_.opened[0].second;
  EXPECT_EQ(opening.text, "Node invitation. Update the app to see it.") << "what an older app shows";
  ASSERT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u);
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21))[0].owner, (FactField{"issued", 1}));
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21))[0].expires_at, kNow + kMaxRelayInviteLifetimeMs);

  Deliver(ann_, bob, bob_);
  const auto pending = bob.Pending();
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].invite.provider, ann_.me.id);
  EXPECT_EQ(pending[0].link.peer_id, "QmAnnsRelay") << "where the relay is, with the invite";
  ASSERT_EQ(bob_.rows.size(), 1u);
  ASSERT_EQ(bob_.rows[0].chat_actions.size(), 2u) << "Join / Not now on the invitee's line";
  EXPECT_NE(bob_.rows[0].chat_actions[0].payload->find(relay_invite::kJoinActionType), std::string::npos);
  EXPECT_TRUE(bob_.sent.empty()) << "no ack: the line's delivery is the owner's receipt";

  ASSERT_TRUE(bob.Join(IdOf(0x21)));
  EXPECT_EQ(bob_.joined, std::vector<RelayId>{IdOf(0x21)});
  ASSERT_EQ(bob_.marked.size(), 1u) << "Bob's line reads joined";
  EXPECT_EQ(bob_.marked[0].second.answer, (FactField{"accepted", 1}));
  EXPECT_TRUE(relay_invite::Merge(bob_.rows[0], bob_.marked[0].second));
  EXPECT_TRUE(bob_.rows[0].chat_actions.empty()) << "answered: no actions";
  ASSERT_EQ(bob_.sent.size(), 1u) << "the answer, on the lane";
  Deliver(bob_, ann, ann_);
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21))[0].answer, (FactField{"accepted", 1}));
  ASSERT_EQ(ann_.marked.size(), 1u) << "Ann's line reads joined";
}

TEST_F(RelayInvitesTest, OnlyTheOwnerInvitesAndOnlyItsOwnInviteIsKept) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  EXPECT_EQ(bob.Invite(ann_.me.id, IdOf(0x21)).error().message, "relay_not_ours");
  ann_.blocked.insert(bob_.me.id);
  EXPECT_EQ(ann.Invite(bob_.me.id, IdOf(0x21)).error().message, "relay_invitee_not_a_contact");
  ann_.blocked.clear();

  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ThreadMessage message = ann_.opened.at(0).second;
  auto fact = relay_invite::Parse(message);
  ASSERT_TRUE(fact && *fact);
  const Account mallory = Account::Of(0x43);
  known_[mallory.id] = mallory;
  EXPECT_FALSE(bob.OnFact(**fact, mallory.id, message)) << "an invite another account forwards is not its to give";
  EXPECT_TRUE(bob.Pending().empty());
  known_.erase(ann_.me.id);
  EXPECT_FALSE(bob.OnFact(**fact, ann_.me.id, message)) << "its owner's key not known: not checked, not kept";
  // An answer only from the invitee.
  auto answer = relay_invite::Parse(relay_invite::BuildAnswer(IdOf(0x21), bob_.me.id, {"accepted", 1}).value());
  EXPECT_FALSE(ann.OnFact(**answer, mallory.id, message));
}

TEST_F(RelayInvitesTest, TheSweepRenewsOnTheLaneAndRevokesWhoIsNoLongerAContact) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);

  ann_.now += kDayMs;
  ann.Sweep();
  EXPECT_TRUE(ann_.sent.empty() && ann_.opened.empty()) << "no resend: the opening rides the stream, held as a message";

  const int64_t expires = ann.IssuedTo(IdOf(0x21))[0].expires_at;
  ann_.now = expires - kRelayInviteRenewBeforeMs + 1;
  bob_.now = ann_.now;
  ann_.lane_refuses = true; // the lane refuses it at once
  ann.Sweep();
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21))[0].expires_at, expires) << "not renewed while the lane refuses it";
  ann_.lane_refuses = false;
  ann.Sweep();
  ASSERT_EQ(ann_.sent.size(), 1u) << "less than 30 days left: renewed, on the lane";
  EXPECT_TRUE(ann_.opened.empty()) << "no second line";
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21))[0].owner, (FactField{"renewed", 2}));
  EXPECT_GT(ann.IssuedTo(IdOf(0x21))[0].expires_at, expires);
  Deliver(ann_, bob, bob_);
  ASSERT_EQ(bob.Pending().size(), 1u);
  EXPECT_EQ(bob.Pending()[0].owner, (FactField{"renewed", 2}));
  EXPECT_GT(bob.Pending()[0].invite.expires_at, expires);

  ann_.blocked.insert(bob_.me.id);
  ann_.relay_down = true;
  ann.Sweep();
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u) << "the relay not told yet: kept, tried again";
  ann_.relay_down = false;
  ann.Sweep();
  EXPECT_EQ(ann_.revoked, std::vector<std::string>{bob_.me.id}) << "the relay told first";
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21)).empty());
  ASSERT_EQ(ann_.sent.size(), 1u);
  auto end = relay_invite::Parse(ann_.sent[0].second);
  EXPECT_EQ((*end)->owner, (FactField{"revoked", 3}));
  Deliver(ann_, bob, bob_);
  EXPECT_TRUE(bob.Pending().empty());
}

TEST_F(RelayInvitesTest, AnEndFromTheOwnerDropsTheInviteAndTheRelayAddedFromIt) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  OurNodeRelaysList list = bob_.store.List(); // Bob added it (NodeRelaysWorkflow's part)
  list.relays.push_back(OurNodeRelay{.relay_id = IdOf(0x21), .peer_id = "QmAnnsRelay", .owner = ann_.me.id});
  ASSERT_TRUE(bob_.store.Replace(list));

  ASSERT_TRUE(ann.Revoke(bob_.me.id, true));
  EXPECT_EQ(ann_.revoked, std::vector<std::string>{bob_.me.id + " +mail"});
  ASSERT_EQ(ann_.marked.size(), 1u) << "Ann's line reads ended";
  Deliver(ann_, bob, bob_);
  EXPECT_TRUE(bob_.store.List().received.empty());
  EXPECT_EQ(bob_.dropped, std::vector<RelayId>{IdOf(0x21)});
  ASSERT_EQ(bob_.marked.size(), 1u);
  EXPECT_TRUE(relay_invite::Merge(bob_.rows[0], bob_.marked[0].second));
  EXPECT_TRUE(bob_.rows[0].chat_actions.empty()) << "ended: nothing to answer";
  // A copy of the end again: applied to the same effect.
  auto again = relay_invite::Parse(bob_.rows[1]);
  ASSERT_TRUE(bob.OnFact(**again, ann_.me.id, bob_.rows[1]));
  EXPECT_EQ(bob_.dropped.size(), 1u);
}

// Stale-safe (MESSAGE_CATEGORIES.md): a device that never got the end (it was away past the relay's window) joins
// from its card; the relay no longer takes the invite, so the Join is refused at once, and the line says ended.
TEST_F(RelayInvitesTest, AJoinOnAStaleCardIsRefusedWithALineAndNeverHangs) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  ann_.lane_refuses = true;
  ASSERT_TRUE(ann.Revoke(bob_.me.id, false)) << "the relay is told; Bob's devices are not";
  EXPECT_TRUE(ann_.sent.empty());
  ASSERT_EQ(bob.Pending().size(), 1u) << "Bob's card still offers Join";

  bob_.admitted = false; // the relay: invite_required
  auto join = bob.Join(IdOf(0x21));
  ASSERT_FALSE(join);
  EXPECT_EQ(join.error().message, RelayInvites::kInviteEnded);
  EXPECT_EQ(bob_.asked, 1);
  EXPECT_TRUE(bob_.joined.empty()) << "nothing added";
  EXPECT_TRUE(bob.Pending().empty());
  ASSERT_EQ(bob_.marked.size(), 1u);
  ThreadMessage& line = bob_.rows[0];
  EXPECT_TRUE(relay_invite::Merge(line, bob_.marked[0].second));
  EXPECT_TRUE(line.chat_actions.empty());
  auto fact = relay_invite::Parse(line);
  EXPECT_FALSE((*fact)->Live()) << "the line reads ended";
  EXPECT_TRUE(bob_.sent.empty()) << "the owner's field is never sent by the invitee";

  // One that ran out is refused without asking the relay.
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  bob_.now += kMaxRelayInviteLifetimeMs;
  EXPECT_EQ(bob.Join(IdOf(0x21)).error().message, RelayInvites::kInviteEnded);
  EXPECT_EQ(bob_.asked, 1);
}

TEST_F(RelayInvitesTest, ADeclinedInviteStaysAnsweredAndANewInviteAsksAgain) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  ASSERT_EQ(bob.Pending().size(), 1u);

  ASSERT_TRUE(bob.Decline(IdOf(0x21)));
  EXPECT_TRUE(bob.Pending().empty());
  EXPECT_EQ(bob_.store.List().received.size(), 1u) << "kept, answered";
  ASSERT_EQ(bob_.sent.size(), 1u) << "the owner is told";
  Deliver(bob_, ann, ann_);
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21))[0].answer, (FactField{"declined", 1}));

  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21))[0].owner, (FactField{"issued", 2}));
  Deliver(ann_, bob, bob_);
  EXPECT_EQ(bob.Pending().size(), 1u) << "a new invite asks again";
}

// The lane's "arrives" (MESSAGE_CATEGORIES.md, Fact rules): a later state is handed to the relay; one the app stopped
// before handing over is sent once at the next start, from the kept state; once handed over, a start sends nothing.
TEST_F(RelayInvitesTest, ALaterStateNotHandedOverIsSentOnceAtTheNextStart) {
  auto start = [this] {
    ann_.store.Load();
    bob_.store.Load();
    ann_.sent.clear();
    bob_.sent.clear();
    ann_.waiting.clear(); // the app stopped: what was on its way is gone
    bob_.waiting.clear();
  };
  {
    RelayInvites ann(ann_.store, ann_.Ports(&known_));
    RelayInvites bob(bob_.store, bob_.Ports(&known_));
    ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
    Deliver(ann_, bob, bob_);
    ann_.hand_over = false;
    ann_.now = ann.IssuedTo(IdOf(0x21))[0].expires_at - kRelayInviteRenewBeforeMs + 1;
    ann.Sweep();
    ASSERT_EQ(ann_.sent.size(), 1u) << "renewed, not handed over yet";
  }
  start();
  ann_.hand_over = true;
  {
    RelayInvites ann(ann_.store, ann_.Ports(&known_));
    RelayInvites bob(bob_.store, bob_.Ports(&known_));
    ann.Resume();
    ASSERT_EQ(ann_.sent.size(), 1u) << "the mark behind: sent once";
    const int64_t expires = ann.IssuedTo(IdOf(0x21))[0].expires_at;
    bob_.now = ann_.now;
    Deliver(ann_, bob, bob_);
    ASSERT_EQ(bob.Pending().size(), 1u);
    EXPECT_EQ(bob.Pending()[0].owner, (FactField{"renewed", 2}));
    EXPECT_EQ(bob.Pending()[0].invite.expires_at, expires) << "the kept invite, signed again";

    bob_.hand_over = false;
    ASSERT_TRUE(bob.Join(IdOf(0x21)));
    ASSERT_EQ(bob_.sent.size(), 1u) << "the answer, not handed over yet";
    ann_.hand_over = false;
    ASSERT_TRUE(ann.Revoke(bob_.me.id, false));
    ASSERT_EQ(ann_.sent.size(), 1u) << "the revoke, not handed over yet";
    EXPECT_TRUE(ann.IssuedTo(IdOf(0x21)).empty()) << "revoked: no longer listed";
  }
  start();
  ann_.hand_over = true;
  bob_.hand_over = true;
  {
    RelayInvites ann(ann_.store, ann_.Ports(&known_));
    RelayInvites bob(bob_.store, bob_.Ports(&known_));
    ann.Resume();
    bob.Resume();
    ASSERT_EQ(ann_.sent.size(), 1u);
    EXPECT_EQ((*relay_invite::Parse(ann_.sent[0].second))->owner, (FactField{"revoked", 3}));
    ASSERT_EQ(bob_.sent.size(), 1u);
    EXPECT_EQ((*relay_invite::Parse(bob_.sent[0].second))->answer, (FactField{"accepted", 1}));
    EXPECT_TRUE(ann_.store.List().relays[0].invites.empty()) << "the revoke handed over: nothing of it kept";
  }
  start();
  {
    RelayInvites ann(ann_.store, ann_.Ports(&known_));
    RelayInvites bob(bob_.store, bob_.Ports(&known_));
    ann.Resume();
    bob.Resume();
    EXPECT_TRUE(ann_.sent.empty() && bob_.sent.empty()) << "every mark current: nothing sent";
  }
}

// The later states' audience is both accounts' devices: an answer reaches the invitee's other device (it stops
// offering Join) and the owner's; an end reaches the owner's other device (its line reads ended).
TEST_F(RelayInvitesTest, AnAnswerAndAnEndReachTheOtherDevicesOfBothAccounts) {
  Side ann_phone(ann_.me, (dir_ / "ann_phone").string());
  Side bob_phone(bob_.me, (dir_ / "bob_phone").string());
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites ann_other(ann_phone.store, ann_phone.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  RelayInvites bob_other(bob_phone.store, bob_phone.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, {{&bob, &bob_}, {&bob_other, &bob_phone}});
  ASSERT_EQ(bob_other.Pending().size(), 1u) << "every device of Bob's offers Join";

  ASSERT_TRUE(bob.Join(IdOf(0x21)));
  ASSERT_EQ(bob_.own.size(), 1u) << "the answer to Bob's other devices too";
  Deliver(bob_, {{&ann, &ann_}, {&ann_other, &ann_phone}, {&bob_other, &bob_phone}});
  EXPECT_TRUE(bob_other.Pending().empty()) << "answered on another device: no Join offered here";
  ASSERT_EQ(bob_phone.marked.size(), 1u) << "its line reads joined";
  EXPECT_EQ(bob_phone.marked[0].second.answer, (FactField{"accepted", 1}));
  EXPECT_TRUE(relay_invite::Merge(bob_phone.rows[0], bob_phone.marked[0].second));
  EXPECT_TRUE(bob_phone.rows[0].chat_actions.empty());
  EXPECT_TRUE(bob_phone.sent.empty() && bob_phone.own.empty()) << "the device that answered hands it over";
  ASSERT_EQ(ann_phone.marked.size(), 1u) << "the owner's other device sees the answer";
  EXPECT_EQ(ann_phone.marked[0].second.answer, (FactField{"accepted", 1}));

  ASSERT_TRUE(ann.Revoke(bob_.me.id, false));
  ASSERT_EQ(ann_.own.size(), 1u) << "the end to Ann's other devices too";
  Deliver(ann_, {{&bob, &bob_}, {&bob_other, &bob_phone}, {&ann_other, &ann_phone}});
  ASSERT_EQ(ann_phone.marked.size(), 2u) << "the owner's other device sees the end";
  EXPECT_EQ(ann_phone.marked[1].second.owner, (FactField{"revoked", 2}));
  EXPECT_EQ(ann_phone.marked[1].first, bob_.me.id) << "in its chat with the invitee";
  EXPECT_TRUE(bob_other.Pending().empty());
  EXPECT_TRUE(bob_phone.store.List().received.empty()) << "the end dropped it on every device";
}

TEST(RelayInviteFactTest, ItsFieldsRoundTripAndMergeKeepsTheNewestOfEach) {
  const RelayInvite invite{.relay_id = IdOf(0x21),
                           .provider = "account:ann",
                           .invitee_account_id = "account:bob",
                           .issued_at = kNow,
                           .expires_at = kNow + kDayMs,
                           .signature = Base64Encode(ByteVector(3310, 1))};
  const NodeRelayLink link{.peer_id = "QmAnnsRelay", .relay_id = IdOf(0x21), .addrs = {}};
  ThreadMessage row = relay_invite::BuildOwner(invite, link, {"issued", 1}).value();
  auto parsed = relay_invite::Parse(row);
  ASSERT_TRUE(parsed && *parsed);
  EXPECT_EQ((*parsed)->invite, invite);
  EXPECT_EQ((*parsed)->link, link);
  EXPECT_TRUE((*parsed)->Opening());
  EXPECT_FALSE(relay_invite::BuildOwner(invite, NodeRelayLink{.peer_id = "Qm", .relay_id = IdOf(0x22)}, {"issued", 1}))
      << "another relay's link";
  EXPECT_FALSE(relay_invite::BuildOwnerEnd(IdOf(0x21), "account:bob", {"accepted", 1})) << "not the owner's word";

  relay_invite::TakeIn(row);
  EXPECT_EQ(row.chat_actions.size(), 2u);
  const auto answer =
      relay_invite::Parse(relay_invite::BuildAnswer(IdOf(0x21), "account:bob", {"declined", 1}).value());
  EXPECT_TRUE(relay_invite::Merge(row, **answer));
  EXPECT_FALSE(relay_invite::Merge(row, **answer)) << "the same again: nothing changes";
  const auto end = relay_invite::Parse(relay_invite::BuildOwnerEnd(IdOf(0x21), "account:bob", {"ended", 2}).value());
  EXPECT_TRUE(relay_invite::Merge(row, **end));
  const auto stale = relay_invite::Parse(relay_invite::BuildOwner(invite, link, {"renewed", 1}).value());
  EXPECT_FALSE(relay_invite::Merge(row, **stale)) << "an older owner's state: ignored";
  auto merged = relay_invite::Parse(row);
  EXPECT_EQ((*merged)->owner, (FactField{"ended", 2}));
  EXPECT_EQ((*merged)->answer, (FactField{"declined", 1}));
  EXPECT_TRUE((*merged)->to_us);
  EXPECT_TRUE(row.chat_actions.empty());
  const auto other = relay_invite::Parse(relay_invite::BuildOwnerEnd(IdOf(0x22), "account:bob", {"ended", 9}).value());
  EXPECT_FALSE(relay_invite::Merge(row, **other)) << "another subject";

  ThreadMessage chat;
  chat.content_type = ChatContentType::Text;
  EXPECT_FALSE(*relay_invite::Parse(chat)) << "not an invite";
}

// The opening is the chat's line on the stream; every later state rides the lane; a Local line from a peer is refused.
TEST(RelayInviteFactTest, TheOpeningRidesTheStreamAndLaterStatesTheLane) {
  SystemControlFamily family = relay_invite::MakeFamily({});
  const RelayInvite invite{.relay_id = IdOf(0x21),
                           .provider = "account:ann",
                           .invitee_account_id = "account:bob",
                           .issued_at = kNow,
                           .expires_at = kNow + kDayMs,
                           .signature = Base64Encode(ByteVector(3310, 1))};
  const NodeRelayLink link{.peer_id = "QmAnnsRelay", .relay_id = IdOf(0x21), .addrs = {}};
  ThreadMessage opening = relay_invite::BuildOwner(invite, link, {"issued", 1}).value();
  EXPECT_TRUE(family.owns(opening));
  EXPECT_FALSE(family.on_lane(opening));
  EXPECT_TRUE(family.on_lane(relay_invite::BuildOwner(invite, link, {"renewed", 2}).value()));
  EXPECT_TRUE(family.on_lane(relay_invite::BuildOwnerEnd(IdOf(0x21), "account:bob", {"revoked", 3}).value()));
  EXPECT_TRUE(family.on_lane(relay_invite::BuildAnswer(IdOf(0x21), "account:bob", {"accepted", 1}).value()));
  EXPECT_EQ(family.lane_max_age_ms, AcceptedAgeMsOf(*FindMessageKind(relay_invite::kControlType)))
      << "taken for its lifetime";
  EXPECT_TRUE(family.week_lane);

  ThreadMessage local;
  local.content_type = ChatContentType::System;
  local.payload_json = R"({"control_type":"relay_pay_seen","detail":"{\"relay_id\":\")" + IdOf(0x21).ToString() +
                       R"(\",\"owner\":\"account:ann\",\"until\":1}"})";
  EXPECT_TRUE(family.owns(local));
  EXPECT_FALSE(family.apply(local, SystemControlContext{.sender_identity = "account:ann"})) << "never sent";
}

} // namespace
} // namespace pp::delivery
