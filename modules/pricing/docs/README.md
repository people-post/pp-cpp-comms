# pricing — capability docs

Initiation pricing: what contacting someone costs, for messages and calls alike, and the system-control families initiation billing and payment promises ride. The payment promise itself (its codec, checks, store and lifecycle) is pp-cpp-core's `payment` capability (`"core/payment/…"`), which every paid service uses.

**Paths** (`modules/pricing/`, included as `"pricing/…"`, namespace `pp::pricing`; capability-repos CR030, cpp-source-layout CS006): [`pricing/`](../). Its targets are in [`CMakeLists.txt`](../CMakeLists.txt); its tests carry the CTest label `capability:pricing`.

**Below it:** delivery, core's payment, and what is below them ([capability-repos DESIGN § Target](https://github.com/people-post/pp-dude/blob/main/projects/capability-repos/DESIGN.md#target), [SRC_LAYOUT § Capabilities (across layers)](https://github.com/people-post/pp-dude/blob/main/docs/architecture/SRC_LAYOUT.md#capabilities-across-layers)).

## Docs about it

- Projects: [pricing](https://github.com/people-post/pp-dude/tree/main/projects/pricing/)
- Decisions: [CR020](https://github.com/people-post/pp-dude/blob/main/projects/capability-repos/DECISIONS.md#cr020--secure-delivery-below-messaging-and-realtime), [CR022](https://github.com/people-post/pp-dude/blob/main/projects/capability-repos/DECISIONS.md#cr022--capabilities-move-into-capabilitiesname-before-any-repo-split)

This folder holds the capability's own docs and leaves with its code when the capability leaves pp-browser ([CR025](https://github.com/people-post/pp-dude/blob/main/projects/capability-repos/DECISIONS.md#cr025--documentation-lives-with-what-it-describes-pp-specs-public-holds-shared-contracts-vectors-and-cross-repo-programs), [CR005](https://github.com/people-post/pp-dude/blob/main/projects/capability-repos/DECISIONS.md#cr005--move-a-capability-only-when-a-second-app-needs-it)). The contracts and projects above stay where they are until then; shared ones go to pp-specs after release 1.
