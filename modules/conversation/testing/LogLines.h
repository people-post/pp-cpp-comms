#pragma once

#include "common/Logger.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * The lines every logger writes, at INFO and above, for a test that checks a line is written (MC001 6: every refusal
 * says why). A handler cannot be taken off a logger, so there is one for the process; Start() empties it.
 */
class LogLines final : public logging::Handler {
public:
  static LogLines& Start() {
    static const std::shared_ptr<LogLines> capture = [] {
      auto made = std::make_shared<LogLines>();
      made->setLevel(logging::Level::INFO);
      logging::getRootLogger().addHandler(made);
      return made;
    }();
    capture->Clear();
    return *capture;
  }

  void emit(logging::Level level, const std::string& /*logger*/, const std::string& message) override {
    if (level < getLevel()) {
      return; // a handler filters by its own level (the logger hands it every line)
    }
    std::lock_guard lock(mutex_);
    lines_.push_back(message);
  }

  void Clear() {
    std::lock_guard lock(mutex_);
    lines_.clear();
  }

  /** Whether a line written since Start() holds `needle`. */
  bool Has(const std::string& needle) const {
    std::lock_guard lock(mutex_);
    for (const std::string& line : lines_) {
      if (line.find(needle) != std::string::npos) {
        return true;
      }
    }
    return false;
  }

private:
  mutable std::mutex mutex_;
  std::vector<std::string> lines_;
};

} // namespace pp::conversation
