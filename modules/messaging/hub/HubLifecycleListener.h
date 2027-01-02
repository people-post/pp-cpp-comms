#pragma once

#include "messaging/hub/HubPolicyPrefs.h"
#include "core/types/NetworkChange.h"
#include "common/Error.h"
#include "conversation/types/IGroupRosterStore.h"

#include <functional>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * Who hears the hub's lifecycle: one listener, the app's profile session. The session runs the features riding the
 * profile at these points, in its own order; the hub only says where it is — at the points, on the threads and in the
 * order it always drove its participants — and never knows what rides it. The mesh is the session's to bring up and
 * stop: the hub says when (BringUpMesh, StopMesh, …), and the session runs the mesh's points for what rides it.
 *
 * Set on the hub before Initialize (ConversationsHub::SetLifecycleListener) and cleared after its Shutdown, before the
 * listener goes. Read from any thread. Threads below are the hub's: "the hub's thread" is the UI thread, except where
 * noted.
 */
class HubLifecycleListener {
public:
  virtual ~HubLifecycleListener() = default;

  // --- The profile (Initialize / Shutdown) -------------------------------------------------------------------
  /**
   * The profile's stores are borrowed and our relays open (no messaging, no mesh yet). An error fails initialization.
   * Initialize's thread (UI).
   */
  virtual Roe<void> OnStoresOpened() { return {}; }
  /** Register the vault-backed state of what rides the hub with the profile's secrets (Initialize's thread, UI). */
  virtual void RegisterDekConsumers(ProfileSecretsEngine& secrets) {}
  /**
   * Unregister it, before the mesh stops (Shutdown's thread, UI). The hub's own consumers are unregistered just before.
   */
  virtual void UnregisterDekConsumers(ProfileSecretsEngine& secrets) {}
  /**
   * The messaging stack was built: once, at Initialize (UI).
   */
  virtual void OnMessagingBuilt() {}
  /** The policy prefs: after the messaging stack is built and on every change (Apply) (UI). */
  virtual void OnPolicyPrefs(const HubPolicyPrefs& prefs) {}
  /**
   * Messaging is up and starts its coordinator timers (EnsureMessagingReady's thread: UI, or the PIN unlock's worker):
   * the session starts its own among them (the app's: the renewal of the org's AI service token).
   */
  virtual void StartSessionTimers() {}
  /**
   * Messaging stops its coordinator timers (Shutdown: UI): the session stops its own. Also when none was started.
   */
  virtual void StopSessionTimers() {}
  /** Shutdown starts: drop callbacks into UI-bound objects (UI). */
  virtual void OnTeardownStarting() {}
  /**
   * The messaging stack is going (the mesh has stopped): drop what holds it. Shutdown (UI), and nothing else.
   */
  virtual void OnMessagingDropped() {}
  /** Shutdown's last step for what rides the hub: free everything (its DEK consumers are unregistered) (UI). */
  virtual void OnShutdown() {}

  // --- The mesh: the session brings it up and stops it -------------------------------------------------------------
  // The hub says where messaging is; the session runs the mesh's sequence there (and the features riding it at its
  // points). Messaging's own part stays the hub's: AttachToMesh / DetachFromMesh, the orchestrator's tick.
  /**
   * Messaging is ready and wants the mesh (EnsureMessagingReady's thread: UI, or the PIN unlock's worker): bring it up
   * off the caller's thread, unless a bring-up is under way or done for this messaging stack.
   */
  virtual void BringUpMesh() {}
  /**
   * Messaging is going (Shutdown: UI, and nothing else): stop the mesh now, before messaging drops.
   * Messaging's transports detach on the way down (ConversationsHub::DetachFromMesh).
   */
  virtual void StopMesh() {}
  /**
   * The relay-capable stack is ready for an unlock (BuildLocalMessagingStack's thread): the contacts' endpoints go to
   * delivery (through the orchestrator), and the mesh's admission follows. It may come more than once for one messaging
   * stack, with no OnMessagingDropped between: an unlock that was given up for a close, then the next one. What is
   * booked here is booked again. Do not wait for the network or for another
   * thread here, nor in StartSessionTimers and BringUpMesh: Shutdown may wait for the unlock these run in.
   */
  virtual void OnLocalStackReady() {}
  /** Messaging attached its transports to the running mesh (AttachToMesh, UI): what rides the mesh follows. */
  virtual void OnMeshAttached() {}
  /** The 1 s tick while messaging is ready (the coordinator), after the orchestrator's. */
  virtual void OnMeshTick() {}
  /** Apply took a new mesh slice (MeshSettings; UI). */
  virtual void OnMeshSettingsChanged() {}
  /** Apply took a slice whose role hosts or serves something else while the mesh runs and messaging is ready (UI). */
  virtual void RefreshMeshCapabilities() {}
  /** Drop cold peer connections (the app went to the background, or the facade asked): a phone's listen follows. */
  virtual void SuspendMeshColdPeers() {}
  /**
   * The app came back to the foreground (AppLifecycle, UI; from Initialize to Shutdown): the mesh's side, before
   * messaging's own (its relays' identity checks, our card's recovery, the open chat's peer warmed).
   */
  virtual void OnAppForeground() {}

  // --- Changes -----------------------------------------------------------------------------------------------
  /**
   * A group's roster changed (a group call drops who is gone). On the writer's thread, maybe under the roster lock:
   * post, do not block.
   */
  virtual void OnGroupRosterChanged(const GroupRosterChange& change) {}
  /**
   * The device's network changed. Any thread (the session's network watch, a test's): the mesh's view of it, then what
   * rides it; messaging's own part follows.
   */
  virtual void OnLocalNetworkChanged(const NetworkChange& change) {}
  /** The address book changed (its writer's thread, maybe under its lock: post, do not block). */
  virtual void OnContactsChanged() {}
  /**
   * Who may learn our address is due again now, on the caller's thread: our own account's device list changed (the
   * orchestrator's thread), or a card fetch to a contact just added is about to dial it (UI).
   */
  virtual void RepublishAddressDisclosure() {}
  /** Shutdown was requested (RequestShutdown): unblock waits. Any thread. */
  virtual void OnShutdownRequested() {}
};

} // namespace pp::messaging
