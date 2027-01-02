# The conversation module: the conversation messaging and calls share — the thread model and its store ports (types/),
# its store in memory, the groups' membership with its workflows, the thread-bound keys and admission, and the receive
# pipeline's conversation steps. Above delivery and pricing, below messaging and calls. Includes read "conversation/…",
# namespace pp::conversation (cpp-source-layout CS001, CS006).
pp_comms_module(conversation)

# Its vocabulary: the thread model (rows, records, the memory), the store ports (IThreadStore and its parts) and who may
# invite a person into a live session (LiveInvitePolicy).
add_library(pp_conversation_types STATIC
  types/GroupTypes.cpp
  types/IGroupRosterStore.cpp
  types/IThreadSync.cpp
  types/LiveInvitePolicy.cpp
  types/ThreadJson.cpp)
target_include_directories(pp_conversation_types PUBLIC ${PP_CAPABILITY_SRC})
target_link_libraries(pp_conversation_types PUBLIC pp_core_base pp_delivery_types PRIVATE sodium)
pp_comms_apply_warnings(pp_conversation_types)

# Built with the app only (no headless build uses it yet); its stores are the app's, behind ports.
if(NOT PP_HEADLESS)
  # The thread logic, the groups' membership (codecs, rules, roster sync), the thread-bound keys
  # (PskSessionCoordinator, PublicPskLockCoordinator, EpochBumpCoordinator), the receive pipeline's conversation steps
  # (ThreadReceivePipeline, ThreadTimelineIngest, InboundMembership) and a live session's conversation.
  pp_comms_add_library(pp_conversation
    SOURCES
      E2eIngestClassifier.cpp
      EpochBumpCoordinator.cpp
      GroupChange.cpp
      GroupChangeLines.cpp
      GroupInviteGate.cpp
      GroupInviteLink.cpp
      GroupLinkJoin.cpp
      GroupLinkJoinFamily.cpp
      GroupMembershipApply.cpp
      GroupChangePlaces.cpp
      GroupChangesLost.cpp
      GroupMembershipCodec.cpp
      GroupMissedMemory.cpp
      OwedCopyMemory.cpp
      GroupPermissions.cpp
      GroupEntries.cpp
      GroupPicture.cpp
      GroupRosterRules.cpp
      GroupRosterStatement.cpp
      GroupRosterSync.cpp
      GroupRosterSyncCodec.cpp
      GroupRosterSyncFamily.cpp
      GroupTitle.cpp
      ProvedChanges.cpp
      InboundMembership.cpp
      LiveGroups.cpp
      LiveSessionConversation.cpp
      NodeRelayChat.cpp
      PeerDirectRequestChat.cpp
      PeerThreadLogic.cpp
      PskSessionCoordinator.cpp
      PublicPskLockCoordinator.cpp
      ThreadReceivePipeline.cpp
      ThreadTimelineIngest.cpp
    PUBLIC_LIBS
      pp_conversation_types
      pp_delivery
      pp_core_people
      pp_core_error
      pp_core_crypto
      pp_crypto pp_core_base
      sodium)

  if(PP_BUILD_TESTS)
    # Test binaries only, never linked into the app: its store in memory (threads and peer sessions over shared rows, as
    # the app's SQLite stores keep them), the group stores in memory (rosters, invite links) and a live session's
    # conversation (FakeLiveSessionConversation).
    pp_comms_add_library(pp_conversation_testing
      SOURCES
        testing/FakeLiveSessionConversation.cpp
        testing/InMemoryConversationStore.cpp
        testing/InMemoryGroupStores.cpp
      PUBLIC_LIBS
        pp_conversation_types
        pp_conversation
        pp_delivery)
  endif()
  pp_add_test_subdirectory(tests)

  # Its workflows: the groups' membership (GroupMembershipWorkflow, invites and invite links), who gets a relay grant
  # (RelayGrantPeers) and a stranger's hold (StrangerHold); the conversations hub owns them.
  pp_comms_add_library(pp_conversation_hub
    SOURCES
      hub/GroupAssets.cpp
      hub/GroupInviteBatch.cpp
      hub/GroupInviteLinkWorkflow.cpp
      hub/GroupMembershipWorkflow.cpp
      hub/MembershipFollowUp.cpp
      hub/RelayGrantPeers.cpp
      hub/StrangerHold.cpp
    PUBLIC_LIBS
      pp_conversation
      pp_content
      pp_delivery
      pp_core_people_peers
      pp_core_people
      pp_core_crypto
      pp_core_error
      pp_core_runtime
      pp_core_runtime_app)
  pp_add_test_subdirectory(hub/tests)
endif()
