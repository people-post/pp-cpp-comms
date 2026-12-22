#pragma once

#include "content/RelayFileTransfer.h"
#include "messaging/attachments/FileOffers.h"
#include "messaging/attachments/HolderFetch.h"
#include "delivery/RelayClients.h"
#include "delivery/types/ChatPayloadTypes.h"
#include "conversation/types/IThreadCatalog.h"
#include "core/net/OrgBackendClients.h"
#include "core/people/ContactsStore.h"
#include "core/people/IdentityStore.h"

#include "common/Error.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * Where a fetch's bytes (or its final error) came from: a pushed copy on this device, the peer, a node relay holding
 * the blob, or the server.
 */
enum class AttachmentFetchSource : int { None, Pushed, Peer, Server, Node };

struct AttachmentFetchContext {
  std::string thread_id;
  IThreadCatalog* store = nullptr;
  ContactsStore* contacts = nullptr;
  IdentityStore* identity = nullptr;
  /** The peer client the job started with, held to its end (a detach meanwhile leaves it answering "detached"). */
  std::shared_ptr<IChatBlobPeerClient> peer_client;
  std::string profile_data_dir;
  /** (bytes received, bytes expected) of a CDN download; false cancels it. */
  std::function<bool(uint64_t done, uint64_t total)> progress;
  /** Tests only: allow a plain-http / loopback CDN url (a peer-controlled url is https + public otherwise). */
  bool allow_local_cdn_for_test = false;
  /**
   * Tests only: with no runtime running, a peer's answer continues on the answering thread (the server download, the
   * size check, the decrypt) instead of ending "not ready". The app never sets it: there the answer only posts.
   */
  bool run_peer_answer_inline_for_test = false;
  /** Our node relays' stores, for a version 2 reference's holders; none: the holders are skipped. */
  NodeStoreLookup node_stores;
  /** The places file offers gave for a reference, newest first (the ladder's step 5); none: not asked. */
  std::function<std::vector<OfferedPlace>(const ContentRef& fields)> offered_places;
  /** An offered place did not give the reference's bytes. */
  std::function<void(const ContentRef& fields, const OfferedPlace& place)> offered_place_failed;
  /** Optional: set to where the result came from (the `attachment.fetch` metric); read once the fetch has finished. */
  std::shared_ptr<std::atomic<AttachmentFetchSource>> source;
};

/**
 * The app was not running when the peer answered (start-up, quit): the fetch is not continued. Nothing was downloaded
 * and no server was asked, so FetchFailureReachedTheServer is false for it and a later look queues the file again.
 */
Error AttachmentFetchNotReadyError();
bool IsAttachmentFetchNotReady(const Error& error);

/** True when a holder, the CDN URL, pending ciphertext, or the peer fetch path may apply. */
bool CanFetchAttachment(const ContentRef& fields, const AttachmentFetchContext& context);

/**
 * A version 2 reference's bytes are its blob: they hash to `blob_id` at `blob_length` (whichever way they came).
 * Version 1: true.
 */
bool IsTheReferencedBlob(const ContentRef& fields, const std::vector<uint8_t>& ciphertext);

/**
 * Fetch ciphertext (projects/file-delivery DESIGN.md § The fetch ladder): a pending pushed copy; the sender's device
 * for a small file or one with no other place; a version 2 reference's holders, in order; the CDN GET; the places file
 * offers gave.
 */
Roe<std::vector<uint8_t>> FetchAttachmentCiphertext(const ContentRef& fields, const AttachmentFetchContext& context);
void FetchAttachmentCiphertextAsync(const ContentRef& fields, const AttachmentFetchContext& context,
                                    std::function<void(Roe<std::vector<uint8_t>>)> on_done);

/** Decrypt verified attachment bytes (local → peer → CDN ladder). */
Roe<std::vector<uint8_t>> FetchAndDecryptAttachment(const ContentRef& fields, const AttachmentFetchContext& context);
void FetchAndDecryptAttachmentAsync(const ContentRef& fields, const AttachmentFetchContext& context,
                                    std::function<void(Roe<std::vector<uint8_t>>)> on_done);

} // namespace pp::messaging
