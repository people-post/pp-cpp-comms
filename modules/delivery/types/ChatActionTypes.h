#pragma once

#include <optional>
#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {

struct TranscriptChatAction {
  std::string label;
  std::string message;
  std::optional<std::string> payload;
};

} // namespace pp::delivery
