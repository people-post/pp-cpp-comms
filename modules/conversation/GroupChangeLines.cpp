#include "conversation/GroupChangeLines.h"

#include "conversation/GroupMembershipCodec.h"
#include "conversation/GroupPicture.h"
#include "conversation/types/GroupRosterVersion.h"

#include "common/Utilities.h"

#include "conversation/types/Names.h"

namespace pp::conversation {
namespace group_change_lines {

std::optional<ThreadMessage> LineFor(const std::string& thread_id, const GroupChange& change, const uint64_t epoch) {
  Roe<std::string> detail = Error("no line");
  GroupMembershipControlType type = GroupMembershipControlType::MemberLeft;
  std::string text;
  switch (change.kind) {
    case GroupChangeKind::Leave:
      detail = GroupMembershipCodec::EncodeMemberLeft(change.group_id, change.signer, epoch);
      text = "Member left";
      break;
    case GroupChangeKind::Remove:
      type = GroupMembershipControlType::MemberRemoved;
      detail = GroupMembershipCodec::EncodeMemberRemoved(change.group_id, change.member, epoch, change.signer);
      text = "Member removed";
      break;
    case GroupChangeKind::Add: {
      type = GroupMembershipControlType::MemberJoined;
      GroupMembershipCodec::MemberJoinedPayload joined;
      joined.group_id = change.group_id;
      joined.member_identity = change.member;
      joined.roster_epoch = epoch;
      joined.added_by = change.signer;          // "Alice added Carol"
      joined.by_link = !change.link_id.empty(); // "Carol joined by Alice's link"
      detail = GroupMembershipCodec::EncodeMemberJoined(joined);
      text = "Member joined the group";
      break;
    }
    case GroupChangeKind::Rename:
      type = GroupMembershipControlType::GroupRenamed;
      detail = GroupMembershipCodec::EncodeGroupRenamed(change.group_id, change.title, epoch, change.title_version);
      text = "Group renamed to " + change.title;
      break;
    default:
      return std::nullopt;
  }
  if (!detail) {
    return std::nullopt;
  }
  auto line = GroupMembershipCodec::BuildSystemMessage(thread_id, type, text, *detail, change.signer);
  if (!line) {
    return std::nullopt;
  }
  return std::move(*line);
}

Roe<std::optional<std::string>> Append(IThreadStore& store, const std::string& group_id,
                                       const std::vector<GroupChange>& changes, const uint64_t epoch,
                                       const std::string& local_identity) {
  std::optional<std::string> about_us;
  if (changes.empty()) {
    return about_us;
  }
  auto thread = store.FindGroupThread(group_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread) {
    return about_us; // the chat was deleted here
  }
  for (const GroupChange& change : changes) {
    auto line = LineFor((*thread)->id, change, epoch);
    if (!line) {
      continue;
    }
    if (auto appended = store.AppendMessage(*line); !appended) {
      return appended.error();
    }
    if (change.kind == GroupChangeKind::Remove && !local_identity.empty() && change.member == local_identity) {
      about_us = (*thread)->id;
    }
  }
  GroupRosterVersion::Bump(); // the composer's `@` lines see the new roster
  return about_us;
}

Roe<void> AppendPicture(IThreadStore& store, const std::string& group_id, const GroupChange& change) {
  const std::optional<GroupPicture> said = group_picture::Of(change);
  if (!said) {
    return {};
  }
  auto thread = store.FindGroupThread(group_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread) {
    return {}; // the chat was deleted here
  }
  const bool taken_away = !said->picture;
  auto line = GroupMembershipCodec::BuildSystemMessage(
      (*thread)->id, GroupMembershipControlType::GroupPictureChanged,
      taken_away ? "Group picture removed" : "Group picture changed",
      GroupMembershipCodec::EncodeGroupPictureChanged({.group_id = group_id, .taken_away = taken_away}), change.signer);
  if (!line) {
    return line.error();
  }
  auto appended = store.AppendMessage(*line);
  return appended ? Roe<void>() : Roe<void>(appended.error());
}

Roe<std::optional<std::string>> AppendRemovedUs(IThreadStore& store, const std::string& group_id, const uint64_t epoch,
                                                const std::string& local_identity, const std::string& told_by) {
  auto thread = store.FindGroupThread(group_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread || local_identity.empty()) {
    return std::optional<std::string>();
  }
  auto detail = GroupMembershipCodec::EncodeMemberRemoved(group_id, local_identity, epoch); // no `by`: not known
  if (!detail) {
    return detail.error();
  }
  auto line = GroupMembershipCodec::BuildSystemMessage((*thread)->id, GroupMembershipControlType::MemberRemoved,
                                                       "Member removed", *detail, told_by);
  if (!line) {
    return line.error();
  }
  if (auto appended = store.AppendMessage(*line); !appended) {
    return appended.error();
  }
  GroupRosterVersion::Bump();
  return std::optional<std::string>((*thread)->id);
}

Roe<void> AppendLost(IThreadStore& store, const std::string& group_id, const std::vector<GroupChange>& lost,
                     const std::string& account, const std::string& device) {
  using Lost = GroupMembershipCodec::LostChange;
  GroupMembershipCodec::GroupChangesLostPayload payload{.group_id = group_id, .lost = {}};
  for (const GroupChange& change : lost) {
    if (change.signer != account || change.signer_device != device) {
      continue; // its maker's device says so
    }
    switch (change.kind) {
      case GroupChangeKind::Add:
        payload.lost.push_back({.kind = Lost::Kind::Add, .member = change.member, .by_link = !change.link_id.empty()});
        break;
      case GroupChangeKind::Remove:
        payload.lost.push_back({.kind = Lost::Kind::Remove, .member = change.member});
        break;
      case GroupChangeKind::Rename:
        payload.lost.push_back({.kind = Lost::Kind::Rename, .title = change.title});
        break;
      case GroupChangeKind::LinkAdd:
        payload.lost.push_back({.kind = Lost::Kind::LinkAdd, .link_id = change.link_id});
        break;
      case GroupChangeKind::LinkRevoke:
        payload.lost.push_back({.kind = Lost::Kind::LinkRevoke, .link_id = change.link_id});
        break;
      case GroupChangeKind::Leave:
        break;
    }
  }
  if (payload.lost.empty()) {
    return {};
  }
  auto thread = store.FindGroupThread(group_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread) {
    return {}; // the chat was deleted here
  }
  auto line = GroupMembershipCodec::BuildSystemMessage((*thread)->id, GroupMembershipControlType::GroupChangesLost,
                                                       "Some of your changes aren't in the group",
                                                       GroupMembershipCodec::EncodeGroupChangesLost(payload), account);
  if (!line) {
    return line.error();
  }
  auto appended = store.AppendMessage(*line);
  return appended ? Roe<void>() : Roe<void>(appended.error());
}

Roe<void> FollowTitle(IThreadStore& store, const std::string& group_id, const std::string& title) {
  auto thread = store.FindGroupThread(group_id);
  if (!thread) {
    return thread.error();
  }
  if (!*thread || title.empty() || (*thread)->title == title) {
    return {};
  }
  Thread row = **thread;
  row.title = title;
  row.updated_at = util::NowUnixMs();
  if (auto saved = store.UpsertThread(row); !saved) {
    return saved.error();
  }
  return {};
}

} // namespace group_change_lines
} // namespace pp::conversation
