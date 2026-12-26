#pragma once

#include "calls/ICallChats.h"
#include "conversation/types/ILiveSessionConversation.h"
#include "conversation/types/IThreadCatalog.h"
#include "conversation/types/ThreadTypes.h"

#include <functional>
#include <memory>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

/** A thread as calls see it. */
calls::CallChat CallChatOf(const conversation::Thread& thread);

/** The device's chats over its thread catalog, which outlives every call and the stack given this. */
std::shared_ptr<const calls::ICallChats> MakeCallChats(const conversation::IThreadCatalog& threads);

/** The conversation a call belongs to, over conversation's own answer to the same questions; it holds it. */
std::shared_ptr<calls::ICallConversation> MakeCallConversation(
    std::shared_ptr<conversation::ILiveSessionConversation> conversation);

} // namespace pp::calls_binding
