#pragma once

#include "messaging/PeerDisplayResolver.h"
#include "messaging/hub/InboxController.h"
#include "messaging/hub/PeerDisplaySources.h"

#include "core/people/ContactsStore.h"
#include "core/people/DirectoryShadowCache.h"

#include <optional>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * A chat's transcript as the inbox builds it, for tests of what screens draw from it (capability-repos CR030: a
 * screen's test reaches messaging through its testing/, not its hub). It wires the inbox to `store` and `contacts` the
 * way the hub does, with the people's names from `shadows`, and lets a test change what the transcript shows.
 */
class TranscriptHarness {
public:
  TranscriptHarness(IThreadStore& store, ContactsStore& contacts, DirectoryShadowCache& shadows)
      : labels_(contacts, PeerDisplaySourcesFrom(shadows)), inbox_(store, contacts, labels_, &shadows) {}

  std::vector<TranscriptRow> BuildTranscript(const std::string& thread_id,
                                             std::optional<int64_t> oldest_inclusive = std::nullopt,
                                             std::optional<int64_t> newest_inclusive = std::nullopt) const {
    return inbox_.BuildTranscript(thread_id, oldest_inclusive, newest_inclusive);
  }
  /** Bound to this harness; valid while it lives. */
  TranscriptFacts Facts() const { return inbox_.Facts(); }
  /** How the features' control messages show (hidden, worded). Not owned. */
  void SetSystemControls(const SystemControlRegistry* controls) { inbox_.SetSystemControls(controls); }
  Roe<void> DeleteMessageForMe(const std::string& thread_id, const std::string& message_id) {
    return inbox_.DeleteMessageForMe(thread_id, message_id);
  }
  Roe<void> UpdatePreview(const std::string& thread_id, const std::string& preview, bool assistant_text = false) {
    return inbox_.UpdatePreview(thread_id, preview, assistant_text);
  }

private:
  PeerDisplayResolver labels_;
  InboxController inbox_;
};

} // namespace pp::messaging
