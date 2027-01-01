// Rules the peer transports keep that no behaviour test can see in time, read from their sources: what a reach check
// reads, where a fetch's caller continues, and that the reads the app's UI makes (a chat's link, warming it, a
// contact's addresses, the status bar) never wait for the io lane's turn.

#include <gtest/gtest.h>
#include <fstream>
#include <utility>
#include <vector>
#include <sstream>
#include <string>

namespace {

/**
 * `relative`'s module is net_binding or one it builds on (cmake/PpComms.cmake). CI leaves this test out of a pull
 * request that changes no such module, so a rule about any other module's source would not run when it is broken.
 */
bool IsOfAModuleBelow(const std::string& relative) {
  const std::string below = std::string(",net_binding,") + PP_COMMS_BELOW_NET_BINDING + ",";
  return below.find("," + relative.substr(0, relative.find('/')) + ",") != std::string::npos;
}

/** A source under modules/, its line ends made LF (a Windows checkout has CRLF). Empty when it cannot be read. */
std::string ReadModuleSource(const std::string& relative) {
  EXPECT_TRUE(IsOfAModuleBelow(relative)) << relative << " is of no module net_binding builds on";
  std::ifstream in(std::string(PP_COMMS_MODULES_DIR) + "/" + relative, std::ios::binary);
  if (!in) {
    return {};
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  std::string text = buffer.str();
  std::erase(text, '\r');
  return text;
}

/**
 * The definition of `qualified` (e.g. "PeerTargets::Pick") in `source`: from its line to the first "\n}\n" after it
 * (a definition at namespace scope ends there). Empty when it is not found.
 */
std::string FunctionBody(const std::string& source, const std::string& qualified) {
  size_t at = 0;
  while ((at = source.find(qualified + "(", at)) != std::string::npos) {
    const size_t line = source.rfind('\n', at);
    const size_t line_start = line == std::string::npos ? 0 : line + 1;
    // A definition starts its line with its return type, not with a call's indent or a comment.
    if (source[line_start] != ' ' && source[line_start] != '/' && source[line_start] != '*') {
      const size_t end = source.find("\n}\n", at);
      if (end == std::string::npos) {
        return {};
      }
      return source.substr(line_start, end + 3 - line_start);
    }
    at += qualified.size();
  }
  return {};
}

/** From the call `call` in `body` to the end of its statement (the first ");\n" after it). Empty when not found. */
std::string CallStatement(const std::string& body, const std::string& call) {
  const size_t at = body.find(call);
  if (at == std::string::npos) {
    return {};
  }
  const size_t end = body.find(");\n", at);
  return end == std::string::npos ? std::string() : body.substr(at, end + 2 - at);
}

bool Contains(const std::string& text, const std::string& what) {
  return text.find(what) != std::string::npos;
}

/** An in-class member's body: from `signature` to the closing brace at the signature line's own indent. */
std::string MemberBody(const std::string& source, const std::string& signature) {
  const size_t at = source.find(signature);
  if (at == std::string::npos) {
    return {};
  }
  const size_t line = source.rfind('\n', at);
  const size_t line_start = line == std::string::npos ? 0 : line + 1;
  const std::string indent = source.substr(line_start, at - line_start);
  const size_t end = source.find("\n" + indent + "}\n", at);
  return end == std::string::npos ? std::string() : source.substr(at, end - at);
}

/** What a reach check must never do: take the io lane's turn, or read the node past its guest view. */
void ExpectReadsOnlyTheGuest(const std::string& name, const std::string& body) {
  for (const char* forbidden : {"WithIoLock", "RunOnLane", "->Amp()", "Links()", "Reachability()"}) {
    EXPECT_FALSE(Contains(body, forbidden)) << name << " uses " << forbidden;
  }
}

TEST(TransportSourceRulesTest, OnlyAModuleBelowIsRead) {
  EXPECT_TRUE(IsOfAModuleBelow("net_binding/PeerAccess.cpp"));
  EXPECT_TRUE(IsOfAModuleBelow("peer_rpc/PeerPort.cpp"));
  EXPECT_TRUE(IsOfAModuleBelow("messaging/hub/ConversationsHub.cpp"));
  EXPECT_FALSE(IsOfAModuleBelow("calls/CallsFeature.cpp"));
  EXPECT_FALSE(IsOfAModuleBelow("live/hub/LiveHub.cpp"));
  EXPECT_FALSE(IsOfAModuleBelow("binding/PeerAccess.cpp"));
}

struct ReachRead {
  const char* file;
  const char* function;
  /** What its body must read through. */
  std::vector<const char*> reads;
};

// A reach check (may this peer be asked now?) runs on the caller's thread, often a send's: it reads only what the io
// lane published through the port's guest view (PeerPort::Guest, PeerTargets::Pick), never the lane itself.
TEST(TransportSourceRulesTest, ReachChecksReadOnlyTheGuestsPublishedState) {
  const ReachRead reads[] = {
      {"net_binding/AmpChatBlobTransport.cpp", "AmpChatBlobTransport::IsPeerReachable", {"Pick(", "->Guest()"}},
      {"net_binding/AmpChatBlobTransport.cpp",
       "AmpChatBlobTransport::FetchChatBlobAsync",
       {"Pick(", "wire.port->Guest()"}},
      {"net_binding/AmpChatBlobTransport.cpp",
       "AmpChatBlobTransport::PushChatBlobAsync",
       {"Pick(", "wire.port->Guest()"}},
      {"net_binding/AmpChatHistoryTransport.cpp", "AmpChatHistoryTransport::IsPeerReachable", {"Pick(", "->Guest()"}},
      {"net_binding/AmpChatHistoryTransport.cpp",
       "AmpChatHistoryTransport::FetchChatHistoryAsync",
       {"Pick(", "wire.port->Guest()"}},
      {"net_binding/AmpDirectChatTransport.cpp", "AmpDirectChatTransport::ReachableKey", {"Pick(", "->Guest()"}},
      {"net_binding/AmpDirectChatTransport.cpp", "AmpDirectChatTransport::IsPeerConnected", {"->Guest()"}},
      {"peer_rpc/PeerPort.cpp", "PeerTargets::Pick", {"HasWay(guest"}},
      {"peer_rpc/PeerPort.cpp", "PeerTargets::HasWay", {"guest->GetLinkSnapshot("}},
  };
  for (const ReachRead& read : reads) {
    const std::string source = ReadModuleSource(read.file);
    ASSERT_FALSE(source.empty()) << read.file << " not read";
    const std::string body = FunctionBody(source, read.function);
    ASSERT_FALSE(body.empty()) << read.function << " not found in " << read.file;
    for (const char* through : read.reads) {
      EXPECT_TRUE(Contains(body, through)) << read.function << " does not read through " << through;
    }
    ExpectReadsOnlyTheGuest(read.function, body);
  }
}

// A fetch's answer arrives on the io lane (a frame, a timeout, a failed open); its caller may then download from the
// server or decrypt a whole file. Every lane-side completion goes through the one `finish`, which hands the caller's
// continuation to the worker (RunWorker on post_worker_).
TEST(TransportSourceRulesTest, ABlobFetchHandsItsCallerToTheWorker) {
  const std::string source = ReadModuleSource("net_binding/AmpChatBlobTransport.cpp");
  ASSERT_FALSE(source.empty());
  const std::string body = FunctionBody(source, "AmpChatBlobTransport::FetchChatBlobAsync");
  ASSERT_FALSE(body.empty());

  const size_t finish_at = body.find("auto finish =");
  ASSERT_NE(finish_at, std::string::npos) << "no single finish";
  EXPECT_EQ(body.find("auto finish =", finish_at + 1), std::string::npos) << "more than one finish";
  const std::string finish = CallStatement(body.substr(finish_at), "auto finish =");
  EXPECT_TRUE(Contains(finish, "post_worker = post_worker_")) << "finish does not take post_worker_";
  EXPECT_TRUE(Contains(finish, "RunWorker(post_worker")) << "finish does not post the caller's continuation";

  const std::string ask = CallStatement(body, "OpenAndAsk(");
  ASSERT_FALSE(ask.empty()) << "no OpenAndAsk";
  EXPECT_TRUE(Contains(ask, "(*finish)(")) << "OpenAndAsk's completion bypasses finish";
  EXPECT_FALSE(Contains(ask, "on_done")) << "OpenAndAsk's completion calls the caller directly";
}

// The chat header reads a peer's link every 400 ms on the UI thread, which the io lane may be posting to: the read goes
// to the network's link view, which reads the node's guest (what the lane last published), never the lane itself.
TEST(TransportSourceRulesTest, TheChatHeaderReadsWhatTheLanePublished) {
  const std::string orchestrator = ReadModuleSource("messaging/hub/MeshDeliveryOrchestrator.cpp");
  ASSERT_FALSE(orchestrator.empty());
  const std::string header = FunctionBody(orchestrator, "MeshDeliveryOrchestrator::GetThreadPeerLink");
  ASSERT_FALSE(header.empty()) << "GetThreadPeerLink not found";
  EXPECT_TRUE(Contains(header, "Reach().LinkOf(peer)")) << "the peer's link, as the network reads it";
  ExpectReadsOnlyTheGuest("GetThreadPeerLink", header);
  EXPECT_FALSE(Contains(header, "GetLinkSnapshot(")) << "no read of its own";

  const std::string peers = ReadModuleSource("net_binding/PeerAccess.cpp");
  ASSERT_FALSE(peers.empty());
  const std::string shown = FunctionBody(peers, "PeerAccess::ShownLink");
  ASSERT_FALSE(shown.empty()) << "PeerAccess::ShownLink not found";
  EXPECT_TRUE(Contains(shown, "node_->Guest()")) << "the guest's reads";
  ExpectReadsOnlyTheGuest("PeerAccess::ShownLink", shown);
  for (const char* via : {"PeerAccess::LinkSnapshot", "PeerAccess::LinkOf"}) {
    const std::string body = FunctionBody(peers, via);
    ASSERT_FALSE(body.empty()) << via << " not found";
    EXPECT_TRUE(Contains(body, "ShownLink(")) << via << " reads through ShownLink";
    ExpectReadsOnlyTheGuest(via, body);
  }
}

// Opening a chat (the UI thread) warms its peer's link: a task on the lane (the node's prefetch) dials, the caller never
// reads or dials itself. A retry (TryNow) is the same task, past the backoff.
TEST(TransportSourceRulesTest, OpeningAChatWarmsTheLinkOnTheLane) {
  const std::string warm = FunctionBody(ReadModuleSource("net_binding/PeerAccess.cpp"), "PeerAccess::WarmByKey");
  ASSERT_FALSE(warm.empty()) << "WarmByKey not found";
  EXPECT_TRUE(Contains(warm, "node_->Prefetch(peer_id)")) << "the warm-up is the node's prefetch";
  for (const char* forbidden : {"GetLinkSnapshot(", "EnsureAssociation(", "WithIoLock", "RunOnLane"}) {
    EXPECT_FALSE(Contains(warm, forbidden)) << "WarmByKey uses " << forbidden;
  }
  const std::string prefetch = MemberBody(ReadModuleSource("peer_rpc/PeerPort.cpp"),
                                          "void PostDial(const std::string& peer_id, bool past_backoff) {");
  ASSERT_FALSE(prefetch.empty()) << "the mesh ports' dial (Prefetch, TryNow) not found";
  const size_t post = prefetch.find("lane->Post(");
  ASSERT_NE(post, std::string::npos) << "posted to the lane";
  const size_t dial = prefetch.find("EnsureAssociation(");
  ASSERT_NE(dial, std::string::npos);
  EXPECT_GT(dial, post) << "the dial runs in the posted task";
  // The retry's dial (TryNow) clears the failed dial's wait in the same task, just before it dials.
  const size_t clear = prefetch.find("if (past_backoff) {\n          dial->ClearDialBackoff(peer_id);");
  ASSERT_NE(clear, std::string::npos) << "a retry clears the backoff";
  EXPECT_GT(clear, post);
  EXPECT_LT(clear, dial);
}

// The link view's retry is its own event, so the reach dials past the backoff; an opened chat keeps to it.
TEST(TransportSourceRulesTest, TheRetryIsTheReachsRetryEvent) {
  const std::string orchestrator = ReadModuleSource("messaging/hub/MeshDeliveryOrchestrator.cpp");
  const std::string retry = FunctionBody(orchestrator, "MeshDeliveryOrchestrator::NoteRetryAsked");
  ASSERT_FALSE(retry.empty()) << "NoteRetryAsked not found";
  EXPECT_TRUE(Contains(retry, "Reach().NoteDirectChat(peer, DirectChatEvent::RetryAsked)"));
  const std::string opened = FunctionBody(orchestrator, "MeshDeliveryOrchestrator::NoteChatOpened");
  ASSERT_FALSE(opened.empty()) << "NoteChatOpened not found";
  EXPECT_TRUE(Contains(opened, "Reach().NoteDirectChat(peer, DirectChatEvent::Opened)"));
  const std::string facade = ReadModuleSource("messaging/hub/ConversationsFacade.cpp");
  EXPECT_TRUE(Contains(FunctionBody(facade, "ConversationsFacade::NoteRetryAsked"), "MeshMessaging().NoteRetryAsked("));
}

// A prefetch queued before a rewire (which replaces the dial registry) or a stop checks the connectivity's objects are
// still the ones it was posted for before it touches them.
TEST(TransportSourceRulesTest, ALaneTaskAfterADetachTouchesNothing) {
  const std::string prefetch = MemberBody(ReadModuleSource("peer_rpc/PeerPort.cpp"),
                                          "void PostDial(const std::string& peer_id, bool past_backoff) {");
  ASSERT_FALSE(prefetch.empty()) << "the mesh ports' dial (Prefetch, TryNow) not found";
  const size_t alive = prefetch.find("pp::Lifetime::Alive(token, snapshot)");
  ASSERT_NE(alive, std::string::npos) << "a queued task checks the wiring it was posted for";
  const size_t dial = prefetch.find("connectivity->Dial()");
  ASSERT_NE(dial, std::string::npos);
  EXPECT_LT(alive, dial) << "before it reads the dial registry";
}

// A contact's addresses are registered from the UI thread (after a reachability update), per contact: it registers
// them under the PeerIds they name and reads no link state, so nothing in it waits for the lane's turn.
TEST(TransportSourceRulesTest, AContactsRegistrationReadsNoLinkState) {
  const std::string source = ReadModuleSource("net_binding/PeerAccess.cpp");
  for (const char* function : {"PeerAccess::NoteContact", "PeerAccess::RegisterEndpoints", "PeerAccess::Book"}) {
    const std::string body = FunctionBody(source, function);
    ASSERT_FALSE(body.empty()) << function << " not found";
    for (const char* read : {"PreferredMultiaddr(", "GetLinkSnapshot(", "IsConnected(", "WithIoLock", "RunOnLane"}) {
      EXPECT_FALSE(Contains(body, read)) << function << " reads " << read;
    }
  }
  EXPECT_TRUE(Contains(FunctionBody(source, "PeerAccess::NoteContact"), "Book(")) << "it registers";
}

// The dial book is bounded: whoever opens to a peer by PeerId gives it the peer's kept addresses first (PickToOpen, or
// BookAgain for a PeerId it was given).
TEST(TransportSourceRulesTest, AnOpenToAPeerBooksItsKeptAddressesFirst) {
  for (const auto& [file, booked] : {std::pair{"AmpDirectChatTransport.cpp", "targets.PickToOpen("},
                                     std::pair{"AmpChatHistoryTransport.cpp", "targets.PickToOpen("},
                                     std::pair{"AmpChatBlobTransport.cpp", "targets.PickToOpen("},
                                     std::pair{"AmpAccountCardTransport.cpp", "targets.BookAgain("}}) {
    const std::string source = ReadModuleSource(std::string("net_binding/") + file);
    const size_t asks = source.find("AskPeer(");
    ASSERT_NE(asks, std::string::npos) << file;
    EXPECT_EQ(source.find("AskPeer(", asks + 1), std::string::npos) << file << ": a second open, which books nothing?";
    EXPECT_LT(source.find(booked), asks) << file;
  }
}

// The app's status bar is drawn inside the window system's event watch during a live resize: its ports must never wait
// for the io lane, which may post to the UI from its turn. They read the mesh's operator snapshot and the link count the
// lane published.
TEST(TransportSourceRulesTest, TheStatusBarPortsTakeNoLaneTurn) {
  const std::string source = ReadModuleSource("net_binding/MessagingShellPorts.cpp");
  ASSERT_FALSE(source.empty()) << "MessagingShellPorts.cpp not read";
  for (const char* forbidden : {"WithIoLock", "RunAndWait", "RunOnLane", ".Links()"}) {
    EXPECT_FALSE(Contains(source, forbidden)) << "the status bar's ports use " << forbidden;
  }
  EXPECT_TRUE(Contains(source, "owner.LinkCount()")) << "the link count the lane published";
  EXPECT_TRUE(Contains(source, "->OperatorSnapshot()")) << "the relays, parked relays and reachability";
  for (const char* pointer : {"->Reachability()", "->Amp()", "->AmpCircuitServer()", "->AmpMediaRelayServer()",
                              "->AmpCircuitClient()", "->AmpDht()"}) {
    EXPECT_FALSE(Contains(source, pointer)) << "read through the snapshot, not " << pointer;
  }
  // The network's state is read from the mesh owner (RO004): the hub has none to give.
  for (const char* owner_read :
       {"owner.Host()", "owner.LastError()", "owner.RunReachabilityProbe(", "owner.LinkCount()"}) {
    EXPECT_TRUE(Contains(source, owner_read)) << owner_read;
  }
}

// The hub reads of the network only whether it runs and what it publishes (records-off-network R4, the hub off the
// host; its port, HubNetworkOwner, has nothing else): no address is chosen in the hub.
TEST(TransportSourceRulesTest, TheHubReadsNoHost) {
  const std::string hub = ReadModuleSource("messaging/hub/ConversationsHub.cpp");
  ASSERT_FALSE(hub.empty()) << "ConversationsHub.cpp not read";
  for (const char* read : {"->Host()", "AdvertisedListenMultiaddrs(", "AmpListenMultiaddr(", "PublishesAddresses("}) {
    EXPECT_FALSE(Contains(hub, read)) << read;
  }
  EXPECT_TRUE(Contains(hub, "mesh_owner_->PublishedAddresses()"));
  EXPECT_TRUE(Contains(hub, "mesh_owner_->Running()"));
}

// The hub's timers and the chats' files run on the coordinator and the workers: neither waits for the io lane's turn, nor
// drives what the lane drives (the mesh's DHT ticks on it).
TEST(TransportSourceRulesTest, TheHubAndTheChatsFilesTakeNoLaneTurn) {
  for (const char* file : {"messaging/hub/ConversationsHub.cpp", "messaging/hub/ChatFiles.cpp"}) {
    const std::string source = ReadModuleSource(file);
    ASSERT_FALSE(source.empty()) << file << " not read";
    for (const char* forbidden : {"WithIoLock", "RunOnLane", "RunAndWait", "AmpDht()", ".Pump()", "->Pump()"}) {
      EXPECT_FALSE(Contains(source, forbidden)) << file << " uses " << forbidden;
    }
  }
}

} // namespace
