#pragma once

#include "core/crypto/RelayId.h"
#include "core/crypto/blob/BlobId.h"
#include "core/net/RelayAudience.h"
#include "core/net/RelayStore.h"
#include "core/net/RelayStoreTransfer.h"
#include "core/net/RelayTransport.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include "content/types/Names.h"

namespace pp::content {

/** How long a sender holds a file's blob when the relay allows it (projects/file-delivery FD004): 30 days. */
inline constexpr int64_t kFileHoldMs = 30LL * 24 * 60 * 60 * 1000;

/**
 * When a hold taken at `now_ms` ends: 30 days on, or sooner when the relay's `max_hold_s` is shorter (0 is no limit).
 */
int64_t FileHoldUntil(const StoreUsage& usage, int64_t now_ms);

/**
 * Whether our account can hold a blob of `blob_length` bytes at the relay `usage` describes, put over the link the
 * usage was read on: standing `active`, `serving`, no end announced, the blob within `max_blob_bytes` and within our
 * quota (FD004's holder).
 */
bool CanHoldFile(const StoreUsage& usage, uint64_t blob_length);

/** A blob's bytes in memory, by chunk (a put from a ciphertext not staged on disk). */
class MemoryChunkSource : public IStoreChunkSource {
public:
  explicit MemoryChunkSource(std::span<const uint8_t> bytes) : bytes_(bytes) {}
  Roe<std::vector<uint8_t>> ReadChunk(uint64_t index, uint64_t size) override;

private:
  std::span<const uint8_t> bytes_;
};

/** A blob's chunks kept in memory as they arrive (a small get, and tests). */
class MemoryChunkSink : public IStoreChunkSink {
public:
  Roe<void> Prepare(uint64_t byte_length) override;
  Roe<void> WriteChunk(uint64_t index, std::span<const uint8_t> bytes) override;
  std::vector<uint8_t> Take() { return std::move(bytes_); }

private:
  std::vector<uint8_t> bytes_;
  uint64_t byte_length_ = 0;
};

/** Who asks for a blob: our account (a signed read), or nobody (a blob anyone may read: the relay learns no account). */
enum class StoreReader : uint8_t { OurAccount, Anyone };

/**
 * One relay's store, for our account (pp-specs contracts/relay/STORE.md): its usage, a hold with its put, a get, a
 * release. The relay's calls go over `transport` (the relay protocol, on Amp or HTTPS); its bytes over channels
 * `opener` opens, or as requests under `https` when it is set. All are signed for `audience` by our account key. A
 * refusal of `relayed` is tried once more on a new link, as the contract allows; every other refusal comes back as the
 * result's outcome, a relay that does not serve the store over HTTPS among them (kStoreUnavailable, kNotServed).
 *
 * Blocking: worker threads (the large-transfer lane for a file over 4 MiB).
 */
class NodeRelayStore {
public:
  struct Parts {
    RelayId relay_id;
    std::shared_ptr<IRelayTransport> transport;
    std::shared_ptr<IRelayAudience> audience;
    /** The bytes' channels on Amp; not used when `https` is set. */
    std::shared_ptr<IStoreChannelOpener> opener;
    /** The store over HTTPS at this relay: its bytes go as requests. `transport` is then an HttpRelayTransport. */
    std::optional<StoreHttpsBinding> https;
    std::string account_id;
    RelayAuthSigner sign;
    /** Unix milliseconds (the signed calls' timestamp, and a hold's start). */
    std::function<int64_t()> now_ms;
  };

  explicit NodeRelayStore(Parts parts);

  const RelayId& relay_id() const { return parts_.relay_id; }

  /** `store-list`'s usage: our use and the relay's limits, for the link this call goes on. */
  Roe<StoreResult<StoreUsage>> Usage();

  /**
   * Holds `tree`'s blob until `until` (Unix ms; 0: no end) for `read` and puts the chunks the relay needs, read from
   * `source`. A blob the relay has whole needs no bytes. `complete` once the relay has it all.
   */
  Roe<StorePutResult> Put(const BlobTree& tree, IStoreChunkSource& source, int64_t until,
                          const StoreTransferControl& control = {}, StoreRead read = StoreRead::kAccounts);

  /**
   * Holds the blob until `until` for `read` without putting bytes: a hold we have changes its end. The answer's `need`
   * is not empty when the relay lacks bytes: Put them.
   */
  Roe<StoreResult<StoreHoldAnswer>> Hold(const BlobId& blob_id, uint64_t blob_length, int64_t until, StoreRead read);

  /** Gets `blob_id` into `sink` as `reader`, each chunk checked against the id. */
  Roe<StoreGetResult> Get(const BlobId& blob_id, IStoreChunkSink& sink, const StoreGetOptions& options,
                          const StoreTransferControl& control = {}, StoreReader reader = StoreReader::OurAccount);

  /** Ends our hold on `blob_id`, or its unfinished upload. Releasing what we do not hold succeeds. */
  Roe<StoreOutcome> Release(const BlobId& blob_id);

private:
  Parts parts_;
  RelayStoreClient client_;
  RelayStoreTransfer transfer_;
};

/** A refusal worth one more try on a new link: `store_unavailable` with reason `relayed`. */
bool StoreRelayed(const StoreOutcome& outcome);

} // namespace pp::content
