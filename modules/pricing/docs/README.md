# pricing — capability docs

Initiation pricing: what contacting someone costs, for messages and calls alike (`InitiationOffers`: the offer due to a peer, our floor against a peer's, the pair opened; calls ask it through `calls_binding`), and the system-control families initiation billing and payment promises ride. The payment promise itself (its codec, checks, store and lifecycle) is pp-cpp-core's `payment` capability (`"core/payment/…"`), which every paid service uses.

**Paths** (`modules/pricing/`, included as `"pricing/…"`, namespace `pp::pricing`; cpp-source-layout CS006): [`pricing/`](../). Its targets are in [`CMakeLists.txt`](../CMakeLists.txt); its tests carry the CTest label `capability:pricing`.

**Below it:** delivery, core's payment, and what is below them.

This folder holds the capability's own docs: documentation lives with what it describes.
