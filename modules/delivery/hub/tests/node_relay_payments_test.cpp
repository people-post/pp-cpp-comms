// Paying a node relay (pp-specs contracts/relay/PAYMENT.md): its owner's offers read under the owner's key, our offer
// signed and sent, and a quote checked against the offer before a payment request is made from it — against a node
// that answers as the contract says.

#include "delivery/hub/NodeRelayPayments.h"

#include "core/crypto/CryptoUtil.h"
#include "core/crypto/MlDsa.h"
#include "core/crypto/TypedBlob.h"
#include "core/error/AppError.h"
#include "core/payment/codec/PayReference.h"

#include "common/ValueJson.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <filesystem>
#include <functional>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

namespace fs = std::filesystem;

constexpr int64_t kNow = 1'800'000'000'000;
constexpr uint64_t kPrice = 2'500'000;
const RelayPayTo kPayTo{.network_id = "pp-testnet", .account = 1042};

/** An account's key from a seed: its Account ID, its typed key and its signer. */
struct Key {
  MlDsaKeyPair pair;
  std::string account_id;
  std::string typed_b64;

  static Key Of(const uint8_t seed) {
    Key key;
    key.pair = MlDsa::GenerateKeyPairFromSeed(ByteVector(pp::crypto::kMlDsa65SeedBytes, seed)).value();
    key.account_id = AccountIdFromMlDsaPublicKey(key.pair.public_key).value();
    key.typed_b64 = Base64Encode(TypedSigningPublicKey(key.pair.public_key).value());
    return key;
  }
  ProviderBytesSigner Signer() const {
    const ByteVector secret = pair.secret_key;
    return [secret](const ByteVector& bytes) -> Roe<std::string> {
      auto signature = MlDsa::Sign(secret, bytes);
      if (!signature) {
        return signature.error();
      }
      return Base64Encode(*signature);
    };
  }
};

RelayId IdOf(const uint8_t fill) {
  return RelayId::FromRaw(ByteVector(kRelayIdBytes, fill)).value();
}

std::string Reference() {
  PayReferenceBytes bytes{};
  for (size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = static_cast<uint8_t>(0xA0 + i);
  }
  return PayReferenceText(bytes);
}

/** A node relay as the contract has it answer: the offers it holds, the quote it gives, each call kept. */
class FakeNode : public IRelayTransport {
public:
  struct Sent {
    std::string op;
    Object body;
  };
  Roe<RelayAnswer> Call(const std::string_view op, const Object& body) override {
    sent.push_back({std::string(op), body});
    if (op == "offers") {
      const RelayOffersAnswer answer{.offers = offers, .payment_networks = networks, .limits = limits, .end = {}};
      return RelayAnswer{.status = 200, .body = pp::common::DumpJson(RelayOffersAnswerToJson(answer))};
    }
    if (op == "offer-set") {
      if (refusal.empty()) {
        return RelayAnswer{.status = 200, .body = "{}"};
      }
      Object refused;
      refused.set("error", std::string("x"));
      refused.set("code", refusal);
      if (refusal_limits) {
        refused.set("limits",
                    RelayLimitsToJson(*refusal_limits)); // an offer that promised more than the relay enforces
      }
      return RelayAnswer{.status = refusal_status, .body = pp::common::DumpJson(refused)};
    }
    if (op == "end-set") {
      if (unanswered) {
        return Error("no answer");
      }
      if (refusal.empty()) {
        return RelayAnswer{.status = 200, .body = "{}"};
      }
      return RelayAnswer{.status = refusal_status, .body = R"({"error":"x","code":")" + refusal + "\"}"};
    }
    if (op == "pay-quote") {
      if (meanwhile) {
        meanwhile();
      }
      if (!refusal.empty()) {
        Object refused;
        refused.set("error", std::string("x"));
        refused.set("code", refusal);
        SetRelayMembership(refused, membership);
        return RelayAnswer{.status = refusal_status, .body = pp::common::DumpJson(refused)};
      }
      const RelayPayQuote answer = quotes.size() > 1 ? quotes[std::min(quote_calls, quotes.size() - 1)] : quotes.at(0);
      ++quote_calls;
      Object json = RelayPayQuoteToJson(answer);
      SetRelayMembership(json, membership);
      return RelayAnswer{.status = 200, .body = pp::common::DumpJson(json)};
    }
    return Error("no such op");
  }
  size_t Count(const std::string& op) const {
    return static_cast<size_t>(std::count_if(sent.begin(), sent.end(), [&op](const Sent& s) { return s.op == op; }));
  }

  std::vector<RelayOffer> offers;
  /** The relay's own word in `offers`' answer (NODE_RELAY_RECORDS.md § What the relay says of itself). */
  std::vector<std::string> networks;
  std::optional<RelayLimits> limits;
  /** `offer-set`'s refusal carries the relay's limits. */
  std::optional<RelayLimits> refusal_limits;
  std::vector<RelayPayQuote> quotes{RelayPayQuote{.state = RelayPayState::kNone}};
  size_t quote_calls = 0;
  std::string refusal;
  long refusal_status = 400;
  /** What `pay-quote`'s answers say of our membership. */
  RelayMembership membership = RelayMembership::kUnstated;
  /** Runs as `pay-quote` is answered. */
  std::function<void()> meanwhile;
  /** `end-set` gets no answer (the call fails). */
  bool unanswered = false;
  std::vector<Sent> sent;
};

class NodeRelayPaymentsTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    fs::remove_all(dir_);
    store_.Load();
  }
  void TearDown() override { fs::remove_all(dir_); }

  /** Our relay (we own it), or a friend's we added by its owner's invite. */
  void List(const bool ours) {
    OurNodeRelaysList list;
    list.relays.push_back(OurNodeRelay{.relay_id = relay_id_,
                                       .peer_id = "QmNode",
                                       .owner = ours ? me_.account_id : owner_.account_id,
                                       .certificate_b64 = "Y2VydA=="});
    if (!ours) {
      list.received.push_back(Invited());
    }
    ASSERT_TRUE(store_.Replace(list));
  }
  ReceivedInvite Invited() const {
    return ReceivedInvite{.invite = RelayInvite{.relay_id = relay_id_,
                                                .provider = owner_.account_id,
                                                .invitee_account_id = me_.account_id,
                                                .issued_at = kNow - 1000,
                                                .expires_at = kNow + 1000000,
                                                .signature = "c2ln"},
                          .link = NodeRelayLink{.peer_id = "QmNode", .relay_id = relay_id_}};
  }

  NodeRelayPayments::Ports Ports() {
    NodeRelayPayments::Ports ports;
    ports.account_id = [this] { return me_.account_id; };
    ports.account_key = [this]() -> Roe<std::string> { return me_.typed_b64; };
    ports.owner_key = [this](const std::string& account) -> std::optional<std::string> {
      if (account == owner_.account_id && owner_known_) {
        return owner_.typed_b64;
      }
      return std::nullopt;
    };
    ports.sign = me_.Signer();
    ports.reach = [this](const RelayId& relay_id) -> std::optional<NodeRelayReach> {
      if (!reached_ || relay_id != relay_id_) {
        return std::nullopt;
      }
      return NodeRelayReach{.transport = node_, .audience = std::make_shared<FixedRelayAudience>("QmNode")};
    };
    ports.paid = [this](const RelayId& relay_id) { paid_.push_back(relay_id); };
    ports.revoked = [this](const RelayId& relay_id, int64_t) { revoked_.push_back(relay_id); };
    ports.now_ms = [] { return kNow; };
    return ports;
  }

  /** The owner's offer to friends: `price` per month, paid to kPayTo. */
  RelayOffer OwnersOffer(const uint64_t price = kPrice, const Key* signer = nullptr,
                         const int64_t issued_at = kNow - 5000) const {
    RelayOffer offer{.provider = owner_.account_id,
                     .relay_id = relay_id_,
                     .retention_days = 7,
                     .max_records = 1000,
                     .max_bytes = 16777216,
                     .price_minor = price,
                     .issued_at = issued_at};
    if (price > 0) {
      offer.ext = WithRelayPayTo({}, kPayTo).value();
    }
    return SignRelayOffer(offer, (signer ? *signer : owner_).Signer()).value();
  }
  static RelayPayQuote Pending(const uint64_t periods = 3, const uint64_t received = 0) {
    return RelayPayQuote{.state = RelayPayState::kPending,
                         .network = kPayTo.network_id,
                         .pay_to = kPayTo.account,
                         .amount = periods * kPrice,
                         .received = received,
                         .periods = periods,
                         .reference = Reference(),
                         .expires_at = kNow + 60 * 60 * 1000};
  }

  fs::path dir_ = fs::temp_directory_path() / ("node_relay_pay_" + std::to_string(std::random_device{}()));
  OurNodeRelaysStore store_{dir_.string()};
  RelayOfferMarks marks_{dir_.string(), [] { return kNow; }};
  Key me_ = Key::Of(0x32);
  Key owner_ = Key::Of(0x31);
  RelayId relay_id_ = IdOf(0x21);
  std::shared_ptr<FakeNode> node_ = std::make_shared<FakeNode>();
  bool reached_ = true;
  bool owner_known_ = true;
  std::vector<RelayId> paid_;
  std::vector<RelayId> revoked_;
};

TEST_F(NodeRelayPaymentsTest, AFriendsOffersAreReadUnderItsOwnersKey) {
  List(false);
  NodeRelayPayments payments(store_, marks_, Ports());
  const Key stranger = Key::Of(0x33);
  const RelayOffer offer = OwnersOffer(); // a signature differs each time one is made: this one
  node_->offers = {offer};
  auto offers = payments.OffersAnswer(relay_id_);
  ASSERT_TRUE(offers) << offers.error().message;
  ASSERT_EQ(offers->offers.size(), 1u);
  EXPECT_EQ(offers->offers.at(0), offer);

  node_->offers = {OwnersOffer(kPrice, &stranger)};
  offers = payments.OffersAnswer(relay_id_);
  ASSERT_TRUE(offers);
  EXPECT_TRUE(offers->offers.empty()) << "not signed by its owner: no offer";

  owner_known_ = false;
  EXPECT_FALSE(payments.OffersAnswer(relay_id_)) << "its owner's key not known: nothing to check them with";
  reached_ = false;
  owner_known_ = true;
  const auto unreached = payments.OffersAnswer(relay_id_);
  ASSERT_FALSE(unreached);
  EXPECT_EQ(static_cast<Err::Network>(unreached.error().code), Err::Network::Unreachable);
  EXPECT_FALSE(payments.OffersAnswer(IdOf(0x22))) << "not ours, no invite to it";
}

// The relay's own word beside its offers comes through whole: the ledger networks it reads and the limits it enforces,
// the store's with them (NODE_RELAY_RECORDS.md § What the relay says of itself). A relay that says nothing of itself
// answers with the offers alone.
TEST_F(NodeRelayPaymentsTest, TheOffersAnswerCarriesTheRelaysOwnWord) {
  List(false);
  NodeRelayPayments payments(store_, marks_, Ports());
  const RelayOffer offer = OwnersOffer();
  node_->offers = {offer};
  auto bare = payments.OffersAnswer(relay_id_);
  ASSERT_TRUE(bare) << bare.error().message;
  EXPECT_EQ(bare->offers, std::vector<RelayOffer>{offer});
  EXPECT_TRUE(bare->payment_networks.empty());
  EXPECT_FALSE(bare->limits) << "a relay from before those keys";

  const RelayLimits limits{.grace_s = 86400,
                           .mailbox = {.retention_days = 14, .max_records = 5000, .max_bytes = 67108864},
                           .store = RelayStoreLimits{.quota_bytes = 1073741824, .max_blob_bytes = 16777216}};
  node_->networks = {"pp-devnet"};
  node_->limits = limits;
  auto answer = payments.OffersAnswer(relay_id_);
  ASSERT_TRUE(answer) << answer.error().message;
  EXPECT_EQ(answer->offers, std::vector<RelayOffer>{offer});
  EXPECT_EQ(answer->payment_networks, std::vector<std::string>{"pp-devnet"});
  ASSERT_TRUE(answer->limits);
  EXPECT_EQ(*answer->limits, limits);

  const Key stranger = Key::Of(0x33);
  node_->offers = {OwnersOffer(kPrice, &stranger)};
  answer = payments.OffersAnswer(relay_id_);
  ASSERT_TRUE(answer);
  EXPECT_TRUE(answer->offers.empty()) << "not signed by its owner: no offer";
  EXPECT_EQ(answer->payment_networks, std::vector<std::string>{"pp-devnet"}) << "the relay's word still stands";
}

// An offer that promises more than the relay enforces is refused with the relay's limits, to build the offer again
// (NODE_RELAY_RECORDS.md § Giving a relay its offer).
TEST_F(NodeRelayPaymentsTest, ARefusalForLimitsCarriesTheRelaysLimits) {
  List(true);
  NodeRelayPayments payments(store_, marks_, Ports());
  RelayOffer terms{.retention_days = 30, .max_records = 100000, .max_bytes = 1073741824, .price_minor = 0};
  const RelayLimits limits{.grace_s = 86400,
                           .mailbox = {.retention_days = 14, .max_records = 5000, .max_bytes = 67108864},
                           .store = std::nullopt};
  node_->refusal = "invalid_request";
  node_->refusal_status = 400;
  node_->refusal_limits = limits;
  auto refused = payments.SetOfferResult(relay_id_, terms, std::nullopt);
  ASSERT_TRUE(refused) << refused.error().message;
  EXPECT_EQ(refused->outcome, RelayOfferSetOutcome::kRefused);
  ASSERT_TRUE(refused->limits);
  EXPECT_EQ(*refused->limits, limits);

  node_->refusal_limits.reset();
  refused = payments.SetOfferResult(relay_id_, terms, std::nullopt);
  ASSERT_TRUE(refused);
  EXPECT_EQ(refused->outcome, RelayOfferSetOutcome::kRefused);
  EXPECT_FALSE(refused->limits) << "refused for another reason: no limits";

  node_->refusal.clear();
  auto taken = payments.SetOfferResult(relay_id_, terms, std::nullopt);
  ASSERT_TRUE(taken);
  EXPECT_EQ(taken->outcome, RelayOfferSetOutcome::kTaken);
  EXPECT_FALSE(taken->limits);
}

TEST_F(NodeRelayPaymentsTest, OurOfferIsSignedForOurRelayAndSentWithWhereItIsPaid) {
  List(true);
  NodeRelayPayments payments(store_, marks_, Ports());
  RelayOffer terms{.retention_days = 7, .max_records = 1000, .max_bytes = 16777216, .price_minor = kPrice};
  terms.provider = "account:someone-else"; // replaced: the offer is ours
  terms.issued_at = 1;
  auto taken = payments.SetOfferResult(relay_id_, terms, kPayTo);
  ASSERT_TRUE(taken) << taken.error().message;
  EXPECT_EQ(taken->outcome, RelayOfferSetOutcome::kTaken);
  ASSERT_EQ(node_->Count("offer-set"), 1u);
  RelayOffer sent;
  ASSERT_TRUE(ReadSignedRelayOffer(node_->sent.back().body, me_.typed_b64, &sent).accepted()) << "signed by us";
  EXPECT_EQ(sent.provider, me_.account_id);
  EXPECT_EQ(sent.relay_id, relay_id_);
  EXPECT_EQ(sent.issued_at, kNow) << "issued now: later than the one the relay holds";
  EXPECT_EQ(sent.price_minor, kPrice);
  EXPECT_EQ(sent.max_records, 1000u);
  EXPECT_EQ(RelayOfferPayTo(sent), kPayTo);

  node_->refusal = "payment_unavailable";
  node_->refusal_status = 503;
  EXPECT_EQ(payments.SetOfferResult(relay_id_, terms, kPayTo)->outcome, RelayOfferSetOutcome::kPaymentUnavailable)
      << "a network the relay cannot read: how a wrong network id is caught";
  node_->refusal = "invalid_request";
  node_->refusal_status = 400;
  EXPECT_EQ(payments.SetOfferResult(relay_id_, terms, kPayTo)->outcome, RelayOfferSetOutcome::kRefused);

  node_->refusal.clear();
  const size_t sent_before = node_->sent.size();
  EXPECT_FALSE(payments.SetOfferResult(relay_id_, terms, std::nullopt)) << "a price with nowhere to pay it";
  EXPECT_EQ(node_->sent.size(), sent_before) << "nothing sent";
  RelayOffer free_terms = terms;
  free_terms.price_minor = 0;
  EXPECT_TRUE(payments.SetOfferResult(relay_id_, free_terms, std::nullopt)) << "free: nothing to pay";
}

// Our relay's end notice (SetNodeRelayEnd on the facade passes through here to RelayPaymentClient::SetEnd): signed by
// us, issued now, sent as `end-set`; the relay's answer is the outcome, and what cannot be sent is an error.
TEST_F(NodeRelayPaymentsTest, OurRelaysEndNoticeIsSignedAndSentAndItsRefusalOrFailureComesBack) {
  List(true);
  NodeRelayPayments payments(store_, marks_, Ports());
  const int64_t ends_at = kNow + 30LL * 24 * 60 * 60 * 1000;
  auto taken = payments.SetEnd(relay_id_, ends_at);
  ASSERT_TRUE(taken) << taken.error().message;
  EXPECT_EQ(*taken, RelayEndSetOutcome::kTaken);
  ASSERT_EQ(node_->Count("end-set"), 1u);
  RelayEndNotice sent;
  ASSERT_TRUE(ReadSignedRelayEndNotice(node_->sent.back().body, me_.typed_b64, &sent).accepted()) << "signed by us";
  EXPECT_EQ(sent.provider, me_.account_id);
  EXPECT_EQ(sent.relay_id, relay_id_);
  EXPECT_EQ(sent.issued_at, kNow);
  EXPECT_EQ(sent.ends_at, ends_at);
  EXPECT_EQ(payments.SetEnd(relay_id_, 0).value(), RelayEndSetOutcome::kTaken) << "0 withdraws the notice";

  node_->refusal = "invalid_request"; // not newer than the one it holds, or inside its grace period
  EXPECT_EQ(payments.SetEnd(relay_id_, ends_at).value(), RelayEndSetOutcome::kRefused);
  node_->refusal.clear();
  node_->unanswered = true;
  EXPECT_FALSE(payments.SetEnd(relay_id_, ends_at)) << "no answer: an error";
  node_->unanswered = false;

  const size_t sent_before = node_->sent.size();
  EXPECT_FALSE(payments.SetEnd(relay_id_, -1)) << "a date before 1970";
  reached_ = false;
  EXPECT_FALSE(payments.SetEnd(relay_id_, ends_at)) << "not reached";
  reached_ = true;
  EXPECT_EQ(node_->sent.size(), sent_before) << "nothing sent";

  List(false); // a friend's relay
  EXPECT_FALSE(payments.SetEnd(relay_id_, ends_at)) << "an end notice is its owner's";
  EXPECT_EQ(node_->sent.size(), sent_before);
}

TEST_F(NodeRelayPaymentsTest, OnlyItsOwnerSetsAnOffer) {
  List(false);
  NodeRelayPayments payments(store_, marks_, Ports());
  EXPECT_FALSE(payments.SetOfferResult(relay_id_, RelayOffer{}, kPayTo));
  EXPECT_TRUE(node_->sent.empty());
}

TEST_F(NodeRelayPaymentsTest, AQuoteThatMatchesTheOfferComesWithItsPaymentRequest) {
  List(false);
  NodeRelayPayments payments(store_, marks_, Ports());
  const RelayOffer offer = OwnersOffer();
  node_->offers = {offer};
  node_->quotes = {Pending(3)};
  auto quote = payments.Quote(relay_id_, 3);
  ASSERT_TRUE(quote) << quote.error().message;
  EXPECT_EQ(quote->outcome, RelayPayQuoteOutcome::kAnswered);
  EXPECT_TRUE(quote->matches);
  EXPECT_EQ(quote->quote, Pending(3));
  ASSERT_TRUE(quote->offer.has_value());
  EXPECT_EQ(*quote->offer, offer);
  const PayRequest request = PayRequestForQuote(Pending(3), offer).value();
  EXPECT_EQ(quote->request_text, PayRequestText(request));
  EXPECT_TRUE(quote->request_text.starts_with("pp-pay-v1:")) << quote->request_text;

  const Object& call = node_->sent.back().body;
  EXPECT_EQ(node_->sent.back().op, "pay-quote");
  EXPECT_EQ(call.getIf<int64_t>("periods").value_or(0), 3);
  EXPECT_EQ(call.getString("public_key").value_or(""), me_.typed_b64);
  EXPECT_NE(call.getObject("invite"), nullptr) << "the invite that admits us goes with it";
  EXPECT_TRUE(paid_.empty()) << "pending: nothing paid yet";

  EXPECT_FALSE(payments.Quote(relay_id_, 0)) << "0 periods is the status, not a quote";
  EXPECT_FALSE(payments.Quote(relay_id_, kMaxRelayPayPeriods + 1));
}

TEST_F(NodeRelayPaymentsTest, AQuoteThatDoesNotMatchIsAskedForOnceMoreThenRefused) {
  List(false);
  NodeRelayPayments payments(store_, marks_, Ports());
  node_->offers = {OwnersOffer()};
  RelayPayQuote dearer = Pending(3);
  dearer.amount += 1;
  RelayPayQuote elsewhere = Pending(3);
  elsewhere.pay_to = 1043;
  for (const RelayPayQuote& wrong : {dearer, elsewhere}) {
    node_->sent.clear();
    node_->quote_calls = 0;
    node_->quotes = {wrong};
    const auto quote = payments.Quote(relay_id_, 3);
    ASSERT_FALSE(quote) << "not shown";
    EXPECT_EQ(quote.error().message, kRelayQuoteMismatch);
    EXPECT_EQ(node_->Count("offers"), 2u) << "the offer read again";
    EXPECT_EQ(node_->Count("pay-quote"), 2u) << "asked once more";
  }

  node_->sent.clear();
  node_->quote_calls = 0;
  node_->quotes = {dearer, Pending(3)};
  const auto second = payments.Quote(relay_id_, 3);
  ASSERT_TRUE(second) << "the second answer matches";
  EXPECT_FALSE(second->request_text.empty());
}

TEST_F(NodeRelayPaymentsTest, WhatIsSeenCarriesThroughAndAPaymentSeenIsNotAskedForAgain) {
  List(false);
  NodeRelayPayments payments(store_, marks_, Ports());
  node_->offers = {OwnersOffer()};
  RelayPayQuote seen = Pending(3, kPrice);
  seen.seen = 2 * kPrice; // received + seen reach the amount
  seen.admitted_until = kNow + 60 * 60 * 1000;
  node_->quotes = {seen};
  const auto quote = payments.Quote(relay_id_, 3);
  ASSERT_TRUE(quote) << quote.error().message;
  EXPECT_TRUE(quote->matches);
  EXPECT_EQ(quote->quote.seen, 2 * kPrice);
  EXPECT_EQ(quote->quote.admitted_until, kNow + 60 * 60 * 1000) << "payment seen, you're in";
  EXPECT_TRUE(quote->request_text.empty()) << "nothing left to pay";
  EXPECT_EQ(paid_, std::vector<RelayId>{relay_id_}) << "admitted: our registration there is due now";

  RelayPayQuote part = Pending(3, kPrice);
  part.seen = kPrice;
  node_->quotes = {part};
  const auto partly = payments.Quote(relay_id_, 3);
  ASSERT_TRUE(partly);
  const PayRequest rest = PayRequestForQuote(part, OwnersOffer()).value();
  EXPECT_EQ(rest.amount, kPrice) << "what is left: amount − received − seen";
  EXPECT_EQ(partly->request_text, PayRequestText(rest));
}

TEST_F(NodeRelayPaymentsTest, TheStatusShowsAQuoteUnderAnEarlierOfferButOffersNoPaymentOnIt) {
  List(false);
  NodeRelayPayments payments(store_, marks_, Ports());
  node_->offers = {OwnersOffer(kPrice + 1)}; // the owner priced it again since
  node_->quotes = {Pending(3)};
  auto status = payments.Status(relay_id_);
  ASSERT_TRUE(status) << status.error().message;
  EXPECT_EQ(node_->sent.back().body.getIf<int64_t>("periods").value_or(-1), 0) << "0 periods: the status";
  EXPECT_EQ(status->quote, Pending(3)) << "shown as it is";
  EXPECT_FALSE(status->matches);
  EXPECT_TRUE(status->request_text.empty()) << "not offered for payment";

  RelayPayQuote credited = Pending(3, 3 * kPrice);
  credited.state = RelayPayState::kCredited;
  credited.paid_until = kNow + 90LL * 24 * 60 * 60 * 1000;
  node_->quotes = {credited};
  status = payments.Status(relay_id_);
  ASSERT_TRUE(status);
  EXPECT_EQ(status->quote.state, RelayPayState::kCredited);
  EXPECT_EQ(paid_, std::vector<RelayId>{relay_id_}) << "credited: our registration there is due now";

  node_->quotes = {RelayPayQuote{.state = RelayPayState::kFree}};
  node_->offers = {};
  status = payments.Status(relay_id_);
  ASSERT_TRUE(status);
  EXPECT_EQ(status->quote.state, RelayPayState::kFree);
  EXPECT_FALSE(status->offer.has_value()) << "no offer: free";
  EXPECT_TRUE(status->request_text.empty());

  node_->refusal = "invite_required";
  node_->refusal_status = 403;
  status = payments.Status(relay_id_);
  ASSERT_TRUE(status);
  EXPECT_EQ(status->outcome, RelayPayQuoteOutcome::kInviteRequired);
}

// pp-specs NODE_RELAY_RECORDS.md § Membership: a quote's or status's answer that says the owner revoked us, whatever its
// outcome, stops the relay at once; nothing else of it is acted on.
TEST_F(NodeRelayPaymentsTest, AnAnswerThatSaysWeWereRevokedStopsTheRelayAndNothingElse) {
  List(false);
  NodeRelayPayments payments(store_, marks_, Ports());
  node_->offers = {OwnersOffer()};
  RelayPayQuote credited = Pending(1, kPrice);
  credited.state = RelayPayState::kCredited;
  credited.paid_until = kNow + 1000;
  node_->quotes = {credited};
  node_->membership = RelayMembership::kRevoked;
  auto status = payments.Status(relay_id_);
  ASSERT_TRUE(status) << status.error().message;
  EXPECT_TRUE(status->revoked);
  EXPECT_EQ(revoked_, std::vector<RelayId>{relay_id_}) << "the relay goes at once";
  EXPECT_TRUE(paid_.empty()) << "no registration on a relay that revoked us";

  auto quote = payments.Quote(relay_id_, 1);
  ASSERT_TRUE(quote) << quote.error().message;
  EXPECT_TRUE(quote->revoked);
  EXPECT_TRUE(quote->request_text.empty());
  EXPECT_EQ(node_->Count("pay-quote"), 2u) << "not asked again for a mismatch";

  node_->refusal = "invite_required";
  node_->refusal_status = 403;
  status = payments.Status(relay_id_);
  ASSERT_TRUE(status);
  EXPECT_EQ(status->outcome, RelayPayQuoteOutcome::kInviteRequired);
  EXPECT_TRUE(status->revoked) << "on a refusal too";
  EXPECT_EQ(revoked_.size(), 3u);

  node_->refusal.clear();
  node_->membership = RelayMembership::kUnstated;
  status = payments.Status(relay_id_);
  ASSERT_TRUE(status);
  EXPECT_FALSE(status->revoked);
  EXPECT_EQ(revoked_.size(), 3u);
}

// Said while the relay is not ours, or took no registration of ours since we added it, it is of an earlier one: the price
// is read and quoted as for any invite, so that it can be paid and joined.
TEST_F(NodeRelayPaymentsTest, AWordOnAnEarlierRegistrationLeavesAnInvitesPriceReadable) {
  for (const bool added : {false, true}) {
    SCOPED_TRACE(added);
    List(false);
    OurNodeRelaysList list = store_.List();
    if (added) {
      list.relays[0].joined_by = 0;
    } else {
      list.relays.clear();
    }
    ASSERT_TRUE(store_.Replace(list));
    NodeRelayPayments payments(store_, marks_, Ports());
    node_->offers = {OwnersOffer()};
    node_->quotes = {Pending(1)};
    node_->quote_calls = 0;
    node_->membership = RelayMembership::kRevoked;
    const auto quote = payments.Quote(relay_id_, 1);
    ASSERT_TRUE(quote) << quote.error().message;
    EXPECT_FALSE(quote->revoked);
    EXPECT_TRUE(quote->matches);
    EXPECT_FALSE(quote->request_text.empty());
    EXPECT_TRUE(revoked_.empty());
  }
}

// The answer speaks of when it was asked: not of a registration the relay took meanwhile.
TEST_F(NodeRelayPaymentsTest, ARegistrationTakenWhileAStatusIsAskedIsNotWhatItSaysWasRevoked) {
  List(false);
  OurNodeRelaysList list = store_.List();
  list.relays[0].joined_by = 0;
  ASSERT_TRUE(store_.Replace(list));
  NodeRelayPayments payments(store_, marks_, Ports());
  node_->offers = {OwnersOffer()};
  node_->quotes = {Pending(1)};
  node_->membership = RelayMembership::kRevoked;
  node_->meanwhile = [this] {
    store_.Record(NodeRelayKey(relay_id_), {.state = RelayRegistrationRecord::State::Registered});
  };
  auto status = payments.Status(relay_id_);
  ASSERT_TRUE(status) << status.error().message;
  EXPECT_FALSE(status->revoked);
  EXPECT_TRUE(revoked_.empty());

  status = payments.Status(relay_id_);
  ASSERT_TRUE(status) << status.error().message;
  EXPECT_TRUE(status->revoked) << "said of this registration now";
  EXPECT_EQ(revoked_.size(), 1u);
}

TEST_F(NodeRelayPaymentsTest, ARelayWeAreInvitedToIsPricedBeforeItIsAdded) {
  OurNodeRelaysList list;
  list.received.push_back(Invited());
  ASSERT_TRUE(store_.Replace(list));
  NodeRelayPayments payments(store_, marks_, Ports());
  node_->offers = {OwnersOffer()};
  node_->quotes = {RelayPayQuote{.state = RelayPayState::kCredited,
                                 .paid_until = kNow + 1000,
                                 .network = kPayTo.network_id,
                                 .pay_to = kPayTo.account,
                                 .amount = kPrice,
                                 .received = kPrice,
                                 .periods = 1,
                                 .reference = Reference(),
                                 .expires_at = kNow + 1000}};
  auto offers = payments.OffersAnswer(relay_id_);
  ASSERT_TRUE(offers) << offers.error().message;
  EXPECT_EQ(offers->offers.size(), 1u) << "its owner is the invite's provider";
  ASSERT_TRUE(payments.Status(relay_id_));
  EXPECT_TRUE(paid_.empty()) << "not added: no registration of ours there to make due";
}

// A relay that serves an older offer than one this device saw: not its owner's present terms. It is neither free nor a
// price: no quote is asked for, and one the relay holds is not offered for payment.
TEST_F(NodeRelayPaymentsTest, AnOfferOlderThanOneSeenIsNotCurrentAndNeverPaid) {
  List(false);
  const RelayOffer earlier = OwnersOffer(kPrice, nullptr, kNow - 5000);
  const RelayOffer newer = OwnersOffer(2 * kPrice, nullptr, kNow - 1000);
  {
    NodeRelayPayments payments(store_, marks_, Ports());
    node_->offers = {newer};
    ASSERT_EQ(payments.OffersAnswer(relay_id_)->offers, std::vector<RelayOffer>{newer});
  }
  RelayOfferMarks kept(dir_.string(), [] { return kNow; }); // the app started again
  kept.Load();
  NodeRelayPayments payments(store_, kept, Ports());
  node_->offers = {earlier};
  const auto answer = payments.OffersAnswer(relay_id_);
  ASSERT_TRUE(answer);
  EXPECT_TRUE(answer->offers.empty());
  EXPECT_EQ(answer->older_than_seen, std::vector<RelayOfferWho>{RelayOfferWho::Friends}) << "told apart from no offer";

  node_->sent.clear();
  node_->quotes = {Pending(3)}; // it would match the earlier offer
  const auto quote = payments.Quote(relay_id_, 3);
  ASSERT_FALSE(quote);
  EXPECT_EQ(quote.error().message, kRelayOfferNotCurrent);
  EXPECT_EQ(node_->Count("pay-quote"), 0u) << "none asked for";

  const auto status = payments.Status(relay_id_);
  ASSERT_TRUE(status) << status.error().message;
  EXPECT_TRUE(status->offer_not_current);
  EXPECT_FALSE(status->offer);
  EXPECT_FALSE(status->matches);
  EXPECT_TRUE(status->request_text.empty());
  EXPECT_EQ(status->quote, Pending(3)) << "shown as the relay says it";

  node_->offers = {newer};
  RelayPayQuote present = Pending(3);
  present.amount = 3 * 2 * kPrice;
  node_->quote_calls = 0;
  node_->quotes = {present};
  const auto current = payments.Quote(relay_id_, 3);
  ASSERT_TRUE(current) << current.error().message;
  EXPECT_TRUE(current->matches);
  EXPECT_FALSE(current->offer_not_current);

  node_->offers = {};
  node_->quote_calls = 0;
  const auto none = payments.Status(relay_id_);
  ASSERT_TRUE(none);
  EXPECT_FALSE(none->offer_not_current) << "no offer served: as before";
}

// Our own relay taking a new offer of ours is a mark too: serving the one before it is found out.
TEST_F(NodeRelayPaymentsTest, OurOfferTakenMakesTheOneBeforeItNotCurrent) {
  List(true);
  NodeRelayPayments payments(store_, marks_, Ports());
  RelayOffer terms{.retention_days = 7, .max_records = 1000, .max_bytes = 16777216, .price_minor = 0};
  RelayOffer before = terms;
  before.provider = me_.account_id;
  before.relay_id = relay_id_;
  before.issued_at = kNow - 5000;
  node_->offers = {SignRelayOffer(before, me_.Signer()).value()};
  node_->refusal = "invalid_request";
  node_->refusal_status = 400;
  ASSERT_EQ(payments.SetOfferResult(relay_id_, terms, std::nullopt)->outcome, RelayOfferSetOutcome::kRefused);
  node_->refusal.clear();
  EXPECT_EQ(payments.OffersAnswer(relay_id_)->offers.size(), 1u) << "refused: the one before stands";
  ASSERT_EQ(payments.SetOfferResult(relay_id_, terms, std::nullopt)->outcome, RelayOfferSetOutcome::kTaken);
  EXPECT_EQ(payments.OffersAnswer(relay_id_)->older_than_seen.size(), 1u);
}

} // namespace
} // namespace pp::delivery
