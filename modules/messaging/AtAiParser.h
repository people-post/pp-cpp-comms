#pragma once

#include <string>
#include "messaging/types/Names.h"

namespace pp::messaging {

enum class AtAiMode { None, Local, SharedReply, SharedFull };

struct AtAiParseResult {
  bool is_ai_invoke = false;
  AtAiMode mode = AtAiMode::None;
  std::string prompt;
};

AtAiParseResult ParseAtAiPrefix(const std::string& text);

} // namespace pp::messaging
