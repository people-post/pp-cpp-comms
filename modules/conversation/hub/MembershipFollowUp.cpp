#include "conversation/hub/MembershipFollowUp.h"

#include "conversation/hub/GroupMembershipWorkflow.h"
#include "conversation/types/GroupTypes.h"
#include "conversation/types/Names.h"

namespace pp::conversation {

void FollowUpMembershipAfterIngest(GroupMembershipWorkflow* groups, const MembershipOutcome& outcome) {
  if (!groups) {
    return;
  }
  if (outcome.publish_member_joined_group_id && outcome.publish_member_joined_member_identity) {
    (void)groups->PublishMemberJoined(*outcome.publish_member_joined_group_id,
                                      *outcome.publish_member_joined_member_identity,
                                      outcome.publish_member_joined_epoch, outcome.publish_member_joined_invite_nonce);
  }
  if (outcome.admit_group_id) {
    // We invited as a member or admin — our device signs the add and sends it.
    (void)groups->AdmitInvitee(*outcome.admit_group_id, outcome.admit_invite_nonce, outcome.admit_member);
  }
  if (outcome.picture_group_id) {
    groups->NotePicture(*outcome.picture_group_id);
  }
  if (outcome.fold_group_id) {
    groups->ScheduleFold(*outcome.fold_group_id); // debounced, a burst of changes folds once
  }
  if (outcome.catch_up_group_id) {
    (void)groups->StartCatchUp(*outcome.catch_up_group_id, outcome.catch_up_ask, {}, outcome.catch_up_theirs);
  }
  if (outcome.refuse_invite_group_id) {
    (void)groups->RefuseInvite(*outcome.refuse_invite_group_id, outcome.refuse_invite_nonce,
                               outcome.refuse_invite_member, outcome.refuse_invite_reason);
  }
  if (outcome.took_ownership_group_id) {
    (void)groups->SignAndSendRoster(*outcome.took_ownership_group_id, outcome.took_ownership_transfer);
  }
  if (outcome.restart_roster_check_group_id) {
    (void)groups->StartRosterCheck(*outcome.restart_roster_check_group_id);
  }
  // An invite to a group that was dissolved is void; its card in the DM says so instead of offering Accept.
  for (const auto& [inviter, nonce] : outcome.voided_invite_cards) {
    (void)groups->ResolveInviteCard(inviter, nonce, InviteStatus::Expired, "This group was dissolved");
  }
  // A newer invite from the same person to the same group replaced these.
  for (const auto& [inviter, nonce] : outcome.superseded_invite_cards) {
    (void)groups->ResolveInviteCard(inviter, nonce, InviteStatus::Expired, "Replaced by a newer invitation");
  }
}

} // namespace pp::conversation
