#include "account/hub/ProviderRegistrations.h"

#include "delivery/hub/OwnerKey.h"
#include "delivery/hub/PushDeviceCoordinator.h"
#include "delivery/hub/RelayAccess.h"
#include "delivery/BackendClientSet.h"
#include "core/net/certificate/RelayOrigins.h"
#include "core/people/RegistrationStatus.h"
#include "core/error/AppError.h"
#include "common/runtime/AppRuntime.h"
#include "common/Utilities.h"

#include <utility>

#include "account/types/Names.h"
#include "common/LogText.h"
#include "delivery/OurNodeRelays.h"

namespace pp::account {

ProviderRegistrations::ProviderRegistrations(RelayAccess& relays) : relays_(relays) {
  redirectLogger("ProviderRegistrations");
}

void ProviderRegistrations::Open(const OwnerKey&, IdentityStore& identity, const std::string& data_dir) {
  Close(kOwner); // a reset: closed at Shutdown already
  ProviderReceipts::Ports receipt_ports;
  receipt_ports.account_id = [this]() {
    IdentityStore* const store = Identity();
    auto held = store ? store->Get() : Roe<LocalIdentity>(Error("no identity"));
    return held ? held->account_id : std::string();
  };
  receipt_ports.sign = relays_.Clients(kOwner).Signer(); // the account's key: a renewal is the account's call
  receipt_ports.registrar = [this](const std::string& name) { return relays_.Registrar(kOwner, name); };
  receipt_ports.revoked = [this](const std::string& provider) {
    log().warning << "provider " << pp::logging::LogId(provider) << " revoked this account: its services go";
    if (ports_.provider_revoked) {
      ports_.provider_revoked(provider);
    }
  };
  auto receipts = std::make_shared<ProviderReceipts>(data_dir, std::move(receipt_ports));
  receipts->Load();
  auto registrations = std::make_shared<RelayRegistrationsWorkflow>(identity);
  registrations->SetCard([this]() { return RegistrationCard(); });
  registrations->SetOnResult([this](const std::string& origin, const RelayRegistrationRecord& record) {
    relays_.RecordRegistration(kOwner, origin, record); // My relays' row keeps what the relay answered
  });
  // A relay that issues provider receipts answered one with our registration: kept, renewed at that relay.
  registrations->SetOnReceipt(
      [this, receipts](const std::string& origin, const Object& receipt) { KeepReceipt(*receipts, receipt, origin); });
  // A relay that took our registration takes our push token too (any relay holding mail can wake the phone).
  // Not a node relay: it holds no push token (it serves no push).
  registrations->SetOnRegistered([this](const std::string& origin) {
    if (!IsNodeRelayKey(origin)) {
      (void)PushDeviceCoordinator::RegisterOn(relays_, origin);
    }
  });
  {
    std::lock_guard lock(relay_registrations_mu_);
    relay_registrations_ = std::move(registrations);
    receipts_ = std::move(receipts);
  }
}

void ProviderRegistrations::Close(const OwnerKey&) {
  std::shared_ptr<RelayRegistrationsWorkflow> closing;
  {
    std::lock_guard lock(relay_registrations_mu_);
    closing = std::move(relay_registrations_);
    receipts_.reset(); // a sweep in progress holds its own reference
  }
  if (closing) {
    closing->Close();
  }
}

Roe<ProviderRegistrations::PendingRegistration> ProviderRegistrations::BeginRegistration(const std::string& nickname) {
  IdentityStore* const store = Identity();
  if (!Initialized() || store == nullptr) {
    return AppError::Pin(Err::Pin::Required, "Messaging hub not initialized");
  }
  if (!MessagingReady()) {
    return AppError::Pin(Err::Pin::Required, "Unlock profile PIN to register");
  }

  auto identity = store->Get();
  if (!identity) {
    return identity.error();
  }

  if (!nickname.empty()) {
    LocalIdentity updated = *identity;
    updated.nickname = nickname;
    if (auto saved = store->Update(updated); !saved) {
      return saved.error();
    }
    identity = store->Get();
    if (!identity) {
      return identity.error();
    }
  }

  std::vector<std::string> listen_addrs = ports_.listen_addrs ? ports_.listen_addrs() : std::vector<std::string>{};
  return PendingRegistration(MakeRegistrationJob(relays_.Registration(kOwner), *store, *identity,
                                                 std::move(listen_addrs), RegistrationCard()));
}

Roe<RegistrationResult> ProviderRegistrations::RunRegistration(const PendingRegistration& pending) {
  return RunRegistrationJob(pending.job_);
}

Roe<void> ProviderRegistrations::FinishRegistration(const RegistrationResult& result, const std::string& account_id) {
  IdentityStore* const store = Identity();
  if (!Initialized() || store == nullptr) {
    return AppError::Pin(Err::Pin::Required, "Messaging hub not initialized");
  }
  if (!MessagingReady()) {
    return AppError::Pin(Err::Pin::Required, "Unlock profile PIN to register");
  }
  if (auto applied = PersistRenewal(*store, result, account_id, PreferredRegistrationHome()); !applied) {
    return applied.error();
  }
  if (const auto receipts = Receipts(kOwner); receipts && result.receipt) {
    const std::shared_ptr<IRegistrationClient> preferred = relays_.Registration(kOwner);
    KeepReceipt(*receipts, *result.receipt, preferred ? preferred->BaseUrl() : std::string());
  }
  if (ports_.binding_stored) {
    ports_.binding_stored(); // the locker keeps the relay binding: a phrase restore needs it
  }
  RegisterOnOtherRelaysSoon(); // and our other relays follow the preferred one
  return {};
}

Roe<void> ProviderRegistrations::RegisterIdentity(const std::string& nickname) {
  auto job = BeginRegistration(nickname);
  if (!job) {
    return job.error();
  }
  auto result = RunRegistration(*job);
  if (!result) {
    return result.error();
  }
  return FinishRegistration(*result, job->account_id);
}

Roe<LocalIdentity> ProviderRegistrations::FinishAndPersistRegistration(const std::string& nickname) {
  IdentityStore* const store = Identity();
  if (store == nullptr) {
    return Error("no identity");
  }
  auto registered = pp::core::FinishAndPersistRegistration(*relays_.Registration(kOwner), *store, nickname, {},
                                                           RegistrationCard(), PreferredRegistrationHome());
  if (registered) {
    RegisterOnOtherRelaysSoon(); // our other relays follow the preferred one
  }
  return registered;
}

Roe<std::optional<RegistrationResult>> ProviderRegistrations::MaybeAutoRenewRegistrationNetworkOnly(
    const bool auto_renew_registration) {
  IdentityStore* const store = Identity();
  if (store == nullptr) {
    return Error("no identity");
  }
  return MaybeAutoRenewNetworkOnly(*relays_.Registration(kOwner), *store, auto_renew_registration, RegistrationCard());
}

Roe<LocalIdentity> ProviderRegistrations::PersistRegistrationRenewal(const RegistrationResult& result,
                                                                     const std::string& expected_account_id) {
  IdentityStore* const store = Identity();
  if (store == nullptr) {
    return Error("no identity");
  }
  return PersistRenewal(*store, result, expected_account_id, PreferredRegistrationHome());
}

Roe<RegistrationResult> ProviderRegistrations::UpdateRegisteredNickname(const std::string& nickname) {
  IdentityStore* const store = Identity();
  if (store == nullptr) {
    return Error("no identity");
  }
  return pp::core::UpdateRegisteredNickname(*relays_.Registration(kOwner), *store, nickname);
}

Roe<void> ProviderRegistrations::RenewLlmKey() {
  IdentityStore* const store = Identity();
  if (store == nullptr) {
    return Error("no identity");
  }
  const std::shared_ptr<IRegistrationClient> org = relays_.LlmKeyRegistration(kOwner);
  if (!org) {
    return Error(kOrgRelayNotOurs);
  }
  if (auto renewed = RenewBackendLlmTokenWithIdentity(*org, *store); !renewed) {
    return renewed.error();
  }
  return {};
}

std::string ProviderRegistrations::RegistrationBackendUrl() const {
  return relays_.Registration(kOwner)->BaseUrl();
}

void ProviderRegistrations::HealPreferredRegistration(const OwnerKey&, const int64_t now_ms, const int64_t mono_ms) {
  IdentityStore* const store = Identity();
  if (store == nullptr) {
    return; // no profile open: nothing of ours to make again
  }
  auto identity = store->Get();
  const std::shared_ptr<IRegistrationClient> registration = relays_.Registration(kOwner);
  // Only a registration we believe current: registered there and not expired (an expired one renews as it does).
  const RegistrationStatus status =
      identity ? ClassifyRegistration(*identity, now_ms, registration->BaseUrl()) : RegistrationStatus::Unregistered;
  if (status != RegistrationStatus::Active && status != RegistrationStatus::ExpiringSoon) {
    return;
  }
  if (!PreferredHealDue(kOwner, mono_ms)) {
    return; // lost again soon after the last heal: after its backoff
  }
  log().warning << "the preferred relay no longer holds our registration; registering again";
  // Whatever the auto-renew preference: the person registered there already (the self-heal).
  auto renewed = pp::core::FinishAndPersistRegistration(*registration, *store, identity->nickname, {},
                                                        RegistrationCard(), PreferredRegistrationHome());
  if (!renewed) {
    log().warning << "registering again on the preferred relay failed: " << renewed.error().message;
    return;
  }
  (void)PushDeviceCoordinator::Register(relays_); // push binds again; polling resumes on its own
}

bool ProviderRegistrations::PreferredHealDue(const OwnerKey&, const int64_t mono_ms) {
  std::lock_guard lock(preferred_loss_mu_);
  if (preferred_heal_due_ms_ == 0) {
    preferred_heal_due_ms_ = preferred_loss_.Lost(mono_ms);
  }
  if (mono_ms < preferred_heal_due_ms_) {
    return false; // lost again soon after the last heal: after its backoff
  }
  preferred_heal_due_ms_ = 0;
  return true;
}

Roe<void> ProviderRegistrations::RenewAtPreferred(const OwnerKey&) {
  IdentityStore* const store = Identity();
  if (store == nullptr) {
    return Error("no identity");
  }
  // The card now lists the new order, so it goes whatever the auto-renew preference (ShouldPublishAccountCard),
  // and the registration records the relay it was made at (the backend-switch path).
  auto renewed = MaybeAutoRenewRegistration(*relays_.Registration(kOwner), *store, true, RegistrationCard(),
                                            PreferredRegistrationHome());
  if (!renewed) {
    return renewed.error();
  }
  (void)PushDeviceCoordinator::Register(relays_); // the new preferred relay wakes the phone too
  return {};
}

std::optional<RelayRegistrationRecord> ProviderRegistrations::PreferredRegistrationRecord() {
  IdentityStore* const store = Identity();
  auto identity = store ? store->Get() : Roe<LocalIdentity>(Error("no identity"));
  if (!identity) {
    return std::nullopt;
  }
  RelayRegistrationRecord record{.expires_at = identity->registration_expires_at,
                                 .card_issued_at = identity->registered_card_issued_at};
  switch (ClassifyRegistration(*identity, util::NowUnixMs(), relays_.Registration(kOwner)->BaseUrl())) {
    case RegistrationStatus::Active:
    case RegistrationStatus::ExpiringSoon:
      record.state = RelayRegistrationRecord::State::Registered;
      break;
    case RegistrationStatus::Expired:
      record.state = RelayRegistrationRecord::State::Expired;
      break;
    case RegistrationStatus::Unregistered:
    case RegistrationStatus::WrongBackend:
      // Never registered, or registered at the relay preferred before (a Make preferred whose renewal failed).
      record = RelayRegistrationRecord{.state = RelayRegistrationRecord::State::NotRegistered};
      break;
  }
  return record;
}

RegistrationHome ProviderRegistrations::PreferredRegistrationHome() const {
  return [this]() { return RegistrationBackendUrl(); };
}

RegistrationPublishOpts ProviderRegistrations::RegistrationCard() {
  return ports_.card ? ports_.card() : RegistrationPublishOpts{};
}

void ProviderRegistrations::WireOtherRelays(const OwnerKey&) {
  std::vector<RelayRegistrationsWorkflow::Relay> others;
  OurRelaysStore* const store = relays_.Store(kOwner);
  const OurRelaysList kept = store ? store->List() : OurRelaysList{};
  for (const BackendClientSet::OurRelay& relay : relays_.Clients(kOwner).OurRelays()) {
    if (relay.registration) {
      RelayRegistrationRecord last;
      for (const OurRelayEntry& entry : kept.relays) {
        if (SameRelay(entry.origin, relay.origin)) {
          last = entry.registration; // what it answered before this start
        }
      }
      others.push_back({.origin = relay.origin, .client = relay.registration, .last = std::move(last)});
    }
  }
  // Our node relays, registered on over Amp, keyed by NodeRelayKey.
  for (RelayRegistrationsWorkflow::Relay& node : relays_.NodeRelays().Registrations(kOwner)) {
    others.push_back(std::move(node));
  }
  if (const auto registrations = OtherRelayRegistrations(kOwner)) {
    registrations->SetRelays(std::move(others));
  }
}

std::shared_ptr<RelayRegistrationsWorkflow> ProviderRegistrations::OtherRelayRegistrations(const OwnerKey&) const {
  std::lock_guard lock(relay_registrations_mu_);
  return relay_registrations_;
}

std::shared_ptr<ProviderReceipts> ProviderRegistrations::Receipts(const OwnerKey&) const {
  std::lock_guard lock(relay_registrations_mu_);
  return receipts_;
}

void ProviderRegistrations::KeepReceipt(ProviderReceipts& receipts, const Object& receipt,
                                        const std::string& origin) const {
  const std::string provider = relays_.ProviderOf(origin, ports_.kept_card);
  auto kept = provider.empty() ? Roe<void>(Error("no provider is known to have this relay as its registrar"))
                               : receipts.Keep(receipt, origin, provider);
  if (!kept) {
    log().warning << "a receipt from " << pp::delivery::RelayKeyForLog(origin) << " not kept: " << kept.error().message;
  }
}

void ProviderRegistrations::SweepReceipts(const OwnerKey&) {
  if (const auto receipts = Receipts(kOwner); receipts && !Stopping()) {
    receipts->Sweep();
  }
}

std::string ProviderRegistrations::RegisteredAccountId() {
  IdentityStore* const store = Identity();
  auto identity = store ? store->Get() : Roe<LocalIdentity>(Error("no identity"));
  return identity && identity->registered ? identity->account_id : std::string();
}

bool ProviderRegistrations::RegisteredAt(const std::string& origin) {
  const auto registrations = OtherRelayRegistrations(kOwner);
  return registrations && registrations->Registered(origin);
}

void ProviderRegistrations::NotRegisteredAt(const std::string& origin) {
  const std::vector<std::string> ours = relays_.OurRelayOrigins();
  if (!ours.empty() && SameRelay(origin, ours.front())) {
    HealPreferredRegistration(kOwner, util::NowUnixMs(), util::MonotonicNowMs());
    return;
  }
  // Another relay of ours (a relay not ours, the org's origin alone, is not healed: nothing of ours is there).
  if (const auto registrations = OtherRelayRegistrations(kOwner);
      registrations && registrations->Lost(origin, util::NowUnixMs())) {
    RegisterOnOtherRelaysSoon();
  }
}

void ProviderRegistrations::RegisterOnOtherRelaysSoon() {
  AppRuntime::PostWorkerNormal([this]() {
    // A copy: Shutdown may take the workflow meanwhile; once it is closed this run does nothing.
    const auto registrations = OtherRelayRegistrations(kOwner);
    if (!registrations || !MessagingReady() || Stopping()) {
      return;
    }
    registrations->RunDue(util::NowUnixMs());
  });
}

Roe<void> ProviderRegistrations::Leave(const std::string& origin) {
  const auto registrations = OtherRelayRegistrations(kOwner);
  if (!registrations) {
    return {};
  }
  return registrations->Revoke(origin); // with the account's push devices there
}

void ProviderRegistrations::Rejoin(const std::string& origin) {
  if (const auto registrations = OtherRelayRegistrations(kOwner)) {
    registrations->Rejoin(origin);
  }
  RegisterOnOtherRelaysSoon();
}

} // namespace pp::account
