#pragma once

#include "calls/CallTypes.h"

#include <functional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * What calls asks of this node, and what it tells it back — handed over once by the stack when it builds the calls,
 * answered by live's network binding (`LiveMeshNetwork`), the app and the stack itself. An empty member: that ask has
 * no answer here (harness), the tell goes nowhere. Calls owner.
 */
struct CallNodePorts {
  // --- asks
  /** Local `/ip4/…/tcp/…/p2p/…` listen set for call-control dial bootstrap. */
  std::function<std::vector<std::string>()> local_listen_multiaddrs;
  /** Local mesh PeerId (base58) for invite / accept — PeerId → relay without contacts. */
  std::function<std::string()> local_mesh_peer_id;
  /** Local capability ads for invite / accept (V030). */
  std::function<CallPeerCaps()> local_peer_caps;
  /** H013: the relays this node is parked on now (a callee advertises them in its CallAccept). */
  std::function<std::vector<std::string>()> parked_relays;
  /**
   * V070 4: `peer_id` is a device of this account (its device list): a leg from it is never a callee's arrival. Empty:
   * only this device's own PeerId and a PeerId the calls map to this account count.
   */
  std::function<bool(const std::string& peer_id)> own_account_device;
  /** Privacy: `peer` may learn our listen addresses (and gets a signalling punch answer). Empty: anyone may. */
  std::function<bool(const std::string& peer)> may_learn_our_address;
  /** `account` is a contact, for "who can call me". Empty: nothing to judge by, so it is. */
  std::function<bool(const std::string& account)> knows_contact;

  // --- tells
  /** Make this peer reachable by circuit (reserve on the bootstrap seeds). */
  std::function<void()> ensure_circuit_ready;
  /** Async circuit park for the accept gate; `done` comes back as an event. */
  std::function<void(int timeout_ms, std::function<void(bool ready)> done)> park_circuit;
  /** Warm a peer's reachability (async association / DHT lookup). */
  std::function<void(const std::string& identity)> prefetch_peer_reach;
  /** Register a peer's listen multiaddrs (from invite / accept) into the dial registry. */
  std::function<void(const std::string& identity, const std::vector<std::string>& multiaddrs)>
      register_peer_listen_multiaddrs;
  /** A participant's caps in a call — from invite / accept, then `call_caps_update` (K005). */
  std::function<void(const std::string& call_id, const std::string& identity, const CallPeerCaps& caps)> on_peer_caps;
  /** H013: the relays the call's answerer said it is parked on (its CallAccept). */
  std::function<void(const std::string& call_id, const std::vector<std::string>& relays)> on_peer_parked_relays;
  /** A call learned that `account` speaks from device `peer_id`: its card, asked of that device, confirms it. */
  std::function<void(const std::string& account, const std::string& peer_id)> note_peer_device;
};

} // namespace pp::calls
