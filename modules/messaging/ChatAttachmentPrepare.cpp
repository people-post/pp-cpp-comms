#include "messaging/ChatAttachmentPrepare.h"

#include "content/SealedContent.h"
#include "messaging/AttachmentCache.h"

#include "messaging/types/Names.h"

namespace pp::messaging {

Roe<PreparedChatAttachment> PrepareChatAttachmentFromBytes(const std::vector<uint8_t>& plaintext,
                                                           const std::string& filename, const std::string& mime,
                                                           const uint64_t max_bytes) {
  if (plaintext.empty()) {
    return Error("Attachment file is empty");
  }
  if (plaintext.size() > max_bytes) {
    return Error("Attachment is over the size limit");
  }

  auto sealed = SealContent(plaintext);
  if (!sealed) {
    return sealed.error();
  }

  PreparedChatAttachment prepared;
  prepared.fields = std::move(sealed->ref);
  prepared.fields.filename = filename.empty() ? "attachment" : filename;
  prepared.fields.mime = mime.empty() ? AttachmentMimeFromFilename(prepared.fields.filename) : mime;
  prepared.ciphertext = std::move(sealed->ciphertext); // no second copy
  return prepared;
}

} // namespace pp::messaging
