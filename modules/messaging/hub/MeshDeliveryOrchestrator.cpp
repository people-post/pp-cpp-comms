#include "core/net/certificate/RelayOrigins.h"
#include "core/people/ContactTypes.h"
#include "core/people/ContactIdentity.h"
#include "core/people/CardKeys.h"
#include "delivery/LocalKeysFromIdentity.h"
#include "conversation/hub/GroupMembershipWorkflow.h"
#include "conversation/hub/MembershipFollowUp.h"
#include "messaging/attachments/AttachmentFetchWorkflow.h"
#include "delivery/DeliveryRowMark.h"
#include "messaging/hub/MeshDeliveryOrchestrator.h"
#include "messaging/hub/QueuedResend.h"
#include "conversation/hub/StrangerHold.h"
#include "messaging/EditMessage.h"

#include "core/types/Localized.h"

#include "common/Diag.h"
#include "delivery/TextSpans.h"
#include "messaging/MentionAlert.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/PublicPskLockCoordinator.h"

#include "core/crypto/CryptoTypes.h"
#include "core/crypto/CryptoUtil.h"
#include "common/Utilities.h"
#include "delivery/DirectChatTargetFromContact.h"
#include "core/people/PeerDisplayLabel.h"
#include "pricing/InitiationBillingCodec.h"
#include "pricing/InitiationOffers.h"
#include "pricing/types/PricingTypes.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/ChatPayloadValidator.h"
#include "delivery/types/ChatPayloadTypes.h"
#include "conversation/types/E2eIntegrityUtil.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "delivery/E2ePublicSessionLogic.h"
#include "messaging/GroupE2ePayloadCodec.h"
#include "conversation/types/IGroupRosterStore.h"
#include "delivery/ControlLaneEnvelope.h"
#include "delivery/EnvelopeSigner.h"
#include "delivery/InboundCopy.h"
#include "delivery/types/MessagingJson.h"
#include "core/directory/DirectoryCodecs.h"
#include "delivery/types/ReactionTypes.h"
#include "delivery/PskRotateCodec.h"
#include "delivery/OutboundMessage.h"
#include "messaging/ChatSyncLogic.h"
#include "delivery/CardAhead.h"
#include "delivery/RelayRecords.h"
#include "delivery/types/SendRelayOptions.h"
#include "delivery/types/MessagingLimits.h"
#include "core/types/EmojiKey.h"
#include "delivery/types/RelayStreamKey.h"
#include "delivery/RelayWirePayload.h"
#include "delivery/types/SyncStateTypes.h"
#include "core/people/ContactIdentity.h"
#include "core/runtime/AppLifecycle.h"
#include "common/runtime/AppRuntime.h"
#include "common/Logger.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <utility>

#include "common/ValueJson.h"
#include "common/LogText.h"
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

/** Mark a message whose send could not even start as failed; returns the error to pass up. */
std::vector<RelayCopy> PartOf(const std::vector<RelayCopy>& copies, const CopyRange part) {
  const auto first = copies.begin() + static_cast<std::ptrdiff_t>(part.first);
  return {first, first + static_cast<std::ptrdiff_t>(part.count)};
}

Error FailOutbound(IThreadStore& store, ThreadMessage& message, Error error) {
  message.delivery = MessageDelivery::Failed;
  (void)store.UpdateMessage(message);
  return error;
}

} // namespace

MeshDeliveryOrchestrator::MeshDeliveryOrchestrator(IThreadStore& store, ContactsStore& contacts,
                                                   IdentityStore& identity, std::shared_ptr<IRelayClient> relay,
                                                   InboxController& inbox, AccountKeyResolver& account_keys,
                                                   IPeerSessionStore& psk_store, IGroupRosterStore& group_roster,
                                                   GroupInviteGate* invite_gate, const BuildNetwork& build_network)
    : store_(store),
      contacts_(contacts),
      identity_(identity),
      inbox_(inbox),
      account_keys_(account_keys),
      psk_store_(psk_store),
      group_roster_(group_roster),
      network_(build_network ? build_network({.threads = store,
                                              .identity = identity,
                                              .signing_keys = account_keys.Signing(),
                                              .sessions = psk_store})
                             : NoRecordsNetwork()),
      epoch_coordinator_(store),
      psk_coordinator_(store, psk_store),
      public_lock_(store, psk_store),
      session_keys_(psk_store, account_keys.Kem()),
      own_cards_(identity, account_keys),
      card_service_(identity, own_cards_, account_keys, contacts),
      delivery_(identity, own_cards_, account_keys, session_keys_, std::move(relay)) {
  redirectLogger("MeshDeliveryOrchestrator");
  WireCardHooks();
  WireReceivePipeline(invite_gate);
  WireOutbox();
  // Blob + chat/history: Amp single entry, attached with the mesh (AttachAmpTransports).
  chat_sync_ = std::make_unique<ChatSyncWorkflow>(store_, identity_, delivery_.PreferredRelay(), *receive_pipeline_,
                                                  inbox_, network_->History());
  chat_sync_->SetOnMessagesChanged([this]() {
    if (on_messages_changed_) {
      AppRuntime::PostUI([this]() { on_messages_changed_(); });
    }
  });
}

void MeshDeliveryOrchestrator::WireCardHooks() {
  // Our device list changed here (a device linked in, a sibling's newer list, the nickname): our other devices hear,
  // through our own mailbox.
  own_cards_.SetOnChanged([this](const AccountCard& card) {
    log().info << "own account card now lists " << card.devices.size() << " device(s)";
    AppRuntime::PostWorkerNormal([this]() { NotifySiblings(); });
    std::function<void(const AccountCard&)> changed;
    {
      std::lock_guard lock(own_hooks_mu_);
      changed = on_own_card_changed_;
    }
    if (changed) {
      changed(card);
    }
  });
}

void MeshDeliveryOrchestrator::WireReceivePipeline(GroupInviteGate* invite_gate) {
  receive_pipeline_ = std::make_unique<RelayReceivePipeline>(
      store_,
      [this](const std::string& account_id) -> std::optional<AccountCard> {
        auto kept = account_keys_.Kept(account_id);
        if (!kept || !kept->has_value()) {
          return std::nullopt;
        }
        return (*kept)->newest_card;
      },
      psk_store_, LocalKeysFromIdentity(identity_), group_roster_, invite_gate);
  receive_pipeline_->SetContactTrust(&contacts_);
  // A session opener's newer card that verified it: the sender's devices are answerable from now on. Our own
  // account's (a sibling's notice) is our device list.
  receive_pipeline_->SetOnSenderCard([this](const AccountCard& card) {
    auto identity = identity_.Get();
    if (identity && card.keys.account_id == identity->account_id) {
      if (auto learned = own_cards_.Learn(card, util::NowUnixMs()); !learned) {
        log().warning << "a sibling's card not taken: " << learned.error().message;
      }
      return;
    }
    if (auto kept = account_keys_.AddAccountCard(card, util::NowUnixMs(), "envelope"); !kept) {
      log().warning << "sender's account card not kept: " << kept.error().message;
      return;
    }
    // A change held for want of this card may count now.
    if (groups_) {
      AppRuntime::PostWorkerNormal([this, account = card.keys.account_id]() {
        if (groups_) {
          groups_->RecheckChangesBy(account);
        }
      });
    }
  });
  // A sender whose list is newer than ours (a device taken out): ask its device for the card.
  receive_pipeline_->SetOnSenderCardVersion(
      [this](const std::string& account, const std::string& device, const int64_t issued_at) {
        auto own = identity_.Get();
        if (own && account == own->account_id) {
          return; // our own list arrives by the device_list notice
        }
        AskForNewerCard(account, device, issued_at, CardAskGate::Source::Verified);
      });
  // A card in a newer card_version than ours (U2): the sender needs a newer app here, and asking its device again
  // would only bring the same card back — no asks for a while (CardAskGate::NoteUnreadable), before the one below.
  receive_pipeline_->SetOnUnreadableSenderCard([this](const std::string& account) {
    {
      std::lock_guard lock(card_asks_mutex_);
      card_ask_gate_.NoteUnreadable(account, util::MonotonicNowMs());
    }
    NotePeerNeedsUpdate(account, "account card of a newer card_version");
  });
  // An envelope we could not check (no card for its device; lane messages carry the card only when the peer may
  // lack it): ask that device. Unverified, so its hint counts for nothing and the asks are rate-limited (CardAskGate).
  receive_pipeline_->SetOnUnknownSenderDevice(
      [this](const std::string& account, const std::string& device, const int64_t issued_at) {
        auto own = identity_.Get();
        if (own && account == own->account_id) {
          return; // our own list arrives by the device_list notice
        }
        AskForNewerCard(account, device, issued_at, CardAskGate::Source::Unverified);
      });
  receive_pipeline_->SetAccountCardFloor(
      [this](const std::string& account_id) { return account_keys_.CardFloor(account_id); });
  receive_pipeline_->SetTakeInLater(
      [this](const std::string& group_id, const int64_t delay_ms) { TakeInQueuedLater(group_id, delay_ms); });
  receive_pipeline_->SetOnRosterMember([this](const GroupMembershipCodec::MemberJoinedEntry& member) {
    if (member.card) {
      if (auto kept =
              account_keys_.AddCarriedCard(*member.card, util::NowUnixMs(), "group_roster", member.member_identity);
          !kept) {
        log().warning << "roster card not kept: " << kept.error().message;
      } else {
        ReplayHeldControl(member.member_identity); // its lane messages that waited for a card
      }
    }
  });
  // A peer withdrew a message we hold: its bytes, summary and preview follow (the pipeline wiped the row).
  receive_pipeline_->SetOnMessageRetracted([this](const std::string& thread_id, const ThreadMessage& original) {
    inbox_.AfterMessageDeleted(thread_id, original);
  });
  // Our other device deleted a message still being sent from here, or voided an edit of one: it is not sent any more.
  receive_pipeline_->SetCancelPendingSend([this](const std::string& message_id) { CancelPendingSend(message_id); });
  // A peer (or another of our devices) edited a message we hold: its preview, mention marker and summary follow.
  receive_pipeline_->SetOnMessageEdited(
      [this](const std::string& thread_id, const ThreadMessage& before, const ThreadMessage& after) {
        inbox_.AfterMessageEdited(thread_id, before, after);
      });
}

void MeshDeliveryOrchestrator::WireOutbox() {
  RecordsNetwork::Ports reach;
  reach.inbound = [this](RelayEnvelope envelope, std::string from_peer_id) {
    HandleDirectInbound(std::move(envelope), from_peer_id);
  };
  // Chat reaches an account over a live link to one of the devices its card lists.
  reach.devices_of = [this](const std::string& key) { return card_service_.DevicesOf(key); };
  reach.proven_devices_of = [this](const std::string& key) {
    auto kept = card_service_.Kept(key);
    return kept && *kept ? std::move((*kept)->proven_devices) : std::vector<std::string>{};
  };
  // A look at the card kept, on the worker that answers a peer: no answer issues one (OwnCards::Card may).
  reach.own_card_at = [this]() -> int64_t {
    const auto identity = identity_.Get();
    if (!identity) {
      return 0;
    }
    const auto kept = account_keys_.Kept(identity->account_id);
    return kept && *kept && (*kept)->newest_card ? (*kept)->newest_card->issued_at : 0;
  };
  network_->SetPorts(std::move(reach));
  // Who may have our card unasked: as the network's audience says now (the setting may change at any time).
  card_service_.SetAudience([this]() { return network_->CardAudience(); });
  DeliveryHost::Ports ports;
  ports.direct_chat = [this]() { return network_->DirectChat(); };
  ports.ask_card = [this](const std::string& peer_id, const std::string& account_id,
                          std::function<void(Roe<PeerCardRecord>)> done) {
    card_service_.Fetch(peer_id, account_id, std::move(done));
  };
  // A contact added by QR is written to its locator's relay until its card is kept.
  ports.starting_relays = [this](const std::string& account_id) {
    auto contact = contacts_.FindByIdentity(account_id, core::ContactIdKind::Account);
    return contact && *contact ? ContactRelays(**contact, std::nullopt).origins : std::vector<std::string>{};
  };
  ports.take = [this](const RelayInboxCoordinator::Batch& batch, const std::string& account_id) {
    TakeRelayBatch(batch, account_id);
  };
  // On the worker that finished the send: the row is marked before the UI hears of it.
  ports.sent = [this](const DeliveryOutcome& outcome) {
    if (TakeOwedOutcome(outcome)) {
      return;
    }
    if (!outcome.ok && outcome.retrying) {
      // The outbox tries again (a stranger quota's backoff, a relay that did not answer): the row stays queued, nothing
      // is told yet — only the outbox giving up fails it.
      log().info << "send not through yet message_id=" << outcome.message_id << " (" << outcome.detail
                 << "): it stays queued";
      if (outcome.stranger_quota && outcome.group_member.empty()) {
        NoteStrangerHeld(outcome.thread_id, outcome.message_id);
      }
      return;
    }
    if (!outcome.group_member.empty()) {
      ApplyGroupMemberOutcome(outcome);
    } else {
      ApplySendOutcome(outcome);
      NoteReach(outcome);
    }
    if (outcome.failure == SendFailure::PaymentRequired && !outcome.ok) {
      NotePaymentRequired(outcome.relay_recipient, outcome.initiation_floor);
    }
  };
  ports.thread_paused = [this](const std::string& thread_id) { return IsThreadCompromised(thread_id); };
  delivery_.SetPorts(std::move(ports));
}

void MeshDeliveryOrchestrator::NotePaymentRequired(const std::string& recipient, const int64_t floor) {
  if (!initiation_billing_ || recipient.empty()) {
    return;
  }
  // What the person charges is on the card they signed; the refusal is the relay's word. So the card is fetched again, its
  // devices first, then the directories, and what it says holds the next sends or lets them go. With no card to be had, the
  // relay's word does.
  log().info << "relay refused a stranger's send: " << pp::logging::LogId(recipient) << " charges floor=" << floor;
  AppRuntime::PostWorkerNormal(copies_lifetime_.Bind([this, recipient, floor]() {
    delivery_.Recipients().RefreshIfDue(recipient);
    if (!initiation_billing_ || delivery_.RelayGrants().GrantFor(recipient)) {
      return; // whose grant we hold does not charge us, whatever their relays say
    }
    if (auto noted = initiation_billing_->RelayAsksPayment(recipient, floor); !noted) {
      log().warning << "a relay's price not noted: " << noted.error().message;
    }
    if (on_messages_changed_) {
      AppRuntime::PostUI(copies_lifetime_.Bind([this]() { on_messages_changed_(); }));
    }
  }));
}

RelayRoutes MeshDeliveryOrchestrator::RecipientRelayRoutes() {
  RelayRoutes routes = delivery_.RecipientRelayRoutes();
  routes.refresh_later = [this](const std::string& recipient) {
    AppRuntime::PostWorkerNormal(
        copies_lifetime_.Bind([this, recipient]() { delivery_.Recipients().RefreshIfDue(recipient); }));
  };
  return routes;
}

std::optional<Object> MeshDeliveryOrchestrator::OwnCardJson() {
  auto card = own_cards_.Card(util::NowUnixMs());
  if (!card) {
    log().warning << "own account card unavailable: " << card.error().message;
    return std::nullopt;
  }
  return AccountCardToJson(*card);
}

void MeshDeliveryOrchestrator::NotifyContactsOfDevices(const std::vector<std::string>& accounts) {
  std::vector<ControlSend> sends;
  sends.reserve(accounts.size());
  const ThreadMessage notice = DeviceListNotice();
  for (const std::string& account : accounts) {
    sends.push_back(ControlSend{.peer_identity = account, .control = notice, .with_card = true});
  }
  // Background: every contact, nothing live — the critical lane stays for signaling.
  delivery_.Lane().SendToMany(
      std::move(sends),
      [this](std::vector<ControlSendResult> results) {
        size_t told = 0;
        for (const ControlSendResult& result : results) {
          if (result.queued) {
            ++told;
          } else {
            log().info << "device list not sent to " << pp::logging::LogId(result.peer_identity) << ": "
                       << result.queued.error().message;
          }
        }
        log().info << "device list sent to " << told << " of " << results.size() << " contact(s)";
      },
      WorkerLane::Background);
}

void MeshDeliveryOrchestrator::NudgeSiblings() {
  // The device_list notice alone: nothing about our own devices changed, so no disclosure republish.
  if (auto card = own_cards_.Card(util::NowUnixMs()); !card || card->devices.size() < 2) {
    return;
  }
  if (auto sent = delivery_.Lane().NotifySiblings(DeviceListNotice(), SiblingNotice::DeviceList); !sent) {
    log().info << "siblings not nudged: " << sent.error().message;
  }
}

void MeshDeliveryOrchestrator::MirrorDelivered(const std::string& thread_id, const std::string& message_id) {
  auto thread = store_.GetThread(thread_id);
  auto row = store_.GetMessage(thread_id, message_id);
  // Ours, sent from this device (a sibling's copy is not mirrored back): a Fact's row may name our account.
  const auto identity = identity_.Get();
  const bool ours = row && *row &&
                    ((*row)->sender_contact_id == kLocalSelfContactId ||
                     (identity && !identity->account_id.empty() && (*row)->sender_contact_id == identity->account_id));
  if (!thread || !*thread || !ours || (*row)->sender_device) {
    return;
  }
  ThreadMessage sent = **row;
  sent.thread_id = thread_id;
  if ((*thread)->kind == ThreadKind::Group && (*thread)->group_id) {
    MirrorToSiblings(sent, SentCopyTarget{.group_id = *(*thread)->group_id});
  } else if ((*thread)->kind == ThreadKind::Direct && (*thread)->channel == ThreadChannel::E2ePublic) {
    // Public chats only: a private Secure chat stays on its device.
    MirrorToSiblings(sent, SentCopyTarget{.peer_account = (*thread)->peer_identity_value});
  }
}

void MeshDeliveryOrchestrator::MirrorToSiblings(const ThreadMessage& sent, SentCopyTarget target) {
  if (!sent_copy::Mirrored(sent)) {
    return;
  }
  if (on_mirror_for_test_) {
    on_mirror_for_test_(sent, target);
  }
  AppRuntime::PostWorkerNormal([this, sent, target = std::move(target)]() {
    if (auto card = own_cards_.Card(util::NowUnixMs()); !card || card->devices.size() < 2) {
      return; // no other device, or signed out
    }
    auto notice = sent_copy::BuildNotice(sent, target);
    if (!notice) {
      log().warning << "sent copy not built message_id=" << sent.id << ": " << notice.error().message;
      return;
    }
    if (auto copied = delivery_.Lane().NotifySiblings(*notice, SiblingNotice::SentCopy); !copied) {
      log().info << "sent copy not sent message_id=" << sent.id << ": " << copied.error().message;
    }
  });
}

GroupCardLookup MeshDeliveryOrchestrator::GroupChangeCards() {
  return [this](const std::string& account) -> std::optional<AccountCard> {
    if (auto kept = account_keys_.Kept(account); kept && kept->has_value() && (*kept)->newest_card) {
      return (*kept)->newest_card;
    }
    if (auto own = identity_.Get(); own && own->account_id == account) {
      if (auto card = own_cards_.Card(util::NowUnixMs())) {
        return std::move(*card);
      }
    }
    return std::nullopt;
  };
}

void MeshDeliveryOrchestrator::AskForNewerCard(const std::string& account, const std::string& device,
                                               const int64_t issued_at, const CardAskGate::Source source) {
  {
    std::lock_guard lock(card_asks_mutex_);
    if (!card_ask_gate_.Allow(account, issued_at, source, util::NowUnixMs(), util::MonotonicNowMs())) {
      return; // asked lately (or too many unverified asks just now)
    }
  }
  AppRuntime::PostWorkerNormal([this, account, device]() {
    auto notice = card_ask::BuildNotice(device);
    if (!notice) {
      return;
    }
    // Through the relay: a direct link may be refused by the peer's privacy gate (not a contact of theirs). With
    // our card: the device answering may not know ours either.
    if (auto asked = delivery_.Lane().Send(account, *notice, false, true); !asked) {
      log().info << "newer card not asked of " << pp::logging::LogId(account) << ": " << asked.error().message;
      return;
    }
    log().info << "newer card asked of " << pp::logging::LogId(account) << " device=" << pp::logging::LogId(device);
  });
}

void MeshDeliveryOrchestrator::ShowCardTo(const std::string& account) {
  if (account.empty() || own_cards_.SignedOut()) {
    return;
  }
  const auto card = own_cards_.Card(util::NowUnixMs());
  if (!card) {
    return;
  }
  {
    std::lock_guard lock(card_asks_mutex_);
    if (card_show_gate_.ShownTo(account, card->issued_at, util::MonotonicNowMs())) {
      return; // each message it sends that we cannot read comes here
    }
  }
  AppRuntime::PostWorkerNormal([this, account]() {
    if (!MaySendCardTo(account)) {
      return;
    }
    if (auto sent = delivery_.Lane().Send(account, DeviceListNotice(), false, true); !sent) {
      log().info << "card not shown to " << pp::logging::LogId(account) << ": " << sent.error().message;
      return;
    }
    log().info << "card shown to " << pp::logging::LogId(account)
               << " (its lane message had no copy this device could read)";
  });
}

bool MeshDeliveryOrchestrator::MaySendCardTo(const std::string& account) {
  const int64_t now_ms = util::NowUnixMs();
  const auto card = own_cards_.Card(now_ms);
  if (!card) {
    return false;
  }
  const bool tied = Tied(account);
  {
    std::lock_guard lock(card_asks_mutex_);
    if (!card_show_gate_.Allow(account, tied, card->issued_at, util::MonotonicNowMs())) {
      return false;
    }
  }
  if (control_lane_seen_) {
    // An earlier run may have sent it. Not readable: this run's count alone.
    const auto first = control_lane_seen_->FirstSight(account, CardShownMark(card->issued_at, now_ms), now_ms);
    return !first || *first;
  }
  return true;
}

void MeshDeliveryOrchestrator::AnswerCardAsk(const std::string& to_device, const std::string& asker_account) {
  auto self = own_cards_.DevicePeerId();
  if (!self || *self != to_device) {
    return; // the device named answers (its siblings hold the same list)
  }
  if (!MaySendCardTo(asker_account)) {
    return;
  }
  if (auto sent = delivery_.Lane().Send(asker_account, DeviceListNotice(), false, true); !sent) {
    log().info << "card not sent to " << pp::logging::LogId(asker_account) << ": " << sent.error().message;
    return;
  }
  log().info << "card sent to " << pp::logging::LogId(asker_account) << " (it asked for the newer list)";
}

void MeshDeliveryOrchestrator::NoteMissingCopy(const RelayReceiveOutcome::MissingCopy& missing) {
  {
    std::lock_guard lock(asked_copies_mutex_);
    if (asked_copies_.size() > 1000) {
      asked_copies_.clear();
    }
    if (!asked_copies_.insert(missing.message_id).second) {
      return;
    }
  }
  PostLater(kMissingCopyWaitMs, [this, missing]() {
    // Arrived another way meanwhile (a copy over a link, or the sender learned of us): nothing to ask.
    Roe<std::optional<Thread>> thread = std::optional<Thread>{};
    if (!missing.group_id.empty()) {
      thread = store_.FindGroupThread(missing.group_id);
    } else {
      thread = store_.FindDirectThread(DirectChatTarget{.peer_identity_kind = "account",
                                                        .peer_identity_value = missing.sender_account,
                                                        .channel = ThreadChannel::E2ePublic});
    }
    if (thread && *thread) {
      if (auto seen = store_.HasMessageId((*thread)->id, missing.message_id); seen && *seen) {
        return;
      }
    }
    auto self = own_cards_.DevicePeerId();
    if (!self) {
      return;
    }
    auto notice = copy_ask::BuildNotice(CopyAsk{.message_id = missing.message_id,
                                                .group_id = missing.group_id,
                                                .to_device = missing.sender_device,
                                                .from_device = *self});
    if (!notice) {
      return;
    }
    // With our card: the asker's device may be one the sender does not know yet (that is why it missed a copy).
    if (auto asked = delivery_.Lane().Send(missing.sender_account, *notice, false, true); !asked) {
      log().info << "copy not asked for message_id=" << missing.message_id << ": " << asked.error().message;
      return;
    }
    log().info << "copy asked for message_id=" << missing.message_id << " from "
               << pp::logging::LogId(missing.sender_device);
  });
}

std::optional<MeshDeliveryOrchestrator::AskedMessage> MeshDeliveryOrchestrator::FindAskedMessage(
    const std::string& message_id, const std::string& group_id, const std::string& from_device,
    const std::string& asker_account) {
  Roe<std::optional<Thread>> thread = std::optional<Thread>{};
  if (!group_id.empty()) {
    thread = store_.FindGroupThread(group_id);
  } else {
    thread = store_.FindDirectThread(DirectChatTarget{
        .peer_identity_kind = "account", .peer_identity_value = asker_account, .channel = ThreadChannel::E2ePublic});
  }
  if (!thread || !*thread) {
    return std::nullopt;
  }
  auto found = store_.GetMessage((*thread)->id, message_id);
  if (!found || !*found) {
    return std::nullopt;
  }
  // Ours (this device's or a sibling's) and chat content.
  const ThreadMessage& message = **found;
  if (message.sender_contact_id != kLocalSelfContactId || message.content_type == ChatContentType::System ||
      message.content_type == ChatContentType::Deleted) {
    return std::nullopt;
  }
  if (!group_id.empty()) {
    auto member = group_roster_.IsMember(group_id, asker_account);
    if (!member || !*member) {
      return std::nullopt; // not one of the group's: none of its messages
    }
  }
  // The asking device as the asker's account card lists it (an ask that carried the card: just learned).
  for (const AccountCardDevice& listed : PeerDevices(asker_account)) {
    if (listed.peer_id == from_device) {
      return AskedMessage{.thread = std::move(**thread), .message = std::move(**found), .device = listed};
    }
  }
  log().info << "ask from a device not on " << pp::logging::LogId(asker_account)
             << "'s card: " << pp::logging::LogId(from_device);
  return std::nullopt;
}

bool MeshDeliveryOrchestrator::MaySendCopyTo(const std::string& account, const std::string& device,
                                             const std::string& message_id) {
  {
    std::lock_guard lock(asked_copies_mutex_);
    if (!copy_answer_gate_.Allow(account, device, message_id, util::MonotonicNowMs())) {
      return false;
    }
  }
  if (control_lane_seen_) {
    // An earlier run may have sent it. Not readable: this run's count alone.
    const auto first = control_lane_seen_->FirstSight(account, CopySentMark(message_id, device), util::NowUnixMs());
    if (first && !*first) {
      std::lock_guard lock(asked_copies_mutex_);
      copy_answer_gate_.SentBefore(account);
      return false;
    }
  }
  return true;
}

void MeshDeliveryOrchestrator::AnswerCopyAsk(const CopyAsk& ask, const std::string& asker_account) {
  auto self = own_cards_.DevicePeerId();
  if (!self || *self != ask.to_device) {
    return; // another device of ours sent it (each holds its own sessions)
  }
  std::optional<AskedMessage> asked = FindAskedMessage(ask.message_id, ask.group_id, ask.from_device, asker_account);
  if (!asked || asked->message.sender_device) {
    return; // not one this device sent (a sibling's copy is not ours to seal again)
  }
  if (!MaySendCopyTo(asker_account, asked->device.peer_id, ask.message_id)) {
    log().debug << "copy asked for again too soon, or too many in a day message_id=" << ask.message_id;
    return;
  }
  auto sent = ask.group_id.empty() ? ResendDirectCopy(asked->thread, asked->message, asker_account, asked->device)
                                   : ResendGroupCopy(asked->thread, asked->message, asker_account, asked->device);
  if (!sent) {
    log().warning << "copy not resent message_id=" << ask.message_id << ": " << sent.error().message;
    return;
  }
  log().info << "copy resent message_id=" << ask.message_id << " to " << pp::logging::LogId(asked->device.peer_id);
}

std::optional<ContentRef> MeshDeliveryOrchestrator::AskedFileReference(const FileAsk& ask,
                                                                       const std::string& asker_account) {
  std::optional<AskedMessage> asked = FindAskedMessage(ask.message_id, ask.group_id, ask.from_device, asker_account);
  if (!asked) {
    return std::nullopt;
  }
  auto fields = ChatPayloadCodec::DecodeAttachmentJson(asked->message.payload_json);
  if (!fields) {
    return std::nullopt;
  }
  return std::move(*fields);
}

std::optional<std::string> MeshDeliveryOrchestrator::MainDeviceOf(const std::string& account) {
  std::vector<AccountCardDevice> devices = PeerDevices(account);
  if (devices.empty()) {
    return std::nullopt;
  }
  return devices.front().peer_id;
}

Roe<void> MeshDeliveryOrchestrator::ResendDirectCopy(const Thread& thread, const ThreadMessage& message,
                                                     const std::string& asker, const AccountCardDevice& device,
                                                     const CopyFor why) {
  auto identity = identity_.Get();
  if (!identity) {
    return identity.error();
  }
  auto sender = OwnSender(*identity);
  if (!sender) {
    return sender.error();
  }
  auto device_kem = RawKemPublicKey(device.kem_public_key_b64, "the device KEM key");
  if (!device_kem) {
    return device_kem.error();
  }
  const SendRelayOptions options = copy_ask::ResendOptions(message);
  const PeerSessionKey pair = GroupE2ePayloadCodec::PairTargetKey(asker, device.peer_id);
  auto copy = SealPairCopy(message, identity->account_id, options, psk_store_, pair, *device_kem);
  if (!copy) {
    return copy.error();
  }
  RelayEnvelope envelope = BuildDirectEnvelope(message, options, *sender, thread.channel, asker,
                                               {DeviceCopy(device.peer_id, std::move(*copy))}, NextRelayOrderKey());
  if (auto signed_ok = SignEnvelope(envelope); !signed_ok) {
    return signed_ok.error();
  }
  SendResentCopy(thread, message, asker, device.peer_id, std::move(envelope), why);
  return {};
}

void MeshDeliveryOrchestrator::SendResentCopy(const Thread& thread, const ThreadMessage& message,
                                              const std::string& account, const std::string& device,
                                              RelayEnvelope envelope, const CopyFor why) {
  const bool asked = why == CopyFor::Asked;
  if (asked) {
    std::lock_guard lock(asked_copies_mutex_);
    copy_answer_gate_.Took(account, RelayRecordBytes(envelope));
  }
  // An owed copy opens no link: it goes over the one that is up, and by relay where one is said to have a mailbox, as a
  // contact's send alone.
  envelope.relay_with_grant_only = !asked;
  delivery_.Outbox().Send(
      DeliveryRequest{.envelope = std::move(envelope),
                      .thread_id = thread.id,
                      .message_id = message.id,
                      .amp_peer_key = LinkedTo(device) ? device : std::string(),
                      .relay_recipient = why == CopyFor::OwedByLink ? std::nullopt : RelayRecipientFor(account),
                      .amp_fallback_key = asked ? account : std::string(),
                      .group_member = thread.kind == ThreadKind::Group ? account : std::string(),
                      .copy_device = device,
                      .once = !asked});
}

Roe<void> MeshDeliveryOrchestrator::ResendGroupCopy(const Thread& thread, const ThreadMessage& message,
                                                    const std::string& asker, const AccountCardDevice& device,
                                                    const CopyFor why) {
  if (!thread.group_id) {
    return Error("Not a group thread");
  }
  const std::string& group_id = *thread.group_id;
  auto identity = identity_.Get();
  if (!identity) {
    return identity.error();
  }
  auto sender = OwnSender(*identity);
  if (!sender) {
    return sender.error();
  }
  GroupMemberTarget target;
  target.member_identity = asker;
  target.target_key = GroupE2ePayloadCodec::PairTargetKey(asker, device.peer_id);
  auto pair = psk_store_.Load(target.target_key);
  target.session_epoch = pair && pair->has_value() ? (*pair)->session_epoch : 1;
  auto seq = group_roster_.AllocateMemberSeq(group_id, asker, target.session_epoch, device.peer_id);
  if (!seq) {
    return seq.error();
  }
  if (auto within = CheckOwnNumber(*seq); !within) {
    return within.error();
  }
  target.sender_seq = *seq;
  std::optional<std::vector<uint8_t>> rich_plaintext;
  if (message.content_type != ChatContentType::Text || !text_spans::FromPayloadJson(message.payload_json).empty()) {
    auto plaintext = ChatPayloadCodec::EncodeToRow(message);
    if (!plaintext) {
      return plaintext.error();
    }
    rich_plaintext = std::move(*plaintext);
  }
  auto resolve_kem = [this](const PeerSessionKey& key) { return PeerKemPublicKey(key); };
  auto encrypted = GroupE2ePayloadCodec::EncryptForMembers(
      message.text, group_id, identity->account_id, message.id, message.timestamp, {target}, psk_store_, resolve_kem,
      rich_plaintext, group_roster_sync::CopyState(group_roster_, group_id));
  if (!encrypted) {
    return encrypted.error();
  }
  if (encrypted->copies.empty() || !encrypted->copies.front()) {
    return Error("No copy could be sealed");
  }
  RelayCopy copy;
  copy.recipient_device = device.peer_id;
  copy.session_epoch = target.session_epoch;
  copy.sender_seq = target.sender_seq;
  copy.key_init_b64 = encrypted->copies.front()->key_init_b64;
  copy.payload_b64 = encrypted->copies.front()->payload_b64;
  RelayEnvelope envelope = BuildGroupMemberEnvelope(message, copy_ask::ResendOptions(message), *sender, group_id, asker,
                                                    {std::move(copy)}, NextRelayOrderKey());
  if (auto signed_ok = SignEnvelope(envelope); !signed_ok) {
    return signed_ok.error();
  }
  SendResentCopy(thread, message, asker, device.peer_id, std::move(envelope), why);
  return {};
}

void MeshDeliveryOrchestrator::NotifySiblings() {
  if (auto card = own_cards_.Card(util::NowUnixMs())) {
    siblings_told_card_at_.store(card->issued_at);
  }
  if (auto sent = delivery_.Lane().NotifySiblings(DeviceListNotice(), SiblingNotice::DeviceList); !sent) {
    log().info << "siblings not told of the device list: " << sent.error().message;
  }
  if (on_own_devices_changed_) {
    on_own_devices_changed_();
  }
}

Roe<EnvelopeSender> MeshDeliveryOrchestrator::OwnSender(const LocalIdentity& identity) {
  if (own_cards_.SignedOut()) {
    return SignedOutSendError(); // the account's newest list leaves this device out
  }
  auto device = own_cards_.DevicePeerId();
  if (!device) {
    return device.error();
  }
  return EnvelopeSender{.account_id = identity.account_id, .device = *device, .card = OwnCardJson()};
}

std::vector<AccountCardDevice> MeshDeliveryOrchestrator::PeerDevices(const std::string& account_id) {
  auto kept = account_keys_.Kept(account_id);
  if (!kept || !kept->has_value() || !(*kept)->newest_card) {
    return {};
  }
  return (*kept)->newest_card->devices;
}

Roe<void> MeshDeliveryOrchestrator::SignEnvelope(RelayEnvelope& envelope) {
  return EnvelopeSigner::Sign(envelope,
                              [this](const std::vector<uint8_t>& bytes) { return identity_.SignDeviceBytes(bytes); });
}

void MeshDeliveryOrchestrator::RegisterPeerKeysFromDirectory(const core::DirectoryHit& hit) {
  if (auto kept = account_keys_.AddDirectoryHit(hit); !kept) {
    log().warning << "Directory entry's keys not kept: " << kept.error().message;
  }
}

MeshDeliveryOrchestrator::~MeshDeliveryOrchestrator() {
  // The network first, whoever frees this: its detach waits for an inbound envelope in progress, which reaches members
  // declared after network_ (destroyed before it). Idempotent after the hub's own DetachAmpTransports.
  DetachAmpTransports();
  copies_lifetime_.InvalidateAndWait();
  if (late_) {
    late_->Stop();
  }
  if (owed_) {
    owed_->Stop();
  }
}

bool MeshDeliveryOrchestrator::CardKept(const std::string& account_id) {
  auto kept = account_keys_.Kept(account_id);
  return kept && kept->has_value();
}

void MeshDeliveryOrchestrator::KeepMissedCopies(IGroupMissedStore* kept) {
  late_ = std::make_unique<LateCopies>(
      kept, group_roster_, store_,
      LateCopies::Ports{.known = [this](const std::string& account_id) { return CardKept(account_id); },
                        .send = [this](const LateCopies::Late& late) { return SendLateCopy(late); },
                        .takes = [this](const LateCopies::Late& late) { return LateCopyTakes(late); },
                        .post = [](std::function<void()> job) { AppRuntime::PostWorkerNormal(std::move(job)); },
                        .now_ms = [] { return util::NowUnixMs(); }});
}

void MeshDeliveryOrchestrator::KeepOwedCopies(IOwedCopyStore* kept) {
  owed_ = std::make_unique<OwedCopies>(
      kept, store_,
      OwedCopies::Ports{
          .devices = [this](const std::string& account_id) { return PeerDevices(account_id); },
          .linked = [this](const std::string& device) { return LinkedTo(device); },
          .may_send = [this](const Thread& thread,
                             const std::string& account_id) { return MaySendNow(thread, account_id); },
          .grant_held =
              [this](const std::string& account_id) {
                return delivery_.RelayGrants().GrantFor(account_id).has_value();
              },
          .send =
              [this](const OwedCopies::Owed& owed, const OwedCopies::Way way) {
                const CopyFor why = way == OwedCopies::Way::Link ? CopyFor::OwedByLink : CopyFor::OwedByRelay;
                const PeerSessionKey pair = GroupE2ePayloadCodec::PairTargetKey(owed.account_id, owed.device.peer_id);
                if (auto restarted = StartNextPairEpochIfRestored(pair); !restarted) { // as a first send
                  return restarted;
                }
                return owed.thread.kind == ThreadKind::Group
                           ? ResendGroupCopy(owed.thread, owed.message, owed.account_id, owed.device, why)
                           : ResendDirectCopy(owed.thread, owed.message, owed.account_id, owed.device, why);
              },
          .post = [](std::function<void()> job) { AppRuntime::PostWorkerNormal(std::move(job)); },
          .now_ms = [] { return util::NowUnixMs(); }});
}

OwedCopies::May MeshDeliveryOrchestrator::MaySendNow(const Thread& thread, const std::string& account_id) {
  using May = OwedCopies::May;
  if (thread.kind == ThreadKind::Group) {
    const auto metadata = group_roster_.LoadMetadata(thread.group_id.value_or(std::string()));
    const auto member = group_roster_.IsMember(thread.group_id.value_or(std::string()), account_id);
    if (!metadata || !member) {
      return May::NotNow; // not read
    }
    if (!*metadata || !*member || (*metadata)->sync_state == GroupSyncState::Removed ||
        (*metadata)->sync_state == GroupSyncState::Dissolved) {
      return May::Never;
    }
    return group_roster_sync::MaySend(**metadata) ? May::Go : May::NotNow;
  }
  const auto scope = public_lock_.GetKeyScope(thread.id);
  if (!scope || !CheckDirectSendAllowed({.direct_thread = true,
                                         .channel = thread.channel,
                                         .peer_known = !thread.peer_identity_value.empty(),
                                         .locked_out = *scope == PublicKeyScope::LockedOut})) {
    return May::NotNow;
  }
  // A person who charges is paid by a message the sender writes, never by one that goes by itself.
  const auto due = InitiationOffers(initiation_billing_, identity_).OfferTo(account_id);
  return due && (!*due || (*due)->amount_minor == 0) ? May::Go : May::NotNow;
}

std::string MeshDeliveryOrchestrator::RecipientOf(const DeliveryOutcome& outcome, const Thread& thread) {
  return !outcome.group_member.empty() ? outcome.group_member : thread.peer_identity_value;
}

bool MeshDeliveryOrchestrator::TakeOwedOutcome(const DeliveryOutcome& outcome) {
  if (outcome.once) {
    if (owed_) {
      owed_->Ended(outcome.copy_device, outcome.message_id,
                   outcome.ok        ? OwedCopies::End::Took
                   : outcome.refused ? OwedCopies::End::Refused
                                     : OwedCopies::End::NotNow);
    }
    return true;
  }
  if (outcome.ok && !outcome.copy_device.empty() && owed_ && owed_->Any()) {
    if (const auto thread = store_.GetThread(outcome.thread_id); thread && *thread) {
      owed_->Reached(RecipientOf(outcome, **thread), outcome.copy_device, outcome.message_id);
    }
  }
  return false;
}

void MeshDeliveryOrchestrator::NoteReach(const DeliveryOutcome& outcome) {
  const bool by_relay = outcome.ok && outcome.transport == MessageTransport::Relay;
  const bool unreached = !outcome.unreached_devices.empty();
  if (!owed_ || outcome.thread_id.empty() || !(unreached || (by_relay && owed_->Any()))) {
    return;
  }
  const auto thread = store_.GetThread(outcome.thread_id);
  if (!thread || !*thread) {
    return;
  }
  const std::string account = RecipientOf(outcome, **thread);
  if (unreached) {
    owed_->Unreached(**thread, account, outcome.message_id, outcome.unreached_devices);
  }
  if (by_relay) {
    owed_->RelayTook(account);
  }
}

std::function<void(const RelayEnvelope& envelope, const std::string& relay_key)>
MeshDeliveryOrchestrator::CopyAcceptedHook() {
  return copies_lifetime_.Bind(
      [this](const RelayEnvelope& envelope, const std::string& relay_key) { NoteCopyAccepted(envelope, relay_key); });
}

void MeshDeliveryOrchestrator::NoteCopyAccepted(const RelayEnvelope& envelope, const std::string& relay_key) {
  if (envelope.row_thread_id.empty() || envelope.message_id.empty() || relay_key.empty()) {
    return; // the control lane: no row
  }
  if (late_ && envelope.recipient_account_id) {
    late_->Accepted(*envelope.recipient_account_id, envelope.message_id, relay_key);
  }
  auto added = store_.AddMessageRelay(envelope.row_thread_id, envelope.message_id, relay_key);
  if (!added) {
    log().warning << "relay not noted on message_id=" << envelope.message_id << ": " << added.error().message;
    return;
  }
  if (*added && on_messages_changed_) {
    AppRuntime::PostUI(copies_lifetime_.Bind([this]() { on_messages_changed_(); }));
  }
}

bool MeshDeliveryOrchestrator::NoteReadFromRelay(const RelayEnvelope& envelope, const RelayReceiveOutcome& outcome) {
  if (envelope.read_from_relay.empty()) {
    return false;
  }
  std::string thread_id = outcome.stored_thread_id;
  std::string message_id = outcome.stored_message_id;
  if (outcome.persisted && outcome.persisted_message && !outcome.thread_id.empty()) {
    thread_id = outcome.thread_id;
    message_id = outcome.persisted_message->id;
  }
  if (thread_id.empty() || message_id.empty()) {
    return false; // no row: the control lane, a refusal
  }
  auto added = store_.AddMessageRelay(thread_id, message_id, envelope.read_from_relay);
  if (!added) {
    log().warning << "relay not noted on message_id=" << message_id << ": " << added.error().message;
    return false;
  }
  return *added;
}

void MeshDeliveryOrchestrator::SetRelayClients(RelayClients clients) {
  delivery_.SetRelays(DeliveryHost::Relays{
      .preferred = clients.preferred, .sender = clients.sender, .inboxes = std::move(clients.inboxes)});
  if (chat_sync_) {
    // The same workflow (its hooks and its attachment downloads stay); a sync in flight keeps the relay it asked.
    chat_sync_->SetHistoryRelay(clients.history ? std::move(clients.history) : std::move(clients.preferred));
  }
  TailSyncActiveE2eThread();
}

void MeshDeliveryOrchestrator::SetOnOwnCardChanged(std::function<void(const AccountCard& card)> changed) {
  std::lock_guard lock(own_hooks_mu_);
  on_own_card_changed_ = std::move(changed);
}

void MeshDeliveryOrchestrator::SetInitiationBillingStore(InitiationBillingStore* store) {
  initiation_billing_ = store;
}

void MeshDeliveryOrchestrator::SetSystemControls(const SystemControlRegistry* controls) {
  controls_ = controls;
  if (receive_pipeline_) {
    receive_pipeline_->SetSystemControls(controls_);
  }
}

void MeshDeliveryOrchestrator::SetGroupMembership(GroupMembershipWorkflow* groups) {
  groups_ = groups;
}

void MeshDeliveryOrchestrator::SetProfileDataDir(std::string profile_data_dir) {
  profile_data_dir_ = std::move(profile_data_dir);
  network_->SetProfileDataDir(profile_data_dir_);
  delivery_.SetProfileDataDir(profile_data_dir_); // the inboxes' cursors live in the profile
}

void MeshDeliveryOrchestrator::SetContent(std::shared_ptr<CasStore> content) {
  network_->SetContent(std::move(content));
}

void MeshDeliveryOrchestrator::SetDeviceProofs(PeerCards* cards) {
  if (!cards) {
    receive_pipeline_->SetDeviceProofs({});
    return;
  }
  const auto proven = [cards](const std::string& account, const std::string& device) {
    auto kept = cards->Get(account);
    return kept && kept->has_value() &&
           std::binary_search((*kept)->proven_devices.begin(), (*kept)->proven_devices.end(), device);
  };
  receive_pipeline_->SetDeviceProofs(DeviceProofs{
      .proven = proven,
      .prove =
          [this, cards, proven](const std::string& account, const std::string& device, const DeviceProof& proof) {
            if (proven(account, device)) {
              return;
            }
            // By the card the envelope names, and by that alone; one that names none (an app from before it did) by its
            // time. Refused is ordinary: an envelope signed under an older card proves nothing under the one kept now.
            auto kept = proof.card_issued_at ? cards->NoteDeviceProvenForCard(account, device, *proof.card_issued_at)
                                             : cards->NoteDeviceProven(account, device, proof.signed_at);
            if (!kept) {
              log().debug << "device not proven: " << kept.error().message;
              return;
            }
            AppRuntime::PostUI(copies_lifetime_.Bind([this, account]() { NoteContactOf(account); }));
          },
  });
}

void MeshDeliveryOrchestrator::NoteContactOf(const std::string& account_id) {
  if (auto contact = contacts_.FindByIdentity(account_id, core::ContactIdKind::Account); contact && *contact) {
    RegisterContactDirectEndpoints(**contact);
  }
}

void MeshDeliveryOrchestrator::SetControlLaneSeen(IControlLaneSeenStore* seen) {
  control_lane_seen_ = seen;
  if (receive_pipeline_) {
    receive_pipeline_->SetControlLaneSeen(control_lane_seen_);
  }
}

std::shared_ptr<IChatBlobPeerClient> MeshDeliveryOrchestrator::PeerBlobClient() const {
  return network_->BlobClient();
}

std::shared_ptr<IChatBlobPeerService> MeshDeliveryOrchestrator::PeerBlobService() const {
  return network_->BlobService();
}

void MeshDeliveryOrchestrator::RegisterPeerDirectEndpoint(const std::string& peer_account_id,
                                                          const std::string& multiaddr) {
  network_->RegisterEndpoint(peer_account_id, multiaddr);
}

void MeshDeliveryOrchestrator::RegisterPeerDirectEndpoints(const std::string& peer_account_id,
                                                           const std::vector<std::string>& multiaddrs) {
  network_->RegisterEndpoints(peer_account_id, multiaddrs);
}

void MeshDeliveryOrchestrator::RegisterContactDirectEndpoints(const Contact& contact) {
  Reach().NoteContact(contact);
}

void MeshDeliveryOrchestrator::NoteVerifiedSender(const RelayEnvelope& envelope, const bool sender_verified) {
  // A verified envelope: its sender is online now — a grant of ours it has not confirmed goes again, one of its we
  // lack is asked for.
  if (sender_verified) {
    delivery_.RelayGrants().NoteHeardFrom(envelope.sender_contact_id);
  }
}

std::function<void(const MeshDeliveryOrchestrator::BackgroundNotice&)> MeshDeliveryOrchestrator::BoundNotice() {
  return copies_lifetime_.Bind([this](const BackgroundNotice& notice) {
    if (on_background_unread_) {
      on_background_unread_(notice.title, notice.body, notice.thread_id, false);
    }
  });
}

void MeshDeliveryOrchestrator::TakeInQueuedLater(const std::string& group_id, const int64_t delay_ms) {
  auto refresh = copies_lifetime_.Bind([this]() {
    if (on_messages_changed_) {
      on_messages_changed_();
    }
  });
  PostLater(delay_ms, [this, group_id, tell = BoundNotice(), refresh = std::move(refresh)]() {
    RelayReceiveOutcome outcome;
    const auto wrote = receive_pipeline_->Membership().TakeInQueued(group_id, &outcome);
    if (!wrote) {
      log().warning << "queued group changes not taken in group=" << group_id << ": " << wrote.error().message;
      return;
    }
    FollowUpMembershipAfterIngest(groups_, outcome);
    if (auto notice = NoteEventAboutUs(outcome)) {
      AppRuntime::PostUI([tell, notice = std::move(*notice)]() { tell(notice); });
    }
    if (*wrote) {
      AppRuntime::PostUI(refresh); // the lines, the title and the roster came after the ingest's own refresh
    }
  });
}

void MeshDeliveryOrchestrator::PostLater(const int64_t delay_ms, std::function<void()> job) {
  // Bound now, not when the timer fires: a job bound while this goes away would run after it. So is what `job` posts.
  AppRuntime::ScheduleCoordinatorOneShot(
      std::chrono::milliseconds(delay_ms),
      [bound = copies_lifetime_.Bind(std::move(job))]() { AppRuntime::PostWorkerNormal(bound); });
}

void MeshDeliveryOrchestrator::ReplayHeldControl(const std::string& account) {
  if (account.empty() || !receive_pipeline_->HoldsControlFrom(account)) {
    return;
  }
  // Off the ingest that found the card (its envelope is still being read): signaling, so the critical lane.
  AppRuntime::PostWorkerCritical([this, account]() {
    auto identity = identity_.Get();
    if (!identity) {
      return;
    }
    for (const auto& replayed : receive_pipeline_->ReplayHeldControl(account, identity->account_id)) {
      const RelayReceiveOutcome& outcome = replayed.outcome;
      NoteVerifiedSender(replayed.envelope, outcome.sender_verified);
      FollowUpMembershipAfterIngest(groups_, outcome);
      if (outcome.from_sibling && on_sibling_notice_) {
        on_sibling_notice_();
      }
      MaybeSurfaceReceiveFailure(outcome);
      if (outcome.show_card_to) {
        ShowCardTo(*outcome.show_card_to);
      }
    }
  });
}

bool MeshDeliveryOrchestrator::PeerNeedsNewerApp(const std::string& account) const {
  std::lock_guard lock(receive_failure_mutex_);
  return peer_update_marks_.Marked(account);
}

void MeshDeliveryOrchestrator::NotePeerNeedsUpdate(const std::string& account, const std::string& detail) {
  auto own = identity_.Get();
  const bool own_device = own && account == own->account_id;
  bool tell = false;
  {
    std::lock_guard lock(receive_failure_mutex_);
    tell = peer_update_marks_.Note(account, util::MonotonicNowMs());
  }
  log().info << "needs a newer app: sender=" << pp::logging::LogId(account) << " detail=" << detail
             << (tell ? " (told)" : "");
  if (!tell) {
    return;
  }
  logging::DiagLine("chat.receive_failed")
      .Add("reason", ReceiveFailureWord(ReceiveFailure::NeedsUpdate))
      .Ref("sender", account)
      .Emit();
  DeliveryNotice notice;
  notice.kind = DeliveryNotice::Kind::ReceiveFailed;
  notice.receive = ReceiveFailure::NeedsUpdate;
  notice.peer = own_device ? std::string() : account; // none: "another device" (ours)
  notice.detail = detail;
  if (on_delivery_notice_) {
    AppRuntime::PostUI([this, notice]() {
      if (on_delivery_notice_) {
        on_delivery_notice_(notice);
      }
    });
  }
  if (on_messages_changed_) {
    AppRuntime::PostUI([this]() { on_messages_changed_(); }); // the chat header's line
  }
}

void MeshDeliveryOrchestrator::MaybeSurfaceReceiveFailure(const RelayReceiveOutcome& outcome) {
  if (!outcome.receive_failure) {
    return;
  }
  if (*outcome.receive_failure == ReceiveFailure::NeedsUpdate) {
    // Its own notice (one per sender a day, no line: the "update to view" row is the line).
    NotePeerNeedsUpdate(outcome.receive_failure_sender.value_or(""), outcome.receive_failure_detail);
    return;
  }
  DeliveryNotice notice;
  notice.kind = DeliveryNotice::Kind::ReceiveFailed;
  notice.receive = *outcome.receive_failure;
  notice.peer = outcome.receive_failure_sender.value_or("");
  notice.family = outcome.receive_failure_family;
  notice.detail = outcome.receive_failure_detail;
  log().warning << "Inbound receive failure sender=" << pp::logging::LogId(notice.peer)
                << " reason=" << ReceiveFailureWire(notice.receive) << " family=" << notice.family
                << " detail=" << notice.detail;
  logging::DiagLine("chat.receive_failed")
      .Add("reason", ReceiveFailureWord(notice.receive))
      .Ref("sender", notice.peer)
      .Emit();

  // One toast/system line per sender+reason within the cooldown — old relay backlog must not flood UI.
  const std::string rate_key = notice.peer + "|" + ReceiveFailureWire(notice.receive) + "|" + notice.family;
  const int64_t mono_ms = util::MonotonicNowMs(); // the cooldown
  {
    std::lock_guard lock(receive_failure_mutex_);
    const auto it = receive_failure_last_ms_.find(rate_key);
    if (it != receive_failure_last_ms_.end() && mono_ms - it->second < kReceiveFailureNoticeCooldownMs) {
      return;
    }
    receive_failure_last_ms_[rate_key] = mono_ms;
    if (receive_failure_last_ms_.size() > 64) {
      // Drop stale entries so the map cannot grow without bound.
      for (auto iter = receive_failure_last_ms_.begin(); iter != receive_failure_last_ms_.end();) {
        if (mono_ms - iter->second >= kReceiveFailureNoticeCooldownMs) {
          iter = receive_failure_last_ms_.erase(iter);
        } else {
          ++iter;
        }
      }
    }
  }

  if (outcome.receive_failure_thread_id && !outcome.receive_failure_thread_id->empty()) {
    ThreadMessage local;
    local.id = util::GenerateUuid();
    local.thread_id = *outcome.receive_failure_thread_id;
    local.sender_contact_id = kLocalSelfContactId;
    local.content_type = ChatContentType::System;
    // No stored words: the transcript words the line from its payload, in the reader's language.
    Object detail;
    detail.set("sender", notice.peer);
    detail.set("reason", ReceiveFailureWire(notice.receive));
    detail.set("family", notice.family);
    detail.set("detail", notice.detail);
    Object payload;
    payload.set("control_type", "receive_failure");
    payload.set("detail", DumpJson(detail));
    local.payload_json = DumpJson(payload);
    local.timestamp = util::NowUnixMs(); // the stored row's time: the wall clock
    local.delivery = MessageDelivery::Local;
    local.relay_visible = false;
    local.generation = "local";
    if (store_.AppendMessage(local)) {
      inbox_.OnInboundMessagePersisted(*outcome.receive_failure_thread_id, std::nullopt,
                                       AppLifecycle::IsUserAttentive());
      notice.thread_id = *outcome.receive_failure_thread_id; // the line is stored: the presenter adds no toast
    }
  }

  if (on_delivery_notice_) {
    AppRuntime::PostUI([this, notice]() {
      if (on_delivery_notice_) {
        on_delivery_notice_(notice);
      }
    });
  }
  if (on_messages_changed_) {
    AppRuntime::PostUI([this]() { on_messages_changed_(); });
  }
}

void MeshDeliveryOrchestrator::HandleDirectInbound(RelayEnvelope envelope, const std::string& from_peer_id) {
  auto identity = identity_.Get();
  if (!identity || RemovedHere(envelope, identity->account_id)) {
    return;
  }
  const RelayReceiveOutcome outcome =
      receive_pipeline_->ProcessEnvelope(envelope, identity->account_id, false, MessageTransport::Direct);
  if (outcome.in_place) {
    inbox_.NotifyChatOrderMoved(outcome.thread_id);
  }
  NoteVerifiedSender(envelope, outcome.sender_verified);
  NoteMessageActivity(outcome.thread_id, from_peer_id);
  // A verified message over a link with a device its account's card does not list yet: ask that device
  // for the card (it proves the device is the account's; the envelope signature alone does not).
  if (outcome.sender_verified) {
    card_service_.NoteDevice(envelope.sender_contact_id, from_peer_id);
  }
  FollowUpMembershipAfterIngest(groups_, outcome);
  MaybeSurfaceReceiveFailure(outcome);
  if (outcome.show_card_to) {
    ShowCardTo(*outcome.show_card_to);
  }
  if (outcome.replay_held_from) {
    ReplayHeldControl(*outcome.replay_held_from);
  }
  // In a private chat only a message that opens a gap asks: the others find it asked for.
  if (envelope.route.channel == ThreadChannel::E2e ? outcome.opened_gap
                                                   : outcome.decision == IngestDecision::AcceptGap) {
    auto thread = store_.FindDirectThread(InboundTargetFromEnvelope(envelope));
    if (thread && *thread) {
      MaybeRepairGap((*thread)->id, envelope);
    }
  }
  if (auto notice = NoticeGroupDissolved(outcome); notice && on_background_unread_) {
    AppRuntime::PostUI([this, notice = std::move(*notice)]() mutable {
      if (on_background_unread_) {
        on_background_unread_(std::move(notice.title), std::move(notice.body), std::move(notice.thread_id),
                              notice.mentions_us);
      }
    });
  }
  if (outcome.persisted && !outcome.thread_id.empty() && !outcome.deleted_by_sender && outcome.suppress_inbox_chrome) {
    // As from the relay (PollInbox): control bookkeeping bumps no unread count and raises no notice.
    if (outcome.sibling_copy) {
      NoteSiblingCopy(outcome);
    }
  } else if (outcome.persisted && !outcome.thread_id.empty() && !outcome.deleted_by_sender) {
    std::optional<std::string> preview;
    if (outcome.persisted_message && !outcome.in_place) {
      preview = outcome.persisted_message->text;
    }
    if (outcome.suppress_inbox_chrome) {
      // As on the relay path: apply side effects only, no unread count, preview or notice.
      if (outcome.sibling_copy) {
        NoteSiblingCopy(outcome);
      }
      // Except an event about this account, which the GROUP thread shows as news.
      if (auto notice = NoteEventAboutUs(outcome); notice && on_background_unread_) {
        AppRuntime::PostUI([this, notice = std::move(*notice)]() mutable {
          if (on_background_unread_) {
            on_background_unread_(std::move(notice.title), std::move(notice.body), std::move(notice.thread_id), false);
          }
        });
      }
    } else {
      inbox_.OnInboundMessagePersisted(outcome.thread_id, preview, AppLifecycle::IsUserAttentive());
      AppRuntime::PostUI([this, ids = NoteInbound(envelope.message_id, outcome), thread_id = outcome.thread_id]() {
        if (on_inbound_message_) {
          for (const auto& id : ids) {
            on_inbound_message_(id, thread_id);
          }
        }
      });
      MaybeEnqueueAttachmentDownload(outcome);
      NoteMention(outcome, identity->account_id);
      // Over a link, as from the relay: the user away gets a notice (a mention alerts in a muted group).
      if (auto notice = BackgroundNoticeFor(outcome, identity->account_id); notice && on_background_unread_) {
        AppRuntime::PostUI([this, notice = std::move(*notice)]() mutable {
          if (on_background_unread_) {
            on_background_unread_(std::move(notice.title), std::move(notice.body), std::move(notice.thread_id),
                                  notice.mentions_us);
          }
        });
      }
    }
  }
  if (outcome.persisted || outcome.thread_changed) {
    if (on_messages_changed_) {
      AppRuntime::PostUI([this]() { on_messages_changed_(); });
    }
  }
}

void MeshDeliveryOrchestrator::TickMesh() {
  // Amp mesh pump is MeshHost::Tick via ConversationsHub; no PeerSessionManager. Peers quiet past
  // kRecentPeerWarmMs lose their warm mark.
  network_->SecondPassed();
}

void MeshDeliveryOrchestrator::NoteChatOpened(const std::string& thread_id) {
  if (!network_->Attached()) {
    return;
  }
  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread || (*thread)->kind != ThreadKind::Direct) {
    return;
  }
  const std::string peer = (*thread)->peer_identity_value;
  if (peer.empty()) {
    return;
  }
  Reach().NoteDirectChat(peer, DirectChatEvent::Opened);
}

void MeshDeliveryOrchestrator::NoteMessageActivity(const std::string& thread_id, const std::string& device_peer_id) {
  // The mark sits on whichever key warmed it: the thread's peer (chat) or the device's PeerId (a call).
  Reach().NoteDirectChat(device_peer_id, DirectChatEvent::Exchanged);
  if (thread_id.empty()) {
    return;
  }
  if (auto thread = store_.GetThread(thread_id); thread && *thread && (*thread)->kind == ThreadKind::Direct) {
    Reach().NoteDirectChat((*thread)->peer_identity_value, DirectChatEvent::Exchanged);
  }
}

Roe<ByteVector> MeshDeliveryOrchestrator::PeerKemPublicKey(const PeerSessionKey& key) const {
  if (key.peer_device.empty()) {
    return session_keys_.PeerKemPublicKey(key); // the account's (an account copy)
  }
  // The device's own, as the peer's newest kept card lists it.
  auto kept = account_keys_.Kept(key.peer_identity_value);
  if (!kept || !kept->has_value() || !(*kept)->newest_card) {
    return Error("No account card for the peer");
  }
  const AccountCardDevice* device = FindCardDevice(*(*kept)->newest_card, key.peer_device);
  if (!device) {
    return Error("The peer's card does not list that device");
  }
  return RawKemPublicKey(device->kem_public_key_b64, "the device KEM key");
}

ThreadPeerLinkView MeshDeliveryOrchestrator::GetThreadPeerLink(const std::string& thread_id) const {
  ThreadPeerLinkView view;
  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread || (*thread)->kind != ThreadKind::Direct) {
    return view;
  }
  const std::string& peer = (*thread)->peer_identity_value;
  // The relay delivers to the peer's Account ID.
  view.relay_available = delivery_.PreferredRelay() != nullptr && IsAccountIdentityValue(peer);
  if (peer.empty() || !network_->Attached()) {
    view.path_kind = view.relay_available && !peer.empty() ? ThreadPeerPathKind::ViaRelay : ThreadPeerPathKind::Failed;
    return view;
  }
  // The UI's read (the chat header every 400 ms, each new message, the call screen) never waits for the network: the
  // reach reads the link as the network last published it. The peer is an account: the link shown is its device's.
  return PeerLinkViewOf(Reach().LinkOf(peer), view.relay_available);
}

void MeshDeliveryOrchestrator::NoteRetryAsked(const std::string& thread_id) {
  if (!network_->Attached()) {
    return;
  }
  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread || (*thread)->kind != ThreadKind::Direct) {
    return;
  }
  const std::string peer = (*thread)->peer_identity_value;
  if (peer.empty()) {
    return;
  }
  Reach().NoteDirectChat(peer, DirectChatEvent::RetryAsked);
}

bool MeshDeliveryOrchestrator::IsE2ePrivateThread(const std::string& thread_id) const {
  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread) {
    return false;
  }
  return (*thread)->kind == ThreadKind::Direct && (*thread)->channel == ThreadChannel::E2e;
}

bool MeshDeliveryOrchestrator::IsThreadCompromised(const std::string& thread_id) const {
  return IsE2ePrivateThread(thread_id) && IsE2eThreadCompromised(store_, thread_id);
}

bool MeshDeliveryOrchestrator::IsPskReadyToSend(const std::string& thread_id) const {
  if (!IsE2ePrivateThread(thread_id)) {
    return true;
  }
  auto status = psk_coordinator_.GetStatus(thread_id);
  return status && status->has_psk && status->verified;
}

std::optional<std::string> MeshDeliveryOrchestrator::LiveExchange() const {
  return controls_ ? controls_->LiveFamily() : std::nullopt;
}

Roe<void> MeshDeliveryOrchestrator::MaybeSendPublicAutoRekey(const std::string& thread_id) {
  if (LiveExchange()) {
    return {};
  }
  auto should = public_lock_.ShouldAutoRekey(thread_id, util::NowUnixMs());
  if (!should) {
    return should.error();
  }
  if (!*should) {
    return {};
  }
  auto sent = SendPublicPskRotate(thread_id, PublicPskRotateKind::Auto);
  if (!sent) {
    log().warning << "Public auto-rekey skipped: " << sent.error().message;
  }
  return {};
}

Roe<ThreadMessage> MeshDeliveryOrchestrator::SendPublicPskRotate(const std::string& thread_id,
                                                                 const PublicPskRotateKind kind) {
  if (const auto live = LiveExchange()) {
    return Error("Finish the " + *live + " first");
  }
  ByteVector peer_account_kem_pk;
  if (kind == PublicPskRotateKind::Lock) {
    auto thread = store_.GetThread(thread_id);
    if (!thread) {
      return thread.error();
    }
    if (!*thread) {
      return Error("Thread not found");
    }
    auto decoded = PeerKemPublicKey(E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(**thread)));
    if (!decoded) {
      return decoded.error();
    }
    peer_account_kem_pk = std::move(*decoded);
  }
  auto plan = kind == PublicPskRotateKind::Lock
                  ? public_lock_.PrepareLock(thread_id, peer_account_kem_pk, util::NowUnixMs())
                  : public_lock_.PrepareAutoRekey(thread_id, util::NowUnixMs());
  if (!plan) {
    return plan.error();
  }
  auto payload = PskRotateCodec::EncodePayloadJson(plan->detail);
  if (!payload) {
    (void)public_lock_.AbortPrepare(*plan);
    return payload.error();
  }
  SendRelayOptions opts;
  opts.content_type = ChatContentType::System;
  opts.payload_json = *payload;
  opts.key_init_b64 = plan->key_init_b64;
  // Stored and sent as English: the chat's preview and a notice's text on both sides. The transcript words the
  // line from its payload (the peer's) or in the UI language (ours: StoredSystemLineText).
  const char* text = kind == PublicPskRotateKind::Lock ? "New messages stay on this device." : "Chat key updated.";
  auto sent = SendUserMessage(thread_id, text, opts);
  if (!sent) {
    (void)public_lock_.AbortPrepare(*plan);
    return sent.error();
  }
  if (auto committed = public_lock_.Commit(*plan, util::NowUnixMs()); !committed) {
    return committed.error();
  }
  PurgeRetryQueueForThread(thread_id);
  return sent;
}

Roe<void> MeshDeliveryOrchestrator::LockPublicThreadToThisDevice(const std::string& thread_id) {
  auto sent = SendPublicPskRotate(thread_id, PublicPskRotateKind::Lock);
  if (!sent) {
    return sent.error();
  }
  return {};
}

Roe<PublicKeyScope> MeshDeliveryOrchestrator::GetPublicKeyScope(const std::string& thread_id) const {
  return public_lock_.GetKeyScope(thread_id);
}

Roe<bool> MeshDeliveryOrchestrator::CanLockPublicToThisDevice(const std::string& thread_id) const {
  if (!support_account_id_.empty()) {
    auto thread = store_.GetThread(thread_id);
    if (thread && *thread && (*thread)->peer_identity_value == support_account_id_) {
      return false;
    }
  }
  return public_lock_.CanLockToThisDevice(thread_id);
}

void MeshDeliveryOrchestrator::SetSupportAccountId(std::string account_id) {
  support_account_id_ = std::move(account_id);
}

void MeshDeliveryOrchestrator::PurgeRetryQueueForThread(const std::string& thread_id) {
  delivery_.Outbox().PurgeThread(thread_id);
  if (late_) {
    late_->ThreadDropped(thread_id);
  }
}

Roe<uint32_t> MeshDeliveryOrchestrator::StartNewSecureChat(const std::string& thread_id) {
  if (!IsE2ePrivateThread(thread_id)) {
    return Error("Not a private E2E thread");
  }
  auto new_epoch = epoch_coordinator_.StartNewSecureChat(thread_id);
  if (!new_epoch) {
    return new_epoch.error();
  }
  PurgeRetryQueueForThread(thread_id);
  if (on_messages_changed_) {
    AppRuntime::PostUI([this]() { on_messages_changed_(); });
  }
  return *new_epoch;
}

Roe<void> MeshDeliveryOrchestrator::PauseIntegrityOnly(const std::string& thread_id) {
  if (!IsE2ePrivateThread(thread_id)) {
    return Error("Not a private E2E thread");
  }
  PurgeRetryQueueForThread(thread_id);
  return epoch_coordinator_.PauseOnly(thread_id);
}

Roe<std::string> MeshDeliveryOrchestrator::RotatePskAndExportBundle(const std::string& thread_id) {
  if (!IsE2ePrivateThread(thread_id)) {
    return Error("Not a private E2E thread");
  }
  auto bundle = psk_coordinator_.RotatePskAndExportBundle(thread_id, util::NowUnixMs());
  if (!bundle) {
    return bundle.error();
  }
  PurgeRetryQueueForThread(thread_id);
  if (on_messages_changed_) {
    AppRuntime::PostUI([this]() { on_messages_changed_(); });
  }
  return bundle;
}

Roe<PskSessionStatus> MeshDeliveryOrchestrator::GetPskStatus(const std::string& thread_id) const {
  return psk_coordinator_.GetStatus(thread_id);
}

Roe<PskExportView> MeshDeliveryOrchestrator::EnsurePskGenerated(const std::string& thread_id) {
  return psk_coordinator_.EnsureGenerated(thread_id);
}

Roe<PskExportView> MeshDeliveryOrchestrator::GetPskExportView(const std::string& thread_id) const {
  return psk_coordinator_.GetExportView(thread_id);
}

Roe<std::string> MeshDeliveryOrchestrator::ExportPskBundleJson(const std::string& thread_id) const {
  return psk_coordinator_.ExportBundleJson(thread_id);
}

Roe<void> MeshDeliveryOrchestrator::ImportPskRawBase64(const std::string& thread_id, const std::string& raw_b64) {
  return psk_coordinator_.ImportRawBase64(thread_id, raw_b64);
}

Roe<void> MeshDeliveryOrchestrator::ImportPskBundleJson(const std::string& thread_id, const std::string& bundle_json) {
  return psk_coordinator_.ImportBundleJson(thread_id, bundle_json);
}

Roe<void> MeshDeliveryOrchestrator::MarkPskVerified(const std::string& thread_id) {
  return psk_coordinator_.MarkVerified(thread_id, util::NowUnixMs());
}

void MeshDeliveryOrchestrator::ScrollBackfill(const std::string& thread_id,
                                              std::function<void(Roe<ChatSyncResult>)> on_complete) {
  RunSyncOnIo(
      thread_id,
      [this, thread_id](std::function<void(Roe<ChatSyncResult>)> done) {
        chat_sync_->ScrollBackfillAsync(thread_id, std::move(done));
      },
      std::move(on_complete));
}

void MeshDeliveryOrchestrator::TailSyncActiveE2eThread() {
  const std::string& active_id = inbox_.ActiveThreadId();
  if (active_id.empty() || !IsE2ePrivateThread(active_id)) {
    return;
  }
  MaybeTailSync(active_id);
}

void MeshDeliveryOrchestrator::RunSyncOnIo(const std::string& thread_id,
                                           std::function<void(std::function<void(Roe<ChatSyncResult>)>)> task,
                                           std::function<void(Roe<ChatSyncResult>)> on_complete) {
  if (!chat_sync_ || !IsE2ePrivateThread(thread_id)) {
    if (on_complete) {
      AppRuntime::PostUI([on_complete = std::move(on_complete)]() { on_complete(Error("Sync not available")); });
    }
    return;
  }

  bool expected = false;
  if (!sync_pending_.compare_exchange_strong(expected, true)) {
    if (on_complete) {
      AppRuntime::PostUI([on_complete = std::move(on_complete)]() { on_complete(Error("Sync already in progress")); });
    }
    return;
  }

  AppRuntime::PostWorkerNormal([this, task = std::move(task), on_complete = std::move(on_complete)]() mutable {
    task([this, on_complete = std::move(on_complete)](Roe<ChatSyncResult> result) mutable {
      sync_pending_.store(false, std::memory_order_release);
      if (result && on_messages_changed_) {
        AppRuntime::PostUI([this]() { on_messages_changed_(); });
      }
      if (on_complete) {
        AppRuntime::PostUI([on_complete = std::move(on_complete), result = std::move(result)]() mutable {
          on_complete(std::move(result));
        });
      }
    });
  });
}

void MeshDeliveryOrchestrator::SyncWithPeer(const std::string& thread_id,
                                            std::function<void(Roe<ChatSyncResult>)> on_complete) {
  RunSyncOnIo(
      thread_id,
      [this, thread_id](std::function<void(Roe<ChatSyncResult>)> done) {
        chat_sync_->UserInitiatedSyncAsync(thread_id, std::move(done));
      },
      std::move(on_complete));
}

void MeshDeliveryOrchestrator::RetryGapSync(const std::string& thread_id,
                                            std::function<void(Roe<ChatSyncResult>)> on_complete) {
  RunSyncOnIo(
      thread_id,
      [this, thread_id](std::function<void(Roe<ChatSyncResult>)> done) {
        chat_sync_->RetryGapSyncAsync(thread_id, std::move(done));
      },
      std::move(on_complete));
}

Roe<void> MeshDeliveryOrchestrator::ContinueWithoutMissing(const std::string& thread_id) {
  if (!IsE2ePrivateThread(thread_id)) {
    return Error("Not a private E2E thread");
  }
  auto session_epoch = store_.GetChatTargetSessionEpoch(thread_id);
  if (!session_epoch) {
    return session_epoch.error();
  }
  return receive_pipeline_->Timeline().EndGap(thread_id, *session_epoch);
}

TrustLevel MeshDeliveryOrchestrator::ResolveThreadTrust(const Thread& thread) const {
  if (thread.participant_contact_ids.empty()) {
    return TrustLevel::Unknown;
  }
  const auto contact = contacts_.Get(thread.participant_contact_ids.front());
  if (!contact || !*contact) {
    return TrustLevel::Unknown;
  }
  return (*contact)->trust;
}

void MeshDeliveryOrchestrator::NotifyDeliveryIssue(const Thread& thread, const std::string& message_id,
                                                   const SendFailure failure, const std::string& detail) {
  if (!on_delivery_notice_) {
    return;
  }
  log().info << "send failed thread=" << thread.id << " detail=" << detail;
  DeliveryNotice notice;
  notice.kind = DeliveryNotice::Kind::SendFailed;
  notice.thread_id = thread.id;
  notice.message_id = message_id;
  notice.send = SendFailureForThread(failure, ResolveThreadTrust(thread) == TrustLevel::Friendly);
  logging::DiagLine("chat.send_failed").Add("failure", SendFailureWord(notice.send)).Ref("thread", thread.id).Emit();
  notice.detail = detail;
  AppRuntime::PostUI([this, notice]() {
    if (on_delivery_notice_) {
      on_delivery_notice_(notice);
    }
  });
}

void MeshDeliveryOrchestrator::MaybeTailSync(const std::string& thread_id) {
  NoteChatOpened(thread_id);
  if (!chat_sync_) {
    return;
  }
  // SoftMigrate / Accept must not sit behind history TailSync on the Normal worker + relay HTTP.
  if (const auto live = LiveExchange()) {
    log().info << "MaybeTailSync deferred (live " << *live << ") thread=" << thread_id;
    return;
  }
  AppRuntime::PostWorkerNormal([this, thread_id]() {
    chat_sync_->TailSyncAsync(thread_id, [this](Roe<ChatSyncResult> result) {
      if (result && on_messages_changed_) {
        AppRuntime::PostUI([this]() { on_messages_changed_(); });
      }
    });
  });
}

void MeshDeliveryOrchestrator::AskForMissing(const std::string& thread_id) {
  {
    std::lock_guard lock(missing_asks_mu_);
    const int64_t now_ms = util::MonotonicNowMs();
    const auto [ask, first] = missing_asks_.try_emplace(thread_id);
    if (!first) {
      const int64_t out_ms = now_ms - ask->second.began_ms;
      if (out_ms < missing_ask_within_ms_) {
        ask->second.again = true;
        return;
      }
      log().warning << "the ask for missing messages has not ended in " << out_ms
                    << " ms, asking anew thread=" << thread_id;
    }
    ask->second = {.began_ms = now_ms, .again = false};
  }
  RunMissingAsk(thread_id);
}

void MeshDeliveryOrchestrator::RunMissingAsk(const std::string& thread_id) {
  AppRuntime::PostWorkerNormal([this, thread_id]() {
    chat_sync_->RetryGapSyncAsync(thread_id, [this, thread_id](Roe<ChatSyncResult> result) {
      if (result && on_messages_changed_) {
        AppRuntime::PostUI([this]() { on_messages_changed_(); });
      }
      bool again = false;
      {
        std::lock_guard lock(missing_asks_mu_);
        if (const auto ask = missing_asks_.find(thread_id); ask != missing_asks_.end()) {
          again = ask->second.again;
          if (again) {
            ask->second = {.began_ms = util::MonotonicNowMs(), .again = false};
          } else {
            missing_asks_.erase(ask);
          }
        }
      }
      if (again) {
        RunMissingAsk(thread_id);
      }
    });
  });
}

void MeshDeliveryOrchestrator::MaybeRepairGap(const std::string& thread_id, const RelayEnvelope& envelope) {
  if (!chat_sync_ || !envelope.session_epoch) {
    return;
  }
  if (const auto live = LiveExchange()) {
    log().info << "MaybeRepairGap deferred (live " << *live << ") thread=" << thread_id;
    return;
  }
  auto sync_state = store_.GetPeerSyncState(thread_id, envelope.session_epoch);
  if (!sync_state || sync_state->phase == PeerSyncPhase::Compromised) {
    return;
  }
  if (envelope.route.channel == ThreadChannel::E2e) {
    AskForMissing(thread_id);
    return;
  }
  if (envelope.sender_seq <= sync_state->contiguous_peer_seq + 1) {
    return;
  }
  const uint64_t gap_min = sync_state->contiguous_peer_seq + 1;
  const uint64_t gap_max = envelope.sender_seq - 1;
  AppRuntime::PostWorkerNormal([this, thread_id, gap_min, gap_max]() {
    chat_sync_->RepairGapAsync(thread_id, gap_min, gap_max, [this](Roe<ChatSyncResult> result) {
      if (result && on_messages_changed_) {
        AppRuntime::PostUI([this]() { on_messages_changed_(); });
      }
    });
  });
}

void MeshDeliveryOrchestrator::NoteStrangerHeld(const std::string& thread_id, const std::string& message_id) {
  if (thread_id.empty() || message_id.empty()) {
    return;
  }
  auto thread = store_.GetThread(thread_id);
  auto row = store_.GetMessage(thread_id, message_id);
  if (!thread || !*thread || (*thread)->kind != ThreadKind::Direct || !row || !*row ||
      (*row)->sender_contact_id != kLocalSelfContactId) {
    return;
  }
  switch ((*row)->content_type) {
    case ChatContentType::Text:
    case ChatContentType::Attachment:
    case ChatContentType::ContactCard:
    case ChatContentType::CryptoTx:
      break;
    default:
      // A reaction, an edit, a deletion: it waits as before, the chat is not held for it. A system row (a Fact) never
      // holds a chat either (MESSAGE_CATEGORIES.md § Fact rules): it waits in the outbox for its lifetime.
      return;
  }
  bool added = false;
  {
    // One line per held chat: a burst refused at once (several messages already on their way) makes one, for the
    // first; the others wait behind it and go with it.
    std::lock_guard lock(stranger_hold_mu_);
    if (!ActiveStrangerHold(store_, thread_id)) {
      added = static_cast<bool>(store_.AppendMessage(MakeStrangerHeldRow(thread_id, message_id, util::NowUnixMs())));
    }
  }
  if (added) {
    log().info << "chat held: the recipient has not added us yet (probe message_id=" << message_id << ")";
    if (on_messages_changed_) {
      AppRuntime::PostUI([this]() { on_messages_changed_(); });
    }
  }
}

bool MeshDeliveryOrchestrator::ChatSendHeld(const std::string& thread_id) const {
  return ActiveStrangerHold(store_, thread_id).has_value();
}

RowMarkResult MeshDeliveryOrchestrator::MarkRow(const DeliveryOutcome& outcome, const bool still_under_way) {
  std::lock_guard lock(row_mark_mu_);
  return ApplyOutcomeToRow(store_, outcome, still_under_way);
}

void MeshDeliveryOrchestrator::ApplySendOutcome(const DeliveryOutcome& outcome) {
  // The outbox ends a request before it reports it: anything of the message still known to it is another request
  // (another copy), which then decides. The delivery state only is written: a whole row read earlier would write back
  // words blanked since (a voided edit of ours).
  const bool still_under_way = delivery_.Outbox().SendStartedMs(outcome.message_id).has_value();
  const RowMarkResult row = MarkRow(outcome, still_under_way);
  if (row.delivered_now) {
    MirrorDelivered(outcome.thread_id, outcome.message_id);
  }
  if (row.failed) {
    if (auto thread = store_.GetThread(outcome.thread_id); thread && *thread) {
      NotifyDeliveryIssue(**thread, outcome.message_id, outcome.failure, outcome.detail);
    }
  }
  if (row.changed && on_messages_changed_) {
    AppRuntime::PostUI([this]() { on_messages_changed_(); });
  }
}

Roe<void> MeshDeliveryOrchestrator::StartNextEpochIfRestored(const Thread& thread) {
  return StartNextPairEpochIfRestored(E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(thread)));
}

Roe<void> MeshDeliveryOrchestrator::StartNextPairEpochIfRestored(const PeerSessionKey& key) {
  auto loaded = psk_store_.Load(key);
  if (!loaded) {
    return loaded.error();
  }
  if (!loaded->has_value() || !(*loaded)->restart_pending) {
    return {};
  }
  // This device lost its numbering in the pair (its sessions kept through *Reset chats*): the pair moves to its next
  // epoch at seq 1 instead of rewinding in this one — for the 1:1 chat and for every group copy, which are numbered in
  // the pair too. A fresh session opens there with this send's key_init, which is how the peer follows; the old one is
  // kept retired.
  const uint32_t old_epoch = (*loaded)->session_epoch;
  uint32_t new_epoch = old_epoch + 1;
  DirectChatTarget direct{key.peer_identity_kind, key.peer_identity_value, ThreadChannel::E2ePublic};
  if (!key.peer_device.empty()) {
    // A device pair numbers on its own: its session's next epoch, the thread's count untouched.
  } else if (auto thread = store_.FindDirectThread(direct); thread && thread->has_value()) {
    auto bumped = store_.BumpLocalChatTargetEpoch((**thread).id); // the 1:1 count starts over too
    if (!bumped) {
      return bumped.error();
    }
    new_epoch = *bumped;
  }
  if (auto restarted = RestartE2ePublicSession(psk_store_, key, old_epoch, new_epoch, util::NowUnixMs()); !restarted) {
    return restarted.error();
  }
  log().info << "restored pair restarts at epoch " << new_epoch << " (was " << old_epoch
             << ") peer=" << pp::logging::LogId(key.peer_identity_value);
  return {};
}

Roe<void> MeshDeliveryOrchestrator::PrepareDirectDispatch(const Thread& thread, const bool system_control) {
  // First initiate blocked when peer floor > 0 and payment rails unavailable.
  if (!system_control) {
    InitiationOffers offers(initiation_billing_, identity_);
    const auto due = offers.OfferTo(thread.peer_identity_value);
    if (!due) {
      return due.error();
    }
    if (*due && (*due)->amount_minor > 0) {
      offers.NoteOffered(thread.peer_identity_value, **due);
    } else if (*due) {
      offers.NoteOpen(thread.peer_identity_value); // free: a message to them opens the pair
    }
  }
  if (thread.kind == ThreadKind::Direct && thread.channel == ThreadChannel::E2ePublic) {
    if (auto restarted = StartNextEpochIfRestored(thread); !restarted) {
      return restarted.error();
    }
  }
  return {};
}

Roe<ThreadMessage> MeshDeliveryOrchestrator::SendUserMessage(const std::string& thread_id, const std::string& text,
                                                             const SendRelayOptions& options) {
  if (auto fits = ChatPayloadValidator::ValidateOutboundText(text); !fits) {
    return fits.error(); // before anything is stored
  }
  auto thread = store_.GetThread(thread_id);
  if (!thread) {
    return thread.error();
  }
  DirectSendGate gate;
  gate.direct_thread = *thread && (*thread)->kind == ThreadKind::Direct;
  if (gate.direct_thread) {
    gate.channel = (*thread)->channel;
    gate.peer_known = !(*thread)->peer_identity_value.empty();
    if (gate.channel == ThreadChannel::E2e) {
      gate.compromised = IsThreadCompromised(thread_id);
      gate.psk_ready = IsPskReadyToSend(thread_id);
    } else if (gate.channel == ThreadChannel::E2ePublic) {
      auto scope = public_lock_.GetKeyScope(thread_id);
      if (!scope) {
        return scope.error();
      }
      gate.locked_out = *scope == PublicKeyScope::LockedOut;
    }
  }
  if (auto allowed = CheckDirectSendAllowed(gate); !allowed) {
    return allowed.error();
  }
  // First initiate blocked when peer floor > 0 and payment rails unavailable.
  // System/control traffic (call invite, charge_required, …) must not hit this gate.
  const bool system_control = options.content_type && *options.content_type == ChatContentType::System;
  if (!system_control && (*thread)->channel == ThreadChannel::E2ePublic) {
    if (auto rotated = MaybeSendPublicAutoRekey(thread_id); !rotated) {
      return rotated.error();
    }
  }
  if (auto prepared = PrepareDirectDispatch(**thread, system_control); !prepared) {
    return prepared.error();
  }
  if (!system_control && (*thread)->kind == ThreadKind::Direct) {
    ResumeAwaitingIn(thread_id); // the chat's rows the start sends again go first: they were written first
  }
  ThreadMessage outbound = NewOutboundMessage(thread_id, text, options, util::GenerateUuid(), util::NowUnixMs());
  if (options.stored_payload_json) {
    outbound.payload_json = *options.stored_payload_json;
  }
  auto appended = AppendOutboundMessage(store_, store_, std::move(outbound));
  if (!appended) {
    return appended.error();
  }
  // What goes on the wire: the row as numbered, with everything the send carries.
  ThreadMessage wire = *appended;
  if (options.payload_json) {
    wire.payload_json = *options.payload_json;
  }
  if (options.update_preview) {
    (void)inbox_.UpdatePreview(thread_id, text);
  }

  if (auto dispatched = DispatchDirect(**thread, *appended, wire, options); !dispatched) {
    return FailOutbound(store_, *appended, dispatched.error());
  }

  // Always hop to UI — SendUserMessage runs on IO during membership fan-out (PublishMemberJoined).
  if (on_messages_changed_) {
    AppRuntime::PostUI([this]() { on_messages_changed_(); });
  }
  if (!system_control && (*thread)->channel == ThreadChannel::E2ePublic) {
    (void)public_lock_.NoteTraffic(thread_id);
    // Our other devices get their copy once the recipient's is accepted (MirrorDelivered), not now.
  }
  return *appended;
}

Roe<void> MeshDeliveryOrchestrator::DispatchDirect(const Thread& thread, const ThreadMessage& appended,
                                                   const ThreadMessage& wire, const SendRelayOptions& options) {
  auto identity = identity_.Get();
  if (!identity) {
    return identity.error();
  }
  const std::string amp_peer_key = thread.peer_identity_value;
  const std::optional<std::string> relay_recipient = RelayRecipientFor(amp_peer_key);
  const bool amp_reachable = AmpReaches(amp_peer_key);
  if (!relay_recipient && !amp_reachable) {
    return Error("Direct thread peer has no Account ID");
  }
  auto sender = OwnSender(*identity);
  if (!sender) {
    return sender.error();
  }
  // The relay delivers to the peer's Account ID, as Amp dials it.
  const std::string& route_party = amp_peer_key;
  // A public chat goes to each of the peer's devices on its card, each copy in its device pair; with no device known
  // yet (a first contact), or a key rotation of the account-level session, as one account copy.
  const bool rotating = options.key_init_b64 && !options.key_init_b64->empty();
  const std::vector<AccountCardDevice> devices = thread.channel == ThreadChannel::E2ePublic && !rotating
                                                     ? PeerDevices(amp_peer_key)
                                                     : std::vector<AccountCardDevice>{};
  /** `message`'s records with `copies`: our card beside them, or ahead of them when they leave it no room. */
  const auto records_of = [&](const ThreadMessage& message, const std::vector<RelayCopy>& copies) {
    return InRecordsWithCardAhead(
        copies.size(),
        [&](const CopyRange part, const bool card_shown) -> Roe<RelayEnvelope> {
          EnvelopeSender from = *sender;
          from.card_shown = card_shown;
          RelayEnvelope envelope = BuildDirectEnvelope(message, options, from, thread.channel, route_party,
                                                       PartOf(copies, part), NextRelayOrderKey());
          if (auto signed_ok = SignEnvelope(envelope); !signed_ok) {
            return signed_ok.error();
          }
          return envelope;
        },
        [&] { return delivery_.Lane().CardAheadOf(amp_peer_key); });
  };
  if (!devices.empty()) {
    // A device we have a live link to gets its copy over it (the relay if that fails — a record of its own); every
    // other device's copy shares one relay record to the account.
    std::optional<Error> failure;
    bool any = false;
    std::vector<RelayCopy> relay_copies;
    for (const AccountCardDevice& device : devices) {
      const PeerSessionKey pair = GroupE2ePayloadCodec::PairTargetKey(amp_peer_key, device.peer_id);
      if (auto restarted = StartNextPairEpochIfRestored(pair); !restarted) {
        log().warning << "device pair restart failed peer=" << pp::logging::LogId(amp_peer_key) << ": "
                      << restarted.error().message;
      }
      auto device_kem = RawKemPublicKey(device.kem_public_key_b64, "the device KEM key");
      auto copy = device_kem ? SealPairCopy(wire, identity->account_id, options, psk_store_, pair, *device_kem)
                             : Roe<PairCopy>(device_kem.error());
      if (!copy) {
        log().warning << "copy for device " << pp::logging::LogId(device.peer_id)
                      << " not sealed: " << copy.error().message;
        failure = copy.error();
        continue;
      }
      RelayCopy sealed_copy = DeviceCopy(device.peer_id, std::move(*copy));
      const bool linked = LinkedTo(device.peer_id);
      log().info << "chat copy message_id=" << appended.id << " device=" << pp::logging::LogId(device.peer_id)
                 << (linked ? " over its link" : " by relay");
      if (!linked) {
        relay_copies.push_back(std::move(sealed_copy));
        continue;
      }
      NoteMessageActivity(thread.id, device.peer_id);
      auto record = records_of(wire, {std::move(sealed_copy)}); // the relay may carry it after the link
      if (!record) {
        failure = record.error();
        continue;
      }
      delivery_.Outbox().Send(DeliveryRequest{.envelope = std::move(record->front()),
                                              .thread_id = thread.id,
                                              .message_id = appended.id,
                                              .amp_peer_key = device.peer_id,
                                              .relay_recipient = relay_recipient,
                                              .critical_lane = options.critical_lane,
                                              .copy_device = device.peer_id});
      any = true;
    }
    if (!relay_copies.empty()) {
      // The relay (it reaches every device); a peer not on our relay, over a link to one of its devices.
      auto records = records_of(wire, relay_copies);
      if (!records) {
        failure = records.error();
      } else {
        for (RelayEnvelope& envelope : *records) {
          delivery_.Outbox().Send(DeliveryRequest{.envelope = std::move(envelope),
                                                  .thread_id = thread.id,
                                                  .message_id = appended.id,
                                                  .amp_peer_key = relay_recipient ? std::string() : amp_peer_key,
                                                  .relay_recipient = relay_recipient,
                                                  .amp_fallback_key = amp_peer_key,
                                                  .critical_lane = options.critical_lane,
                                                  .copy_device = "relay"});
        }
        any = true;
      }
    }
    if (!any) {
      return failure.value_or(Error("No copy could be sealed"));
    }
  } else {
    auto sealed = SealDirectPayload(wire, DirectChatTargetOf(thread), identity->account_id, options, psk_store_,
                                    [this](const PeerSessionKey& key) { return PeerKemPublicKey(key); });
    if (!sealed) {
      return sealed.error();
    }
    auto record = records_of(appended, {AccountCopy(appended, std::move(*sealed))});
    if (!record) {
      return record.error();
    }
    // Amp dials the Account ID (invite listen multiaddrs / contact endpoints); the relay delivers to it.
    delivery_.Outbox().Send(DeliveryRequest{.envelope = std::move(record->front()),
                                            .thread_id = thread.id,
                                            .message_id = appended.id,
                                            .amp_peer_key = amp_peer_key,
                                            .relay_recipient = relay_recipient,
                                            .critical_lane = options.critical_lane});
  }
  return {};
}

Roe<void> MeshDeliveryOrchestrator::SendChargeRequired(const std::string& peer_identity,
                                                       const std::optional<int64_t> floor_minor) {
  if (peer_identity.empty()) {
    return Error("Missing peer identity");
  }
  if (!initiation_billing_) {
    return Error("Initiation billing unavailable");
  }
  auto identity = identity_.Get();
  if (!identity) {
    return Error("Local identity unavailable");
  }
  const int64_t floor = floor_minor.value_or(identity->initiation_floor);

  DirectChatTarget direct_target;
  direct_target.peer_identity_kind = ContactIdKindToString(core::ContactIdKind::Account);
  direct_target.peer_identity_value = peer_identity;
  direct_target.channel = ThreadChannel::E2ePublic;

  std::string contact_id;
  std::string dm_title = peer_identity;
  if (auto contact = contacts_.FindByIdentity(peer_identity, core::ContactIdKind::Account)) {
    if (*contact) {
      contact_id = (*contact)->id;
      dm_title = (*contact)->display_name.empty() ? (*contact)->server_nickname : (*contact)->display_name;
      if (dm_title.empty()) {
        dm_title = peer_identity;
      }
    }
  }

  auto thread = store_.FindOrCreateDirectThread(direct_target, contact_id, dm_title);
  if (!thread) {
    return thread.error();
  }

  ChargeRequiredDetail detail;
  detail.peer_identity = identity->account_id;
  detail.floor_minor = floor;
  detail.currency = kPaymentCurrencyId;
  auto detail_json = InitiationBillingCodec::EncodeChargeRequired(detail);
  if (!detail_json) {
    return detail_json.error();
  }

  SendRelayOptions opts;
  opts.content_type = ChatContentType::System;
  Object payload;
  payload.set("control_type", InitiationBillingCodec::ControlTypeToWire(InitiationBillingControlType::ChargeRequired));
  payload.set("detail", *detail_json);
  opts.payload_json = DumpJson(payload);
  opts.generation = "system";
  opts.update_preview = false;
  opts.critical_lane = true;
  opts.sender_contact_id = identity->account_id;

  auto sent = SendUserMessage(thread->id, "Charge required", opts);
  if (!sent) {
    return sent.error();
  }
  // Re-lock after send succeeds (send path skips initiation gate for system controls).
  (void)initiation_billing_->SetFloor(peer_identity, floor);
  (void)initiation_billing_->MarkClosed(peer_identity);
  log().info << "charge_required sent peer=" << pp::logging::LogId(peer_identity) << " floor=" << floor;
  return {};
}

Roe<ThreadMessage> MeshDeliveryOrchestrator::SendGroupMessage(const std::string& thread_id, const std::string& text,
                                                              const SendRelayOptions& options) {
  if (auto fits = ChatPayloadValidator::ValidateOutboundText(text); !fits) {
    return fits.error(); // before anything is stored
  }
  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread || (*thread)->kind != ThreadKind::Group || !(*thread)->group_id) {
    return Error("Not a group thread");
  }
  // A restored group checks its members before it sends (a stale roster would encrypt to someone removed since); a
  // group we were removed from is read-only. Refused before anything is stored.
  if (auto metadata = group_roster_.LoadMetadata(*(*thread)->group_id);
      metadata && *metadata && !group_roster_sync::MaySend(**metadata)) {
    switch ((*metadata)->sync_state) {
      case GroupSyncState::Removed:
        return Error(group_roster_sync::kGroupRemovedError);
      case GroupSyncState::Dissolved:
        return Error(group_roster_sync::kGroupDissolvedError);
      default:
        return Error(group_roster_sync::kGroupCheckingError);
    }
  }

  auto identity = identity_.Get();
  if (!identity || identity->account_id.empty()) {
    return Error("Local account identity unavailable");
  }

  auto members = group_roster_.ListMembers(*(*thread)->group_id);
  if (!members) {
    return members.error();
  }

  auto appended = AppendOutboundMessage(
      store_, store_, NewOutboundMessage(thread_id, text, options, util::GenerateUuid(), util::NowUnixMs()));
  if (!appended) {
    return appended.error();
  }
  const ThreadMessage& message = *appended;
  if (options.update_preview) {
    (void)inbox_.UpdatePreview(thread_id, text);
  }

  if (auto dispatched = DispatchGroup(**thread, message, text, options, *members, *identity); !dispatched) {
    return FailOutbound(store_, *appended, dispatched.error());
  }
  if (on_messages_changed_) {
    AppRuntime::PostUI([this]() { on_messages_changed_(); });
  }
  // Our other devices get their copy once a member's is accepted (MirrorDelivered), not now.
  return *appended;
}

Roe<void> MeshDeliveryOrchestrator::DispatchGroup(const Thread& thread, const ThreadMessage& message,
                                                  const std::string& text, const SendRelayOptions& options,
                                                  const std::vector<GroupRosterMember>& members,
                                                  const LocalIdentity& identity) {
  if (auto sent = SendGroupCopies(thread, message, text, options, members, identity); !sent) {
    return sent.error();
  }
  return {};
}

LateTakes MeshDeliveryOrchestrator::LateCopyTakes(const LateCopies::Late& late) {
  // relay_records_test.cpp holds this to what is sent.
  constexpr size_t kRecordFields = 5 * 1024; // the envelope's own and its signature
  constexpr size_t kCopyFields = 2 * 1024;   // a copy's own and the session's opener
  size_t record = kRecordFields;
  if (late.with_card) {
    if (auto card = own_cards_.Card(util::NowUnixMs())) {
      record += DumpJson(AccountCardToJson(*card)).size();
    }
  }
  const size_t devices = std::max<size_t>(PeerDevices(late.member.member_identity).size(), 1);
  const size_t plain = late.message.text.size() + late.message.payload_json.size();
  const size_t copy = kCopyFields + plain / 3 * 4; // sealed, as base64
  const size_t room = record + copy < kMaxRelayRecordBytes ? (kMaxRelayRecordBytes - record) / copy : 1;
  const size_t records = (devices + room - 1) / room;
  return {.bytes = records * record + devices * copy, .records = records};
}

Roe<size_t> MeshDeliveryOrchestrator::SendLateCopy(const LateCopies::Late& late) {
  auto identity = identity_.Get();
  if (!identity || identity->account_id.empty()) {
    return Error("Local account identity unavailable");
  }
  SendRelayOptions options = copy_ask::ResendOptions(late.message);
  options.update_preview = false;
  return SendGroupCopies(late.thread, late.message, late.message.text, options, {late.member}, *identity,
                         /*card_shown=*/!late.with_card);
}

Roe<size_t> MeshDeliveryOrchestrator::SendGroupCopies(const Thread& thread, const ThreadMessage& message,
                                                      const std::string& text, const SendRelayOptions& options,
                                                      const std::vector<GroupRosterMember>& members,
                                                      const LocalIdentity& identity, const bool card_shown) {
  size_t sends = 0;
  // One copy per member device on the member's card, each numbered in its device pair; a member we know no device of
  // yet gets one account copy.
  std::vector<GroupMemberTarget> targets;
  for (const GroupRosterMember& member : members) {
    if (member.member_identity == identity.account_id) {
      continue;
    }
    std::vector<std::string> devices;
    for (const AccountCardDevice& device : PeerDevices(member.member_identity)) {
      devices.push_back(device.peer_id);
    }
    if (devices.empty()) {
      devices.emplace_back();
    }
    for (const std::string& device : devices) {
      GroupMemberTarget target;
      target.member_identity = member.member_identity;
      target.target_key = GroupE2ePayloadCodec::PairTargetKey(member.member_identity, device);
      // A pair this device lost its count in restarts first, as a 1:1 send does.
      if (auto restarted = StartNextPairEpochIfRestored(target.target_key); !restarted) {
        log().warning << "group send: pair restart failed peer=" << pp::logging::LogId(member.member_identity) << ": "
                      << restarted.error().message;
      }
      auto pair = psk_store_.Load(target.target_key);
      target.session_epoch = pair && pair->has_value() ? (*pair)->session_epoch : 1;
      auto seq =
          group_roster_.AllocateMemberSeq(*thread.group_id, member.member_identity, target.session_epoch, device);
      if (!seq) {
        return seq.error();
      }
      if (auto within = CheckOwnNumber(*seq); !within) {
        return within.error();
      }
      target.sender_seq = *seq;
      targets.push_back(std::move(target));
    }
  }

  auto resolve_kem = [this](const PeerSessionKey& key) { return PeerKemPublicKey(key); };

  std::optional<std::vector<uint8_t>> rich_plaintext;
  // Rich content, or a text with marked ranges (mentions): the whole ChatPayload, not the bare text.
  if ((options.content_type && *options.content_type != ChatContentType::Text) ||
      !text_spans::FromPayloadJson(message.payload_json).empty()) {
    auto plaintext = ChatPayloadCodec::EncodeToRow(message);
    if (!plaintext) {
      return plaintext.error();
    }
    rich_plaintext = std::move(*plaintext);
  }

  const std::string group_id = *thread.group_id;
  // Every copy says which roster we hold, so a member behind or ahead of us notices.
  auto encrypted = GroupE2ePayloadCodec::EncryptForMembers(
      text, group_id, identity.account_id, message.id, message.timestamp, targets, psk_store_, resolve_kem,
      rich_plaintext, group_roster_sync::CopyState(group_roster_, group_id));
  if (!encrypted) {
    if (groups_) {
      for (const GroupMemberTarget& target : targets) {
        groups_->MarkMemberUnreachable(group_id, target.member_identity);
      }
    }
    return encrypted.error();
  }

  if (groups_) {
    for (const std::string& failed_id : encrypted->failed_member_identities) {
      groups_->MarkMemberUnreachable(group_id, failed_id);
    }
  }

  // Each copy goes as a direct message does: over a link to its device (or one of the member's, for an account
  // copy), else the relay to the member's Account ID (DeliveryOutbox). The row is marked once a copy is out.
  auto sender = OwnSender(identity);
  if (!sender) {
    return sender.error();
  }
  sender->card_shown = card_shown;
  bool any_missed = !encrypted->failed_member_identities.empty();
  if (late_ && StoredResendAllowed(thread, message)) {
    // A member with no card here got nothing: kept before anyone is told, and sent once their card is known.
    const std::set<std::string> failed(encrypted->failed_member_identities.begin(),
                                       encrypted->failed_member_identities.end());
    for (const std::string& member : failed) {
      if (!CardKept(member)) {
        late_->Missed(group_id, member, message);
      }
    }
  }
  // Per member: copies for devices we have a live link to go over it, the rest in one relay record.
  std::map<std::string, std::vector<RelayCopy>> relay_copies;
  std::vector<std::string> members_in_order;
  for (size_t i = 0; i < targets.size() && i < encrypted->copies.size(); ++i) {
    if (!encrypted->copies[i]) {
      continue;
    }
    const GroupMemberTarget& target = targets[i];
    const std::string& recipient = target.member_identity;
    const std::string& device = target.target_key.peer_device;
    RelayCopy copy;
    copy.recipient_device = device;
    copy.session_epoch = target.session_epoch;
    copy.sender_seq = target.sender_seq;
    copy.key_init_b64 = encrypted->copies[i]->key_init_b64;
    copy.payload_b64 = encrypted->copies[i]->payload_b64;
    if (device.empty() || !LinkedTo(device)) {
      if (relay_copies.find(recipient) == relay_copies.end()) {
        members_in_order.push_back(recipient);
      }
      relay_copies[recipient].push_back(std::move(copy));
      continue;
    }
    RelayEnvelope envelope = BuildGroupMemberEnvelope(message, options, *sender, group_id, recipient, {std::move(copy)},
                                                      NextRelayOrderKey());
    if (auto signed_ok = SignEnvelope(envelope); !signed_ok) {
      MarkGroupMemberMissed(group_id, recipient);
      any_missed = true;
      continue;
    }
    ++sends;
    delivery_.Outbox().Send(DeliveryRequest{.envelope = std::move(envelope),
                                            .thread_id = thread.id,
                                            .message_id = message.id,
                                            .amp_peer_key = device,
                                            .relay_recipient = RelayRecipientFor(recipient),
                                            .group_member = recipient});
  }
  for (const std::string& recipient : members_in_order) {
    const std::optional<std::string> relay_recipient = RelayRecipientFor(recipient);
    if (!relay_recipient && !AmpReaches(recipient)) {
      MarkGroupMemberMissed(group_id, recipient);
      any_missed = true;
      continue;
    }
    const std::vector<RelayCopy>& copies = relay_copies[recipient];
    auto records = InRelayRecords(copies.size(), [&](const CopyRange part) -> Roe<RelayEnvelope> {
      RelayEnvelope envelope = BuildGroupMemberEnvelope(message, options, *sender, group_id, recipient,
                                                        PartOf(copies, part), NextRelayOrderKey());
      if (auto signed_ok = SignEnvelope(envelope); !signed_ok) {
        return signed_ok.error();
      }
      return envelope;
    });
    if (!records) {
      MarkGroupMemberMissed(group_id, recipient);
      any_missed = true;
      continue;
    }
    for (RelayEnvelope& envelope : *records) {
      ++sends;
      delivery_.Outbox().Send(DeliveryRequest{.envelope = std::move(envelope),
                                              .thread_id = thread.id,
                                              .message_id = message.id,
                                              .amp_peer_key = relay_recipient ? std::string() : recipient,
                                              .relay_recipient = relay_recipient,
                                              .amp_fallback_key = recipient,
                                              .group_member = recipient});
    }
  }
  if (any_missed) {
    NotifyGroupMembersMissed(thread.id, message.id);
  }
  return sends;
}

void MeshDeliveryOrchestrator::MarkGroupMemberMissed(const std::string& group_id, const std::string& member) {
  if (groups_) {
    groups_->MarkMemberUnreachable(group_id, member);
  }
}

void MeshDeliveryOrchestrator::NotifyGroupMembersMissed(const std::string& thread_id, const std::string& message_id) {
  DeliveryNotice notice;
  notice.kind = DeliveryNotice::Kind::GroupMembersMissed;
  notice.thread_id = thread_id;
  notice.message_id = message_id;
  AppRuntime::PostUI([this, notice]() {
    if (on_delivery_notice_) {
      on_delivery_notice_(notice);
    }
  });
}

namespace {

LateCopies::End LateEndOf(const DeliveryOutcome& outcome) {
  if (outcome.ok) {
    return outcome.transport == MessageTransport::Direct ? LateCopies::End::OutDirect : LateCopies::End::Out;
  }
  if (outcome.retrying) {
    return LateCopies::End::Trying;
  }
  return outcome.refused ? LateCopies::End::Refused : LateCopies::End::NotNow;
}

} // namespace

void MeshDeliveryOrchestrator::ApplyGroupMemberOutcome(const DeliveryOutcome& outcome) {
  auto thread = store_.GetThread(outcome.thread_id);
  const std::optional<std::string> group_id =
      thread && *thread && (*thread)->group_id ? (*thread)->group_id : std::nullopt;
  const bool late =
      late_ && group_id && late_->Ended(*group_id, outcome.group_member, outcome.message_id, LateEndOf(outcome));
  if (!outcome.ok) {
    if (!late) { // a late copy's member was marked, and its sender told, when the message was sent
      if (group_id) {
        MarkGroupMemberMissed(*group_id, outcome.group_member);
      }
      NotifyGroupMembersMissed(outcome.thread_id, outcome.message_id);
    }
    // The last member's copy to end, with none out: the message failed (a group's reason is not told per row).
    if (MarkRow(outcome, delivery_.Outbox().SendStartedMs(outcome.message_id).has_value()).changed &&
        on_messages_changed_) {
      AppRuntime::PostUI([this]() { on_messages_changed_(); });
    }
    if (!late) { // a late copy that went to none of the member's devices goes again whole
      NoteReach(outcome);
    }
    return;
  }
  if (groups_ && group_id) {
    groups_->ClearMemberUnreachable(*group_id, outcome.group_member);
  }
  if (late_ && !late) {
    late_->GoTo(outcome.group_member); // their mailbox takes mail: what waits for them goes too
  }
  // The first copy out marks the row; one member's failure does not unmark it.
  const RowMarkResult row = MarkRow(outcome, false);
  if (row.delivered_now) {
    MirrorDelivered(outcome.thread_id, outcome.message_id);
  }
  if (row.changed && on_messages_changed_) {
    AppRuntime::PostUI([this]() { on_messages_changed_(); });
  }
  NoteReach(outcome);
}

namespace {

Roe<ThreadMessage> SendAnnotationReaction(MeshDeliveryOrchestrator& mesh_messaging, IThreadStore& store,
                                          const std::string& thread_id, const std::string& target_message_id,
                                          const std::string& emoji, const char* annotation_type) {
  if (target_message_id.empty()) {
    return Error("Missing target message");
  }
  const bool retract = std::string(annotation_type) == kAnnotationTypeRetract;
  const std::string trimmed = retract ? std::string() : NormalizeEmojiKey(emoji);
  if (trimmed.empty() && !retract) {
    return Error("Empty reaction");
  }
  auto has_target = store.HasMessageId(thread_id, target_message_id);
  if (!has_target) {
    return has_target.error();
  }
  if (!*has_target) {
    return Error("Target message not found");
  }

  SendRelayOptions opts;
  opts.content_type = ChatContentType::Annotation;
  opts.payload_json = BuildReactionPayloadJson(annotation_type, target_message_id, trimmed);
  opts.update_preview = false;
  const std::string display_text = (annotation_type == kAnnotationTypeReactionClear) ? std::string{} : trimmed;

  auto thread = store.GetThread(thread_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread) {
    return Error("Thread not found");
  }
  if ((*thread)->kind == ThreadKind::Group) {
    return mesh_messaging.SendGroupMessage(thread_id, display_text, opts);
  }
  return mesh_messaging.SendUserMessage(thread_id, display_text, opts);
}

} // namespace

Roe<ThreadMessage> MeshDeliveryOrchestrator::SendReaction(const std::string& thread_id,
                                                          const std::string& target_message_id,
                                                          const std::string& emoji) {
  return SendAnnotationReaction(*this, store_, thread_id, target_message_id, emoji, kAnnotationTypeReaction);
}

Roe<ThreadMessage> MeshDeliveryOrchestrator::ClearReaction(const std::string& thread_id,
                                                           const std::string& target_message_id,
                                                           const std::string& emoji) {
  return SendAnnotationReaction(*this, store_, thread_id, target_message_id, emoji, kAnnotationTypeReactionClear);
}

Roe<ThreadMessage> MeshDeliveryOrchestrator::SendRetract(const std::string& thread_id,
                                                         const std::string& target_message_id) {
  return SendAnnotationReaction(*this, store_, thread_id, target_message_id, std::string(), kAnnotationTypeRetract);
}

Roe<ThreadMessage> MeshDeliveryOrchestrator::SendEdit(const std::string& thread_id,
                                                      const std::string& target_message_id, const std::string& text,
                                                      const std::string& message_id, const int64_t sent_at_ms) {
  if (target_message_id.empty() || text.empty()) {
    return Error("Nothing to edit");
  }
  auto thread = store_.GetThread(thread_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread) {
    return Error("Thread not found");
  }
  const SendRelayOptions options = EditSendOptions(target_message_id, text, message_id, sent_at_ms);
  if ((*thread)->kind == ThreadKind::Group) {
    return SendGroupMessage(thread_id, text, options);
  }
  return SendUserMessage(thread_id, text, options);
}

void MeshDeliveryOrchestrator::CancelPendingSend(const std::string& message_id) {
  delivery_.Outbox().Cancel(message_id);
  if (late_) {
    late_->Cancelled(message_id);
  }
}

Roe<bool> MeshDeliveryOrchestrator::ResendStoredMessage(const std::string& thread_id, const std::string& message_id) {
  std::lock_guard resend_lock(stored_resend_mu_);
  if (delivery_.Outbox().SendStartedMs(message_id)) {
    return false; // still being tried: never a second send beside it
  }
  auto thread = store_.GetThread(thread_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread) {
    return Error("Thread not found");
  }
  auto row = store_.GetMessage(thread_id, message_id);
  if (!row) {
    return row.error();
  }
  if (!*row) {
    return Error("Message not found");
  }
  ThreadMessage message = **row;
  message.thread_id = thread_id;
  auto identity = identity_.Get();
  if (!identity || identity->account_id.empty()) {
    return Error("Local account identity unavailable");
  }
  // A Fact of ours (a group's event in its 1:1 chat, an invitation) goes again as a message the person sent does.
  const bool fact = StoredFactResendAllowed(**thread, message, identity->account_id);
  if (!fact && !StoredResendAllowed(**thread, message)) {
    return Error("This message is not sent again");
  }
  if (message.delivery == MessageDelivery::Relayed) {
    return Error("Already delivered");
  }
  std::vector<GroupRosterMember> members;
  if ((*thread)->kind == ThreadKind::Group) {
    // As a first send: a group we were removed from, or one still being checked, sends nothing.
    if (auto metadata = group_roster_.LoadMetadata(*(*thread)->group_id);
        metadata && *metadata && !group_roster_sync::MaySend(**metadata)) {
      switch ((*metadata)->sync_state) {
        case GroupSyncState::Removed:
          return Error(group_roster_sync::kGroupRemovedError);
        case GroupSyncState::Dissolved:
          return Error(group_roster_sync::kGroupDissolvedError);
        default:
          return Error(group_roster_sync::kGroupCheckingError);
      }
    }
    auto listed = group_roster_.ListMembers(*(*thread)->group_id);
    if (!listed) {
      return listed.error();
    }
    members = std::move(*listed);
  } else {
    DirectSendGate gate;
    gate.direct_thread = true;
    gate.channel = (*thread)->channel;
    gate.peer_known = !(*thread)->peer_identity_value.empty();
    auto scope = public_lock_.GetKeyScope(thread_id);
    if (!scope) {
      return scope.error();
    }
    gate.locked_out = *scope == PublicKeyScope::LockedOut;
    if (auto allowed = CheckDirectSendAllowed(gate); !allowed) {
      return allowed.error();
    }
    // As a first send: the initiation billing gate (a recipient that charges, and no way to pay: refused here as a new
    // send is, never sent blindly), and a pair restored without our numbering starting its next epoch.
    if (auto prepared = PrepareDirectDispatch(**thread, /*system_control=*/fact); !prepared) {
      if (message.delivery == MessageDelivery::Pending) {
        (void)FailOutbound(store_, message, prepared.error()); // the start's resume: red, not left queued
      }
      return prepared.error();
    }
  }
  // Queued again before anything goes: the clock shows, and a restart before it is through finds it to send.
  auto queued = store_.UpdateMessageDelivery(thread_id, message_id, MessageDelivery::Pending, std::nullopt,
                                             /*unless_delivered=*/true);
  if (!queued) {
    return queued.error();
  }
  if (!*queued) {
    return Error("Already delivered");
  }
  message.delivery = MessageDelivery::Pending;
  // What the stored row's send carried (its content beyond the text), as a copy asked for is sealed again. It wakes
  // nobody (a re-sent copy does not wake): a recipient that has it would get a second "new message" alert; one
  // that does not gets it at its next poll, when the app opens, or with the next message that wakes it.
  SendRelayOptions options = copy_ask::ResendOptions(message);
  options.update_preview = false;
  const Roe<void> dispatched = (*thread)->kind == ThreadKind::Group
                                   ? DispatchGroup(**thread, message, message.text, options, members, *identity)
                                   : DispatchDirect(**thread, message, message, options);
  if (!dispatched) {
    (void)FailOutbound(store_, message, dispatched.error());
    return dispatched.error();
  }
  log().info << "sent again as itself message_id=" << message_id << " thread=" << thread_id;
  if (on_messages_changed_) {
    AppRuntime::PostUI([this]() { on_messages_changed_(); });
  }
  return true;
}

std::optional<int64_t> MeshDeliveryOrchestrator::SendStartedMs(const std::string& message_id) const {
  if (auto started = delivery_.Outbox().SendStartedMs(message_id)) {
    return started;
  }
  std::lock_guard lock(resume_mu_);
  for (const QueuedRow& row : awaiting_resume_) {
    if (row.message_id == message_id) {
      return created_mono_ms_; // the start sends it again: queued, not red, before it is handed over
    }
  }
  return std::nullopt;
}

void MeshDeliveryOrchestrator::PrimeQueuedResume() {
  {
    std::lock_guard lock(resume_mu_);
    if (resume_primed_) {
      return;
    }
    resume_primed_ = true;
  }
  auto identity = identity_.Get();
  const QueuedResumePlan plan = PlanQueuedResume(
      store_, util::NowUnixMs(), created_ms_,
      [this](const std::string& message_id) { return delivery_.Outbox().SendStartedMs(message_id).has_value(); },
      identity ? identity->account_id : std::string());
  size_t given_up = 0;
  for (const QueuedRow& row : plan.give_up) {
    // Too old to turn up by itself now: failed (the red mark; a tap sends it).
    if (auto failed = store_.UpdateMessageDelivery(row.thread_id, row.message_id, MessageDelivery::Failed, std::nullopt,
                                                   /*unless_delivered=*/true);
        failed && *failed) {
      ++given_up;
    }
  }
  {
    std::lock_guard lock(resume_mu_);
    awaiting_resume_ = plan.resend;
  }
  if (!plan.resend.empty() || given_up > 0) {
    log().info << "after the start: " << plan.resend.size() << " queued message(s) to send again, " << given_up
               << " too old (failed)";
  }
}

void MeshDeliveryOrchestrator::ResumeAwaitingIn(const std::string& thread_id) {
  std::vector<QueuedRow> rows;
  {
    std::lock_guard lock(resume_mu_);
    for (const QueuedRow& row : awaiting_resume_) {
      if (row.thread_id == thread_id) {
        rows.push_back(row);
      }
    }
  }
  for (const QueuedRow& row : rows) {
    // As ResumeQueuedSends, in its order (PlanQueuedResume: as written): handed over before the new send is.
    if (auto sent = ResendStoredMessage(row.thread_id, row.message_id); !sent) {
      log().info << "queued message not sent again message_id=" << row.message_id << ": " << sent.error().message;
    }
    std::lock_guard lock(resume_mu_);
    std::erase(awaiting_resume_, row);
  }
}

void MeshDeliveryOrchestrator::ResumeQueuedSends() {
  PrimeQueuedResume();
  std::vector<QueuedRow> rows;
  {
    std::lock_guard lock(resume_mu_);
    rows = awaiting_resume_;
  }
  size_t resent = 0;
  for (const QueuedRow& row : rows) {
    auto sent = ResendStoredMessage(row.thread_id, row.message_id);
    if (sent && *sent) {
      ++resent;
    } else if (!sent) {
      log().info << "queued message not sent again message_id=" << row.message_id << ": " << sent.error().message;
    }
    // Handed to the outbox (its own clock from now on), already under way, or not sent (red): no longer awaited.
    std::lock_guard lock(resume_mu_);
    std::erase(awaiting_resume_, row);
  }
  if (!rows.empty()) {
    log().info << "after the start: " << resent << " of " << rows.size() << " queued message(s) sent again";
    if (on_messages_changed_) {
      AppRuntime::PostUI([this]() { on_messages_changed_(); });
    }
  }
}

void MeshDeliveryOrchestrator::PollAndMerge() {
  SyncInboxFromWake(false);
}

void MeshDeliveryOrchestrator::SyncInboxFromWake(const bool force) {
  // The first sync with a relay after the start: what was queued when the app last stopped goes again.
  if (delivery_.PreferredRelay() && !queued_sends_resumed_.exchange(true)) {
    AppRuntime::PostWorkerNormal([this]() { ResumeQueuedSends(); });
    if (late_) {
      late_->Start();
    }
  }
  if (owed_) {
    owed_->LinksUp();
  }
  delivery_.SyncInbox(force); // what the outbox holds goes again, then the inboxes are polled
}

void MeshDeliveryOrchestrator::TakeRelayBatch(const RelayInboxCoordinator::Batch& batch,
                                              const std::string& local_account_id) {
  RelayIngestNotes notes;
  {
    // Two relays may carry the same message: one batch at a time, so the second copy finds the first one stored.
    std::lock_guard lock(relay_ingest_mu_);
    const std::string relay_key = RelayOriginKey(batch.origin);
    for (RelayEnvelope envelope : batch.messages) {
      envelope.read_from_relay = relay_key;
      IngestRelayEnvelope(envelope, local_account_id, notes);
    }
  }
  PostRelayIngestNotes(std::move(notes));
}

void MeshDeliveryOrchestrator::IngestRelayEnvelope(const RelayEnvelope& envelope, const std::string& local_account_id,
                                                   RelayIngestNotes& notes) {
  if (RemovedHere(envelope, local_account_id)) {
    return;
  }
  const RelayReceiveOutcome outcome = receive_pipeline_->ProcessEnvelope(envelope, local_account_id);
  if (NoteReadFromRelay(envelope, outcome)) {
    notes.changed = true; // a copy through another relay changes nothing else
  }
  if (outcome.in_place) {
    inbox_.NotifyChatOrderMoved(outcome.thread_id);
  }
  NoteVerifiedSender(envelope, outcome.sender_verified);
  FollowUpMembershipAfterIngest(groups_, outcome);
  if (outcome.from_sibling && on_sibling_notice_) {
    on_sibling_notice_();
  }
  MaybeSurfaceReceiveFailure(outcome);
  if (outcome.missing_copy) {
    NoteMissingCopy(*outcome.missing_copy);
  }
  if (outcome.show_card_to) {
    ShowCardTo(*outcome.show_card_to);
  }
  if (outcome.replay_held_from) {
    ReplayHeldControl(*outcome.replay_held_from);
  }
  // In a private chat only a message that opens a gap asks: the others find it asked for.
  if (envelope.route.channel == ThreadChannel::E2e ? outcome.opened_gap
                                                   : outcome.decision == IngestDecision::AcceptGap) {
    auto thread = store_.FindDirectThread(InboundTargetFromEnvelope(envelope));
    if (thread && *thread) {
      MaybeRepairGap((*thread)->id, envelope);
    }
  }
  if (auto notice = NoticeGroupDissolved(outcome)) {
    notes.background_notices.push_back(std::move(*notice));
  }
  if (!outcome.persisted) {
    return;
  }
  notes.changed = true;
  if (outcome.thread_id.empty()) {
    return;
  }
  if (outcome.suppress_inbox_chrome) {
    // Call MediaKey / SFU / roster — apply side effects only; do not bump sidebar/unread. A sibling's sent attachment
    // still has its bytes fetched, as a received one does.
    if (outcome.sibling_copy) {
      NoteSiblingCopy(outcome);
    }
    if (auto notice = NoteEventAboutUs(outcome)) {
      notes.background_notices.push_back(std::move(*notice));
    }
    return;
  }
  std::optional<std::string> preview;
  if (outcome.persisted_message && !outcome.in_place) {
    preview = outcome.persisted_message->text;
  }
  inbox_.OnInboundMessagePersisted(outcome.thread_id, preview, AppLifecycle::IsUserAttentive());
  for (auto& id : NoteInbound(envelope.message_id, outcome)) {
    notes.inbound_messages.emplace_back(std::move(id), outcome.thread_id);
  }
  MaybeEnqueueAttachmentDownload(outcome);
  NoteMention(outcome, local_account_id);
  if (auto notice = BackgroundNoticeFor(outcome, local_account_id)) {
    notes.background_notices.push_back(std::move(*notice));
  }
}

bool MeshDeliveryOrchestrator::RemovedHere(const RelayEnvelope& envelope, const std::string& local_account_id) const {
  auto removed =
      store_.WasMessageRemoved(RemovedMessageSender(envelope.sender_contact_id, local_account_id), envelope.message_id);
  if (!removed || !*removed) {
    return false;
  }
  log().info << "drop message_id=" << envelope.message_id << ": its chat was cleared or deleted here";
  return true;
}

void MeshDeliveryOrchestrator::PostRelayIngestNotes(RelayIngestNotes notes) {
  if (notes.changed && on_messages_changed_) {
    AppRuntime::PostUI([this]() { on_messages_changed_(); });
  }
  if (!notes.inbound_messages.empty()) {
    // The handler is checked on the UI thread: it may be wired (after unlock) between here and there.
    AppRuntime::PostUI([this, inbound = std::move(notes.inbound_messages)]() {
      if (!on_inbound_message_) {
        return;
      }
      for (const auto& [message_id, thread_id] : inbound) {
        on_inbound_message_(message_id, thread_id);
      }
    });
  }
  if (!notes.background_notices.empty() && on_background_unread_) {
    AppRuntime::PostUI([this, notices = std::move(notes.background_notices)]() mutable {
      for (auto& notice : notices) {
        on_background_unread_(std::move(notice.title), std::move(notice.body), std::move(notice.thread_id),
                              notice.mentions_us);
      }
    });
  }
}

void MeshDeliveryOrchestrator::SetAttachmentDownloads(AttachmentFetchWorkflow* downloads) {
  attachment_downloads_ = downloads;
  if (chat_sync_) {
    chat_sync_->SetAttachmentDownloads(downloads);
  }
}

bool MeshDeliveryOrchestrator::AttachAmpTransports(std::function<void(std::function<void()>)> worker_post) {
  // A re-attach is a detach followed by an attach: what holds the transports lets go of them first, whatever the
  // attach does next (the network moves its own transports off a node it is about to let go of).
  if (chat_sync_) {
    chat_sync_->SetPeerHistoryClient({});
  }
  card_service_.Attach(nullptr);
  if (!network_->Attach(std::move(worker_post))) {
    return false;
  }
  if (chat_sync_) {
    chat_sync_->SetPeerHistoryClient(network_->History());
  }
  card_service_.Attach(network_->AccountCards());
  // Once a start, with other devices on our list: they hear our card again (a notice lost to a restart). A
  // mesh that comes up again later (network change, foreground) does not repeat it for the same card (that was one
  // notice per bring-up, each refused and retried).
  AppRuntime::PostWorkerNormal([this]() {
    if (auto card = own_cards_.Card(util::NowUnixMs());
        card && card->devices.size() > 1 && siblings_told_card_at_.exchange(card->issued_at) != card->issued_at) {
      NotifySiblings();
    }
  });
  return true;
}

void MeshDeliveryOrchestrator::DetachAmpTransports() {
  if (chat_sync_) {
    chat_sync_->SetPeerHistoryClient({});
  }
  card_service_.Attach(nullptr);
  network_->Detach();
}

void MeshDeliveryOrchestrator::SetOnSiblingCopy(std::function<void(const ThreadMessage&)> callback) {
  on_sibling_copy_ = std::move(callback);
}

void MeshDeliveryOrchestrator::NoteSiblingCopy(const RelayReceiveOutcome& outcome) {
  MaybeEnqueueAttachmentDownload(outcome);
  if (on_sibling_copy_ && outcome.persisted_message) {
    on_sibling_copy_(*outcome.persisted_message);
  }
}

void MeshDeliveryOrchestrator::MaybeEnqueueAttachmentDownload(const RelayReceiveOutcome& outcome) {
  // The stored, decrypted message — never the wire payload (ciphertext on every chat channel).
  if (!attachment_downloads_ || !outcome.persisted_message ||
      outcome.persisted_message->content_type != ChatContentType::Attachment || outcome.thread_id.empty()) {
    return;
  }
  attachment_downloads_->EnqueueFromMessage(outcome.thread_id, *outcome.persisted_message);
}

void MeshDeliveryOrchestrator::NotifyMessagesChanged() {
  if (on_messages_changed_) {
    AppRuntime::PostUI([this]() {
      if (on_messages_changed_) {
        on_messages_changed_();
      }
    });
  }
}

void MeshDeliveryOrchestrator::SetOnMessagesChanged(std::function<void()> callback) {
  on_messages_changed_ = std::move(callback);
}

void MeshDeliveryOrchestrator::SetOnDeliveryNotice(std::function<void(const DeliveryNotice&)> callback) {
  on_delivery_notice_ = std::move(callback);
}

std::vector<std::string> MeshDeliveryOrchestrator::NoteInbound(const std::string& message_id,
                                                               const RelayReceiveOutcome& outcome) {
  std::vector<std::string> ids{message_id};
  inbound_threads_.Remember(message_id, outcome.thread_id);
  if (outcome.persisted_message) {
    // A missed 1:1 call reaches the callee as the caller's summary; the call alert's tap names the call id.
    const auto payload = TryParseObject(outcome.persisted_message->payload_json);
    if (payload && payload->getString("control_type") == std::optional<std::string>("call_summary")) {
      const auto detail = TryParseObject(payload->getString("detail").value_or(""));
      if (auto call_id = detail ? detail->getString("call_id") : std::nullopt; call_id && !call_id->empty()) {
        inbound_threads_.Remember(*call_id, outcome.thread_id);
        ids.push_back(std::move(*call_id));
      }
    }
  }
  return ids;
}

void MeshDeliveryOrchestrator::SetOnInboundMessage(std::function<void(std::string, std::string)> callback) {
  on_inbound_message_ = std::move(callback);
}

void MeshDeliveryOrchestrator::SetOnBackgroundUnread(
    std::function<void(std::string, std::string, std::string, bool)> callback) {
  on_background_unread_ = std::move(callback);
}

std::optional<MeshDeliveryOrchestrator::BackgroundNotice> MeshDeliveryOrchestrator::NoteEventAboutUs(
    const RelayReceiveOutcome& outcome) {
  if (outcome.about_us == RelayReceiveOutcome::AboutUs::None || outcome.about_us_group_thread_id.empty()) {
    return std::nullopt;
  }
  const std::string text =
      Localized(outcome.about_us == RelayReceiveOutcome::AboutUs::Removed ? "chat.group_event.you_removed"
                                                                          : "chat.group_event.full");
  inbox_.OnLocalEvent(outcome.about_us_group_thread_id, text, AppLifecycle::IsUserAttentive());
  if (AppLifecycle::IsUserAttentive()) {
    return std::nullopt;
  }
  BackgroundNotice notice;
  notice.title = Localized("notification.new_message");
  if (auto thread = store_.GetThread(outcome.about_us_group_thread_id); thread && *thread) {
    if (std::string label = inbox_.ResolveThreadLabel(**thread).title; !label.empty()) {
      notice.title = std::move(label);
    }
  }
  notice.body = text;
  notice.thread_id = outcome.about_us_group_thread_id;
  return notice;
}

std::optional<MeshDeliveryOrchestrator::BackgroundNotice> MeshDeliveryOrchestrator::BackgroundNoticeFor(
    const RelayReceiveOutcome& outcome, const std::string& local_account) {
  // The user is away (minimized, another window focused, a phone in the background): every chat notifies, the
  // one left open too — it is not being looked at.
  if (outcome.thread_id.empty() || AppLifecycle::IsUserAttentive()) {
    return std::nullopt;
  }
  BackgroundNotice notice;
  notice.title = Localized("notification.new_message");
  if (auto thread = store_.GetThread(outcome.thread_id); thread && *thread) {
    if (std::string label = inbox_.ResolveThreadLabel(**thread).title; !label.empty()) {
      notice.title = std::move(label);
    }
  }
  const std::string preview = outcome.persisted_message ? outcome.persisted_message->text : std::string();
  notice.body = preview.empty() ? Localized("notification.new_message_body") : preview;
  notice.thread_id = outcome.thread_id;
  notice.mentions_us =
      outcome.persisted_message && InboundMentionsUs(outcome.thread_id, *outcome.persisted_message, local_account);
  return notice;
}

std::optional<MeshDeliveryOrchestrator::BackgroundNotice> MeshDeliveryOrchestrator::NoticeGroupDissolved(
    const RelayReceiveOutcome& outcome) {
  if (!outcome.dissolved_group_thread_id) {
    return std::nullopt;
  }
  return NoticeGroupDissolvedIn(*outcome.dissolved_group_thread_id);
}

std::optional<MeshDeliveryOrchestrator::BackgroundNotice> MeshDeliveryOrchestrator::NoticeGroupDissolvedIn(
    const std::string& thread_id) {
  // In the reader's language: the preview is kept as written, the notice shown once.
  return NoticeLocalEvent(thread_id, Localized("chat.group.dissolved_preview"));
}

std::optional<MeshDeliveryOrchestrator::BackgroundNotice> MeshDeliveryOrchestrator::NoticeLocalEvent(
    const std::string& thread_id, const std::string& text) {
  inbox_.OnLocalEvent(thread_id, text, AppLifecycle::IsUserAttentive());
  if (AppLifecycle::IsUserAttentive()) {
    return std::nullopt;
  }
  BackgroundNotice notice;
  notice.title = Localized("notification.new_message");
  if (auto thread = store_.GetThread(thread_id); thread && *thread) {
    if (std::string label = inbox_.ResolveThreadLabel(**thread).title; !label.empty()) {
      notice.title = std::move(label);
    }
  }
  notice.body = text;
  notice.thread_id = thread_id;
  notice.mentions_us = false;
  return notice;
}

void MeshDeliveryOrchestrator::SurfaceGroupDissolved(const std::string& thread_id) {
  auto notice = NoticeGroupDissolvedIn(thread_id);
  if (on_messages_changed_) {
    AppRuntime::PostUI([this]() {
      if (on_messages_changed_) {
        on_messages_changed_();
      }
    });
  }
  if (notice && on_background_unread_) {
    AppRuntime::PostUI([this, notice = std::move(*notice)]() mutable {
      if (on_background_unread_) {
        on_background_unread_(std::move(notice.title), std::move(notice.body), std::move(notice.thread_id), false);
      }
    });
  }
}

void MeshDeliveryOrchestrator::SurfaceParticipantEvent(const std::string& thread_id, const std::string& text) {
  auto notice = NoticeLocalEvent(thread_id, text);
  if (on_messages_changed_) {
    AppRuntime::PostUI([this]() {
      if (on_messages_changed_) {
        on_messages_changed_();
      }
    });
  }
  if (notice && on_background_unread_) {
    AppRuntime::PostUI([this, notice = std::move(*notice)]() mutable {
      if (on_background_unread_) {
        on_background_unread_(std::move(notice.title), std::move(notice.body), std::move(notice.thread_id), false);
      }
    });
  }
}

void MeshDeliveryOrchestrator::NoteMention(const RelayReceiveOutcome& outcome, const std::string& local_account) {
  if (!outcome.persisted_message || outcome.thread_id.empty()) {
    return;
  }
  auto thread = store_.GetThread(outcome.thread_id);
  if (!thread || !*thread || !(*thread)->group_id) {
    return;
  }
  const ThreadMessage& message = *outcome.persisted_message;
  const auto blocked = contacts_.IsAccountBlocked(message.sender_contact_id);
  const MentionVerdict verdict =
      MentionVerdictFor(message, *(*thread)->group_id, local_account, group_roster_, blocked && *blocked);
  if (verdict == MentionVerdict::Held) {
    std::lock_guard lock(held_mentions_mutex_);
    held_mentions_.push_back(HeldMention{.group_id = *(*thread)->group_id,
                                         .thread_id = outcome.thread_id,
                                         .message = message,
                                         .local_account = local_account,
                                         .held_at_ms = util::MonotonicNowMs()});
    return;
  }
  // Same rule as the unread count: the open chat counts too when nobody is looking at it.
  if (verdict == MentionVerdict::Us && mentions_ &&
      CountsAsUnread(outcome.thread_id, inbox_.ActiveThreadId(), AppLifecycle::IsUserAttentive())) {
    if (auto marked = mentions_->Add({.thread_id = outcome.thread_id,
                                      .message_id = message.id,
                                      .received_at = message.received_at,
                                      .sent_at = message.timestamp});
        !marked) {
      log().warning << "mention not marked: " << marked.error().message;
    }
  }
}

void MeshDeliveryOrchestrator::DecideHeldMentions(const std::string& group_id) {
  std::vector<HeldMention> deciding;
  {
    std::lock_guard lock(held_mentions_mutex_);
    auto split = std::stable_partition(held_mentions_.begin(), held_mentions_.end(),
                                       [&](const HeldMention& held) { return held.group_id != group_id; });
    deciding.assign(std::make_move_iterator(split), std::make_move_iterator(held_mentions_.end()));
    held_mentions_.erase(split, held_mentions_.end());
  }
  const int64_t now_ms = util::MonotonicNowMs(); // against held_at_ms
  std::vector<HeldMention> still_held;
  for (HeldMention& held : deciding) {
    const auto blocked = contacts_.IsAccountBlocked(held.message.sender_contact_id);
    const MentionVerdict verdict =
        MentionVerdictFor(held.message, group_id, held.local_account, group_roster_, blocked && *blocked);
    if (verdict == MentionVerdict::Held) {
      if (now_ms - held.held_at_ms < kHeldMentionMaxAgeMs) {
        still_held.push_back(std::move(held));
      }
      continue;
    }
    if (verdict != MentionVerdict::Us || now_ms - held.held_at_ms >= kHeldMentionMaxAgeMs) {
      continue; // not ours after all, or too late to alert
    }
    RelayReceiveOutcome decided;
    decided.persisted = true;
    decided.thread_id = held.thread_id;
    decided.persisted_message = held.message;
    NoteMention(decided, held.local_account);
    if (auto notice = BackgroundNoticeFor(decided, held.local_account); notice && on_background_unread_) {
      AppRuntime::PostUI([this, notice = std::move(*notice)]() mutable {
        if (on_background_unread_) {
          on_background_unread_(std::move(notice.title), std::move(notice.body), std::move(notice.thread_id),
                                notice.mentions_us);
        }
      });
    }
    log().info << "held mention decided group_id=" << group_id << " message_id=" << held.message.id;
  }
  if (!still_held.empty()) {
    std::lock_guard lock(held_mentions_mutex_);
    for (HeldMention& held : still_held) {
      held_mentions_.push_back(std::move(held));
    }
  }
}

bool MeshDeliveryOrchestrator::InboundMentionsUs(const std::string& thread_id, const ThreadMessage& message,
                                                 const std::string& local_account) {
  auto thread = store_.GetThread(thread_id);
  if (!thread || !*thread || !(*thread)->group_id) {
    return false;
  }
  const auto blocked = contacts_.IsAccountBlocked(message.sender_contact_id);
  return MessageMentionsUs(message, *(*thread)->group_id, local_account, group_roster_, blocked && *blocked);
}

} // namespace pp::messaging
