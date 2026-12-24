#include "content/testing/InMemoryStoreRelay.h"

#include "common/ValueJson.h"

#include <algorithm>
#include <deque>
#include "content/types/Names.h"

namespace pp::content::testing {

namespace {

std::vector<uint8_t> Frame(const Object& object) {
  const std::string text = DumpJson(object);
  return {text.begin(), text.end()};
}

RelayAnswer Ok(const Object& body) {
  return RelayAnswer{.status = 200, .body = DumpJson(body)};
}

RelayAnswer Refused(const long status, const std::string& code, Object body = {}) {
  body.set("code", code);
  return RelayAnswer{.status = status, .body = DumpJson(body)};
}

RelayAnswer Unavailable(const std::string& reason) {
  Object body;
  body.set("reason", reason);
  return Refused(503, kStoreUnavailableCode, body);
}

class Transport final : public IRelayTransport {
public:
  explicit Transport(std::shared_ptr<InMemoryStoreRelay> relay) : relay_(std::move(relay)) {}
  Roe<RelayAnswer> Call(const std::string_view op, const Object& body) override { return relay_->Call(op, body); }

private:
  std::shared_ptr<InMemoryStoreRelay> relay_;
};

class Channel final : public IStoreChannel {
public:
  explicit Channel(std::shared_ptr<InMemoryStoreRelay> relay) : relay_(std::move(relay)) {}
  Roe<void> Send(const std::span<const uint8_t> message) override {
    if (closed_) {
      return Error("in-memory store channel: closed");
    }
    std::vector<std::vector<uint8_t>> out;
    relay_->OnChannelMessage(state_, message, out);
    for (auto& frame : out) {
      answers_.push_back(std::move(frame));
    }
    return {};
  }
  Roe<std::vector<uint8_t>> Receive(std::chrono::milliseconds) override {
    if (answers_.empty()) {
      return Error("in-memory store channel: no message in time");
    }
    auto next = std::move(answers_.front());
    answers_.pop_front();
    return next;
  }
  void Close() override { closed_ = true; }

private:
  std::shared_ptr<InMemoryStoreRelay> relay_;
  ChannelState state_;
  std::deque<std::vector<uint8_t>> answers_;
  bool closed_ = false;
};

class Opener final : public IStoreChannelOpener {
public:
  explicit Opener(std::shared_ptr<InMemoryStoreRelay> relay) : relay_(std::move(relay)) {}
  Roe<StoreChannelOpened> Open() override { return relay_->OpenChannel(); }

private:
  std::shared_ptr<InMemoryStoreRelay> relay_;
};

} // namespace

uint64_t InMemoryStoreRelay::Blob::Missing() const {
  return static_cast<uint64_t>(std::count(has.begin(), has.end(), false));
}

std::vector<StoreChunkRange> InMemoryStoreRelay::Blob::Need() const {
  std::vector<StoreChunkRange> need;
  for (uint64_t k = 0; k < has.size(); ++k) {
    if (has[k]) {
      continue;
    }
    if (!need.empty() && need.back().to == k) {
      need.back().to = k + 1;
    } else if (need.size() < kStoreMaxNeedRanges) {
      need.push_back({k, k + 1});
    } else {
      break;
    }
  }
  return need;
}

InMemoryStoreRelay::InMemoryStoreRelay() {
  limits.quota_bytes = 1ULL << 30;
  limits.max_blob_bytes = 100ULL << 20;
  limits.max_pending = 8;
  limits.pending_s = 86400;
  limits.grace_s = 7 * 86400;
  limits.serving = true;
  limits.reach = "direct";
}

std::shared_ptr<InMemoryStoreRelay> InMemoryStoreRelay::Make() {
  return std::shared_ptr<InMemoryStoreRelay>(new InMemoryStoreRelay());
}

void InMemoryStoreRelay::Register(const std::string& account_id) {
  std::lock_guard lock(mu_);
  accounts_.try_emplace(account_id);
}

void InMemoryStoreRelay::SetStanding(const std::string& account_id, const std::string& standing) {
  std::lock_guard lock(mu_);
  accounts_[account_id].standing = standing;
}

void InMemoryStoreRelay::RelayNextOpens(const int n) {
  std::lock_guard lock(mu_);
  relayed_opens_ = n;
}

void InMemoryStoreRelay::SetOffline(const bool offline) {
  std::lock_guard lock(mu_);
  offline_ = offline;
}

void InMemoryStoreRelay::RefuseNextHold(const long status, std::string code) {
  std::lock_guard lock(mu_);
  refuse_hold_ = std::make_pair(status, std::move(code));
}

void InMemoryStoreRelay::Damage(const BlobId& blob_id, const uint64_t chunk) {
  std::lock_guard lock(mu_);
  if (auto it = blobs_.find(blob_id); it != blobs_.end()) {
    it->second.damaged.insert(chunk);
  }
}

bool InMemoryStoreRelay::HasWhole(const BlobId& blob_id) const {
  std::lock_guard lock(mu_);
  const auto it = blobs_.find(blob_id);
  return it != blobs_.end() && it->second.tree.has_value();
}

bool InMemoryStoreRelay::Holds(const std::string& account_id, const BlobId& blob_id) const {
  std::lock_guard lock(mu_);
  const auto account = accounts_.find(account_id);
  return account != accounts_.end() && account->second.holds.contains(blob_id);
}

std::vector<uint8_t> InMemoryStoreRelay::BytesOf(const BlobId& blob_id) const {
  std::lock_guard lock(mu_);
  const auto it = blobs_.find(blob_id);
  return it != blobs_.end() && it->second.tree ? it->second.bytes : std::vector<uint8_t>{};
}

void InMemoryStoreRelay::Seed(const std::string& account_id, const std::vector<uint8_t>& bytes, const int64_t until) {
  BlobTree tree = BlobIdBuilder().Update(bytes).Finish();
  std::lock_guard lock(mu_);
  Blob& blob = blobs_[tree.id()];
  blob.byte_length = tree.byte_length();
  blob.bytes = bytes;
  blob.has.assign(tree.chunk_count(), true);
  blob.leaves = tree.leaves();
  const BlobId id = tree.id();
  blob.tree = std::move(tree);
  accounts_[account_id].holds[id] = Hold{.byte_length = bytes.size(), .until = until};
}

uint64_t InMemoryStoreRelay::ChunksWritten() const {
  std::lock_guard lock(mu_);
  return chunks_written_;
}

int InMemoryStoreRelay::GetsOpened() const {
  std::lock_guard lock(mu_);
  return gets_opened_;
}

std::shared_ptr<IRelayTransport> InMemoryStoreRelay::Transport() {
  return std::make_shared<testing::Transport>(shared_from_this());
}

std::shared_ptr<IStoreChannelOpener> InMemoryStoreRelay::Opener() {
  return std::make_shared<testing::Opener>(shared_from_this());
}

InMemoryStoreRelay::Account* InMemoryStoreRelay::AccountLocked(const std::string& account_id) {
  const auto it = accounts_.find(account_id);
  return it == accounts_.end() ? nullptr : &it->second;
}

bool InMemoryStoreRelay::AnyoneMayReadLocked(const BlobId& blob_id) const {
  return std::any_of(accounts_.begin(), accounts_.end(), [&blob_id](const auto& entry) {
    const auto hold = entry.second.holds.find(blob_id);
    return hold != entry.second.holds.end() && hold->second.read == StoreRead::kAnyone;
  });
}

StoreUsage InMemoryStoreRelay::UsageOfLocked(const Account& account) const {
  StoreUsage usage = limits;
  usage.standing = account.standing;
  usage.bytes_held = 0;
  usage.holds = account.holds.size();
  for (const auto& [id, hold] : account.holds) {
    usage.bytes_held += hold.byte_length;
  }
  return usage;
}

Roe<RelayAnswer> InMemoryStoreRelay::Call(const std::string_view op, const Object& body) {
  std::lock_guard lock(mu_);
  if (offline_) {
    return Error("in-memory store relay: unreachable");
  }
  Account* account = AccountLocked(body.getString("account_id").value_or(""));
  if (account == nullptr) {
    return Refused(403, "not_registered");
  }
  if (op == relay_op::kStoreHold) {
    return HoldLocked(body);
  }
  if (op == relay_op::kStoreRelease) {
    const auto id = BlobId::Parse(body.getString("blob_id").value_or(""));
    if (!id) {
      return Refused(400, "invalid_request");
    }
    account->holds.erase(*id);
    const bool held_elsewhere = std::any_of(accounts_.begin(), accounts_.end(),
                                            [&](const auto& entry) { return entry.second.holds.contains(*id); });
    if (!held_elsewhere) {
      blobs_.erase(*id);
    }
    return Ok(Object{});
  }
  if (op == relay_op::kStoreList) {
    StoreListPage page;
    for (const auto& [id, hold] : account->holds) {
      const Blob& blob = blobs_.at(id);
      page.holds.push_back(StoreHoldRow{.blob_id = id,
                                        .byte_length = hold.byte_length,
                                        .until = hold.until,
                                        .read = hold.read,
                                        .state = blob.tree ? StoreState::kComplete : StoreState::kPending,
                                        .need_count = blob.tree ? std::nullopt : std::optional(blob.Missing())});
    }
    page.usage = UsageOfLocked(*account);
    return Ok(StoreListPageToJson(page));
  }
  return Refused(400, "invalid_request");
}

Roe<RelayAnswer> InMemoryStoreRelay::HoldLocked(const Object& body) {
  Account& account = *AccountLocked(body.getString("account_id").value_or(""));
  if (refuse_hold_) {
    const auto [status, code] = *std::exchange(refuse_hold_, std::nullopt);
    return code == kStoreUnavailableCode ? Unavailable("full") : Refused(status, code);
  }
  const auto id = BlobId::Parse(body.getString("blob_id").value_or(""));
  const uint64_t byte_length = body.getNonNegInt("byte_length").value_or(0);
  const int64_t until = body.getIf<int64_t>("until").value_or(0);
  const StoreRead read =
      body.getString("read") == StoreReadName(StoreRead::kAnyone) ? StoreRead::kAnyone : StoreRead::kAccounts;
  if (!id || byte_length == 0) {
    return Refused(400, "invalid_request");
  }
  if (read == StoreRead::kAnyone && !limits.anyone_allowed) {
    return Refused(403, kNotOfferedCode);
  }
  if (account.standing != "active") {
    return Refused(403, kReadOnlyCode);
  }
  if (limits.max_blob_bytes != 0 && byte_length > limits.max_blob_bytes) {
    return Refused(413, kBlobTooLargeCode);
  }
  const StoreUsage usage = UsageOfLocked(account);
  if (!account.holds.contains(*id) && usage.bytes_held + byte_length > limits.quota_bytes) {
    return Refused(413, kQuotaExceededCode);
  }
  auto [it, fresh] = blobs_.try_emplace(*id);
  Blob& blob = it->second;
  if (fresh) {
    blob.byte_length = byte_length;
    blob.has.assign(BlobChunkCount(byte_length), false);
    blob.leaves.assign(BlobChunkCount(byte_length), BlobHash{});
    blob.bytes.assign(byte_length, 0);
  } else if (blob.byte_length != byte_length) {
    return Refused(400, "invalid_request");
  }
  account.holds[*id] = Hold{.byte_length = byte_length, .until = until, .read = read};
  StoreHoldAnswer answer{.state = blob.tree ? StoreState::kComplete : StoreState::kPending,
                         .until = until,
                         .read = read,
                         .chunk_count = BlobChunkCount(byte_length)};
  if (!blob.tree) {
    answer.need = blob.Need();
  }
  return Ok(StoreHoldAnswerToJson(answer));
}

Roe<StoreChannelOpened> InMemoryStoreRelay::OpenChannel() {
  std::lock_guard lock(mu_);
  if (offline_) {
    return Error("in-memory store relay: unreachable");
  }
  if (relayed_opens_ > 0) {
    --relayed_opens_;
    return StoreChannelOpened{.relayed = true};
  }
  return StoreChannelOpened{.channel = std::make_unique<Channel>(shared_from_this())};
}

void InMemoryStoreRelay::OnChannelMessage(ChannelState& channel, const std::span<const uint8_t> message,
                                          std::vector<std::vector<uint8_t>>& out) {
  std::lock_guard lock(mu_);
  // A put's chunk bytes, after its header.
  if (channel.pending_chunk) {
    const uint64_t k = *std::exchange(channel.pending_chunk, std::nullopt);
    const auto found = blobs_.find(*channel.blob_id);
    if (found == blobs_.end()) {
      out.push_back(Frame(StoreAnswerFrame(404, kBlobNotFoundCode, Object{})));
      return;
    }
    Blob& blob = found->second;
    std::vector<BlobHash> proof;
    if (auto read = ReadBlobProof(channel.pending_proof)) {
      proof = std::move(*read);
    }
    Object body;
    body.set("chunk", static_cast<int64_t>(k));
    if (CheckBlobChunk(*channel.blob_id, blob.byte_length, k, message, proof) != BlobChunkCheck::kOk) {
      body.set("need_count", static_cast<int64_t>(blob.Missing()));
      out.push_back(Frame(StoreAnswerFrame(400, kBadChunkCode, body)));
      return;
    }
    if (!blob.has[k]) {
      blob.has[k] = true;
      blob.leaves[k] = BlobLeafHash(message);
      std::copy(message.begin(), message.end(), blob.bytes.begin() + static_cast<std::ptrdiff_t>(k * kBlobChunkBytes));
      ++chunks_written_;
    }
    body.set("need_count", static_cast<int64_t>(blob.Missing()));
    if (blob.Missing() == 0 && !blob.tree) {
      blob.tree = BlobTree::FromLeaves(blob.byte_length, blob.leaves);
    }
    if (blob.tree) {
      body.set("state", std::string(StoreStateName(StoreState::kComplete)));
    }
    out.push_back(Frame(StoreAnswerFrame(200, "", body)));
    return;
  }
  const auto json = TryParseObject(std::string(message.begin(), message.end()));
  if (!json) {
    out.push_back(Frame(StoreAnswerFrame(400, "invalid_request", Object{})));
    return;
  }
  if (channel.op.empty()) {
    channel.op = json->getString("op").value_or("");
    const Object* open = json->getObject("body");
    channel.account_id = open ? open->getString("account_id").value_or("") : "";
    channel.blob_id = BlobId::Parse(open ? open->getString("blob_id").value_or("") : "");
    const bool unsigned_get = channel.op == "get" && channel.account_id.empty();
    Account* account = AccountLocked(channel.account_id);
    if (account == nullptr && !unsigned_get) {
      out.push_back(Frame(StoreAnswerFrame(403, "not_registered", Object{})));
      return;
    }
    const auto blob = channel.blob_id ? blobs_.find(*channel.blob_id) : blobs_.end();
    if (channel.op == "get") {
      ++gets_opened_;
      if (blob == blobs_.end() || !blob->second.tree || (unsigned_get && !AnyoneMayReadLocked(*channel.blob_id))) {
        out.push_back(Frame(StoreAnswerFrame(404, kBlobNotFoundCode, Object{})));
        return;
      }
      Object answer;
      answer.set("byte_length", static_cast<int64_t>(blob->second.byte_length));
      answer.set("chunk_count", static_cast<int64_t>(blob->second.has.size()));
      out.push_back(Frame(StoreAnswerFrame(200, "", answer)));
      return;
    }
    if (blob == blobs_.end() || !account->holds.contains(*channel.blob_id)) {
      out.push_back(Frame(StoreAnswerFrame(404, kBlobNotFoundCode, Object{})));
      return;
    }
    Object answer;
    if (blob->second.tree) {
      answer.set("state", std::string(StoreStateName(StoreState::kComplete)));
    } else {
      answer.set("byte_length", static_cast<int64_t>(blob->second.byte_length));
      answer.set("chunk_count", static_cast<int64_t>(blob->second.has.size()));
      answer.set("need", StoreNeedToJson(blob->second.Need()));
    }
    out.push_back(Frame(StoreAnswerFrame(200, "", answer)));
    return;
  }
  const uint64_t k = json->getNonNegInt("chunk").value_or(UINT64_MAX);
  if (channel.op == "put") {
    channel.pending_chunk = k;
    channel.pending_proof.clear();
    if (const Array* proof = json->getArray("proof")) {
      for (const Value& hash : proof->elements) {
        channel.pending_proof.push_back(asString(hash).value_or(""));
      }
    }
    return;
  }
  const auto found = blobs_.find(*channel.blob_id);
  if (found == blobs_.end() || !found->second.tree) {
    out.push_back(Frame(StoreAnswerFrame(404, kBlobNotFoundCode, Object{})));
    return;
  }
  const Blob& blob = found->second;
  Object body;
  body.set("chunk", static_cast<int64_t>(k));
  if (k >= blob.has.size()) {
    out.push_back(Frame(StoreAnswerFrame(400, kBadChunkCode, body)));
    return;
  }
  if (blob.damaged.contains(k)) {
    out.push_back(Frame(StoreAnswerFrame(409, kBlobDamagedCode, body)));
    return;
  }
  std::vector<Value> proof;
  for (std::string& text : BlobProofText(blob.tree->ProofOf(k))) {
    proof.emplace_back(std::move(text));
  }
  body.set("proof", ArrayValue(std::move(proof)));
  out.push_back(Frame(StoreAnswerFrame(200, "", body)));
  const auto from = blob.bytes.begin() + static_cast<std::ptrdiff_t>(k * kBlobChunkBytes);
  out.emplace_back(from, from + static_cast<std::ptrdiff_t>(BlobChunkSize(blob.byte_length, k)));
}

} // namespace pp::content::testing
