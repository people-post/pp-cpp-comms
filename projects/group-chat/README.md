# Group chat

<!-- Moved here from the app's repo, 2026-12-12; earlier history is there. -->

**Status:** In progress — open groups (O) built, labs to run. Today: [CURRENT_STATE.md](CURRENT_STATE.md)  
**Owner:** Hongwei + agents  
**Stable refs:** the `conversation` module's [docs](../../modules/conversation/docs/README.md) and
[wire](../../modules/conversation/docs/WIRE.md); calls [V062](https://github.com/people-post/pp-cpp-realtime/blob/main/projects/p2p-av-calls/DECISIONS.md#v062--guests-in-a-groups-call-labelled-brought-by-members-removed-by-owner-and-admins)

## One-line goal

Multi-party E2E group chat with owner-signed membership, invite/block controls, and fork-with-members — built on
pairwise sender-keys (N ciphertexts per message) and relaxed ingest (D046).

The engine is here: membership, the owner's statement and the signed changes on it, roles and presets, invites and
links, the member check, ingest, the wire. What the user sees of a group (screens, copy, flows) and the SQLite stores
are the app's, with the same G ids where a decision has both sides.

## Documents

| File | Purpose |
|------|---------|
| [DESIGN.md](DESIGN.md) | Architecture, membership protocol, roles, invite policy, wire schema, restore and roster sync, open groups |
| [DECISIONS.md](DECISIONS.md) | ADRs (G001+) |
| [PHASES.md](PHASES.md) | Ordering and checkboxes |
| [CURRENT_STATE.md](CURRENT_STATE.md) | What landed, what is next |

## Dependencies

| Prerequisite | Status |
|--------------|--------|
| Private direct E2E (waves 1–7) | Done |
| `e2e_public` auto-key (E013/E024) | Required for pairwise key bootstrap |
| Group wire + N ciphertexts (D095) | This project |

## Phases

Base C0–C5, signed roster R (G010–G013), size limit L (G014), mentions M (G015), open groups O (G017–G023, accepted
2026-11-05): [PHASES.md](PHASES.md); status in [CURRENT_STATE.md](CURRENT_STATE.md).
