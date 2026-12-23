#pragma once

#include "messaging/AttachmentDownloadPolicy.h"
#include "conversation/types/GroupTypes.h"
#include "conversation/types/LiveInvitePolicy.h"
#include "mesh/types/AddressDisclosure.h"
#include "messaging/types/Names.h"

namespace pp::messaging {

/** Inbound group-invite + attachment download policy projected from ProfilePreferences. */
struct HubPolicyPrefs {
  GroupInvitePolicy group_invite_policy = GroupInvitePolicy::Everyone;
  AttachmentDownloadPolicy attachment_download_policy = AttachmentDownloadPolicy::Smart;
  /** "Download everything" (AlwaysAuto) on Wi-Fi / on the mobile network; neither ticked: Smart. */
  bool attachment_auto_on_wifi = true;
  bool attachment_auto_on_cellular = false;
  /**
   * Deprecated: use `live_invite_policy` (calls-through-live CT006). The mesh's word for the same preference; goes in a
   * later release. Comms reads neither field: the app passes the one it set to calls.
   */
  mesh::InboundAudience live_session_invite_policy = mesh::InboundAudience::Everyone;
  /**
   * Who may invite us into a live session (the stored "call_invite_policy": who can call me; `LiveInvitePolicyFromName`
   * reads it); the participants'.
   */
  conversation::LiveInvitePolicy live_invite_policy = conversation::LiveInvitePolicy::Everyone;

  bool operator==(const HubPolicyPrefs& other) const {
    return group_invite_policy == other.group_invite_policy &&
           live_session_invite_policy == other.live_session_invite_policy &&
           live_invite_policy == other.live_invite_policy &&
           attachment_download_policy == other.attachment_download_policy &&
           attachment_auto_on_wifi == other.attachment_auto_on_wifi &&
           attachment_auto_on_cellular == other.attachment_auto_on_cellular;
  }
  bool operator!=(const HubPolicyPrefs& other) const { return !(*this == other); }
};

} // namespace pp::messaging
