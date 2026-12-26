#pragma once

// Members' devices in a group: the real membership workflow and inbound step on each, stores and a relay in memory, and
// the messages between them carried by the test.

#include "conversation/hub/GroupAssets.h"
#include "conversation/hub/GroupInviteLinkWorkflow.h"
#include "conversation/hub/GroupMembershipWorkflow.h"
#include "conversation/hub/MembershipFollowUp.h"

#include "content/testing/InMemoryStoreRelay.h"
#include "conversation/GroupMembershipCodec.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/GroupTitle.h"
#include "conversation/InboundMembership.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/tests/GroupChangeTestKit.h"
#include "core/crypto/CryptoConstants.h"
#include "core/net/SwitchableDirectoryClient.h"
#include "core/net/testing/FakeRelaySigner.h"
#include "core/people/OwnCards.h"
#include "core/people/testing/InMemoryPeerCards.h"

#include "delivery/ChatPayloadCodec.h"
#include "common/Utilities.h"
#include "common/ValueJson.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <thread>
#include "conversation/types/Names.h"

namespace pp::conversation::flow_test {

using content::NodeRelayStore;
using content::testing::InMemoryStoreRelay;
inline constexpr char kGroup[] = "group:hikers";

inline const RelayId& TheRelay() {
  static const RelayId id = RelayId::FromRaw(ByteVector(kRelayIdBytes, 1)).value();
  return id;
}

inline std::vector<uint8_t> Png(const uint8_t n) {
  std::vector<uint8_t> file = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  file.resize(2000, n);
  return file;
}

/** The file a device shows; empty when it shows none. */
inline std::vector<uint8_t> FileOf(const GroupAssets& assets) {
  auto shown = assets.Picture(kGroup);
  return shown ? std::move(shown->file) : std::vector<uint8_t>{};
}

struct Sent {
  std::string from;
  std::string to;
  std::string payload_json;
  /** The sender's: a message is acted on only with its sender's card kept (InboundSender::Check), so it is by then. */
  AccountCard card;
};

/** What the workflow sends, for the test to carry. */
class Post final : public IGroupMembershipMessaging {
public:
  Post(std::deque<Sent>& mail, InMemoryConversationStore& threads, OwnCards& own, GroupCardLookup cards)
      : mail_(mail), threads_(threads), own_(own), cards_(std::move(cards)) {}

  Roe<ThreadMessage> SendUserMessage(const std::string& thread_id, const std::string&,
                                     const SendRelayOptions& options) override {
    auto thread = threads_.GetThread(thread_id);
    if (!thread || !*thread) {
      return Error("no thread");
    }
    if (refuses && refuses((*thread)->peer_identity_value)) {
      return Error("not queued");
    }
    // As the app's send does: what the message format has no room for goes nowhere.
    ThreadMessage message;
    message.content_type = ChatContentType::System;
    message.payload_json = options.payload_json.value_or("");
    const auto encoded = delivery::ChatPayloadCodec::EncodeToRow(message);
    if (!encoded) {
      return encoded.error();
    }
    // And a relay keeps no copy larger than this beside our card (relay_records_test.cpp).
    const size_t ours = DumpJson(AccountCardToJson(own_.Card(util::NowUnixMs()).value())).size();
    EXPECT_LE(encoded->size(), delivery::MaxCopyPlaintextBytes(0));
    card_ahead += encoded->size() > delivery::MaxCopyPlaintextBytes(ours) ? 1 : 0;
    mail_.push_back({.from = me,
                     .to = (*thread)->peer_identity_value,
                     .payload_json = options.payload_json.value_or(""),
                     .card = own_.Card(util::NowUnixMs()).value()});
    return ThreadMessage{};
  }
  Roe<void> SendControl(const std::string&, const ThreadMessage&, bool, bool) override { return {}; }
  void SendControlToMany(std::vector<ControlSend>, ControlSendsDone, WorkerLane) override {}
  Roe<void> NotifyOwnDevices(const ThreadMessage&) override { return {}; }
  OwnCards& OwnAccountCards() override { return own_; }
  GroupCardLookup GroupChangeCards() override { return cards_; }
  void SurfaceGroupDissolved(const std::string&) override {}

  std::string me;
  /** Whether a send to that account fails before it is queued. */
  std::function<bool(const std::string& to)> refuses;

  /** How many went that leave our card no room beside them (delivery's CardAhead). */
  int card_ahead = 0;

private:
  std::deque<Sent>& mail_;
  InMemoryConversationStore& threads_;
  OwnCards& own_;
  GroupCardLookup cards_;
};

class Party {
public:
  Party(const std::string& name, std::deque<Sent>& mail, std::shared_ptr<InMemoryStoreRelay> relay)
      : dir_(std::filesystem::temp_directory_path() / ("pp_picture_flow_" + name + "_" + util::GenerateUuid())),
        identity_((std::filesystem::create_directories(dir_), dir_.string()), name),
        contacts_(dir_.string()),
        relay_(std::move(relay)),
        post(mail, threads, own_, [this](const std::string& account) { return CardOf(account); }) {
    EXPECT_TRUE(identity_.SetDek(ByteVector(kDataEncryptionKeySize, 7)));
    EXPECT_TRUE(identity_.LoadOrCreate());
    EXPECT_TRUE(threads.ListThreads());
    id = own_.Card(util::NowUnixMs()).value().keys.account_id;
    post.me = id;
    inbound_.SetOnRosterMember([this](const GroupMembershipCodec::MemberJoinedEntry& entry) {
      if (!entry.card) {
        return;
      }
      const auto kept = keys_.AddCarriedCard(*entry.card, util::NowUnixMs(), "device", entry.member_identity);
      EXPECT_TRUE(kept) << kept.error().message;
    });
    relay_->Register(id);
    keys_local_.account_id = [this]() -> Roe<std::string> { return id; };
    keys_local_.device_peer_id = [this]() { return own_.DevicePeerId(); };
    pictures = std::make_unique<GroupAssets>(
        assets, GroupAssets::Ports{
                    .relays = []() { return std::vector<GroupAssets::Relay>{{TheRelay(), true}}; },
                    .store = [this](const RelayId&) { return Store(); },
                    .groups = []() { return std::vector<std::string>{kGroup}; },
                    .counted = [this](const std::string& group) { return groups.PictureOf(group); },
                    .may_set = [this](const std::string& group) { return groups.MaySetPicture(group); },
                    .sign = [this](const std::string& group, const std::optional<content::SealedPicture>& picture,
                                   const std::vector<RelayId>& at) { return groups.SignPicture(group, picture, at); },
                    .changed = [](const std::string&) {},
                    .post = [this](std::function<void()> job) { jobs_.push_back(std::move(job)); },
                    .later = [](int64_t, std::function<void()>) {},
                    .now_ms = []() { return util::NowUnixMs(); },
                    .monotonic_ms = [this]() { return monotonic += GroupAssets::kFetchGapMs; }});
    groups.SetOnPicture([this](const std::string& group) { pictures->Follow(group); });
  }
  ~Party() {
    pictures.reset();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  /** The group as `owner` has it, with its members; the statement comes by Take. */
  void Knows(const Party& owner, const std::vector<const Party*>& members) {
    GroupMetadata metadata;
    metadata.group_id = kGroup;
    metadata.owner_identity = owner.id;
    metadata.title = "Hikers";
    ASSERT_TRUE(roster.UpsertMetadata(metadata));
    for (const Party* member : members) {
      ASSERT_TRUE(roster.UpsertMember(
          kGroup, {.member_identity = member->id, .role = member == &owner ? MemberRole::Owner : MemberRole::Member}));
    }
    ASSERT_TRUE(threads.FindOrCreateGroupThread(kGroup, "Hikers", {}));
  }

  Roe<void> Take(const Sent& sent) {
    if (!sent.card.devices.empty()) {
      Keep(sent.card);
    }
    ThreadMessage message;
    message.id = util::GenerateUuid();
    message.content_type = ChatContentType::System;
    message.payload_json = sent.payload_json;
    message.sender_contact_id = sent.from;
    MembershipOutcome outcome;
    auto applied = inbound_.Apply(message, sent.from, &outcome);
    FollowUpMembershipAfterIngest(&groups, outcome);
    return applied;
  }

  bool KeepsCardOf(const std::string& account) { return keys_.Kept(account).value().has_value(); }
  std::optional<AccountCard> CardOf(const std::string& account) {
    const auto kept = keys_.Kept(account);
    return kept && *kept ? (*kept)->newest_card : std::optional<AccountCard>();
  }
  AccountCard Card() { return own_.Card(util::NowUnixMs()).value(); }
  void Keep(const AccountCard& card) { ASSERT_TRUE(keys_.AddAccountCard(card, util::NowUnixMs(), "device")); }
  /** The invite to this device, as its inbound step records it. */
  void Invited(PendingGroupInvite invite) {
    invite.outbound = false;
    ASSERT_TRUE(gate_.RecordPendingInvite(invite));
  }

  void Work() {
    while (!jobs_.empty()) {
      auto job = std::move(jobs_.front());
      jobs_.pop_front();
      job();
    }
  }

  GroupMetadata Metadata() { return roster.LoadMetadata(kGroup).value().value(); }

  /** On the owner's device: the statement after the held one, with `title` at `version`, whatever that is. */
  GroupRosterStatement Says(const std::string& title, const uint64_t version) {
    GroupRosterStatement next = group_roster_sync::Held(Metadata()).value();
    next.roster_epoch += 1;
    next.title = title;
    next.title_version = version;
    const std::string key = identity_.Get().value().account_signing_public_key_b64;
    return group_roster_statement::SignStatement(identity_, key, std::move(next)).value();
  }
  /** On the owner's device: `draft`, signed. */
  GroupRosterStatement Signs(GroupRosterStatement draft) {
    const std::string key = identity_.Get().value().account_signing_public_key_b64;
    return group_roster_statement::SignStatement(identity_, key, std::move(draft)).value();
  }
  /** The same with these links. */
  GroupRosterStatement Lists(std::vector<GroupInviteLink> with) {
    GroupRosterStatement next = group_roster_sync::Held(Metadata()).value();
    next.roster_epoch += 1;
    next.links = std::move(with);
    const std::string key = identity_.Get().value().account_signing_public_key_b64;
    return group_roster_statement::SignStatement(identity_, key, std::move(next)).value();
  }
  /** The same with `count` accounts removed long ago. */
  GroupRosterStatement Removed(const size_t count) {
    GroupRosterStatement next = group_roster_sync::Held(Metadata()).value();
    next.roster_epoch += 1;
    for (size_t n = 0; n < count; ++n) {
      const std::string number = std::to_string(1000 + n);
      next.removed.push_back({.identity = "account:" + std::string(39, 'r') + number,
                              .removal = std::string(60, 'a') + number,
                              .removed_by = id});
    }
    const std::string key = identity_.Get().value().account_signing_public_key_b64;
    return group_roster_statement::SignStatement(identity_, key, std::move(next)).value();
  }
  /** `draft` signed by this device and held here, whatever the workflow would say of it. */
  void Makes(GroupChange draft) {
    draft.group_id = kGroup;
    draft.base_epoch = Metadata().roster_epoch;
    draft.signer = id;
    draft.signer_device = own_.DevicePeerId().value();
    draft.at = util::NowUnixMs();
    const auto made = group_change::Sign(std::move(draft),
                                         [this](const ByteVector& bytes) { return identity_.SignDeviceBytes(bytes); });
    ASSERT_TRUE(made) << made.error().message;
    const auto held = group_roster_sync::HoldChange(
        roster, *made, [this](const std::string& account) { return CardOf(account); }, util::NowUnixMs(), true);
    ASSERT_TRUE(held && *held == group_roster_sync::ChangeHeld::Proved);
  }
  void Hears(const GroupRosterStatement& statement) {
    ASSERT_TRUE(group_roster_sync::KeepAndCatchUp(roster, statement, {}, util::NowUnixMs()));
  }

  /** The kinds of the lines in the group's chat. */
  std::vector<GroupMembershipControlType> Lines() {
    std::vector<GroupMembershipControlType> kinds;
    const auto thread = threads.FindGroupThread(kGroup).value();
    const auto rows = threads.GetMessages(thread->id).value();
    for (const ThreadMessage& row : rows) {
      if (const auto kind = GroupMembershipCodec::ControlTypeFromMessage(row)) {
        kinds.push_back(*kind);
      }
    }
    return kinds;
  }

private:
  std::shared_ptr<NodeRelayStore> Store() {
    return std::make_shared<NodeRelayStore>(
        NodeRelayStore::Parts{.relay_id = TheRelay(),
                              .transport = relay_->Transport(),
                              .audience = std::make_shared<FixedRelayAudience>("12D3KooWRelay"),
                              .opener = relay_->Opener(),
                              .account_id = id,
                              .sign = test::FakeRelaySigner(),
                              .now_ms = []() { return util::NowUnixMs(); }});
  }

  std::filesystem::path dir_;
  IdentityStore identity_;
  ContactsStore contacts_;
  std::shared_ptr<InMemoryStoreRelay> relay_;
  InMemoryPeerCardStore card_rows_;
  PeerCards cards_{card_rows_};
  PeerSigningKeyStore signing_keys_;
  PeerKemKeyStore kem_keys_;
  SwitchableDirectoryClient directory_;
  AccountKeyResolver keys_{signing_keys_, kem_keys_, cards_, directory_};
  OwnCards own_{identity_, keys_};
  std::deque<std::function<void()>> jobs_;
  LocalKeys keys_local_;
  InboundSender sender_{[this](const std::string& account) {
    const auto kept = keys_.Kept(account);
    return kept && *kept ? (*kept)->newest_card : std::optional<AccountCard>();
  }};

public:
  std::string id;
  int64_t monotonic = 0;
  InMemoryConversationStore threads;
  InMemoryGroupRosterStore roster{threads};
  InMemoryGroupAssetStore assets;

private:
  GroupInviteGate gate_{[](const std::string&) { return GroupInviteGate::InviterStanding::Contact; }, roster};

public:
  Post post;

private:
  InboundMembership inbound_{threads, roster, sender_, keys_local_};

public:
  GroupMembershipWorkflow groups{threads, contacts_, identity_, roster, gate_, post, keys_};
  InMemoryGroupInviteLinkStore own_links;
  GroupInviteLinkWorkflow links{roster, &own_links, groups, post, identity_};
  std::unique_ptr<GroupAssets> pictures;
};

} // namespace pp::conversation::flow_test
