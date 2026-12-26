#pragma once

#include "calls/CallCharge.h"
#include "calls/CallChat.h"
#include "calls/CallInvitePolicy.h"
#include "conversation/types/GroupCopyState.h"
#include "conversation/types/LiveInvitePolicy.h"
#include "conversation/types/ThreadRecordTypes.h"
#include "pricing/types/PricingTypes.h"

#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

/**
 * Words that calls and the records each have of their own, turned into each other. A value added to one of them and not
 * here fails the build (the module's sources are compiled with -Werror=switch).
 */
pricing::InitiationChargeDecision DecisionOf(calls::CallCharge charge);
calls::CallCharge ChargeOf(pricing::InitiationChargeDecision decision);

calls::CallInvitePolicy CallPolicyOf(conversation::LiveInvitePolicy policy);
conversation::LiveInvitePolicy LivePolicyOf(calls::CallInvitePolicy policy);

/** No call starts from a chat with the assistant. */
calls::CallChatKind ChatKindOf(conversation::ThreadKind kind);
calls::CallGroupCopyOrder CopyOrderOf(conversation::GroupCopyOrder order);

} // namespace pp::calls_binding
