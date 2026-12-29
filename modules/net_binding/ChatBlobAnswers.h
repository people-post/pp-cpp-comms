#pragma once

#include "common/Error.h"

#include <cstdint>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * A peer's answer to a chat-blob fetch: the sealed bytes, or its refusal (`{"ok": false, …}`) as the error. The bytes
 * are the peer's word: whoever opens them checks them.
 */
Roe<std::vector<uint8_t>> ReadChatBlobFetchAnswer(const std::vector<uint8_t>& body);

/** A peer's answer to a chat-blob push: done only when it says `"ok": true`. */
Roe<void> ReadChatBlobPushAnswer(const std::vector<uint8_t>& body);

} // namespace pp::net_binding
