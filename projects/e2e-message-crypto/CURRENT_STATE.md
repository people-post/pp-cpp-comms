# Current state — as of 2026-12-15

<!-- Moved here from the app's repo, 2026-12-15; earlier history is there. -->

Inventory of what exists in the code today for message encryption. Update when landing phase work.

**Planned:** full E2E stack in [DESIGN.md](DESIGN.md) — see [PHASES.md](PHASES.md).  
**Agent batch:** Waves **1** (**c1**), **5** (**c2**), and **6** (**c3**) are **done**. Public auto-key (c3+), group pairwise E2E and the public device-lock rekey (c3++, E027) are in the code. Next: c4 PQ leftovers (PHASES § c4).

The wire that shipped is envelope v4, signed by the sending device's ML-DSA-65 key, with `account:…` ids:
[MESSAGE_ENCRYPTION](../../docs/contracts/MESSAGE_ENCRYPTION.md). Paths below are this repo's unless they name another
library; the app holds the SQLite stores and the screens.

## Release scope

| In scope | Out of scope (unless expanded) |
|----------|--------------------------------|
| d0 (complete), c1, c2, c3 — **private `e2e` tier** | c4 PQ |
| **`e2e_public` auto-key (E024)** — compose + ingest for direct threads | |
| **Group pairwise E2E (E022/D095)** — N ciphertexts per member, membership events | MLS / sender-key tree |

## E2E crypto module

| Area | Status | Location |
|------|--------|----------|
| AEAD blob, KEM, constants | **Implemented** | pp-cpp-core `core/crypto/` (`MessageCipher`, `EncryptedPayload`, `HybridKem`, `CryptoConstants.h`) |
| libsodium, ML-KEM, ML-DSA, `ReplayWindow` | **Yes** | pp-cpp-crypto (pinned in `cmake/PpPins.cmake`) |
| Session codecs | **Implemented** | `modules/delivery/` (`SessionKeyDeriver`, `CanonicalAad`, `PskFingerprint`, `AutoKeyEstablishment`) |
| `IPeerSessionStore` (was `IPskSessionStore`) | **Port + in-memory store** | `modules/delivery/types/IPeerSessionStore.h`, `delivery/PeerSessions.h`; the app's SQLite store fills it |
| `PskBundleCodec` (E020) | **Implemented** | `modules/delivery/PskBundleCodec.*` |
| Unit tests + frozen vectors | **6 tests** | `modules/delivery/tests/crypto_vectors_test.cpp` |
| `docs/contracts/MESSAGE_ENCRYPTION.md` | **Promoted** | Stable crypto contract, [here](../../docs/contracts/MESSAGE_ENCRYPTION.md) |
| WIRE_SCHEMAS, COMPATIBILITY | **The app's contracts** | Normative wire; dirty disk + newer peer/API |

## Messaging integration (c2)

| Area | Status | Location |
|------|--------|----------|
| Relay wire codec | **Implemented** | `modules/delivery/E2eRelayPayloadCodec.*` |
| Envelope signing (E014, shipped as v4) | **Implemented** | `modules/delivery/EnvelopeSigner.*` |
| Outbound encrypt (`channel == e2e`, `e2e_public`) | **Implemented** | `MeshDeliveryOrchestrator` (`modules/messaging/hub/`), `modules/delivery/OutboundMessage.*`, `E2ePublicSessionLogic.*` |
| Group outbound encrypt (pairwise per member) | **Implemented** | `MeshDeliveryOrchestrator`, `modules/messaging/GroupE2ePayloadCodec.*` |
| Inbound decrypt | **Implemented** | `modules/messaging/RelayReceivePipeline.*`, `modules/conversation/ThreadReceivePipeline.*` |
| History re-encrypt on export | **Implemented** | `modules/messaging/ChatHistoryResponder.*` |
| Peer key resolver (cards, then directory — E028) | **Implemented** | pp-cpp-core `core/people/` (`AccountKeyResolver`, `PeerSigningKeyStore`, `PeerKemKeyStore`) |
| Hub wiring | **Implemented** | `modules/messaging/hub/ConversationsHub.*` |

## PSK UX (c3)

| Area | Status | Location |
|------|--------|----------|
| Generate on secure-thread open | **Implemented** | `PskSessionCoordinator::EnsureGenerated` (`modules/conversation/`), called by `MeshDeliveryOrchestrator`; the app's contacts screen |
| Export raw base64 + fingerprint | **Implemented** | The app's chat screen |
| Import raw base64 or bundle JSON | **Implemented** | `PskSessionCoordinator`; the app's chat screen |
| Verify gate (`psk_verified_at`) | **Implemented** | `MarkPskVerified` / `IsPskVerified` (`delivery/PeerSessions.h`); send blocked until verified |
| `rotate_psk` + bundle export | **Implemented** | `PskSessionCoordinator::RotatePskAndExportBundle`; the app's compromised banner |
| Signing key fingerprint on add-contact | **Implemented** (display-only) | The app's contact screen |
| `e2e_public` send | **Implemented** (auto-key) | `MeshDeliveryOrchestrator`, `delivery/AutoKeyEstablishment.*` |
| Public device-lock rekey (E027) | **Implemented** | `modules/conversation/PublicPskLockCoordinator.*`, `modules/delivery/PskRotateCodec.*` |

## Related messaging (today)

| Area | Status | Location |
|------|--------|----------|
| Payload bytes on wire (`e2e`) | **AEAD ciphertext** | `modules/delivery/E2eRelayPayloadCodec.*` |
| Outbound signing | **Envelope v4, device ML-DSA-65** | `EnvelopeSigner`, `MeshDeliveryOrchestrator` |
| Inbound verify | **Account cards, directory when configured** | `PeerSigningKeyStore`, `AccountKeyResolver` (pp-cpp-core) |
| Tier split (`e2e` / `e2e_public`) | **Implemented** | `ThreadChannel` (`delivery`); the app's chat-storage v2b |

## Tests

| Area | Location |
|------|----------|
| E2E crypto (frozen vectors) | `modules/delivery/tests/crypto_vectors_test.cpp` — **6 tests** |
| PSK bundle codec | `modules/delivery/tests/psk_bundle_codec_test.cpp` — **3 tests** |
| Peer session store | `modules/delivery/tests/peer_session_store_test.cpp` |
| Envelope v4 vectors and signer | `modules/delivery/tests/envelope_vectors_test.cpp`, `modules/messaging/tests/envelope_signer_test.cpp` |
| PSK session coordinator | `modules/conversation/tests/psk_session_coordinator_test.cpp` — **1 test** |
| Public device-lock coordinator (E027) | `modules/conversation/tests/public_psk_lock_coordinator_test.cpp` — **6 tests** |
| Relay encrypt/decrypt + pipeline | `modules/messaging/tests/e2e_relay_crypto_test.cpp` — **2 tests** |
| Public sessions (pair convergence) | `modules/messaging/tests/e2e_public_session_test.cpp` |
| Chat sync (encrypted envelopes) | `modules/messaging/hub/tests/chat_sync_test.cpp` — **16 tests** |
| Cross-cutting ingest | `modules/messaging/tests/messaging_cross_cutting_test.cpp` — **52 tests** |
| Live relay (D093, env-gated) | `modules/delivery/tests/relay_live_integration_test.cpp` |

## Known gaps (summary)

1. QR encode/decode for PSK (optional stretch).
2. Manual two-profile live-relay walkthrough (dev QA).
3. **c1 rule still applies:** no messaging includes in the crypto primitives (pp-cpp-core `core/crypto/`).
4. The frozen AAD and v1 sign-bytes vectors (DESIGN, MESSAGE_ENCRYPTION) carry `channel = 1` for `e2e`, the pre-E023 numbering; the code numbers `e2e` `0`. `crypto_vectors_test` checks the round trip, not those bytes, and `tools/` still writes `1`.

## Phase c3 exit criteria

- [x] Generate/export/import PSK UX
- [x] Fingerprint verify gate before send
- [x] `rotate_psk` bundle export/import with retired tail cap
- [x] Compromised-banner rotate path
- [x] Automated coordinator tests green
- [ ] QR OOB (deferred)
