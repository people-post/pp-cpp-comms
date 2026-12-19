#pragma once

#include "messaging/types/Names.h"

namespace pp::messaging {

/** What the answerer did with a file ask (FileAsk.h): a place on a node or a link, or why none. */
enum class FileOfferResult { Node, Url, Gone, Busy, CannotPlace };

} // namespace pp::messaging
