#pragma once

#include "conversation/types/IGroupRosterStore.h"
#include "messaging/PeerDisplayResolver.h"
#include "core/people/DirectoryShadowCache.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

/** Peer naming over the directory nickname cache and (optionally) the group roster. */
inline PeerDisplaySources PeerDisplaySourcesFrom(DirectoryShadowCache& shadows, IGroupRosterStore* roster = nullptr) {
  PeerDisplaySources sources;
  sources.directory = [&shadows](const std::string& identity) { return shadows.Get(identity); };
  if (roster) {
    sources.group_title = [roster](const std::string& group_id) -> std::optional<std::string> {
      auto meta = roster->LoadMetadata(group_id);
      if (meta && *meta && !(*meta)->title.empty()) {
        return (*meta)->title;
      }
      return std::nullopt;
    };
  }
  return sources;
}

} // namespace pp::messaging
