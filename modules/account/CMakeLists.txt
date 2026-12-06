# The account module (projects/capability-repos CR029 move 2c, CR030): the identity and account workflows over people's
# data that need net and delivery — the account locker, contact refresh, card exchange, profile icons, people search,
# the account-card locator, our own account and the people we know, and the account's registrations with providers
# (ProviderRegistrations, its provider receipts). Below messaging. Includes read "account/…", namespace pp::account
# (cpp-source-layout CS001, CS006).
pp_dude_module(account)
include(PpBrowserFeature)

# Built with the app only (no headless build uses it yet).
if(NOT PP_HEADLESS)
  # The account-card locator (ContactLocator).
  pp_browser_add_lib_library(pp_account
    SOURCES
      ContactLocator.cpp
    PUBLIC_LIBS
      pp_core_people
      pp_core_error
      pp_core_crypto)
  pp_add_test_subdirectory(tests)

  # Its workflows, which the conversations hub owns: the account locker, contacts' refresh and card exchange, profile
  # icons, people search, our own account (OwnAccount), the people we know (KnownPeople) and the registrations
  # (ProviderRegistrations).
  pp_browser_add_feature_library(pp_account_hub
    SOURCES
      hub/AccountLockerWorkflow.cpp
      hub/ContactCardExchange.cpp
      hub/ContactProfileRefresh.cpp
      hub/ContactRefreshWorkflow.cpp
      hub/KnownPeople.cpp
      hub/OwnAccount.cpp
      hub/OwnProfileIconSync.cpp
      hub/PeopleSearch.cpp
      hub/ProviderRegistrations.cpp
    PUBLIC_LIBS
      pp_account
      pp_delivery_hub
      pp_core_net_registration
      pp_delivery_types
      pp_core_people_peers
      pp_core_net
      pp_core_people
      pp_core_crypto
      pp_core_error
      pp_core_runtime
      pp_core_runtime_app)
  pp_add_test_subdirectory(hub/tests)
endif()
