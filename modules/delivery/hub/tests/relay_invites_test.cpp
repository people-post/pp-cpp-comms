// Invites to node relays (node_invite): one opening, a line in the 1:1 chat; the relay holds membership. The owner reads
// who joined and who was revoked from its relay's member list, on every device, and ends what ran out; the invitee
// joins (stale-safe), puts it off on this device, or drops the relay when the relay says it was revoked. Nothing else
// travels between the apps.

#include "delivery/hub/RelayInvites.h"
#include "delivery/hub/NodeRelaysWorkflow.h"

#include "core/crypto/CryptoUtil.h"
#include "core/crypto/MlDsa.h"
#include "core/crypto/TypedBlob.h"
#include "crypto/PeerId.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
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

/** One side: its account, its node relays' list, its invites, and what it opened (to whom). */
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
    ports.mark = [this](const std::string& account, const RelayId& relay_id, const std::string& invitee,
                        const relay_invite::IssuedSpan& issued, const relay_invite::LineState state) {
      marked.push_back(Marked{.account = account, .relay_id = relay_id, .invitee = invitee, .state = state});
      for (ThreadMessage& row : rows) {
        relay_invite::Mark(row, relay_id, invitee, issued, state);
      }
    };
    ports.revoke_at_relay = [this](const IssuedInvite& issued, bool delete_mail, const int64_t at_ms) -> Roe<void> {
      revoke_signed_at = at_ms;
      if (relay_down) {
        return Error("relay down");
      }
      revoked.push_back(issued.invitee_account_id + (delete_mail ? " +mail" : ""));
      return {};
    };
    ports.members = [this](const RelayId&, const NodeRelayLink&) -> Roe<NodeRelayMembers> {
      ++members_read;
      if (relay_down) {
        return Error("relay down");
      }
      NodeRelayMembers members{.checked_at = now};
      for (const auto& [account, member] : held) {
        members.members.push_back(member);
      }
      return members;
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

  /** The relay admitted `account` now (owner-members lists it). */
  void Holds(const std::string& account, const RelayMemberStanding standing = RelayMemberStanding::kMember) {
    held[account] = RelayOwnerMember{.account_id = account, .standing = standing, .registered_at = now};
  }

  struct Marked {
    std::string account;
    RelayId relay_id;
    std::string invitee;
    relay_invite::LineState state;
  };

  Account me;
  OurNodeRelaysStore store;
  std::vector<std::pair<std::string, ThreadMessage>> opened;
  std::vector<Marked> marked;
  /** The rows this side stored of what it took in (the mark port marks them). */
  std::vector<ThreadMessage> rows;
  std::vector<std::string> revoked;
  /** When the last revoke our relay was told of (or not) was signed. */
  int64_t revoke_signed_at = 0;
  std::vector<RelayId> dropped;
  std::vector<RelayId> joined;
  std::set<std::string> blocked;
  /** Who our relay holds (owner-members), by account. */
  std::map<std::string, RelayOwnerMember> held;
  int members_read = 0;
  std::optional<bool> admitted = true;
  int asked = 0;
  bool relay_down = false;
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

  /** Delivers what `from` opened since last time to each side in `to` of the account it went to; each keeps the rows. */
  void Deliver(Side& from, const std::vector<std::pair<RelayInvites*, Side*>>& to) {
    for (auto& [account, opened] : std::exchange(from.opened, {})) {
      for (auto& [invites, side] : to) {
        if (account != side->me.id) {
          continue;
        }
        ThreadMessage message = opened;
        auto opening = relay_invite::Parse(message);
        ASSERT_TRUE(opening && *opening);
        ASSERT_TRUE(invites->OnOpening(**opening, from.me.id, message)) << "taken";
        side->rows.push_back(message);
      }
    }
  }
  void Deliver(Side& from, RelayInvites& to_invites, Side& to) { Deliver(from, {{&to_invites, &to}}); }

  /** Ann's invite to Bob, issued and ending when it says. */
  ThreadMessage AnnsOpening(const int64_t issued_at, const int64_t expires_at) const {
    auto invite = SignRelayInvite(RelayInvite{.relay_id = IdOf(0x21),
                                              .provider = ann_.me.id,
                                              .invitee_account_id = bob_.me.id,
                                              .issued_at = issued_at,
                                              .expires_at = expires_at},
                                  ann_.me.Signer());
    EXPECT_TRUE(invite);
    auto opening =
        relay_invite::BuildOpening(*invite, NodeRelayLink{.peer_id = "QmAnnsRelay",
                                                          .relay_id = IdOf(0x21),
                                                          .addrs = {"/ip4/10.0.0.2/udp/443/adp/2/p2p/QmAnnsRelay"}});
    EXPECT_TRUE(opening);
    return *opening;
  }

  /** Bob added Ann's relay (NodeRelaysWorkflow's part). */
  void BobAdds(const std::optional<int64_t> joined_by = std::nullopt) {
    OurNodeRelaysList list = bob_.store.List();
    list.relays.push_back(
        OurNodeRelay{.relay_id = IdOf(0x21), .peer_id = "QmAnnsRelay", .owner = ann_.me.id, .joined_by = joined_by});
    ASSERT_TRUE(bob_.store.Replace(list));
  }
  void BobRemoves() {
    OurNodeRelaysList list = bob_.store.List();
    list.relays.clear();
    ASSERT_TRUE(bob_.store.Replace(list));
  }

  fs::path dir_ = fs::temp_directory_path() / ("relay_invites_" + std::to_string(std::random_device{}()));
  std::map<std::string, Account> known_;
  Side ann_{Account::Of(0x41), (dir_ / "ann").string()};
  Side bob_{Account::Of(0x42), (dir_ / "bob").string()};
};

using relay_invite::LineState;

/** The relay took `side`'s registration, which went with the invite it holds. */
void Registers(Side& side) {
  side.store.NoteJoinedBy(IdOf(0x21), side.store.List().InviteTo(IdOf(0x21))->invite.issued_at);
}

/** The relay, asked now, says to `side` that its membership was revoked. */
void HearRevoked(RelayInvites& invites, const Side& side) {
  invites.Revoked(IdOf(0x21), side.store.List().RevokedThrough(IdOf(0x21)));
}

TEST_F(RelayInvitesTest, TheOpeningIsALineAndTheOwnerReadsJoinedFromItsRelay) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ASSERT_EQ(ann_.opened.size(), 1u) << "the opening: a line in the chat";
  const ThreadMessage& opening = ann_.opened[0].second;
  EXPECT_EQ(opening.text, "Node invitation. Update the app to see it.") << "what an older app shows";
  ASSERT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u);
  EXPECT_FALSE(ann.IssuedTo(IdOf(0x21))[0].joined) << "waiting";
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21))[0].expires_at, kNow + kMaxRelayInviteLifetimeMs);

  Deliver(ann_, bob, bob_);
  const auto pending = bob.Pending();
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending[0].invite.provider, ann_.me.id);
  EXPECT_EQ(pending[0].link.peer_id, "QmAnnsRelay") << "where the relay is, with the invite";
  ASSERT_EQ(bob_.rows[0].chat_actions.size(), 2u) << "Join / Not now on the invitee's line";
  EXPECT_NE(bob_.rows[0].chat_actions[0].payload->find(relay_invite::kJoinActionType), std::string::npos);

  ann.Check();
  EXPECT_EQ(ann_.members_read, 1) << "the relay asked";
  EXPECT_TRUE(ann_.marked.empty()) << "not registered yet: still waiting";

  ASSERT_TRUE(bob.Join(IdOf(0x21)));
  EXPECT_EQ(bob_.joined, std::vector<RelayId>{IdOf(0x21)});
  ASSERT_EQ(bob_.marked.size(), 1u);
  EXPECT_EQ(bob_.marked[0].state, LineState::Joined) << "Bob's line reads joined";
  EXPECT_TRUE(bob_.rows[0].chat_actions.empty()) << "joined: no actions";
  EXPECT_TRUE(bob_.opened.empty()) << "nothing sent to the owner";

  ann_.Holds(bob_.me.id); // the relay registered Bob
  ann.Check();
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21))[0].joined);
  ASSERT_EQ(ann_.marked.size(), 1u);
  EXPECT_EQ(ann_.marked[0].account, bob_.me.id) << "in its chat with the invitee";
  EXPECT_EQ(ann_.marked[0].state, LineState::Joined) << "Ann's line reads joined";
  ann.Check();
  EXPECT_EQ(ann_.members_read, 3) << "read again: a revoke shows there";
  EXPECT_EQ(ann_.marked.size(), 1u) << "nothing new";
  ann_.now += kMaxRelayInviteLifetimeMs;
  ann.Check();
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u) << "joined: the relay holds the membership, not the invite";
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
  auto opening = relay_invite::Parse(message);
  ASSERT_TRUE(opening && *opening);
  const Account mallory = Account::Of(0x43);
  known_[mallory.id] = mallory;
  EXPECT_FALSE(bob.OnOpening(**opening, mallory.id, message))
      << "an invite another account forwards is not its to give";
  EXPECT_FALSE(ann.OnOpening(**opening, ann_.me.id, message)) << "our own opening: not ours to take";
  EXPECT_TRUE(bob.Pending().empty());
  known_.erase(ann_.me.id);
  EXPECT_FALSE(bob.OnOpening(**opening, ann_.me.id, message)) << "its owner's key not known: not checked, not kept";
}

TEST_F(RelayInvitesTest, AnInviteThatRanOutUnjoinedEndsAndWhoIsNoLongerAContactIsRevoked) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ann_.now += kMaxRelayInviteLifetimeMs;
  ann_.relay_down = true;
  ann.Check();
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21)).empty()) << "nobody waits with it";
  EXPECT_EQ(ann_.store.List().issued.size(), 1u) << "the relay not reached: kept until it says who joined";
  ann_.relay_down = false;
  ann.Check();
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21)).empty()) << "ran out unjoined";
  ASSERT_EQ(ann_.marked.size(), 2u) << "by the clock, then by what the relay holds";
  EXPECT_EQ(ann_.marked[0].state, LineState::Ended);
  EXPECT_EQ(ann_.marked[1].state, LineState::Ended);
  EXPECT_TRUE(ann_.revoked.empty()) << "the relay's own invite ran out: nothing to tell it";
  EXPECT_EQ(ann_.opened.size(), 1u) << "no renewal";

  ann_.now = kNow;
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ann_.Holds(bob_.me.id);
  ann.Check();
  ASSERT_TRUE(ann.IssuedTo(IdOf(0x21))[0].joined);
  ann_.blocked.insert(bob_.me.id);
  ann_.relay_down = true;
  ann.Check();
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u) << "the relay not told yet: kept, tried again";
  ann_.relay_down = false;
  ann.Check();
  EXPECT_EQ(ann_.revoked, std::vector<std::string>{bob_.me.id}) << "a joined member is revoked too";
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21)).empty());
  EXPECT_EQ(ann_.marked.back().state, LineState::Ended);
}

TEST_F(RelayInvitesTest, ARevokeTellsTheRelayWhichTellsTheInviteeAndItsRelayGoes) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  ASSERT_TRUE(bob.Join(IdOf(0x21)));
  BobAdds();

  ann_.relay_down = true;
  EXPECT_FALSE(ann.Revoke(bob_.me.id, true));
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u) << "until the relay knows, the invite is kept";
  ann_.relay_down = false;
  ASSERT_TRUE(ann.Revoke(bob_.me.id, true));
  EXPECT_EQ(ann_.revoked, std::vector<std::string>{bob_.me.id + " +mail"});
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21)).empty());
  ASSERT_EQ(ann_.marked.size(), 1u);
  EXPECT_EQ(ann_.marked[0].state, LineState::Ended) << "Ann's line reads ended";
  EXPECT_TRUE(ann_.opened.empty()) << "nothing sent to Bob: the relay says it";

  HearRevoked(bob, bob_); // the relay's answer: "membership": "revoked"
  EXPECT_EQ(bob_.dropped, std::vector<RelayId>{IdOf(0x21)}) << "the relay goes at once";
  EXPECT_TRUE(bob_.store.List().received.empty());
  EXPECT_EQ(bob_.marked.back().state, LineState::Ended);
  EXPECT_EQ(bob_.marked.back().account, ann_.me.id) << "in its chat with the owner";
  auto line = relay_invite::Parse(bob_.rows[0]);
  EXPECT_EQ((*line)->state, LineState::Ended);
  EXPECT_TRUE(bob_.rows[0].chat_actions.empty());

  // Said again: to the same effect (the list's relay went with drop_relay, NodeRelaysWorkflow's part).
  HearRevoked(bob, bob_);
  EXPECT_EQ(bob_.dropped.size(), 2u) << "asked again while still listed";
  EXPECT_EQ((*relay_invite::Parse(bob_.rows[0]))->state, LineState::Ended);

  // A relay we own never goes by it.
  HearRevoked(ann, ann_);
  EXPECT_TRUE(ann_.dropped.empty());
}

// An invite that ran out reads ended by the clock where its relay is not reached. Who joined with it is the relay's to
// say: until then it is kept, can be revoked, and its line reads joined when the relay says so.
TEST_F(RelayInvitesTest, ALineEndsByTheClockWhileItsRelayIsNotReachedAndTheRelayHasTheLastWord) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ann_.rows.push_back(ann_.opened.at(0).second);
  ann_.Holds(bob_.me.id);
  ann_.relay_down = true;
  ann_.now = kNow + kMaxRelayInviteLifetimeMs - 1;
  ann.Check();
  EXPECT_TRUE(ann_.marked.empty()) << "it can be joined with still";
  ann_.now += 1;
  ann.Check();
  EXPECT_EQ((*relay_invite::Parse(ann_.rows[0]))->state, LineState::Ended);
  EXPECT_FALSE(ann.Revoke(bob_.me.id, false)) << "the relay is asked: a member we did not hear of";
  EXPECT_EQ(ann_.store.List().issued.size(), 1u);

  ann_.relay_down = false;
  ann.Check();
  EXPECT_EQ((*relay_invite::Parse(ann_.rows[0]))->state, LineState::Joined) << "joined before it ran out";
  ASSERT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u);
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21))[0].joined);
  ann_.relay_down = true;
  ann.Check();
  EXPECT_EQ((*relay_invite::Parse(ann_.rows[0]))->state, LineState::Joined) << "a member's does not run out";
  ann_.relay_down = false;
  ASSERT_TRUE(ann.Revoke(bob_.me.id, false));
  EXPECT_EQ((*relay_invite::Parse(ann_.rows[0]))->state, LineState::Ended);
}

// A revoke is of the invites held when it was made: one that another device of ours sent while the relay was told stays,
// and is revoked by itself.
TEST_F(RelayInvitesTest, ARevokeEndsWhatItJudgedAndANewerInviteStays) {
  RelayInvites::Ports ports = ann_.Ports(&known_);
  std::function<void()> meanwhile = [] {};
  ports.revoke_at_relay = [&meanwhile, tell = ports.revoke_at_relay](const IssuedInvite& issued, bool mail,
                                                                     int64_t at_ms) {
    meanwhile();
    return tell(issued, mail, at_ms);
  };
  RelayInvites ann(ann_.store, std::move(ports));
  Side ann_phone(ann_.me, (dir_ / "ann_phone").string());
  ann_phone.now = kNow + 1;
  ASSERT_TRUE(ann_phone.store.Replace(ann_.store.List()));
  RelayInvites ann_other(ann_phone.store, ann_phone.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ann_.rows.push_back(ann_.opened.at(0).second);
  meanwhile = [&] {
    ASSERT_TRUE(ann_other.Invite(bob_.me.id, IdOf(0x21)));
    ann_.rows.push_back(ann_phone.opened.at(0).second);
    ann.OnOwnOpening(**relay_invite::Parse(ann_.rows[1]));
  };
  ASSERT_TRUE(ann.Revoke(bob_.me.id, false));
  ASSERT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u);
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21))[0].issued_at, kNow + 1);
  EXPECT_EQ((*relay_invite::Parse(ann_.rows[1]))->state, LineState::Waiting);

  meanwhile = [] {};
  ASSERT_TRUE(ann.Revoke(bob_.me.id, false));
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21)).empty());
  EXPECT_EQ((*relay_invite::Parse(ann_.rows[1]))->state, LineState::Ended);
}

// An invite given while the revoke before it is on its way is issued once the relay has answered, so that the relay takes
// it. One to somebody else does not wait.
TEST_F(RelayInvitesTest, AnInviteWaitsForTheRevokeBeforeItAndIsIssuedAfter) {
  for (const bool told : {true, false}) {
    SCOPED_TRACE(told);
    const int64_t invited_at = ++ann_.now;
    RelayInvites* invites = nullptr;
    std::future<Roe<void>> again;
    RelayInvites::Ports ports = ann_.Ports(&known_);
    ports.revoke_at_relay = [&](const IssuedInvite& issued, bool, int64_t) -> Roe<void> {
      again = std::async(std::launch::async,
                         [&, to = issued.invitee_account_id] { return invites->Invite(to, IdOf(0x21)); });
      EXPECT_EQ(again.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
      EXPECT_TRUE(invites->Invite("account:carol", IdOf(0x21))) << "another's is not held up";
      return told ? Roe<void>() : Roe<void>(Error("relay down"));
    };
    ports.now_ms = [invited_at] { return invited_at; };
    RelayInvites ann(ann_.store, std::move(ports));
    invites = &ann;
    ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
    (void)ann.Revoke(bob_.me.id, false);
    const Roe<void> invited = again.get();
    ASSERT_TRUE(invited) << invited.error().message;
    const auto held = ann.IssuedTo(IdOf(0x21));
    EXPECT_EQ(std::count_if(held.begin(), held.end(),
                            [this](const IssuedInvite& i) { return i.invitee_account_id == bob_.me.id; }),
              1)
        << "the new one";
  }
}

// A revoke the relay does not answer holds an invite up no longer than the stated wait: then it is refused, nothing is
// sent, and the next one goes once the revoke has ended.
TEST_F(RelayInvitesTest, AnInviteWaitsForARevokeNoLongerThanItsBound) {
  RelayInvites::Ports ports = ann_.Ports(&known_);
  std::promise<void> called;
  std::promise<void> answer;
  ports.revoke_at_relay = [&](const IssuedInvite&, bool, int64_t) -> Roe<void> {
    called.set_value();
    answer.get_future().wait();
    return {};
  };
  RelayInvites ann(ann_.store, std::move(ports), std::chrono::milliseconds(50));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  std::future<Roe<void>> revoke =
      std::async(std::launch::async, [&, to = bob_.me.id] { return ann.Revoke(to, false); });
  called.get_future().wait();
  const Roe<void> refused = ann.Invite(bob_.me.id, IdOf(0x21));
  EXPECT_EQ(ann_.opened.size(), 1u) << "nothing sent";
  answer.set_value();
  ASSERT_TRUE(revoke.get());
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().message, RelayInvites::kRevokeUnderWay);
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21)).empty());
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  EXPECT_EQ(ann_.opened.size(), 2u);
}

// A relay ends the invites up to the time a revoke is signed at, and an invitee keeps the newest: each word of ours to
// one account is signed later than the one before it, in one millisecond and with our clock set back between them.
TEST_F(RelayInvitesTest, EachWordToAnAccountIsSignedLaterThanTheOneBeforeIt) {
  for (const int64_t set_back : {int64_t{0}, int64_t{60 * 1000}}) {
    for (const bool told : {true, false}) {
      SCOPED_TRACE(std::to_string(set_back) + (told ? " told" : " not told"));
      RelayInvites ann(ann_.store, ann_.Ports(&known_));
      const auto invited_at = [&] {
        EXPECT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
        return ann.IssuedTo(IdOf(0x21)).at(0).issued_at;
      };
      ann_.now += kDayMs;
      const int64_t first = invited_at();
      EXPECT_EQ(first, ann_.now) << "our clock, where nothing was said before";
      ann_.now -= set_back;
      const int64_t second = invited_at();
      EXPECT_GT(second, first);
      ann_.relay_down = !told;
      EXPECT_EQ(bool(ann.Revoke(bob_.me.id, false)), told);
      EXPECT_GT(ann_.revoke_signed_at, second);
      ann_.now -= set_back;
      EXPECT_GT(invited_at(), ann_.revoke_signed_at);
      ann_.relay_down = false;
      ASSERT_TRUE(ann.Revoke(bob_.me.id, false));
    }
  }
}

// What an invite says of its time is its signer's: the least and the most a number holds are read, judged and ended as
// any other, at the invitee (in by another, in by this one, not in) and at the owner.
TEST_F(RelayInvitesTest, AnInviteIssuedAtTheLeastOrTheMostIsJudgedAsAnyOther) {
  constexpr int64_t kLeast = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMost = std::numeric_limits<int64_t>::max();
  const auto opening_at = [this](const int64_t issued_at) { return AnnsOpening(issued_at, kMost); };
  enum class In { No, NotNoted, ByIt, ByTheLeast, ByTheMost };
  for (const int64_t issued_at : {kLeast, kLeast + 1, int64_t{0}, kMost - 1, kMost}) {
    for (const In in : {In::No, In::NotNoted, In::ByIt, In::ByTheLeast, In::ByTheMost}) {
      SCOPED_TRACE(std::to_string(issued_at) + " " + std::to_string(static_cast<int>(in)));
      bob_.rows.clear();
      ASSERT_TRUE(bob_.store.Replace(OurNodeRelaysList{}));
      RelayInvites bob(bob_.store, bob_.Ports(&known_));
      for (const int64_t at : {issued_at, kNow}) { // the one judged, and a line of another
        ThreadMessage message = opening_at(at);
        relay_invite::TakeIn(message);
        bob_.rows.push_back(message);
      }
      ThreadMessage message = bob_.rows[0];
      ASSERT_TRUE(bob.OnOpening(**relay_invite::Parse(message), ann_.me.id, message));
      std::optional<int64_t> by;
      if (in != In::No) {
        by = in == In::ByIt ? issued_at : in == In::ByTheLeast ? kLeast : kMost;
        BobAdds(in == In::NotNoted ? std::nullopt : by);
      }
      bob_.admitted = false;
      EXPECT_EQ(bob.Join(IdOf(0x21)).error().message, RelayInvites::kInviteEnded);
      EXPECT_EQ(bob_.store.List().InviteTo(IdOf(0x21)), nullptr);
      // `joined_by` 0: no registration yet, so there is no line we are in by.
      const bool after_ours = in == In::No || in == In::NotNoted || *by == 0 || issued_at > *by;
      EXPECT_EQ((*relay_invite::Parse(bob_.rows[0]))->state, after_ours ? LineState::Ended : LineState::Waiting);
      const bool other_too = after_ours && in != In::NotNoted && kNow <= issued_at && (!by || *by == 0 || kNow > *by);
      EXPECT_EQ((*relay_invite::Parse(bob_.rows[1]))->state, other_too ? LineState::Ended : LineState::Waiting);
    }
    // Ours, from another device of ours: revoked and given again.
    RelayInvites ann(ann_.store, ann_.Ports(&known_));
    ann.OnOwnOpening(**relay_invite::Parse(opening_at(issued_at)));
    ASSERT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u);
    ann_.Holds(bob_.me.id, RelayMemberStanding::kNotKnown);
    ann.Check();
    ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
    EXPECT_EQ(ann.IssuedTo(IdOf(0x21)).at(0).issued_at, ann_.now) << "no relay takes a word so far from its clock";
    ann.OnOwnOpening(**relay_invite::Parse(opening_at(issued_at)));
    ASSERT_TRUE(ann.Revoke(bob_.me.id, false));
    EXPECT_TRUE(ann.IssuedTo(IdOf(0x21)).empty());
  }
}

constexpr int64_t kSkew = 5LL * 60 * 1000;

// Which invite is the newest is its owner's count, and a date further ahead of this device's clock than the skew holds
// the owner to nothing: the next invite takes its place, at the invitee and at the owner's other device.
TEST_F(RelayInvitesTest, AnInviteDatedAheadGivesWayToTheNextOne) {
  for (const int64_t ahead : {int64_t{0}, kSkew, kSkew + 1, std::numeric_limits<int64_t>::max() - kNow}) {
    SCOPED_TRACE(ahead);
    const int64_t first_at = kNow + ahead;
    ASSERT_TRUE(bob_.store.Replace(OurNodeRelaysList{}));
    RelayInvites bob(bob_.store, bob_.Ports(&known_));
    Side ann_phone(ann_.me, (dir_ / ("ann_phone_" + std::to_string(ahead))).string());
    RelayInvites ann_other(ann_phone.store, ann_phone.Ports(&known_));
    for (const int64_t issued_at : {first_at, kNow - 1, first_at}) {
      ThreadMessage message = AnnsOpening(issued_at, kNow + kSkew);
      const auto opening = relay_invite::Parse(message);
      ASSERT_TRUE(opening && *opening);
      ASSERT_TRUE(bob.OnOpening(**opening, ann_.me.id, message));
      ann_other.OnOwnOpening(**opening);
      if (issued_at == kNow - 1) {
        const int64_t kept = ahead <= kSkew ? first_at : issued_at;
        EXPECT_EQ(bob_.store.List().InviteTo(IdOf(0x21))->invite.issued_at, kept);
        EXPECT_EQ(ann_other.IssuedTo(IdOf(0x21)).at(0).issued_at, kept);
      }
    }
    EXPECT_EQ(bob_.store.List().InviteTo(IdOf(0x21))->invite.issued_at, first_at) << "the newer of the two";
  }
}

// An invite lasts 90 days at most: one that states a later end is held to that from when it came, and the skew between
// two clocks. It is kept with the invite, and the same opening again adds nothing to it.
TEST_F(RelayInvitesTest, AnInviteIsHeldNoLongerThanAnInviteLives) {
  constexpr int64_t kLast = kNow + kMaxRelayInviteLifetimeMs + kSkew;
  for (const int64_t stated : {kNow + 1, kLast, kLast + 1, std::numeric_limits<int64_t>::max()}) {
    SCOPED_TRACE(stated);
    const int64_t end = std::min(stated, kLast);
    bob_.now = kNow;
    ASSERT_TRUE(bob_.store.Replace(OurNodeRelaysList{}));
    ThreadMessage message = AnnsOpening(kNow, stated);
    const auto opening = relay_invite::Parse(message);
    ASSERT_TRUE(opening && *opening);
    {
      RelayInvites bob(bob_.store, bob_.Ports(&known_));
      ASSERT_TRUE(bob.OnOpening(**opening, ann_.me.id, message));
    }
    Side again(bob_.me, (dir_ / "bob").string()); // the app started again
    RelayInvites bob(again.store, again.Ports(&known_));
    again.now = end - 1;
    ASSERT_TRUE(bob.OnOpening(**opening, ann_.me.id, message));
    EXPECT_EQ(bob.Pending().size(), 1u);
    again.now = end;
    EXPECT_TRUE(bob.Pending().empty());
    EXPECT_EQ(bob.Join(IdOf(0x21)).error().message, RelayInvites::kInviteEnded);
    EXPECT_TRUE(again.joined.empty());

    Side ann_phone(ann_.me, (dir_ / ("ann_phone_" + std::to_string(stated))).string());
    RelayInvites ann_other(ann_phone.store, ann_phone.Ports(&known_));
    ann_other.OnOwnOpening(**opening);
    ann_phone.now = end - 1;
    EXPECT_EQ(ann_other.IssuedTo(IdOf(0x21)).size(), 1u);
    ann_phone.now = end;
    EXPECT_TRUE(ann_other.IssuedTo(IdOf(0x21)).empty());
  }
}

// One whose end has passed when it comes, by however much, is never open, at the invitee or at the owner's other device.
TEST_F(RelayInvitesTest, AnInviteOverWhenItComesIsNeverOpen) {
  for (const int64_t stated : {std::numeric_limits<int64_t>::min(), int64_t{-1}, int64_t{0}, int64_t{1}, kNow}) {
    SCOPED_TRACE(stated);
    ASSERT_TRUE(bob_.store.Replace(OurNodeRelaysList{}));
    RelayInvites bob(bob_.store, bob_.Ports(&known_));
    ThreadMessage message = AnnsOpening(kNow, stated);
    const auto opening = relay_invite::Parse(message);
    ASSERT_TRUE(opening && *opening);
    ASSERT_TRUE(bob.OnOpening(**opening, ann_.me.id, message));
    EXPECT_TRUE(bob.Pending().empty());
    EXPECT_EQ(bob.Join(IdOf(0x21)).error().message, RelayInvites::kInviteEnded);
    EXPECT_TRUE(bob_.joined.empty());

    Side ann_phone(ann_.me, (dir_ / ("ann_phone_" + std::to_string(stated))).string());
    RelayInvites ann_other(ann_phone.store, ann_phone.Ports(&known_));
    ann_other.OnOwnOpening(**opening);
    EXPECT_TRUE(ann_other.IssuedTo(IdOf(0x21)).empty());
  }
}

// Stale-safe (MESSAGE_CATEGORIES.md): the relay is told of a revoke; a device whose card still offers Join is refused at
// once by the relay, and its line says ended.
TEST_F(RelayInvitesTest, AJoinOnAStaleCardIsRefusedWithALineAndNeverHangs) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  ASSERT_TRUE(ann.Revoke(bob_.me.id, false));
  ASSERT_EQ(bob.Pending().size(), 1u) << "Bob's card still offers Join";

  bob_.admitted = false; // the relay: invite_required
  auto join = bob.Join(IdOf(0x21));
  ASSERT_FALSE(join);
  EXPECT_EQ(join.error().message, RelayInvites::kInviteEnded);
  EXPECT_EQ(bob_.asked, 1);
  EXPECT_TRUE(bob_.joined.empty()) << "nothing added";
  EXPECT_TRUE(bob.Pending().empty());
  ASSERT_EQ(bob_.marked.size(), 1u);
  EXPECT_EQ(bob_.marked[0].state, LineState::Ended);
  EXPECT_TRUE(bob_.rows[0].chat_actions.empty());

  // One that ran out is refused without asking the relay.
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  bob_.now += kMaxRelayInviteLifetimeMs + kDayMs;
  EXPECT_EQ(bob.Join(IdOf(0x21)).error().message, RelayInvites::kInviteEnded);
  EXPECT_EQ(bob_.asked, 1);
}

TEST_F(RelayInvitesTest, NotNowHidesItOnThisDeviceOnlyAndANewInviteAsksAgain) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Side bob_phone(bob_.me, (dir_ / "bob_phone").string());
  RelayInvites bob_other(bob_phone.store, bob_phone.Ports(&known_));
  Deliver(ann_, {{&bob, &bob_}, {&bob_other, &bob_phone}});

  ASSERT_TRUE(bob.NotNow(IdOf(0x21)));
  EXPECT_TRUE(bob.Pending().empty());
  EXPECT_EQ(bob_.store.List().received.size(), 1u) << "kept, put off";
  EXPECT_EQ(bob_.marked.at(0).state, LineState::NotNow);
  EXPECT_TRUE(bob_.rows[0].chat_actions.empty());
  EXPECT_TRUE(bob_.opened.empty()) << "nobody told";
  EXPECT_EQ(bob_other.Pending().size(), 1u) << "another device still offers it";

  ann_.now += kDayMs;
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  ASSERT_EQ(bob.Pending().size(), 1u) << "a new invite asks again";
  EXPECT_FALSE(bob.Pending()[0].not_now);
  EXPECT_EQ(bob_.rows[1].chat_actions.size(), 2u);
}

TEST_F(RelayInvitesTest, AnOlderOpeningAgainIsAppliedToTheSameEffect) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  const ThreadMessage first = ann_.opened[0].second;
  ann_.now += kDayMs;
  bob_.now = ann_.now;
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ASSERT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u) << "one invite per invitee: the new one";
  Deliver(ann_, bob, bob_);
  ThreadMessage older = first;
  auto opening = relay_invite::Parse(older);
  ASSERT_TRUE(bob.OnOpening(**opening, ann_.me.id, older));
  ASSERT_EQ(bob.Pending().size(), 1u);
  EXPECT_EQ(bob.Pending()[0].invite.issued_at, kNow + kDayMs) << "the newest kept";
}

// Every device of the owner reads the same line: one that did not send the invite keeps it from the sent copy it
// filed, and reads joined from the relay as the sender does. Nothing is synced.
TEST_F(RelayInvitesTest, AnotherDeviceOfTheOwnerKeepsTheInviteFromItsSentCopyAndReadsJoined) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  Side ann_phone(ann_.me, (dir_ / "ann_phone").string());
  RelayInvites ann_other(ann_phone.store, ann_phone.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ThreadMessage copy = ann_.opened.at(0).second; // the sent copy the phone files
  ann_phone.rows.push_back(copy);
  auto opening = relay_invite::Parse(copy);
  ASSERT_TRUE(opening && *opening);
  ann_other.OnOwnOpening(**opening);
  ann_other.OnOwnOpening(**opening);
  ASSERT_EQ(ann_other.IssuedTo(IdOf(0x21)).size(), 1u) << "kept once, from the row";
  EXPECT_EQ(ann_other.IssuedTo(IdOf(0x21))[0].link.peer_id, "QmAnnsRelay") << "where to read it, unlisted here";
  EXPECT_EQ(ann_other.IssuedTo(IdOf(0x21))[0], ann.IssuedTo(IdOf(0x21))[0]) << "the same record as the sender's";

  ann_phone.Holds(bob_.me.id);
  ann_other.Check();
  EXPECT_TRUE(ann_other.IssuedTo(IdOf(0x21))[0].joined);
  ASSERT_EQ(ann_phone.marked.size(), 1u);
  EXPECT_EQ(ann_phone.marked[0].state, LineState::Joined);
  EXPECT_EQ((*relay_invite::Parse(ann_phone.rows[0]))->state, LineState::Joined) << "its line reads joined";

  // One of another account, or one that ran out, is not ours to keep.
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  bob.OnOwnOpening(**opening);
  EXPECT_TRUE(bob.IssuedTo(IdOf(0x21)).empty());
  Side ann_tablet(ann_.me, (dir_ / "ann_tablet").string());
  ann_tablet.now = kNow + kMaxRelayInviteLifetimeMs;
  RelayInvites ann_late(ann_tablet.store, ann_tablet.Ports(&known_));
  ann_late.OnOwnOpening(**opening);
  EXPECT_TRUE(ann_late.IssuedTo(IdOf(0x21)).empty());
}

// A revoke made on one device of the owner shows on every other: the relay lists the account revoked, and the line
// there ends too. An invite issued since that registration waits for its own.
TEST_F(RelayInvitesTest, ARevokeAnotherDeviceMadeEndsTheLineHereAndAnInviteSinceWaits) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  Side ann_phone(ann_.me, (dir_ / "ann_phone").string());
  RelayInvites ann_other(ann_phone.store, ann_phone.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ThreadMessage copy = ann_.opened.at(0).second;
  ann_phone.rows.push_back(copy);
  ann_other.OnOwnOpening(**relay_invite::Parse(copy));
  ann_phone.now += 1;
  ann_phone.Holds(bob_.me.id); // Bob registered after the invite
  ann_other.Check();
  ASSERT_TRUE(ann_other.IssuedTo(IdOf(0x21))[0].joined);

  ASSERT_TRUE(ann.Revoke(bob_.me.id, false)); // on the laptop: the relay is told
  ann_phone.held[bob_.me.id].standing = RelayMemberStanding::kRevoked;
  ann_phone.held[bob_.me.id].revoked_why = RelayRevokedWhy::kRemoved;
  ann_other.Check();
  EXPECT_TRUE(ann_other.IssuedTo(IdOf(0x21)).empty()) << "ended on the phone too";
  EXPECT_EQ(ann_phone.marked.back().state, LineState::Ended);
  EXPECT_EQ((*relay_invite::Parse(ann_phone.rows[0]))->state, LineState::Ended) << "its line reads ended";

  // Invited again: the relay still lists the old registration revoked until Bob registers with the new invite.
  ann_.now = ann_phone.now + kDayMs;
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ann_.held = ann_phone.held;
  ann.Check();
  ASSERT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u) << "newer than the revoked registration: it waits";
  EXPECT_FALSE(ann.IssuedTo(IdOf(0x21))[0].joined);
  ann_.Holds(bob_.me.id);
  ann.Check();
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21))[0].joined) << "registered with it";
}

// The relay's member list is one call for all our invites there. The app looked (the relay's invites, the chat with the
// invitee): the relay is read then, at most once per few minutes; the 6-hour check reads every one.
TEST_F(RelayInvitesTest, ARelayIsReadOnceForAllItsInvitesAndWhenTheAppLooksAtMostOncePerFewMinutes) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  const Account carol = Account::Of(0x44);
  known_[carol.id] = carol;
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ASSERT_TRUE(ann.Invite(carol.id, IdOf(0x21)));
  ann_.Holds(carol.id);
  ann.Check();
  EXPECT_EQ(ann_.members_read, 1) << "one call for the relay, not one per invite";
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21))[1].joined);

  ann_.now += RelayInvites::kReadAgainMs;
  ann.Read(IdOf(0x21), std::nullopt);
  EXPECT_EQ(ann_.members_read, 2);
  ann.Read(std::nullopt, bob_.me.id);
  EXPECT_EQ(ann_.members_read, 2) << "read a moment ago";
  ann.Read(IdOf(0x22), std::nullopt);
  EXPECT_EQ(ann_.members_read, 2) << "another relay: none of ours there";
  ann.Check();
  EXPECT_EQ(ann_.members_read, 3) << "the check reads every relay";
  ann_.now += RelayInvites::kReadAgainMs;
  ann_.Holds(bob_.me.id);
  ann.Read(std::nullopt, bob_.me.id);
  EXPECT_EQ(ann_.members_read, 4);
  EXPECT_TRUE(ann.IssuedTo(IdOf(0x21))[0].joined);

  ann_.now += RelayInvites::kReadAgainMs;
  ann.Apply(IdOf(0x21), NodeRelayMembers{}); // the app read the list itself (NodeRelayAccess::OwnerMembers)
  ann.Read(IdOf(0x21), std::nullopt);
  EXPECT_EQ(ann_.members_read, 4) << "a list the app read counts as a read";
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 2u) << "a joined account no longer listed stays joined";
}

TEST(RelayInviteFactTest, TheOpeningRoundTripsAndItsMarksAreTheDevicesOwn) {
  const RelayInvite invite{.relay_id = IdOf(0x21),
                           .provider = "account:ann",
                           .invitee_account_id = "account:bob",
                           .issued_at = kNow,
                           .expires_at = kNow + kDayMs,
                           .signature = Base64Encode(ByteVector(3310, 1))};
  const NodeRelayLink link{.peer_id = "QmAnnsRelay", .relay_id = IdOf(0x21), .addrs = {}};
  ThreadMessage row = relay_invite::BuildOpening(invite, link).value();
  EXPECT_NE(row.payload_json.find(R"(\"owner\":{\"state\":\"issued\",\"version\":1})"), std::string::npos)
      << "v0.46.0's bytes: it reads an opening by the owner's field";
  auto parsed = relay_invite::Parse(row);
  ASSERT_TRUE(parsed && *parsed);
  EXPECT_EQ((*parsed)->invite, invite);
  EXPECT_EQ((*parsed)->link, link);
  EXPECT_FALSE((*parsed)->to_us);
  EXPECT_EQ((*parsed)->state, LineState::Waiting);
  EXPECT_FALSE(relay_invite::BuildOpening(invite, NodeRelayLink{.peer_id = "Qm", .relay_id = IdOf(0x22)}))
      << "another relay's link";

  relay_invite::TakeIn(row);
  EXPECT_EQ(row.chat_actions.size(), 2u);
  EXPECT_TRUE(relay_invite::Mark(row, IdOf(0x21), "account:bob", {.through = kNow}, LineState::NotNow));
  EXPECT_FALSE(relay_invite::Mark(row, IdOf(0x21), "account:bob", {.through = kNow}, LineState::NotNow))
      << "the same: nothing changes";
  EXPECT_FALSE(relay_invite::Mark(row, IdOf(0x22), "account:bob", {.through = kNow}, LineState::Ended))
      << "another relay";
  EXPECT_FALSE(relay_invite::Mark(row, IdOf(0x21), "account:bob", {.through = kNow - 1}, LineState::Ended))
      << "an older invite's end";
  EXPECT_TRUE(row.chat_actions.empty());
  auto marked = relay_invite::Parse(row);
  EXPECT_TRUE((*marked)->to_us);
  EXPECT_EQ((*marked)->state, LineState::NotNow);

  // An ended line stays ended, whatever becomes of a later invite.
  ThreadMessage over = row;
  EXPECT_TRUE(relay_invite::Mark(over, IdOf(0x21), "account:bob", {.through = kNow + 1}, LineState::Ended));
  EXPECT_FALSE(relay_invite::Mark(over, IdOf(0x21), "account:bob", {.through = kNow + 1}, LineState::Joined));
  EXPECT_FALSE(relay_invite::Mark(over, IdOf(0x21), "account:bob", {.through = kNow}, LineState::Joined));

  // But a line of ours that ended by the clock, when the relay says its own invite was joined with.
  ThreadMessage ours = relay_invite::BuildOpening(invite, link).value();
  EXPECT_TRUE(relay_invite::Mark(ours, IdOf(0x21), "account:bob", {.through = kNow}, LineState::Ended));
  EXPECT_FALSE(relay_invite::Mark(ours, IdOf(0x21), "account:bob", {.through = kNow + 1}, LineState::Joined))
      << "a later one was";
  EXPECT_FALSE(relay_invite::Mark(ours, IdOf(0x21), "account:bob", {.through = kNow}, LineState::NotNow));
  EXPECT_TRUE(relay_invite::Mark(ours, IdOf(0x21), "account:bob", {.through = kNow}, LineState::Joined));

  // A sender's marks are not taken in.
  ThreadMessage sent = row;
  relay_invite::TakeIn(sent);
  EXPECT_EQ((*relay_invite::Parse(sent))->state, LineState::Waiting);
  EXPECT_EQ(sent.chat_actions.size(), 2u);

  ThreadMessage chat;
  chat.content_type = ChatContentType::Text;
  EXPECT_FALSE(*relay_invite::Parse(chat)) << "not an invite";
}

// A relay's word that we were revoked speaks of the registration it holds. Removed and invited again, the account joins
// with the new invite, whatever the relay still says of the old registration, until the relay has taken it.
TEST_F(RelayInvitesTest, WhoWasRemovedAndInvitedAgainJoinsWithTheNewInvite) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  ASSERT_TRUE(bob.Join(IdOf(0x21)));
  BobAdds(0);
  HearRevoked(bob, bob_); // an earlier registration's: this one is not made yet
  EXPECT_TRUE(bob_.dropped.empty());
  ASSERT_NE(bob_.store.List().InviteTo(IdOf(0x21)), nullptr);
  Registers(bob_);
  ASSERT_TRUE(ann.Revoke(bob_.me.id, false));
  HearRevoked(bob, bob_);
  ASSERT_EQ(bob_.dropped.size(), 1u);
  BobRemoves();
  EXPECT_TRUE(bob.Pending().empty());

  ann_.now += kDayMs;
  bob_.now += kDayMs;
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  HearRevoked(bob, bob_); // its price was read: the relay holds the old registration still
  ASSERT_EQ(bob.Pending().size(), 1u) << "the new invite stands";
  ASSERT_TRUE(bob.Join(IdOf(0x21)));
  BobAdds(0);
  HearRevoked(bob, bob_); // the first poll comes before the registration
  EXPECT_EQ(bob_.dropped.size(), 1u) << "nothing goes";
  ASSERT_EQ(bob_.rows.size(), 2u);
  EXPECT_EQ((*relay_invite::Parse(bob_.rows[0]))->state, LineState::Ended);
  EXPECT_EQ((*relay_invite::Parse(bob_.rows[1]))->state, LineState::Joined);

  const std::optional<int64_t> asked_before = bob_.store.List().RevokedThrough(IdOf(0x21));
  Registers(bob_);
  bob.Revoked(IdOf(0x21), asked_before);
  bob.Revoked(IdOf(0x21), kNow); // asked while we were in by the invite before
  EXPECT_EQ(bob_.dropped.size(), 1u) << "asked before the relay took this registration: not of it";
  HearRevoked(bob, bob_); // and revoked again
  EXPECT_EQ(bob_.dropped.size(), 2u);
  EXPECT_EQ((*relay_invite::Parse(bob_.rows[1]))->state, LineState::Ended);
}

// The new invite came before the relay's word on the registration we use: the relay goes, the new invite stays. For a
// relay kept before the invite it is joined by was noted,
// every invite ends with it, and the next one stands.
TEST_F(RelayInvitesTest, AnInviteNewerThanTheOneWeAreInByStaysWhenTheRelayGoes) {
  for (const bool noted : {true, false}) {
    SCOPED_TRACE(noted);
    Side carol(Account::Of(noted ? 0x43 : 0x44), (dir_ / (noted ? "carol" : "dan")).string());
    known_[carol.me.id] = carol.me;
    RelayInvites ann(ann_.store, ann_.Ports(&known_));
    RelayInvites theirs(carol.store, carol.Ports(&known_));
    ASSERT_TRUE(ann.Invite(carol.me.id, IdOf(0x21)));
    Deliver(ann_, theirs, carol);
    OurNodeRelaysList list = carol.store.List();
    list.relays.push_back(OurNodeRelay{.relay_id = IdOf(0x21), .peer_id = "QmAnnsRelay", .owner = ann_.me.id});
    ASSERT_TRUE(carol.store.Replace(list));
    if (noted) {
      Registers(carol);
    }
    ann_.now += kDayMs;
    carol.now = ann_.now;
    ASSERT_TRUE(ann.Invite(carol.me.id, IdOf(0x21)));
    Deliver(ann_, theirs, carol);
    HearRevoked(theirs, carol);
    EXPECT_EQ(carol.dropped.size(), 1u) << "the relay goes";
    list = carol.store.List();
    list.relays.clear();
    ASSERT_TRUE(carol.store.Replace(list));
    EXPECT_EQ(theirs.Pending().size(), noted ? 1u : 0u);
    EXPECT_EQ((*relay_invite::Parse(carol.rows.at(0)))->state, LineState::Ended) << "the one we were in by";
    EXPECT_EQ((*relay_invite::Parse(carol.rows.at(1)))->state, noted ? LineState::Waiting : LineState::Ended);
    if (!noted) {
      ann_.now += kDayMs;
      carol.now = ann_.now;
      ASSERT_TRUE(ann.Invite(carol.me.id, IdOf(0x21)));
      Deliver(ann_, theirs, carol);
      HearRevoked(theirs, carol);
      EXPECT_EQ(theirs.Pending().size(), 1u);
    }
  }
}

// A Join on a newer invite that ran out, at a relay we are in by an earlier one: the newer one ended, we are still in.
TEST_F(RelayInvitesTest, AJoinOnANewerInviteThatRanOutLeavesTheLineWeAreInBy) {
  for (const bool noted : {true, false}) {
    SCOPED_TRACE(noted);
    Side carol(Account::Of(noted ? 0x43 : 0x44), (dir_ / (noted ? "carol" : "dan")).string());
    known_[carol.me.id] = carol.me;
    RelayInvites ann(ann_.store, ann_.Ports(&known_));
    RelayInvites theirs(carol.store, carol.Ports(&known_));
    ASSERT_TRUE(ann.Invite(carol.me.id, IdOf(0x21)));
    Deliver(ann_, theirs, carol);
    ASSERT_TRUE(theirs.Join(IdOf(0x21)));
    OurNodeRelaysList list = carol.store.List();
    list.relays.push_back(OurNodeRelay{.relay_id = IdOf(0x21), .peer_id = "QmAnnsRelay", .owner = ann_.me.id});
    ASSERT_TRUE(carol.store.Replace(list));
    if (noted) {
      Registers(carol);
    }
    for (int newer = 0; newer < 2; ++newer) {
      ann_.now += kDayMs;
      carol.now = ann_.now;
      ASSERT_TRUE(ann.Invite(carol.me.id, IdOf(0x21)));
      Deliver(ann_, theirs, carol);
    }
    carol.now += kMaxRelayInviteLifetimeMs;
    auto joined = theirs.Join(IdOf(0x21));
    ASSERT_FALSE(joined);
    EXPECT_EQ(joined.error().message, RelayInvites::kInviteEnded);
    EXPECT_EQ(carol.store.List().InviteTo(IdOf(0x21)), nullptr);
    EXPECT_TRUE(carol.dropped.empty());
    ASSERT_EQ(carol.rows.size(), 3u);
    EXPECT_EQ((*relay_invite::Parse(carol.rows[0]))->state, LineState::Joined) << "we are in by it";
    EXPECT_EQ((*relay_invite::Parse(carol.rows[1]))->state, noted ? LineState::Ended : LineState::Waiting);
    EXPECT_EQ((*relay_invite::Parse(carol.rows[2]))->state, LineState::Ended);
    HearRevoked(theirs, carol);
    EXPECT_EQ((*relay_invite::Parse(carol.rows[0]))->state, LineState::Ended);
  }
}

// The invite we are in by is past its time, and a Join on it is refused: a member stays one, and so does its line. Once
// the relay is not listed, or is another account's than the invite's, nothing of ours there stays.
TEST_F(RelayInvitesTest, AJoinOnTheInviteWeAreInByEndsItsLineOnlyWhenWeAreNotIn) {
  enum class Listed { Theirs, AnotherAccounts, NotRegistered, No };
  uint8_t seed = 0x50;
  for (const Listed listed : {Listed::Theirs, Listed::AnotherAccounts, Listed::NotRegistered, Listed::No}) {
    SCOPED_TRACE(static_cast<int>(listed));
    ++seed;
    Side side(Account::Of(seed), (dir_ / std::to_string(seed)).string());
    known_[side.me.id] = side.me;
    RelayInvites ann(ann_.store, ann_.Ports(&known_));
    RelayInvites theirs(side.store, side.Ports(&known_));
    ASSERT_TRUE(ann.Invite(side.me.id, IdOf(0x21)));
    Deliver(ann_, theirs, side);
    ASSERT_TRUE(theirs.Join(IdOf(0x21)));
    if (listed != Listed::No) {
      OurNodeRelaysList list = side.store.List();
      list.relays.push_back(OurNodeRelay{.relay_id = IdOf(0x21),
                                         .peer_id = "QmAnnsRelay",
                                         .owner = listed == Listed::AnotherAccounts ? "account:zoe" : ann_.me.id,
                                         .joined_by = 0});
      ASSERT_TRUE(side.store.Replace(list));
      if (listed != Listed::NotRegistered) {
        Registers(side);
      }
    }
    side.now = ann_.now + kMaxRelayInviteLifetimeMs;
    EXPECT_FALSE(theirs.Join(IdOf(0x21)));
    EXPECT_EQ((*relay_invite::Parse(side.rows.at(0)))->state,
              listed == Listed::Theirs ? LineState::Joined : LineState::Ended);
  }
}

// The line of the invite we are in by reads ended also when that invite is not held any more (an entry not read).
TEST_F(RelayInvitesTest, TheLineWeAreInByEndsWithNoInviteHeld) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  ASSERT_TRUE(bob.Join(IdOf(0x21)));
  BobAdds(0);
  Registers(bob_);
  OurNodeRelaysList list = bob_.store.List();
  list.received.clear();
  ASSERT_TRUE(bob_.store.Replace(list));
  ASSERT_EQ((*relay_invite::Parse(bob_.rows.at(0)))->state, LineState::Joined);

  HearRevoked(bob, bob_);
  EXPECT_EQ(bob_.dropped.size(), 1u);
  EXPECT_EQ((*relay_invite::Parse(bob_.rows.at(0)))->state, LineState::Ended);
}

// A list from before `joined_by`: the invite held as it is read is the one we are in by, and a newer one is not.
TEST_F(RelayInvitesTest, AListFromBeforeTheInviteWasNotedTakesTheOneHeld) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  {
    RelayInvites bob(bob_.store, bob_.Ports(&known_));
    ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
    Deliver(ann_, bob, bob_);
  }
  BobAdds();
  OurNodeRelaysList list = bob_.store.List();
  list.relays.push_back(OurNodeRelay{.relay_id = IdOf(0x22), .peer_id = "QmAnother", .owner = ann_.me.id});
  ASSERT_TRUE(bob_.store.Replace(list));
  const int64_t first = list.received.at(0).invite.issued_at;
  ASSERT_EQ(bob_.store.List().RevokedThrough(IdOf(0x21)), std::numeric_limits<int64_t>::max());

  bob_.store.Load(); // the app starts
  EXPECT_EQ(bob_.store.List().RevokedThrough(IdOf(0x21)), first);
  EXPECT_EQ(bob_.store.List().RevokedThrough(IdOf(0x22)), std::numeric_limits<int64_t>::max()) << "none held";
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  ann_.now += kDayMs;
  bob_.now = ann_.now;
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  bob_.store.Load(); // and again
  EXPECT_EQ(bob_.store.List().RevokedThrough(IdOf(0x21)), first) << "the newer one is no part of it";
  HearRevoked(bob, bob_);
  BobRemoves();
  EXPECT_EQ(bob.Pending().size(), 1u);
}

// Two words of the same removal (a poll's, a status's) drop the relay once: the second waits for the first, and when it
// returns the relay is gone, so that a Join may add it again.
TEST_F(RelayInvitesTest, TheSameWordFromTwoThreadsDropsTheRelayOnce) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites::Ports ports = bob_.Ports(&known_);
  RelayInvites* invites = nullptr;
  std::future<bool> second;
  int drops = 0;
  ports.drop_relay = [&](const RelayId&) {
    if (++drops == 1) {
      second = std::async(std::launch::async, [&] {
        invites->Revoked(IdOf(0x21), kNow);
        return bob_.store.List().relays.empty();
      });
      EXPECT_EQ(second.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    }
    BobRemoves();
  };
  RelayInvites bob(bob_.store, std::move(ports));
  invites = &bob;
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  BobAdds(kNow);
  bob.Revoked(IdOf(0x21), kNow);
  EXPECT_TRUE(second.get());
  EXPECT_EQ(drops, 1);
}

// What a Join asked about is the invite it held: a newer one that came meanwhile is not ended with it.
TEST_F(RelayInvitesTest, ANewerInviteThatComesWhileAJoinAsksStays) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites::Ports ports = bob_.Ports(&known_);
  std::function<void()> meanwhile;
  ports.still_admitted = [&meanwhile](const RelayId&) -> Roe<bool> {
    meanwhile();
    return false;
  };
  RelayInvites bob(bob_.store, std::move(ports));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  Deliver(ann_, bob, bob_);
  meanwhile = [&] {
    ann_.now += 1;
    ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
    Deliver(ann_, bob, bob_);
  };
  const auto joined = bob.Join(IdOf(0x21));
  ASSERT_FALSE(joined);
  EXPECT_EQ(joined.error().message, RelayInvites::kInviteEnded);
  EXPECT_EQ(bob.Pending().size(), 1u);
  ASSERT_EQ(bob_.rows.size(), 2u);
  EXPECT_EQ((*relay_invite::Parse(bob_.rows[1]))->state, LineState::Waiting);
  EXPECT_FALSE(bob_.rows[1].chat_actions.empty()) << "it still offers Join";
}

// The opening is the chat's line on the stream; a later state an app of v0.46.0 sends is taken and dropped; a Local line
// from a peer is refused.
TEST(RelayInviteFactTest, OnlyTheOpeningIsReadAndALaterStateOfAnOlderAppIsDropped) {
  int openings = 0;
  SystemControlFamily family = relay_invite::MakeFamily(
      [&openings](const relay_invite::Opening&, const std::string&, ThreadMessage&) -> Roe<void> {
        ++openings;
        return {};
      });
  EXPECT_FALSE(family.on_lane) << "nothing on the lane";
  const RelayInvite invite{.relay_id = IdOf(0x21),
                           .provider = "account:ann",
                           .invitee_account_id = "account:bob",
                           .issued_at = kNow,
                           .expires_at = kNow + kDayMs,
                           .signature = Base64Encode(ByteVector(3310, 1))};
  const NodeRelayLink link{.peer_id = "QmAnnsRelay", .relay_id = IdOf(0x21), .addrs = {}};
  ThreadMessage opening = relay_invite::BuildOpening(invite, link).value();
  EXPECT_TRUE(family.owns(opening));
  ASSERT_TRUE(family.apply(opening, SystemControlContext{.sender_identity = "account:ann"}));
  EXPECT_EQ(openings, 1);

  ThreadMessage later;
  later.content_type = ChatContentType::System;
  later.payload_json = R"({"control_type":"node_invite","detail":"{\"relay_id\":\")" + IdOf(0x21).ToString() +
                       R"(\",\"invitee\":\"account:bob\",\"owner\":{\"state\":\"revoked\",\"version\":2}}"})";
  EXPECT_TRUE(family.owns(later));
  EXPECT_FALSE(*relay_invite::Parse(later)) << "no invite: not an opening";
  EXPECT_TRUE(family.apply(later, SystemControlContext{.sender_identity = "account:ann"})) << "taken, dropped";
  EXPECT_EQ(openings, 1);

  ThreadMessage local;
  local.content_type = ChatContentType::System;
  local.payload_json = R"({"control_type":"relay_pay_seen","detail":"{\"relay_id\":\")" + IdOf(0x21).ToString() +
                       R"(\",\"owner\":\"account:ann\",\"until\":1}"})";
  EXPECT_TRUE(family.owns(local));
  EXPECT_FALSE(family.apply(local, SystemControlContext{.sender_identity = "account:ann"})) << "never sent";
}

/** The node list's own workflow over `side`'s store, as `side`'s main device. */
NodeRelaysWorkflow::Ports ListPorts(const Side& side) {
  NodeRelaysWorkflow::Ports ports;
  ports.main_device = [] { return true; };
  ports.account_id = [id = side.me.id] { return id; };
  return ports;
}

// The list has two writers, its invites and its relays. What one changes while the other is at work stays: the relay
// that goes is gone and the invite that came is held, whichever began first.
TEST_F(RelayInvitesTest, AnInviteThatComesWhileARelayGoesStaysAndTheRelayIsGone) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  RelayInvites bob(bob_.store, bob_.Ports(&known_));
  const RelayId old_relay = IdOf(0x31);
  ASSERT_TRUE(bob_.store.Replace(OurNodeRelaysList{
      .relays = {OurNodeRelay{.relay_id = old_relay, .peer_id = "QmBobsRelay", .owner = bob_.me.id}}}));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));

  NodeRelaysWorkflow::Ports ports = ListPorts(bob_);
  ports.leave = [&](const OurNodeRelay&) { Deliver(ann_, bob, bob_); }; // the relay is being left: an invite comes
  NodeRelaysWorkflow list(bob_.store, std::move(ports));
  ASSERT_TRUE(list.Remove(old_relay));
  EXPECT_TRUE(bob_.store.List().relays.empty());
  ASSERT_EQ(bob.Pending().size(), 1u);
  EXPECT_EQ(bob.Pending()[0].invite.relay_id, IdOf(0x21));
}

// An invite is kept before its line goes out, so a relay removed meanwhile takes it along as it takes its others.
TEST_F(RelayInvitesTest, ARelayThatGoesWhileItsInviteIsSentTakesTheInviteAlong) {
  RelayInvites::Ports ports = ann_.Ports(&known_);
  NodeRelaysWorkflow list(ann_.store, ListPorts(ann_));
  ports.open = [&](const std::string& /*account*/, const ThreadMessage& /*message*/) -> Roe<void> {
    return list.Remove(IdOf(0x21));
  };
  RelayInvites ann(ann_.store, std::move(ports));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21))) << "its line went out";
  EXPECT_TRUE(ann_.store.List().relays.empty()) << "the invite's own write does not bring it back";
  EXPECT_TRUE(ann_.store.List().issued.empty());
  ann.Check();
  EXPECT_EQ(ann_.members_read, 0) << "a relay we removed is asked nothing";
}

// The same with a removal the services do not follow: the relay is back, and the invite sent meanwhile with it.
TEST_F(RelayInvitesTest, AnInviteSentWhileARemovalIsUndoneIsKept) {
  NodeRelaysWorkflow::Ports list_ports = ListPorts(ann_);
  list_ports.apply = []() -> Roe<void> { return Error("the services did not follow"); };
  NodeRelaysWorkflow list(ann_.store, std::move(list_ports));
  RelayInvites::Ports ports = ann_.Ports(&known_);
  ports.open = [&](const std::string& /*account*/, const ThreadMessage& /*message*/) -> Roe<void> {
    EXPECT_FALSE(list.Remove(IdOf(0x21)));
    return {};
  };
  RelayInvites ann(ann_.store, std::move(ports));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  EXPECT_NE(ann_.store.List().Find(IdOf(0x21)), nullptr);
  EXPECT_EQ(ann.IssuedTo(IdOf(0x21)).size(), 1u);
}

// The relay goes, or is another account's, before the invite is kept: nothing is sent and nothing is kept.
TEST_F(RelayInvitesTest, AnInviteToARelayNoLongerOursIsNotSent) {
  NodeRelaysWorkflow list(ann_.store, ListPorts(ann_));
  std::function<void()> meanwhile = [&] {
    ASSERT_TRUE(ann_.store.Update([](OurNodeRelaysList& now) -> Roe<bool> {
      now.relays[0].owner = "account:carol";
      return true;
    }));
  };
  RelayInvites::Ports ports = ann_.Ports(&known_);
  ports.sign = [&, sign = ports.sign](const ByteVector& bytes) {
    meanwhile();
    return sign(bytes);
  };
  RelayInvites ann(ann_.store, std::move(ports));
  EXPECT_EQ(ann.Invite(bob_.me.id, IdOf(0x21)).error().message, "relay_not_ours");
  ASSERT_TRUE(ann_.store.Update([&](OurNodeRelaysList& now) -> Roe<bool> {
    now.relays[0].owner = ann_.me.id;
    return true;
  }));
  meanwhile = [&] { ASSERT_TRUE(list.Remove(IdOf(0x21))); };
  EXPECT_EQ(ann.Invite(bob_.me.id, IdOf(0x21)).error().message, "relay_not_ours");
  EXPECT_TRUE(ann_.opened.empty());
  EXPECT_TRUE(ann_.store.List().issued.empty());
}

TEST_F(RelayInvitesTest, AnInviteThatCannotBeKeptIsNotSent) {
  fs::remove_all(dir_ / "ann");
  std::ofstream(dir_ / "ann") << "a file"; // where the folder was: nothing can be written there
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  EXPECT_FALSE(ann.Invite(bob_.me.id, IdOf(0x21)));
  EXPECT_TRUE(ann_.opened.empty());
  EXPECT_TRUE(ann_.store.List().issued.empty());
}

// An invite that is not sent leaves what was kept as it was: none, or the earlier one to them. And one that went with its
// relay does not come back.
TEST_F(RelayInvitesTest, AnInviteThatIsNotSentIsNotKept) {
  NodeRelaysWorkflow list(ann_.store, ListPorts(ann_));
  RelayInvites::Ports ports = ann_.Ports(&known_);
  std::function<Roe<void>()> sent = []() -> Roe<void> { return Error("no chat"); };
  ports.open = [&](const std::string& /*account*/, const ThreadMessage& /*message*/) { return sent(); };
  RelayInvites ann(ann_.store, std::move(ports));
  EXPECT_FALSE(ann.Invite(bob_.me.id, IdOf(0x21)));
  EXPECT_TRUE(ann_.store.List().issued.empty());

  sent = []() -> Roe<void> { return {}; };
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  const std::vector<IssuedInvite> earlier = ann_.store.List().issued;
  ann_.now += kDayMs;
  sent = []() -> Roe<void> { return Error("no chat"); };
  EXPECT_FALSE(ann.Invite(bob_.me.id, IdOf(0x21)));
  EXPECT_EQ(ann_.store.List().issued, earlier);

  sent = [&]() -> Roe<void> {
    EXPECT_TRUE(list.Remove(IdOf(0x21)));
    return Error("no chat");
  };
  EXPECT_FALSE(ann.Invite(bob_.me.id, IdOf(0x21)));
  EXPECT_TRUE(ann_.store.List().issued.empty()) << "it went with its relay";
}

// The services do not follow a removal: the relay and our invites to it come back as they were, in their place, and
// what came meanwhile stays.
TEST_F(RelayInvitesTest, AnUndoneRemovalTakesBackItsOwnChangeAlone) {
  RelayInvites ann(ann_.store, ann_.Ports(&known_));
  ASSERT_TRUE(ann.Invite(bob_.me.id, IdOf(0x21)));
  ASSERT_TRUE(ann_.store.Update([&](OurNodeRelaysList& list) -> Roe<bool> {
    list.relays.push_back(OurNodeRelay{.relay_id = IdOf(0x22), .peer_id = "QmSecond", .owner = ann_.me.id});
    list.relays.push_back(OurNodeRelay{.relay_id = IdOf(0x23), .peer_id = "QmThird", .owner = ann_.me.id});
    list.issued.push_back(IssuedInvite{.relay_id = IdOf(0x21), .invitee_account_id = "account:carol", .issued_at = 1});
    return true;
  }));
  const OurNodeRelaysList before = ann_.store.List();

  NodeRelaysWorkflow::Ports ports = ListPorts(ann_);
  ports.apply = [&]() -> Roe<void> {
    EXPECT_EQ(ann_.store.List().Find(IdOf(0x21)), nullptr) << "gone while the services follow";
    EXPECT_TRUE(ann.IssuedTo(IdOf(0x21)).empty()) << "its invites with it";
    (void)ann_.store.Update([&](OurNodeRelaysList& list) -> Roe<bool> {
      list.issued.push_back(
          IssuedInvite{.relay_id = IdOf(0x21), .invitee_account_id = "account:carol", .issued_at = 2});
      list.received.push_back(ReceivedInvite{.invite = RelayInvite{.relay_id = IdOf(0x44), .provider = "account:dan"}});
      return true;
    });
    return Error("the services did not follow");
  };
  NodeRelaysWorkflow list(ann_.store, std::move(ports));
  EXPECT_EQ(list.Remove(IdOf(0x21)).error().message, NodeRelaysWorkflow::kNotApplied);

  const OurNodeRelaysList after = ann_.store.List();
  EXPECT_EQ(after.relays, before.relays) << "the same relays in the same order";
  EXPECT_EQ(after.received.size(), 1u) << "what came meanwhile";
  ASSERT_EQ(after.issued.size(), 2u);
  for (const IssuedInvite& issued : after.issued) {
    if (issued.invitee_account_id == "account:carol") {
      EXPECT_EQ(issued.issued_at, 2) << "the newer one, once";
    } else {
      EXPECT_EQ(issued, before.issued[0]);
    }
  }
}

} // namespace
} // namespace pp::delivery
