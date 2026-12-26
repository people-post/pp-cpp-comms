#pragma once

#include "calls/ICallBilling.h"
#include "pricing/InitiationOffers.h"

#include <memory>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {

/**
 * Calls' billing over pricing's offers of first contacts: turns the one's words into the other's, and holds no rule.
 * `book` may be null (calls are then free); both outlive every call, and the stack given this.
 */
std::shared_ptr<calls::ICallBilling> MakeCallBilling(pricing::IInitiationBillingBook* book,
                                                     const ILocalAccount& account);

} // namespace pp::calls_binding
