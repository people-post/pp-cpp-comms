#pragma once

#include "core/net/RegistrationClient.h"
#include "core/net/RelayRegistrationsWorkflow.h"
#include "delivery/hub/AccountRegistrations.h"
#include "core/net/OurRelaysStore.h"
#include "core/net/ProviderReceipts.h"
#include "core/people/IdentityStore.h"
#include "common/Module.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "account/types/Names.h"

namespace pp::delivery {
struct OwnerKey;
class RelayAccess;
} // namespace pp::delivery

namespace pp::account {

/**
 * The account's registrations with providers (a provider runs services; an account registers once per provider, shared
 * by its services, and the registration is the account's, covering its devices through its card). Not built yet: the
 * provider's signed receipt. Today the relay is the registrar (a transition): the registration is made at each relay of
 * ours, and the org's AI service token comes from it.
 *
 * It keeps the account's provider receipts (pp-specs PROVIDER_RECEIPT.md; ProviderReceipts): the one a registration
 * answered — the preferred relay's, or another relay's of ours — is kept when it names the provider whose registrar that
 * relay is (RelayAccess::ProviderOf; no relay answers for another's provider), renewed at that relay with two days left
 * by the sweep (SweepReceipts), and dropped when it ends; a provider that revokes the account loses its services
 * (Ports::provider_revoked). A relay that answers none is still the registrar (the transition above).
 *
 * It holds the preferred relay's registration (the identity's: register, renew, the self-heal of one lost, with its
 * backoff; a preferred change renews it) and our account on our other relays (RelayRegistrationsWorkflow: every list
 * change registers on the new ones). Our relays (delivery's RelayAccess, relays only) ask it through
 * AccountRegistrations; it reads their clients and list from them.
 *
 * What is not registration reaches it through Ports its owner sets (the conversations hub, which owns one for its
 * lifetime, as long as RelayAccess, and forwards to it): our card to carry (issuing it is the account's own), whether
 * the profile is open and messaging up, the identity, the addresses the directory may publish, the locker keeping the
 * binding, and the owner's shutdown.
 *
 * Threads as the hub's: the preferred relay's register and finish on the hub's thread (UI), their run on a worker; the
 * heal on a worker; the other relays' registrations run on workers (RegisterOnOtherRelaysSoon), follow our relays on the
 * owner's thread (WireOtherRelays), and are read from any thread (copies under a lock).
 */
class ProviderRegistrations : public Module, public AccountRegistrations {
public:
  /** What the owner answers for it. Set once (SetPorts), before Open; a port not set answers no / nothing. */
  struct Ports {
    /** The owner shuts down (any thread): what is queued does nothing. */
    std::function<bool()> stopping;
    /** The profile is open (the hub initialized; its thread). */
    std::function<bool()> initialized;
    /** Messaging is up (any thread): the registrations wait for it. */
    std::function<bool()> messaging_ready;
    /** The profile's identity, which holds the preferred relay's registration (null: none open). Any thread. */
    std::function<IdentityStore*()> identity;
    /** The addresses the directory may publish for us (privacy Y2: none for a narrower audience). The hub's thread. */
    std::function<std::vector<std::string>()> listen_addrs;
    /** Our account card to carry on register/finish, when there is one to give. Any thread. */
    std::function<RegistrationPublishOpts()> card;
    /** The preferred relay's registration was stored: the account locker keeps the relay binding (a restore needs it). */
    std::function<void()> binding_stored;
    /** The account card kept for `account` (our own included), checked when it was kept; none: no card here. Any thread. */
    std::function<std::optional<AccountCard>(const std::string& account)> kept_card;
    /** `provider` revoked this account (`receipt_revoked`): its services go, as an ended invite's. Any thread. */
    std::function<void(const std::string& provider)> provider_revoked;
  };

  /**
   * A registration under way, between its three steps: which account it is for, and what its requests need (the relay's
   * client among it), which only the steps read.
   */
  class PendingRegistration {
  public:
    std::string account_id;

  private:
    friend class ProviderRegistrations;
    explicit PendingRegistration(RegistrationJob job) : account_id(job.account_id), job_(std::move(job)) {}
    RegistrationJob job_;
  };

  /** RenewLlmKey's error (its message): the org's relay is not one of ours, so nobody of ours gives the key. */
  static constexpr const char* kOrgRelayNotOurs = "org_relay_not_ours";

  /** `relays`: our relays (their clients, the list, the push bindings); outlives this. */
  explicit ProviderRegistrations(RelayAccess& relays);

  // --- The preferred relay's registration (the identity's) --------------------------
  /**
   * Register (or renew) this account: BeginRegistration, RunRegistration, FinishRegistration in a row. Asynchronous
   * callers split them: Begin and Finish on the UI thread, Run on a worker.
   */
  Roe<void> RegisterIdentity(const std::string& nickname);
  /**
   * UI thread: saves a non-empty `nickname`, reads the addresses to advertise and the account card, and returns what
   * RunRegistration needs. Refused when not ready (PIN).
   */
  Roe<PendingRegistration> BeginRegistration(const std::string& nickname);
  /** Worker: the registration's two requests; touches neither the hub nor the stored identity. */
  static Roe<RegistrationResult> RunRegistration(const PendingRegistration& pending);
  /**
   * UI thread: stores what RunRegistration brought (the registration fields only, refused when the stored account is
   * not `account_id`), then the locker keeps the binding (Ports::binding_stored) and the other relays follow.
   */
  Roe<void> FinishRegistration(const RegistrationResult& result, const std::string& account_id);
  /**
   * Registers or renews at the preferred relay with our card and stores the answer, then our other relays follow.
   * Blocks (HTTP).
   */
  Roe<LocalIdentity> FinishAndPersistRegistration(const std::string& nickname);
  /**
   * A renewal in two halves, so the network half can run off the UI thread: nullopt when nothing is due, else the
   * finished registration; nothing stored. PersistRegistrationRenewal then reads the identity again and saves only the
   * registration fields. Blocks (HTTP).
   */
  Roe<std::optional<RegistrationResult>> MaybeAutoRenewRegistrationNetworkOnly(bool auto_renew_registration);
  /**
   * `expected_account_id`: the account the network half ran for. Another one stored now, or an answer from a relay that
   * is no longer the preferred one, is refused and nothing is written.
   */
  Roe<LocalIdentity> PersistRegistrationRenewal(const RegistrationResult& result,
                                                const std::string& expected_account_id);
  /** The registered account's nickname at the preferred relay. Stores nothing here. Blocks (HTTP). */
  Roe<RegistrationResult> UpdateRegisteredNickname(const std::string& nickname);
  /**
   * Renews the backend's AI service key the identity holds, at the org's relay when it is one of ours, and keeps the new
   * one in the identity. kOrgRelayNotOurs when it is not; an error without an identity or a key to renew, or as the relay
   * refused. Blocks (HTTP).
   */
  Roe<void> RenewLlmKey();
  /** The registration base URL in use (empty when none is configured): what a registration is bound to. Any thread. */
  std::string RegistrationBackendUrl() const;
  /** The identity's registration on the preferred relay, as a My relays record (none: not registered there). */
  std::optional<RelayRegistrationRecord> PreferredRegistrationRecord();
  /** Where the identity's registration belongs when a result is stored: the preferred relay now (PersistRenewal). */
  RegistrationHome PreferredRegistrationHome() const;
  /** register/finish's extras for this account: its current card (Ports::card), when it has one to give. */
  RegistrationPublishOpts RegistrationCard();

  // --- AccountRegistrations: what our relays ask -------------------------------------
  /** The Account ID our relays know us by, once registered (empty: not registered). Any thread. */
  std::string RegisteredAccountId() override;
  bool RegisteredAt(const std::string& origin) override;
  /** Registers on our other relays that are due, off the caller's thread (after the preferred one, on a timer). */
  void RegisterOnOtherRelaysSoon() override;

  // --- The owner's: need the key (delivery/hub/OwnerKey.h), so no page can call them ---------------------------------
  void SetPorts(const OwnerKey&, Ports ports) { ports_ = std::move(ports); }
  /**
   * The profile opens (`data_dir`): our other relays' registrations, with the identity they sign with (after our relays
   * open), and the receipts kept (`provider_receipts.json`).
   */
  void Open(const OwnerKey&, IdentityStore& identity, const std::string& data_dir);
  /**
   * Shutdown's: our other relays' registrations (a queued run, a revoke) close, after My relays and before the identity
   * they sign with goes. Waits for a run or a revoke in progress.
   */
  void Close(const OwnerKey&);
  /**
   * The preferred relay's lost registration (its self-heal; a worker): made again whatever the auto-renew preference,
   * when we believe it current, at once or after its backoff (PreferredHealDue); push binds again. `now_ms` (wall)
   * judges the stored registration's expiry, `mono_ms` (util::MonotonicNowMs) the backoff.
   */
  void HealPreferredRegistration(const OwnerKey&, int64_t now_ms, int64_t mono_ms);
  /**
   * The preferred relay's lost registration may be made again at `mono_ms` (util::MonotonicNowMs): at once, or after a
   * backoff when it was lost again soon after the last heal (RegistrationLossBackoff). Any thread.
   */
  bool PreferredHealDue(const OwnerKey&, int64_t mono_ms);
  /**
   * A preferred change (My relays' `register_preferred`; a worker): the registration is renewed at the new preferred
   * relay, whatever the auto-renew preference (the card lists the new order), then push binds there.
   */
  Roe<void> RenewAtPreferred(const OwnerKey&);
  /** Our other relays to their registrations, each with what it answered before this start. The owner's thread. */
  void WireOtherRelays(const OwnerKey&);
  /** Our account on our other relays; none before Open and after Close. Any thread. */
  std::shared_ptr<RelayRegistrationsWorkflow> OtherRelayRegistrations(const OwnerKey&) const;
  /** The account's receipts; none before Open and after Close. Any thread. */
  std::shared_ptr<ProviderReceipts> Receipts(const OwnerKey&) const;
  /** Renews the receipts due and drops those that ended (the grants' sweep; a worker: it calls the registrars). */
  void SweepReceipts(const OwnerKey&);

private:
  // What our relays tell us, as AccountRegistrations alone: no page's.
  /** The preferred relay: HealPreferredRegistration; another of ours: lost there, registered on again (its backoff). */
  void NotRegisteredAt(const std::string& origin) override;
  Roe<void> Leave(const std::string& origin) override;
  void Rejoin(const std::string& origin) override;

  bool Stopping() const { return ports_.stopping && ports_.stopping(); }
  bool Initialized() const { return ports_.initialized && ports_.initialized(); }
  bool MessagingReady() const { return ports_.messaging_ready && ports_.messaging_ready(); }
  IdentityStore* Identity() const { return ports_.identity ? ports_.identity() : nullptr; }

  /** Keeps `receipt`, which our relay `origin` answered a registration with, in `receipts`; logged when it is not kept. */
  void KeepReceipt(ProviderReceipts& receipts, const Object& receipt, const std::string& origin) const;

  RelayAccess& relays_;
  Ports ports_;
  /**
   * Our account on our other relays; with the identity it signs with. Read with OtherRelayRegistrations (a queued run,
   * a worker); Close closes it before the identity goes.
   */
  std::shared_ptr<RelayRegistrationsWorkflow> relay_registrations_;
  /** The account's provider receipts, opened and closed with relay_registrations_ (under its mutex). */
  std::shared_ptr<ProviderReceipts> receipts_;
  mutable std::mutex relay_registrations_mu_;
  /** The preferred relay's lost registration (its self-heal): when it is made again. */
  std::mutex preferred_loss_mu_;
  RegistrationLossBackoff preferred_loss_;
  int64_t preferred_heal_due_ms_ = 0; // util::MonotonicNowMs, as preferred_loss_'s times (0: none)
};

} // namespace pp::account
