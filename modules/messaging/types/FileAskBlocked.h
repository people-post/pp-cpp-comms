#pragma once

#include <cstdint>

#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * Why no file ask may go now: the code of ConversationsHub::AskForFile's error (Error::code), for the app's own
 * wording. Any other code (0 included) is a failure the person cannot act on (messaging not ready, no such message).
 */
enum class FileAskBlocked : int32_t {
  /** Not a received file (our own, or not a file). */
  NotReceived = 1,
  /** The sender's app cannot answer an ask: the file is no longer available. */
  SenderCannotAnswer = 2,
  /** Asked about this file already today (and the place last offered did not fail). */
  AskedToday = 3,
};

/** The error text that goes with the code (English; the app words it itself). */
constexpr const char* FileAskBlockedText(const FileAskBlocked blocked) {
  switch (blocked) {
    case FileAskBlocked::NotReceived:
      return "Not a received file";
    case FileAskBlocked::SenderCannotAnswer:
      return "The file is no longer available";
    case FileAskBlocked::AskedToday:
      return "Asked already today";
  }
  return "";
}

} // namespace pp::messaging
