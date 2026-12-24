#pragma once

#include "core/crypto/blob/BlobId.h"
#include "core/net/RelayStore.h"
#include "core/net/RelayStoreTransfer.h"
#include "core/net/RelayTransport.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <string>
#include <utility>
#include <vector>
#include "content/types/Names.h"

namespace pp::content::testing {

/** One channel's state on the relay's side. */
struct ChannelState {
  std::string op;
  std::string account_id;
  std::optional<BlobId> blob_id;
  std::optional<uint64_t> pending_chunk;
  std::vector<std::string> pending_proof;
};

/**
 * A node relay's store in memory (pp-specs contracts/relay/STORE.md), for tests and the lab: blobs by id, each
 * account's holds and use, the calls on the relay protocol (`Transport`) and the bytes protocol (`Opener`). Signatures
 * are not checked: the account is the one the call names; a get that names none reads what is held for anyone. A
 * registered account is active unless set otherwise.
 * Thread-safe.
 */
class InMemoryStoreRelay : public std::enable_shared_from_this<InMemoryStoreRelay> {
public:
  static std::shared_ptr<InMemoryStoreRelay> Make();

  /** The relay's limits and reach, as `store-list`'s usage reports them (an account's own use is filled in). */
  StoreUsage limits;

  /** Accounts may hold and read only once registered. */
  void Register(const std::string& account_id);
  void SetStanding(const std::string& account_id, const std::string& standing);

  /** The next `n` channel opens report a relayed link (STORE.md § Only on a direct link). */
  void RelayNextOpens(int n);
  /** Every call and open fails as an unreachable relay would (a node off). */
  void SetOffline(bool offline);
  /** The next `store-hold` is refused with `code` (and HTTP `status`). */
  void RefuseNextHold(long status, std::string code);
  /** A chunk the relay lost: gets of it are refused `blob_damaged`. */
  void Damage(const BlobId& blob_id, uint64_t chunk);

  /** The relay has the whole blob. */
  bool HasWhole(const BlobId& blob_id) const;
  /** `account_id` holds the blob. */
  bool Holds(const std::string& account_id, const BlobId& blob_id) const;
  /** The bytes of a whole blob (empty when not whole). */
  std::vector<uint8_t> BytesOf(const BlobId& blob_id) const;
  /** Puts a whole blob there directly, held by `account_id` (a blob put earlier). */
  void Seed(const std::string& account_id, const std::vector<uint8_t>& bytes, int64_t until);
  /** Chunks written by puts, and gets opened, since the start. */
  uint64_t ChunksWritten() const;
  int GetsOpened() const;

  std::shared_ptr<IRelayTransport> Transport();
  std::shared_ptr<IStoreChannelOpener> Opener();

  // The relay's side, for the transport and channels.
  Roe<RelayAnswer> Call(std::string_view op, const Object& body);
  /** A channel's message in, its answers out. */
  void OnChannelMessage(ChannelState& channel, std::span<const uint8_t> message,
                        std::vector<std::vector<uint8_t>>& out);
  Roe<StoreChannelOpened> OpenChannel();

private:
  InMemoryStoreRelay();

  struct Blob {
    uint64_t byte_length = 0;
    std::vector<uint8_t> bytes;
    std::vector<bool> has;
    std::vector<BlobHash> leaves;
    /** Built once every chunk is there: what a get's proofs come from. */
    std::optional<BlobTree> tree;
    std::set<uint64_t> damaged;
    uint64_t Missing() const;
    std::vector<StoreChunkRange> Need() const;
  };
  struct Hold {
    uint64_t byte_length = 0;
    int64_t until = 0;
    StoreRead read = StoreRead::kAccounts;
  };
  struct Account {
    std::string standing = "active";
    std::map<BlobId, Hold> holds;
  };

  StoreUsage UsageOfLocked(const Account& account) const;
  Roe<RelayAnswer> HoldLocked(const Object& body);
  Account* AccountLocked(const std::string& account_id);
  /** Some account holds the blob for anyone to read (an unsigned get). */
  bool AnyoneMayReadLocked(const BlobId& blob_id) const;

  mutable std::mutex mu_;
  std::map<std::string, Account> accounts_;
  /** A blob is known from its first hold, with its length; its bytes as they are put. */
  std::map<BlobId, Blob> blobs_;
  int relayed_opens_ = 0;
  bool offline_ = false;
  std::optional<std::pair<long, std::string>> refuse_hold_;
  uint64_t chunks_written_ = 0;
  int gets_opened_ = 0;
};

} // namespace pp::content::testing
