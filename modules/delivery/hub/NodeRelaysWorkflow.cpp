#include "delivery/hub/NodeRelaysWorkflow.h"

#include "core/error/AppError.h"
#include "core/net/certificate/RelayOwnership.h"

#include "common/Logger.h"
#include "mesh/types/RelayNames.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <utility>
#include "delivery/types/Names.h"
#include "common/LogText.h"

namespace pp::delivery {

namespace {

const char* IdentityErrorCode(const Error& error) {
  if (AppError::IsNewerFormat(error)) {
    return NodeRelaysWorkflow::kUpgrade;
  }
  if (AppError::CategoryOf(error) == ErrorCategory::Network &&
      (error.code == static_cast<int32_t>(Err::Network::Unreachable) ||
       error.code == static_cast<int32_t>(Err::Network::Timeout))) {
    return NodeRelaysWorkflow::kUnreachable;
  }
  return NodeRelaysWorkflow::kIdentityUnavailable;
}

} // namespace

NodeRelaysWorkflow::NodeRelaysWorkflow(OurNodeRelaysStore& store, Ports ports)
    : store_(store), ports_(std::move(ports)) {}

Roe<void> NodeRelaysWorkflow::Add(const std::string& text, const OwnerWord word) {
  std::lock_guard change(change_mutex_);
  if (closed_.load()) {
    return Error(kClosed);
  }
  if (ports_.main_device && !ports_.main_device()) {
    return Error(RelayListProblemCode(RelayListProblem::NotMainDevice));
  }
  auto link = FindRelayLink(text);
  if (!link) {
    return Error(kLinkUnreadable);
  }
  // The list's own refusals first: no relay is asked to prove itself for a change that cannot be made.
  if (auto trial =
          WithNodeRelayAdded(store_.List(), OurNodeRelay{.relay_id = link->relay_id, .peer_id = link->peer_id});
      !trial) {
    return trial.error();
  }
  if (!ports_.identity) {
    return Error(kUnreachable);
  }
  auto certificate = ports_.identity(*link);
  if (!certificate) {
    logging::getLogger("NodeRelays").info << "node relay " << pp::logging::LogId(link->relay_id.ToString())
                                          << " not added: " << certificate.error().message;
    return Error(IdentityErrorCode(certificate.error()));
  }
  const std::string account = ports_.account_id ? ports_.account_id() : std::string();
  const std::string owner = RelayCertificateOwner(*certificate).value_or("");
  if (account.empty() || owner.empty()) {
    return Error(kNotOurs);
  }
  const bool ours = owner == account;
  if (ours && word != OwnerWord::Mine) {
    return Error(kOwnerWordNeeded);
  }
  const OurNodeRelay added{.relay_id = certificate->relay_id,
                           .peer_id = link->peer_id,
                           .addrs = link->addrs,
                           .relays = mesh::NamedRelays(link->relays, link->peer_id),
                           .owner = owner,
                           .owner_confirmed = ours,
                           .joined_by = ours ? std::nullopt : std::optional<int64_t>(0),
                           .certificate_b64 = certificate->ToBase64()};
  return Commit(
      [&added, ours](OurNodeRelaysList& list) -> Roe<bool> {
        // Ours, or another account's that invites us: its owner is the invite's provider.
        const ReceivedInvite* const invite = ours ? nullptr : list.InviteTo(added.relay_id);
        if (!ours && (invite == nullptr || invite->invite.provider != added.owner)) {
          return Error(kNotOurs);
        }
        auto next = WithNodeRelayAdded(list, added);
        if (!next) {
          return next.error();
        }
        list = std::move(*next);
        return true;
      },
      [&added](OurNodeRelaysList& list) -> Roe<bool> {
        return std::erase_if(list.relays, [&added](const OurNodeRelay& r) { return r.relay_id == added.relay_id; }) > 0;
      });
}

Roe<void> NodeRelaysWorkflow::ConfirmOwner(const RelayId& relay_id) {
  std::lock_guard change(change_mutex_);
  if (closed_.load()) {
    return Error(kClosed);
  }
  if (ports_.main_device && !ports_.main_device()) {
    return Error(RelayListProblemCode(RelayListProblem::NotMainDevice));
  }
  const std::string account = ports_.account_id ? ports_.account_id() : std::string();
  auto confirmed = store_.Update([&](OurNodeRelaysList& list) -> Roe<bool> {
    const auto relay = std::find_if(list.relays.begin(), list.relays.end(),
                                    [&relay_id](const OurNodeRelay& r) { return r.relay_id == relay_id; });
    if (relay == list.relays.end() || account.empty() || relay->owner != account) {
      return Error(kNotListed);
    }
    return !std::exchange(relay->owner_confirmed, true); // said already: nothing to write
  });
  if (!confirmed) {
    return confirmed.error();
  }
  if (*confirmed && ports_.changed) {
    ports_.changed(); // the card and the services stay as they are
  }
  return {};
}

Roe<void> NodeRelaysWorkflow::AcceptInvite(const RelayId& relay_id) {
  const OurNodeRelaysList list = store_.List();
  const ReceivedInvite* invite = list.InviteTo(relay_id);
  if (invite == nullptr) {
    return Error(kNoInvite);
  }
  auto link = EncodeRelayLink(invite->link);
  if (!link) {
    return Error(kLinkUnreadable);
  }
  return Add(*link, OwnerWord::NotGiven); // checked over Amp as any relay; its owner's invite admits it
}

Roe<std::string> NodeRelaysWorkflow::LinkText(const RelayId& relay_id) const {
  const std::string account = ports_.account_id ? ports_.account_id() : std::string();
  const OurNodeRelaysList list = store_.List();
  const OurNodeRelay* relay = list.Find(relay_id);
  if (relay == nullptr || account.empty() || relay->owner != account) {
    return Error(kNotListed); // another account's relay is not ours to share
  }
  auto text = EncodeRelayLink(NodeRelayLink{
      .peer_id = relay->peer_id, .relay_id = relay->relay_id, .addrs = relay->addrs, .relays = relay->relays});
  if (!text) {
    return text.error();
  }
  return *text;
}

Roe<void> NodeRelaysWorkflow::Remove(const RelayId& relay_id) {
  std::lock_guard change(change_mutex_);
  if (closed_.load()) {
    return Error(kClosed);
  }
  if (ports_.main_device && !ports_.main_device()) {
    return Error(RelayListProblemCode(RelayListProblem::NotMainDevice));
  }
  const OurNodeRelaysList listed = store_.List();
  if (auto trial = WithNodeRelayRemoved(listed, relay_id); !trial) {
    return trial.error();
  }
  if (ports_.leave) {
    ports_.leave(*listed.Find(relay_id));
  }
  // What goes, as it is when it goes: the relay with its place, and our invites to it.
  std::optional<OurNodeRelay> gone;
  size_t place = 0;
  std::vector<IssuedInvite> invites;
  return Commit(
      [&](OurNodeRelaysList& list) -> Roe<bool> {
        auto next = WithNodeRelayRemoved(list, relay_id);
        if (!next) {
          return next.error();
        }
        const OurNodeRelay* const row = list.Find(relay_id);
        gone = *row;
        place = static_cast<size_t>(row - list.relays.data());
        std::copy_if(list.issued.begin(), list.issued.end(), std::back_inserter(invites),
                     [&relay_id](const IssuedInvite& i) { return i.relay_id == relay_id; });
        list = std::move(*next);
        return true;
      },
      [&](OurNodeRelaysList& list) -> Roe<bool> {
        list.relays.insert(list.relays.begin() + static_cast<std::ptrdiff_t>(std::min(place, list.relays.size())),
                           *gone);
        for (IssuedInvite& invite : invites) {
          // One to the same invitee kept meanwhile is the newer one.
          if (std::none_of(list.issued.begin(), list.issued.end(), [&invite](const IssuedInvite& i) {
                return i.relay_id == invite.relay_id && i.invitee_account_id == invite.invitee_account_id;
              })) {
            list.issued.push_back(std::move(invite));
          }
        }
        return true;
      });
}

Roe<void> NodeRelaysWorkflow::SetDelivery(const DeliveryMode mode) {
  std::lock_guard change(change_mutex_);
  if (closed_.load()) {
    return Error(kClosed);
  }
  if (ports_.main_device && !ports_.main_device()) {
    return Error(RelayListProblemCode(RelayListProblem::NotMainDevice));
  }
  const DeliveryMode before = store_.List().delivery; // this workflow alone changes it
  if (before == mode) {
    return {};
  }
  const auto set = [](const DeliveryMode to) {
    return [to](OurNodeRelaysList& list) -> Roe<bool> { return std::exchange(list.delivery, to) != to; };
  };
  return Commit(set(mode), set(before));
}

DeliveryMode NodeRelaysWorkflow::Delivery() const {
  return store_.List().delivery;
}

Roe<void> NodeRelaysWorkflow::Commit(const Change& change, const Change& undo) {
  if (auto kept = store_.Update(change); !kept) {
    return kept.error();
  }
  if (ports_.apply) {
    if (auto applied = ports_.apply(); !applied) {
      logging::getLogger("NodeRelays").warning << "node relays not applied: " << applied.error().message;
      (void)store_.Update(undo);
      return Error(kNotApplied);
    }
  }
  if (ports_.changed) {
    ports_.changed();
  }
  return {};
}

void NodeRelaysWorkflow::NotePolled(const std::string& key, const bool ok) {
  {
    std::lock_guard lock(reach_mutex_);
    const auto it =
        std::find_if(reach_.begin(), reach_.end(), [&key](const auto& entry) { return entry.first == key; });
    if (it != reach_.end() && it->second == ok) {
      return;
    }
    if (it != reach_.end()) {
      it->second = ok;
    } else {
      reach_.emplace_back(key, ok);
    }
  }
  if (ports_.changed && !closed_.load()) {
    ports_.changed();
  }
}

std::vector<NodeRelayStatus> NodeRelaysWorkflow::Status() const {
  if (closed_.load()) {
    return {};
  }
  const std::string account = ports_.account_id ? ports_.account_id() : std::string();
  std::vector<NodeRelayStatus> out;
  std::lock_guard lock(reach_mutex_);
  for (const OurNodeRelay& relay : store_.List().relays) {
    NodeRelayStatus status{.key = NodeRelayKey(relay.relay_id),
                           .relay_id = relay.relay_id,
                           .peer_id = relay.peer_id,
                           .ours = !account.empty() && relay.owner == account,
                           .owner_confirmed = !account.empty() && relay.owner == account && relay.owner_confirmed,
                           .owner = relay.owner,
                           .registration = relay.registration};
    const auto it =
        std::find_if(reach_.begin(), reach_.end(), [&status](const auto& entry) { return entry.first == status.key; });
    status.polled = it != reach_.end();
    status.reachable = status.polled && it->second;
    out.push_back(std::move(status));
  }
  return out;
}

void NodeRelaysWorkflow::Close() {
  closed_.store(true);
  std::lock_guard change(change_mutex_); // a change in progress finishes first
}

} // namespace pp::delivery
