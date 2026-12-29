// What a peer says about what contacting it costs, and a payment promise: the details of InitiationBillingCodec and
// PaymentPromiseWireCodec, read by their control type. Each that is read is written and read again as the same.

#include "delivery/testing/FuzzChecks.h"
#include "pricing/InitiationBillingCodec.h"
#include "pricing/PaymentPromiseWireCodec.h"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace pp::pricing;
using pp::delivery::testing::CheckReadsBack;

namespace {

/** An empty currency is written as the one there is. */
template <typename Detail>
bool Same(Detail read, const Detail& again) {
  if (read.currency.empty()) {
    read.currency = again.currency;
  }
  return read == again;
}

/** As its detail says it, every field of it. */
bool SamePromise(const PaymentPromise& read, const PaymentPromise& again) {
  return *PaymentPromiseWireCodec::EncodeDetail(read) == *PaymentPromiseWireCodec::EncodeDetail(again);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using Codec = InitiationBillingCodec;
  const auto message = pp::delivery::testing::SystemMessageOfInput(data, size);
  const std::string detail = *pp::delivery::SystemDetailOf(message);
  if (const auto type = Codec::ControlTypeFromMessage(message)) {
    switch (*type) {
      case InitiationBillingControlType::ChargeRequired:
        CheckReadsBack(detail, Codec::DecodeChargeRequired, Codec::EncodeChargeRequired, Same<ChargeRequiredDetail>);
        break;
      case InitiationBillingControlType::InitiationOffer:
        CheckReadsBack(detail, Codec::DecodeInitiationOffer, Codec::EncodeInitiationOffer, Same<InitiationOfferDetail>);
        break;
      case InitiationBillingControlType::InitiationAccept:
        CheckReadsBack(detail, Codec::DecodeInitiationAccept, Codec::EncodeInitiationAccept,
                       Same<InitiationAcceptDetail>);
        break;
    }
  }
  if (PaymentPromiseWireCodec::ControlTypeFromMessage(message)) {
    CheckReadsBack(detail, PaymentPromiseWireCodec::DecodeDetail, PaymentPromiseWireCodec::EncodeDetail, SamePromise);
  }
  return 0;
}
