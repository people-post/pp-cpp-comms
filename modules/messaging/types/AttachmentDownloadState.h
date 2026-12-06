#pragma once

#include "messaging/types/Names.h"

namespace pp::messaging {

/** Where a message's attachment is: on disk, waiting, downloading, failed, or above the size this device takes. */
enum class AttachmentDownloadState { Ready, Pending, Downloading, Failed, TooLarge };

} // namespace pp::messaging
