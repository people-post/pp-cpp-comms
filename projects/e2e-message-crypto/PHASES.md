# Phased roadmap

<!-- Moved here from the app's repo, 2026-12-15; the waves ran there, and paths in the checklists are where the work lives now. -->

Check boxes when the work is **merged and verified**. **Design must be solid before c1** — resolve open questions in [DECISIONS.md](DECISIONS.md) and complete d0 exit criteria in [CURRENT_STATE.md](CURRENT_STATE.md).

This file has **two orderings**:

| Ordering | Use when |
|----------|----------|
| **Phase sections below** (d0 → c1 → c2 → …) | Traceability, exit criteria, dependencies |
| **[Agent batch delivery](#agent-batch-delivery-order)** | Agents finish all in-scope work before a single release — parallel with the app's chat-storage waves |

---

## Traceability

| Phase | Agent wave | Depends on | Maturity |
|-------|------------|------------|----------|
| d0 | — (done) | — | Design baseline |
| c1 | 1 | d0 | `base/crypto`, frozen vectors, no messaging types |
| c2 | 5 | c1; chat v2b + v6 (the app's chat-storage) | Private `e2e` encrypt/decrypt on relay |
| c3 | 6 | c2; chat v2b “Secure message” | PSK UX, rotation, verify gate |
| c3+ | 7 | c3 | `e2e_public` auto-key (E013/E024) |
| c3++ | — | c3+ | Public 1:1 device-lock rekey (E027) |
| c4 | — (deferred) | c3+ | Post-quantum hybrid |

---

## Agent batch delivery order

For **batch delivery** (agents complete work before one release), coordinate with the app's chat-storage agent waves. Phase checklists below are unchanged.

### Critical path (cannot parallelize)

```
d0 (complete)
  → c1  ∥  chat v2a-core          ← wave 1
  → chat v2a-p2p + v2b            ← wave 2
  → chat v3 ∥ v4                  ← wave 3
  → chat v6 (split sub-packages)  ← wave 4 — blocks c2
  → c2 → c3                       ← waves 5–6
```

**c2 is blocked by chat v6** (`sender_seq`, `session_epoch` on envelope for AAD + E014). **c1 is not** — start c1 in wave 1 alongside chat v2a-core.

### E2E waves (this project)

| Wave | Phase | Work | Checkpoint |
|------|-------|------|------------|
| **1** | **c1** | Vendor libsodium; the crypto module; the SQLite PSK store skeleton; **all** frozen vector tests | No `#include` of `ThreadTypes` / `MeshDeliveryOrchestrator` in `base/crypto` |
| **5** | **c2** | `MeshDeliveryOrchestrator` encrypt/decrypt; `EnvelopeSigner`; `PeerSigningKeyStore`; inbound verify before decrypt | Two devices, shared PSK, relay sees ciphertext only |
| **6** | **c3** | Generate/export/import PSK; fingerprint gate; rotation bundle (D086); compromise hooks to chat D038 | User verify + send/receive + simulated epoch bump |
| **7** | **c3+** | Public tier auto-key (E013/E024) + chat `e2e_public` functional | Landed |

### Agent session reading list

1. [DESIGN.md](DESIGN.md) — module map, test vectors
2. [docs/contracts/MESSAGE_ENCRYPTION.md](../../docs/contracts/MESSAGE_ENCRYPTION.md) — normative wire/crypto (agents implement against this)
3. The app's WIRE_SCHEMAS — `RelayEnvelope`, binary ChatPayload (c2+)
4. The app's COMPATIBILITY — forward-compat vs hard reject
5. The app's chat-storage DESIGN § Implementer constraints — when touching envelope or store columns
6. Relevant **phase checklist** below + [CURRENT_STATE.md](CURRENT_STATE.md) (update in same PR)

### Rollout gates to skip in batch mode

| Gate | Batch-mode alternative |
|------|-------------------------|
| c1 before any chat work | c1 only needs d0 — **parallel** with v2a-core |
| c2 after full v6 UX | c2 needs v6 **envelope + ingest pipeline**, not every v6 UX banner |
| Per-phase doc churn | Batch the app's P2P_MESSAGING and agent guide updates at end of c1 or c3 |

### Anti-patterns (cause rework)

- Messaging includes from `base/crypto` before c2
- Encrypt/decrypt before chat v6 adds `sender_seq` / `session_epoch` to envelope types
- Signing JSON `dump()` instead of E014 canonical bytes
- Skipping frozen vector tests in c1 (“fix in c2”)

### Scope: what “all phases” means

| Include in v1 batch | Defer |
|---------------------|-------|
| d0, c1, c2, c3 | c4 (PQ) |
| Private `e2e` only | c3+ `e2e_public` auto-key unless explicitly in scope |
| | Group E2E (E022), identity encryption at rest |

---

## Phase d0 — Design baseline

**Goal:** Agreed spec in this project folder; no production code yet.

### Documents

- [x] [README.md](README.md) — scope, links, progress table
- [x] [DESIGN.md](DESIGN.md) — threat model, algorithms, wire format, module map, PQ posture
- [x] [DECISIONS.md](DECISIONS.md) — E001–E008 recorded from planning discussions
- [x] [CURRENT_STATE.md](CURRENT_STATE.md) — inventory + d0 checklist
- [x] [PHASES.md](PHASES.md) — this file
- [x] Cross-link from [projects/README.md](../README.md)
- [x] Cross-link from the app's chat-storage README

### Design closure (required before c1)

- [x] Resolve **O001** — `body.e2e.payload_b64` (E009)
- [x] Resolve **O002** — binary `ChatPayload` plaintext (E010/D087)
- [x] Resolve **O003** — PSK establishment UX (E011); rotation bundle (E020/D086)
- [x] Resolve **O006** — peer signing keys (E016)
- [x] Resolve **O007** — `e2e_public` auto-key trust anchor (E024); CAIP-10 blockchain ids (D091)
- [x] Document canonical **Ed25519 sign payload** field list for e2e envelopes (coordinate with chat-storage v6) — E014
- [x] Add **Ed25519 frozen test vectors** (hex) to DESIGN.md § Test vectors
- [x] Add **HKDF** frozen test vector to DESIGN.md § Test vectors (E015)
- [x] Add AEAD / blob codec frozen test vectors ([`tools/gen_aead_vectors.py`](tools/gen_aead_vectors.py))
- [x] Promote to [docs/contracts/MESSAGE_ENCRYPTION.md](../../docs/contracts/MESSAGE_ENCRYPTION.md) (stable reference copy)

**Exit criteria:** All open decisions for c1 resolved; **all** frozen test vectors (incl. AEAD/codec) in DESIGN.md; `docs/contracts/MESSAGE_ENCRYPTION.md` promoted; human sign-off to start implementation.

---

## Phase c1 — `base/crypto` groundwork

**Goal:** Self-contained libsodium module; unit tests; **no** `ThreadTypes` / `MeshDeliveryOrchestrator` changes.

**Depends on:** d0 exit.

### Vendor libsodium

libsodium is pp-cpp-crypto's today (pinned in `cmake/PpPins.cmake`).

- [x] Vendor `libsodium` (`jedisct1/libsodium` tag `1.0.20`), its upstream record and README
- [x] Build it with tests and benchmarks off
- [x] Link the base library to `sodium`

### Crypto module (now pp-cpp-core `core/crypto/` and `modules/delivery/`: [DESIGN § Crypto module map](DESIGN.md#crypto-module-map))

- [x] `CryptoTypes.h`, `CryptoConstants.h`
- [x] `PskFingerprint` — BLAKE2b-256 + display format
- [x] `SessionKeyDeriver` — HKDF-SHA256 per DESIGN
- [x] `CanonicalAad` — build/parse per byte layout
- [x] `MessageCipher` — XChaCha20-Poly1305 AEAD
- [x] `EncryptedPayload` — blob codec + base64
- [x] `ReplayWindow` — seq acceptance helper
- [x] `IPskSessionStore` (now `delivery/types/IPeerSessionStore.h`) + the app's SQLite store — `chat_targets` PSK columns in `profile.db` (E008/D084, E018)

### Tests

- [x] GTest vector tests (now `modules/delivery/tests/crypto_vectors_test.cpp`)
- [x] HKDF determinism matches DESIGN test vector
- [x] AEAD round-trip, tamper fail, wrong AAD fail
- [x] Codec round-trip; ReplayWindow accept/reject
- [x] PskSessionStore load/save round-trip; retired PSK lookup by epoch (E018) — `modules/delivery/tests/peer_session_store_test.cpp`, on the in-memory store; the app tests its SQLite one

### Docs / agent guide

- [x] Agent guide row for the crypto module + `docs/contracts/MESSAGE_ENCRYPTION.md`

**Exit criteria:** All c1 tests green; module usable from tests/examples without messaging includes.

---

## Phase c2 — Messaging integration

**Goal:** E2E direct tiers encrypt body on send, decrypt on poll (D090).

**Depends on:** c1; the app's chat-storage v2b (channel split) and v6 (`sender_seq`, `session_epoch` on envelope).

### Envelope and types

- [x] Wire shape: `body.e2e.payload_b64` only (chat v2a-p2p — plaintext bytes until c2)
- [x] `MeshDeliveryOrchestrator`: **encrypt/decrypt** on `channel == e2e` (replace `RelayWirePayload` plaintext path)
- [x] Encrypt: `ChatPayloadCodec::Encode` → AAD → `MessageCipher` → `body.e2e.payload_b64`
- [x] Decrypt on poll → `ChatPayloadCodec::Decode` → `ThreadMessage`
- [x] `EnvelopeSigner` — build/verify canonical sign bytes per E014 (coordinate `ChatPayloadCodec` for body hash)
- [x] `IPeerSigningKeyResolver` + `RelayDirectorySigningKeyResolver` (since E028 pp-cpp-core's `AccountKeyResolver`) + `PeerSigningKeyStore` with provenance (E016/E024); lazy `GET /v1/users/{relay_user_id}`
- [x] Inbound Ed25519 verify before decrypt — resolve key via resolver (E016/E024, D081)

### Ingest

- [x] Wire `ReplayWindow` into receive path
- [x] Fail closed on decrypt error (do not store plaintext garbage)

### Docs

- [x] Update the app's P2P_MESSAGING relay envelope section
- [x] Update the app's chat-storage CURRENT_STATE

**Exit criteria:** Two devices with shared PSK exchange E2E messages via relay; relay cannot read body; public thread still plaintext. *(Automated round-trip + pipeline tests green.)*

---

## Phase c3 — Key distribution UX

**Goal:** Users can establish and rotate PSK without raw developer workflows.

**Depends on:** c2; chat-storage “Secure message” thread creation (v2b).

- [x] Secure-message flow: **Generate** PSK (CSPRNG, E011) — default for thread starter
- [x] **Export** epoch-1 key: raw base64 + Copy + fingerprint display (E011)
- [x] **Import** PSK: raw base64 (E011) or bundle on rotation (E020/D086)
- [x] Fingerprint compare + explicit confirm; persist **`psk_verified_at`**; E2E send gate until verified (E011)
- [x] Add-contact: display signing-key fingerprint (E016); **`[later]`** explicit confirm
- [x] Key rotation flow: `rotate_psk` → export **`pp-browser-psk-bundle-v1`** (E020/D086); append `retired_psks[]`, bump `session_epoch` (E018); epoch-only bump (D014) without retired entry
- [x] Bundle import: merge retired tail, cap at **`kMaxRetiredPskEpochs` (8)**; truncate disclosure when export omits older epochs
- [x] Compromise path hooks chat-storage D011/D038 UX (choice sheet + E018 disclosure copy)
- [ ] Optional: QR encode/decode for PSK

**Exit criteria:** User can start e2e thread, verify fingerprint, send/receive, rotate after simulated epoch bump.

---

## Phase c3++ — Public 1:1 device-lock rekey (E027)

**Goal:** Account-KEM default stays. Explicit **Use only this device…** on public 1:1. Quiet auto-`rotate_psk` only when both sides are device-bound. Device-scoped PSKs off the link bundle (M020 / D101).

- [x] `key_scope` + conversation KEM fields on `PeerSessionRecord` (`delivery/types/IPeerSessionStore.h`); the `chat_targets` columns (`profile.db` user_version 3) are the app's
- [x] `psk_rotate` system control + wrap to account vs conversation KEM (`conversation/PublicPskLockCoordinator.*`, `delivery/PskRotateCodec.*`)
- [x] Sibling `locked_out` path (`PublicKeyScope::LockedOut`)
- [ ] Link-device copies only `key_scope=account` (the app's link bundle; its state is tracked there)
- [x] Auto-rekey watermark on `device_pair` (`kPublicPskAutoRotateMsgCount`, `kPublicPskAutoRotateIntervalMs`); thread menu, confirm and banners are the app's
- [x] Tests: lock, sibling lock-out, both-lock, concurrent winner, auto-rekey gate (`modules/conversation/tests/public_psk_lock_coordinator_test.cpp`)

**Exit criteria:** Two profiles: lock from A, B sees notice, A's other install is locked out; after both lock, auto-rekey wraps to conversation KEMs.

---

## Phase c4 — Post-quantum migration

**Goal:** PQ account signing + ML-KEM auto-key (aggressive PQ — E026 / multi-device M008).

- [x] Choose libs: **mlkem-native** + **mldsa-native** (PQCP v2.0.0), not liboqs/OpenSSL 3.5
- [x] Vendor lean trees + CMake; `HybridKem` → ML-KEM-768 only; `MlDsa` wrapper + Account ID helper
- [x] Brief (www): KEM size **1184** + **ml-dsa-65-only** register/API verify + Account ID binding (hard cut; wipe legacy rows)
- [x] Client register uses account ML-DSA; `IdentityStore::SignBytes` / envelope verify → ML-DSA-65
- [x] Wire `ChatTargetKey` / `sender_contact_id` → Account ID (multi-device m2): `account:…` on the wire (MESSAGE_ENCRYPTION § Identity in AAD and wire)
- [ ] Migration: wipe/regenerate legacy Kyber-draft KEM blobs (client path started in IdentityStore)

**Exit criteria:** TBD when threat model and library support firm up.

---

## Explicitly out of scope (c1–c3 unless noted)

- Chaos-based encryption
- Replacing BoringSSL with libsodium globally
- **Group E2E** — pairwise sender-keys (E022)
- **Public tier auto-key** — after c3 (E021/E013/E024)
- libp2p direct transport crypto rewrite
- Encrypting `identity.json` at rest — **done** in the app's at-rest-crypto project (`identity.enc` + PIN vault)

## Suggested implementation order (cross-project)

See **[Agent batch delivery](#agent-batch-delivery-order)** and the app's chat-storage agent waves for parallel work. Dependency spine:

```
d0 (complete)
  → c1 ∥ chat v2a-core
  → chat v2a-p2p + v2b
  → chat v3 ∥ v4
  → chat v6 (schema → pipeline → sync → libp2p → integrity)
  → c2 → c3
  → c3+ (e2e_public auto-key — landed) → c3++ device-lock (E027)
  → group E2E (E022 — landed)
  → c4 PQ
```

---

## Changelog

| Date | Change |
|------|--------|
| 2026-07-02 | Agent batch delivery order — waves, reading list, cross-project critical path; traceability table |
| 2026-07-02 | Pre-implementation doc hygiene — CURRENT_STATE (libsodium vendored), release scope, P2P_MESSAGING alignment |
