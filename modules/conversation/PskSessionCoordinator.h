#pragma once

#include "delivery/types/IPeerSessionStore.h"
#include "conversation/types/IThreadKeyState.h"

#include "common/Error.h"

#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {

struct PskExportView {
  std::string master_psk_b64;
  std::string fingerprint;
};

struct PskSessionStatus {
  bool has_psk = false;
  bool verified = false;
  std::string fingerprint;
  uint32_t session_epoch = 1;
};

/** PSK generate, import, verify, and rotate orchestration. */
class PskSessionCoordinator {
public:
  PskSessionCoordinator(IThreadKeyState& targets, IPeerSessionStore& psk_store);

  Roe<PskSessionStatus> GetStatus(const std::string& thread_id) const;
  Roe<PskExportView> EnsureGenerated(const std::string& thread_id);
  Roe<PskExportView> GetExportView(const std::string& thread_id) const;
  Roe<std::string> ExportBundleJson(const std::string& thread_id) const;
  Roe<void> ImportRawBase64(const std::string& thread_id, const std::string& raw_b64);
  Roe<void> ImportBundleJson(const std::string& thread_id, const std::string& bundle_json);
  Roe<void> MarkVerified(const std::string& thread_id, int64_t verified_at_ms);
  Roe<std::string> RotatePskAndExportBundle(const std::string& thread_id, int64_t retired_at_ms);

private:
  Roe<PeerSessionKey> TargetKeyForThread(const std::string& thread_id) const;
  /** The chat takes the bundle's key and epoch; its own key from an earlier epoch leaves it at the epoch it has. */
  Roe<void> ApplyBundleToThread(const std::string& thread_id, const PeerSessionKey& key, PskBundleV1 bundle);

  IThreadKeyState& targets_;
  IPeerSessionStore& psk_store_;
};

} // namespace pp::conversation
