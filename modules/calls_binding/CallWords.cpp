#include "calls_binding/CallWords.h"

#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

using calls::CallCharge;
using calls::CallChatKind;
using calls::CallGroupCopyOrder;
using calls::CallInvitePolicy;
using conversation::GroupCopyOrder;
using conversation::LiveInvitePolicy;
using conversation::ThreadKind;
using pricing::InitiationChargeDecision;

InitiationChargeDecision DecisionOf(const CallCharge charge) {
  switch (charge) {
    case CallCharge::Waive:
      return InitiationChargeDecision::Waive;
    case CallCharge::TakeAll:
      return InitiationChargeDecision::TakeAll;
  }
  return InitiationChargeDecision::Waive;
}

CallCharge ChargeOf(const InitiationChargeDecision decision) {
  switch (decision) {
    case InitiationChargeDecision::Waive:
      return CallCharge::Waive;
    case InitiationChargeDecision::TakeAll:
      return CallCharge::TakeAll;
  }
  return CallCharge::Waive;
}

CallInvitePolicy CallPolicyOf(const LiveInvitePolicy policy) {
  switch (policy) {
    case LiveInvitePolicy::Everyone:
      return CallInvitePolicy::Everyone;
    case LiveInvitePolicy::Contacts:
      return CallInvitePolicy::Contacts;
    case LiveInvitePolicy::Nobody:
      return CallInvitePolicy::Nobody;
  }
  return CallInvitePolicy::Contacts;
}

LiveInvitePolicy LivePolicyOf(const CallInvitePolicy policy) {
  switch (policy) {
    case CallInvitePolicy::Everyone:
      return LiveInvitePolicy::Everyone;
    case CallInvitePolicy::Contacts:
      return LiveInvitePolicy::Contacts;
    case CallInvitePolicy::Nobody:
      return LiveInvitePolicy::Nobody;
  }
  return LiveInvitePolicy::Contacts;
}

CallChatKind ChatKindOf(const ThreadKind kind) {
  switch (kind) {
    case ThreadKind::Direct:
      return CallChatKind::Direct;
    case ThreadKind::Group:
      return CallChatKind::Group;
    case ThreadKind::Ai:
      return CallChatKind::Other;
  }
  return CallChatKind::Other;
}

CallGroupCopyOrder CopyOrderOf(const GroupCopyOrder order) {
  switch (order) {
    case GroupCopyOrder::Unknown:
      return CallGroupCopyOrder::Unknown;
    case GroupCopyOrder::Same:
      return CallGroupCopyOrder::Same;
    case GroupCopyOrder::Behind:
      return CallGroupCopyOrder::Behind;
    case GroupCopyOrder::Ahead:
      return CallGroupCopyOrder::Ahead;
  }
  return CallGroupCopyOrder::Unknown;
}

} // namespace pp::calls_binding
