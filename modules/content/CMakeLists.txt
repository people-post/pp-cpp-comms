# The content module (projects/capability-repos CR029, CR030): the profile's content store (content-addressed private
# and public realms, the library, private content by hash; projects/content-cas) and the attachment content cipher, on
# the records plane below delivery, messaging and posts alike; the file reference they carry (ContentRef, in types/);
# and content in transit (relay files, the lanes large transfers run on, the transfer metric). Includes read
# "content/…", namespace pp::content (cpp-source-layout CS001, CS006). It uses people, net and the base.
pp_dude_module(content)

# Its vocabulary (headers only): the file reference messages and posts carry (ContentRef), for delivery's codecs.
add_library(pp_content_types INTERFACE)
target_include_directories(pp_content_types INTERFACE ${PP_CAPABILITY_SRC})
target_link_libraries(pp_content_types INTERFACE pp_core_base)

# Built with the app only (no headless build uses it yet); its index is the app's, behind IObjectIndex (CR024).
if(NOT PP_HEADLESS)
  # The content store (CasStore over the IObjectIndex port; its SQLite one is the app's storage), the library, private
  # content and the attachment content cipher; relay files (their share links, the upload of sealed content, the
  # download, deleting our copy) and the large-transfer lanes. Chat's attachment policy stays messaging's.
  pp_browser_add_lib_library(pp_content
    SOURCES
      AttachmentContentCipher.cpp
      CasLibrary.cpp
      CasStore.cpp
      PrivateContent.cpp
      SealedContent.cpp
      LargeTransferLane.cpp
      RelayFile.cpp
      RelayFileTransfer.cpp
      RelayFileUrl.cpp
    PUBLIC_LIBS
      pp_content_types
      pp_core_net
      pp_core_error
      pp_core_crypto
      pp_core_diagnostics
      pp_core_runtime
      sodium)

  if(PP_BUILD_TESTS)
    # The content index in memory: test binaries only, never linked into the app.
    pp_browser_add_lib_library(pp_content_testing
      SOURCES
        testing/InMemoryObjectIndex.cpp
      PUBLIC_LIBS
        pp_content)
  endif()
  pp_add_test_subdirectory(tests)
endif()
