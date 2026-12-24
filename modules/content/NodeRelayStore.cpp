#include "content/NodeRelayStore.h"

#include <algorithm>
#include <utility>
#include "content/types/Names.h"

namespace pp::content {

namespace {

constexpr char kStandingActive[] = "active";

RelayStoreTransfer TransferOf(const NodeRelayStore::Parts& parts) {
  if (parts.https) {
    return RelayStoreTransfer(*parts.https, parts.audience, parts.account_id, parts.sign);
  }
  return RelayStoreTransfer(parts.opener, parts.audience, parts.account_id, parts.sign);
}

} // namespace

int64_t FileHoldUntil(const StoreUsage& usage, const int64_t now_ms) {
  int64_t keep_ms = kFileHoldMs;
  if (usage.max_hold_s > 0) {
    const uint64_t cap_ms = usage.max_hold_s * 1000;
    if (cap_ms < static_cast<uint64_t>(keep_ms)) {
      keep_ms = static_cast<int64_t>(cap_ms);
    }
  }
  return now_ms + keep_ms;
}

bool CanHoldFile(const StoreUsage& usage, const uint64_t blob_length) {
  if (usage.standing != kStandingActive || !usage.serving || usage.ends_at != 0 || blob_length == 0) {
    return false;
  }
  if (usage.max_blob_bytes != 0 && blob_length > usage.max_blob_bytes) {
    return false;
  }
  return usage.bytes_held <= usage.quota_bytes && blob_length <= usage.quota_bytes - usage.bytes_held;
}

bool StoreRelayed(const StoreOutcome& outcome) {
  return outcome.code == StoreCode::kStoreUnavailable && outcome.reason == StoreUnavailableReason::kRelayed;
}

Roe<std::vector<uint8_t>> MemoryChunkSource::ReadChunk(const uint64_t index, const uint64_t size) {
  const uint64_t offset = index * kBlobChunkBytes;
  if (offset > bytes_.size() || size > bytes_.size() - offset) {
    return Error("node relay store: the bytes are shorter than their blob");
  }
  const auto first = bytes_.begin() + static_cast<std::ptrdiff_t>(offset);
  return std::vector<uint8_t>(first, first + static_cast<std::ptrdiff_t>(size));
}

Roe<void> MemoryChunkSink::Prepare(const uint64_t byte_length) {
  byte_length_ = byte_length;
  bytes_.resize(static_cast<size_t>(byte_length));
  return {};
}

Roe<void> MemoryChunkSink::WriteChunk(const uint64_t index, std::span<const uint8_t> bytes) {
  const uint64_t offset = index * kBlobChunkBytes;
  if (offset > byte_length_ || bytes.size() > byte_length_ - offset) {
    return Error("node relay store: a chunk past the blob's end");
  }
  std::copy(bytes.begin(), bytes.end(), bytes_.begin() + static_cast<std::ptrdiff_t>(offset));
  return {};
}

NodeRelayStore::NodeRelayStore(Parts parts)
    : parts_(std::move(parts)),
      client_(parts_.transport, parts_.audience, parts_.account_id, parts_.sign),
      transfer_(TransferOf(parts_)) {}

Roe<StoreResult<StoreUsage>> NodeRelayStore::Usage() {
  auto page = client_.List("", 1, parts_.now_ms());
  if (!page) {
    return page.error();
  }
  StoreResult<StoreUsage> result{.outcome = page->outcome};
  if (page->answer) {
    result.answer = page->answer->usage;
  }
  return result;
}

Roe<StorePutResult> NodeRelayStore::Put(const BlobTree& tree, IStoreChunkSource& source, const int64_t until,
                                        const StoreTransferControl& control, const StoreRead read) {
  StorePutResult result;
  for (int attempt = 0; attempt < 2; ++attempt) {
    auto held = client_.Hold(tree.id(), tree.byte_length(), until, read, parts_.now_ms());
    if (!held) {
      return held.error();
    }
    if (!held->outcome.ok()) {
      result.outcome = held->outcome;
      if (StoreRelayed(held->outcome) && attempt == 0) {
        continue;
      }
      return result;
    }
    if (!held->answer) {
      return Error("node relay store: the hold has no answer");
    }
    auto put = transfer_.Put(tree, *held->answer, source, parts_.now_ms(), control); // a whole blob needs no bytes
    if (!put) {
      return put.error();
    }
    result = std::move(*put);
    if (!(StoreRelayed(result.outcome) && attempt == 0)) {
      return result;
    }
  }
  return result;
}

Roe<StoreResult<StoreHoldAnswer>> NodeRelayStore::Hold(const BlobId& blob_id, const uint64_t blob_length,
                                                       const int64_t until, const StoreRead read) {
  return client_.Hold(blob_id, blob_length, until, read, parts_.now_ms());
}

Roe<StoreGetResult> NodeRelayStore::Get(const BlobId& blob_id, IStoreChunkSink& sink, const StoreGetOptions& options,
                                        const StoreTransferControl& control, const StoreReader reader) {
  StoreGetOptions resumed = options;
  for (int attempt = 0;; ++attempt) {
    auto got = transfer_.Get(blob_id, sink, reader == StoreReader::OurAccount, parts_.now_ms(), resumed, control);
    if (!got) {
      return got.error();
    }
    if (!(StoreRelayed(got->outcome) && attempt == 0)) {
      return got;
    }
    if (!got->have.empty()) {
      resumed.have = got->have;
    }
  }
}

Roe<StoreOutcome> NodeRelayStore::Release(const BlobId& blob_id) {
  return client_.Release(blob_id, parts_.now_ms());
}

} // namespace pp::content
