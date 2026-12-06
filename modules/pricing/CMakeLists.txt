# The pricing module (projects/capability-repos CR008, CR030): what contacting someone costs, for messages and calls
# alike — initiation billing (its codec and store) — and the system-control families billing and payment promises ride
# (projects/pricing/). The payment promise itself is pp-cpp-core's (core/payment). Includes read "pricing/…",
# namespace pp::pricing (cpp-source-layout CS001, CS006). It uses delivery and what is below it.
pp_dude_module(pricing)

# Built with the app only (no headless build uses it yet); its stores are JSON files in the profile.
if(NOT PP_HEADLESS)
  pp_browser_add_lib_library(pp_pricing
    SOURCES
      InitiationBillingCodec.cpp
      InitiationBillingStore.cpp
      InitiationPricing.cpp
      PaymentPromiseWireCodec.cpp
      PricingControlFamilies.cpp
    PUBLIC_LIBS
      pp_core_payment
      pp_core_people_types
      pp_delivery_types
      pp_core_error
      pp_core_crypto)

  pp_add_test_subdirectory(tests)
endif()
